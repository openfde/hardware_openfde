/*
 * Copyright (C) 2012 The Android Open Source Project
 * Copyright (C) 2021 The Openfde Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// HWC2 composer device with a wayland backend. All display functions are
// per display as required by hwcomposer2.h; the protocol state machine lives
// in common/hwc2_device.cpp, this file only implements the backend that
// presents per-display layer lists on wayland surfaces.

#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdlib.h>
#include <sys/time.h>
#include <sys/resource.h>
#include <unistd.h>
#include <wayland-client.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <poll.h>
#include <string>
#include <sstream>
#include <set>
#include <functional>
#include <algorithm>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <thread>

#include <log/log.h>
#include <cutils/properties.h>
#include <hardware/hwcomposer.h>
#include <hidl/HidlTransportSupport.h>
#include <system/graphics.h>
#include <ui/Rect.h>
#include <ui/GraphicBufferMapper.h>
#include <sync/sync.h>
#include <drm_fourcc.h>
#include <presentation-time-client-protocol.h>
#include <viewporter-client-protocol.h>
#include <gralloc_handle.h>
#include <cros_gralloc/cros_gralloc_handle.h>

#define ATRACE_TAG ATRACE_TAG_GRAPHICS
#include <cutils/trace.h>
#include <utils/Trace.h>

#include "../common/hwc2_device.h"
#include "../common/gralloc_handle_types.h"
#include "OpenfdeWindow.h"
#include "egl-tools.h"
#include "xdg-shell-client-protocol.h"

#include <hidl/HidlTransportSupport.h>

using ::android::OK;
using ::android::status_t;
using ::android::hardware::configureRpcThreadpool;
using ::android::hardware::joinRpcThreadpool;

using ::openfde::Hwc2Backend;
using ::openfde::Hwc2Device;
using ::openfde::Hwc2Display;
using ::openfde::Hwc2DumpState;
using ::openfde::Hwc2Layer;
using ::openfde::handle_ext;

using ::vendor::openfde::window::V1_1::IOpenfdeWindow;
using ::vendor::openfde::window::implementation::OpenfdeWindow;

using namespace HWC2;

namespace {

class WaylandBackend : public Hwc2Backend {
  public:
    WaylandBackend(struct display* display, bool useSubsurface, bool multiWindows)
        : mDisplay(display), mUseSubsurface(useSubsurface), mMultiWindows(multiWindows) {}

    ~WaylandBackend() override {
        shutdownTopologyPublish();
        for (auto& pair : mDisplay->buffer_map) {
            if (pair.second) {
                destroy_buffer(pair.second);
            }
        }
        mDisplay->buffer_map.clear();
        destroy_display(mDisplay);
    }

    // Hwc2Backend interface
    std::vector<hwc2_config_t> getConfigs(Hwc2Display& display) override {
        if (!display.isPrimary()) {
            // The external display exposes a single fixed configuration matching
            // the secondary wl_output's physical resolution.
            return {0};
        }
        // The primary display supports multiple resolutions: config 0 is the
        // real one, the rest are deduplicated presets
        std::vector<hwc2_config_t> configs;
        for (int i = 0; i < gScreenConfigCount; i++) {
            configs.push_back((hwc2_config_t)i);
        }
        return configs;
    }

    Error getActiveConfig(Hwc2Display& display, hwc2_config_t* outConfig) override {
        if (!display.isPrimary()) {
            *outConfig = 0;
            return Error::None;
        }
        *outConfig = mDisplay->active_config;
        return Error::None;
    }

    Error setActiveConfig(Hwc2Display& display, hwc2_config_t config) override;
    Error getAttribute(Hwc2Display& display, hwc2_config_t config, Attribute attribute,
                       int32_t* outValue) override;
    Error validate(Hwc2Display& display) override;
    Error present(Hwc2Display& display) override;
    // Renders the external display (non-primary) onto the secondary-output window.
    Error presentExternal(Hwc2Display& display);
    Hwc2DumpState getDumpState(Hwc2Display& display) override;

    // Creates the initial "Openfde" window matching the desktop file
    void createInitialWindow();

    // External display (wayland secondary output) management, mirroring the
    // x11 backend. The external display is a second wl_output on the same
    // wl_display connection, presented through a dedicated fullscreen window.
    void createExternalDisplays(Hwc2Device& device) override;
    void destroyExternalDisplay(void* backendData) override;
    bool isExternalDisplaySupported() override;

    // Re-evaluate external-display support after an output hotplug and fire the
    // kSupported/kUnsupported transition. Auto-closes the external display when
    // it can no longer be hosted (secondary output removed).
    static void onExternalDisplayChanged(void* userdata);
    void updateSupported(bool supported);
    void closeExternalIfUnsupported();

    // Debounced external-position publisher (mirrors x11's topology publish
    // thread): computes left/right/top/bottom from the outputs' logical geometry
    // and delivers openfde.external_position + the framework hook from a private
    // thread, never from the wayland dispatch thread.
    void publishTopologyFromGeometry(bool repin = false);
    void scheduleTopologyPublish(int32_t position, bool repin = false);
    // Force the compositor to recompute the external toplevel's global position
    // after the monitor layout settles (unmap + re-fullscreen on the target
    // wl_output). Runs on the topology publish thread, never on the dispatch
    // thread, so the sync wait cannot block output event delivery.
    void repinSecondaryWindowForTopology();
    void shutdownTopologyPublish();
    static void* topologyPublishThreadEntry(void* data);
    static void onDisplayTopology(int32_t position, void* userdata);
    static void onLogicalGeometryChanged(void* userdata);

    // Backend threads: wayland dispatch, window service and egl worker
    int startThreads();

  public:
    void setDevice(Hwc2Device* device) { mDevice = device; }

  private:
    void resizeWindows(int target_width, int target_height);
    // Re-assert fullscreen and stretch window geometry / viewport to the
    // output's current logical size after a mode change (x11's
    // resizeX11Windows + x11_update_scale equivalent), for both displays.
    void resizeWindowsForOutput(struct output* out);

    struct buffer* getWlBuffer(buffer_handle_t handle, const handle_ext& ext,
                               hwc_rect_t fallbackFrame);
    struct wl_surface* getSurface(hwc_rect_t frame, hwc_frect_t crop, Transform transform,
                                  struct window* window, bool multi);
    bool updateCursorSurface(Hwc2Layer& layer);
    void eraseCursorLayerBuffer(buffer_handle_t handle);

    static void* waylandThreadEntry(void* data);
    static void* windowServiceThreadEntry(void* data);

    struct display* mDisplay;
    std::map<std::string, struct window*> mWindows;
    bool mUseSubsurface;
    // Set after the Hwc2Device exists; used to ask the framework for a mode.
    Hwc2Device* mDevice = nullptr;
    bool mMultiWindows;

    pthread_t mWaylandThread = 0;
    pthread_t mWindowServiceThread = 0;
    pthread_t mEglWorkerThread = 0;

    // ---- External display (wayland secondary output) ----
    // Last known support state, so kSupported/kUnsupported only fire on change.
    bool mLastSupported = false;
    // The non-primary output used as the external display (nullptr when none).
    struct output* mSecondaryOutput = nullptr;
    // Top-level window presented on the secondary output.
    struct window* mSecondaryWindow = nullptr;
    // Window map for the external display (mirrors mWindows for the primary).
    std::map<std::string, struct window*> mSecondaryWindows;
    // Gralloc handles imported into buffer_map while the external display was
    // open. Used to release exactly those wayland buffers on close: the map is
    // keyed by handle POINTER, and SurfaceFlinger recycles freed handle
    // addresses, so stale entries would be hit by the next open's freshly
    // allocated buffers (getWlBuffer returns orphaned wl_buffers -> flicker).
    std::set<buffer_handle_t> mExternalBufferHandles;

    // ---- Topology publish debounce state (private thread) ----
    static constexpr int kTopologyDebounceMs = 180;
    std::mutex mTopoMutex;
    std::condition_variable mTopoCv;
    bool mTopoPending = false;
    bool mTopoRepin = false;
    bool mTopoExit = false;
    int32_t mTopoPosition = 0;
    int64_t mTopoDueMs = 0;
    std::thread mTopoThread;
};

static void setupViewportDestination(wp_viewport* viewport, hwc_rect_t frame,
                                     struct display* display) {
    wp_viewport_set_destination(viewport,
            fmax(1, ceil((frame.right - frame.left) * display->aosp_to_wl_scale_x)),
            fmax(1, ceil((frame.bottom - frame.top) * display->aosp_to_wl_scale_y)));
}

void WaylandBackend::eraseCursorLayerBuffer(buffer_handle_t handle) {
    auto it = mDisplay->buffer_map.find(handle);
    if (it != mDisplay->buffer_map.end()) {
        destroy_buffer(it->second);
        mDisplay->buffer_map.erase(it);
    }
}

static bool isCursorLayer(const std::string& layerName) {
    return layerName.length() >= 12 && layerName.substr(0, 12) == "[BBQ] Sprite";
}

bool WaylandBackend::updateCursorSurface(Hwc2Layer& layer) {
    if (!mDisplay->cursor_surface) {
        return false;
    }

    const std::string& layerName = layer.getName();
    if (!isCursorLayer(layerName)) {
        return false;
    }

    /*
     * To update the wayland cursor, the fde.mouse_icon_addr system property was introduced.
     * When the internal mouse shape changes, its value will change accordingly.
     * Its value is set by SpriteController and PointerController.
     */
    int64_t mouse_icon_addr = property_get_int64("fde.mouse_icon_addr", 0);
    if (mDisplay->mouse_icon_addr != mouse_icon_addr) {
        mDisplay->mouse_icon_addr = mouse_icon_addr;
        mDisplay->additional_refresh_cursor_times = 0;
        eraseCursorLayerBuffer(layer.buffer());
    } else {
        if (mDisplay->additional_refresh_cursor_times > 60) {
            return true;
        }
        eraseCursorLayerBuffer(layer.buffer());
    }

    struct buffer* buf = getWlBuffer(layer.buffer(), layer.getHandleExt(),
                                     layer.displayFrame());
    if (!buf) {
        ALOGE("Failed to get wayland buffer");
        return true;
    }

    wl_surface_attach(mDisplay->cursor_surface, buf->buffer, 0, 0);
    if (wl_surface_get_version(mDisplay->cursor_surface) >= WL_SURFACE_DAMAGE_BUFFER_SINCE_VERSION)
        wl_surface_damage_buffer(mDisplay->cursor_surface, 0, 0, buf->width, buf->height);
    else
        wl_surface_damage(mDisplay->cursor_surface, 0, 0, buf->width, buf->height);
    //locally_calculated_scale add for mutter env
    if ((!mDisplay->viewporter && mDisplay->scale > 1) ||
        mDisplay->scale > mDisplay->locally_calculated_scale) {
        // With no viewporter the scale is guaranteed to be integer
        wl_surface_set_buffer_scale(mDisplay->cursor_surface, (int)mDisplay->scale);
    } else if (mDisplay->viewporter && mDisplay->scale != 1) {
        setupViewportDestination(mDisplay->cursor_viewport, layer.displayFrame(), mDisplay);
    }

    wl_surface_commit(mDisplay->cursor_surface);
    int32_t icon_hotspot_x = property_get_int32("fde.mouse_icon_hotspot_x", 5);
    int32_t icon_hotspot_y = property_get_int32("fde.mouse_icon_hotspot_y", 5);
    if (mDisplay->pointer) {
        wl_pointer_set_cursor(mDisplay->pointer, mDisplay->serial,
                              mDisplay->cursor_surface, icon_hotspot_x, icon_hotspot_y);
    }
    mDisplay->additional_refresh_cursor_times++;

    return true;
}

Error WaylandBackend::validate(Hwc2Display& display) {
    // Keep geo_changed scoped to the primary display: this flag is only for the
    // primary's full buffer_map rebuild. Both displays share one struct display,
    // so if the external display's geometry change also sets it, a present()
    // rebuild of buffer_map could destroy a buffer still in use by the external
    // display (in-use destroy).
    if (display.isPrimary() && display.geometryChanged() && mUseSubsurface) {
        mDisplay->geo_changed = true;
    }

    mDisplay->validate_seq++;
    for (auto* layer : display.getLayersByZ()) {
        if (isCursorLayer(layer->getName())) {
            // The cursor layer never goes through SurfaceFlinger GPU
            // compositing; it is presented on the wayland cursor surface.
            // Record global arbitration state: any display seeing a cursor
            // layer forbids hiding it.
            mDisplay->cursor_found_round = mDisplay->validate_seq;
            display.requestCompositionChange(*layer, Composition::Device);
            updateCursorSurface(*layer);
            continue;
        }

        Composition desired;
        if (display.isPrimary()) {
            desired = mUseSubsurface ? Composition::Device : Composition::Client;
            if (display.colorTransformForced()) {
                desired = Composition::Client;
            }
        } else {
            // The external display has only one render path, the "single-frame
            // client target" (presentExternal takes SF's composed result
            // directly); Device layers cannot be presented here. If SF still
            // requests Device composition, those layers neither go into the
            // client target nor have any way to be rendered. Force Client
            // composition for all layers so SF GPU-composites a client target
            // every frame and avoids a blank display.
            desired = Composition::Client;
        }
        display.requestCompositionChange(*layer, desired);
    }

    // Decide cursor visibility from the global arbitration state: hide only
    // after >=2 consecutive validate calls (across both displays) saw no
    // cursor layer, to avoid flicker from the two displays fighting.
    if (mDisplay->mouse_icon_addr != -1 &&
        mDisplay->validate_seq - mDisplay->cursor_found_round >= 2) {
        if (mDisplay->pointer) {
            wl_pointer_set_cursor(mDisplay->pointer, mDisplay->serial, NULL, 0, 0);
        }
        mDisplay->mouse_icon_addr = -1;
        ALOGI("wayland cursor hidden");
    }

    return Error::None;
}

static void update_shm_buffer(struct display* display, struct buffer* buffer) {
    // Slower but always correct
    if (display->gtype != GRALLOC_DEFAULT) {
        display->egl_work_queue.push_back(std::bind(egl_render_to_pixels, display, buffer));
        sem_post(&display->egl_go);
        sem_wait(&display->egl_done);
        return;
    }

    // Fast path for when the buffer is guaranteed to be linear and 4bpp
    void* data;
    int shm_stride, src_stride;
    android::Rect bounds(buffer->width, buffer->height);
    if (android::GraphicBufferMapper::get().lock(buffer->handle, GRALLOC_USAGE_SW_READ_OFTEN,
                                                 bounds, &data) == 0) {
        src_stride = buffer->pixel_stride;
        shm_stride = buffer->width;
        for (int i = 0; i < buffer->height; i++) {
            uint32_t* source = (uint32_t*)data + (i * src_stride);
            uint32_t* dist = (uint32_t*)buffer->shm_data + (i * shm_stride);
            uint32_t* end = dist + shm_stride;

            while (dist < end) {
                uint32_t c = *source;
                *dist = (c & 0xFF00FF00) | ((c & 0xFF0000) >> 16) | ((c & 0xFF) << 16);
                source++;
                dist++;
            }
        }
        android::GraphicBufferMapper::get().unlock(buffer->handle);
    }
}

struct buffer* WaylandBackend::getWlBuffer(buffer_handle_t handle, const handle_ext& ext,
                                           hwc_rect_t fallbackFrame) {
    uint32_t format = ext.format;
    uint32_t pixel_stride = ext.stride;
    uint32_t width = ext.width;
    uint32_t height = ext.height;

    if (!width)
        width = fallbackFrame.right - fallbackFrame.left;
    if (!height)
        height = fallbackFrame.bottom - fallbackFrame.top;

    auto it = mDisplay->buffer_map.find(handle);
    if (it != mDisplay->buffer_map.end()) {
        if (it->second->isShm) {
            if (width != (uint32_t)it->second->width || height != (uint32_t)it->second->height) {
                destroy_buffer(it->second);
                mDisplay->buffer_map.erase(it);
            } else {
                update_shm_buffer(mDisplay, it->second);
                return it->second;
            }
        } else {
            return it->second;
        }
    }

    struct buffer* buf;
    int ret = 0;

    buf = new struct buffer();
    if (mDisplay->gtype == GRALLOC_GBM) {
        struct gralloc_handle_t* drm_handle = (struct gralloc_handle_t*)handle;
        if (mDisplay->dmabuf) {
            ret = create_dmabuf_wl_buffer(mDisplay, buf, drm_handle->width, drm_handle->height, drm_handle->format, -1 /* compute drm format */, drm_handle->prime_fd, pixel_stride, drm_handle->stride, 0 /* offset */, drm_handle->modifier, handle);
        } else {
            ret = create_shm_wl_buffer(mDisplay, buf, drm_handle->width, drm_handle->height, drm_handle->format, pixel_stride, handle);
            update_shm_buffer(mDisplay, buf);
        }
    } else if (mDisplay->gtype == GRALLOC_CROS) {
        const struct cros_gralloc_handle* cros_handle = (const struct cros_gralloc_handle*)handle;
        if (mDisplay->dmabuf) {
            ret = create_dmabuf_wl_buffer(mDisplay, buf, cros_handle->width, cros_handle->height, cros_handle->droid_format, cros_handle->format, cros_handle->fds[0], pixel_stride, cros_handle->strides[0], cros_handle->offsets[0], cros_handle->format_modifier, handle);
        } else {
            ret = create_shm_wl_buffer(mDisplay, buf, cros_handle->width, cros_handle->height, cros_handle->droid_format, pixel_stride, handle);
            update_shm_buffer(mDisplay, buf);
        }
    } else if (mDisplay->gtype == GRALLOC_X100) {
        const X100_native_handle_t* cros_handle = (const X100_native_handle_t*)handle;
        if (mDisplay->dmabuf) {
            //stride = pixel_stride * 4 is based on aligned memory by page(32bit)
            ret = create_dmabuf_wl_buffer(mDisplay, buf, cros_handle->iWidth, cros_handle->iHeight, cros_handle->iFormat, -1, cros_handle->fd[0], pixel_stride, pixel_stride *4, 0,DRM_FORMAT_MOD_INVALID, handle);
            if (ret != 0) {
                ALOGE("x100 create dmabuf wl buffer failed");
            }
        } else {
            ret = create_shm_wl_buffer(mDisplay, buf, cros_handle->iWidth, cros_handle->iHeight, cros_handle->iFormat, pixel_stride, handle);
            if (ret != 0) {
                ALOGE("x100 create shm wl buffer failed");
            }
            update_shm_buffer(mDisplay, buf);
        }
    } else if (mDisplay->gtype == GRALLOC_FTG340) {
        const gc_private_handle_t* gc_handle = (const gc_private_handle_t*)handle;
        if (mDisplay->dmabuf) {
            ret = create_dmabuf_wl_buffer(mDisplay, buf, gc_handle->width, gc_handle->height, gc_handle->format,
                -1, gc_handle->prime_fd, pixel_stride, gc_handle->stride, 0, DRM_FORMAT_MOD_INVALID, handle);
        } else {
            ret = create_shm_wl_buffer(mDisplay, buf, gc_handle->width, gc_handle->height, gc_handle->format, pixel_stride, handle);
            update_shm_buffer(mDisplay, buf);
        }
    } else {
        if (mDisplay->gtype == GRALLOC_ANDROID) {
            ret = create_android_wl_buffer(mDisplay, buf, width, height, format, pixel_stride, handle);
        } else {
            ret = create_shm_wl_buffer(mDisplay, buf, width, height, format, pixel_stride, handle);
            update_shm_buffer(mDisplay, buf);
        }
    }

    if (ret) {
        ALOGE("failed to create a wayland buffer");
        delete buf;
        return NULL;
    }
    mDisplay->buffer_map[handle] = buf;

    return buf;
}

struct wl_surface* WaylandBackend::getSurface(hwc_rect_t frame, hwc_frect_t crop,
                                              Transform transform, struct window* window,
                                              bool multi) {
    mDisplay->windows[window->surface] = window;
    if (!multi) {
        mDisplay->layers[window->surface] = {
            .x = frame.left,
            .y = frame.top };
        // The AOSP resolution may differ from the physical one, in which case
        // the viewport stretches it to the fullscreen surface even at scale 1.
        const bool needViewport = mDisplay->viewporter &&
                (mDisplay->scale != 1 || mDisplay->aosp_to_wl_scale_x != 1.0 ||
                 mDisplay->aosp_to_wl_scale_y != 1.0);
        if ((needViewport && !window->viewport) || mDisplay->preferred_scale) {
            if (mDisplay->preferred_scale) {
                mDisplay->preferred_scale = false;
            }
            if (!window->viewport) {
                window->viewport = wp_viewporter_get_viewport(mDisplay->viewporter,
                                                              window->surface);
            }
            setupViewportDestination(window->viewport, frame, mDisplay);

            mDisplay->surface_width = (int)(mDisplay->full_width / mDisplay->scale);
            mDisplay->surface_height = (int)(mDisplay->full_height / mDisplay->scale);
            wl_update_scale(mDisplay);

            if (window->bg_viewport) {
                wl_surface_attach(window->bg_surface, window->bg_buffer, 0, 0);
                wl_surface_damage_buffer(window->bg_surface, 0, 0, 1, 1);
                wp_viewport_set_destination(window->bg_viewport, mDisplay->surface_width,
                                            mDisplay->surface_height);
                wl_surface_commit(window->bg_surface);
            }
            find_primary(mDisplay);
            if (mDisplay->num_outputs > 0 && mDisplay->primary) {
                xdg_toplevel_set_fullscreen(window->xdg_toplevel,
                                            mDisplay->primary->wl_output);
            } else {
                xdg_toplevel_set_fullscreen(window->xdg_toplevel, NULL);
            }
        } else if (window->viewport) {
            // Keep the stretch current after a resolution switch.
            setupViewportDestination(window->viewport, frame, mDisplay);
        }
        return window->surface;
    }

    struct wl_surface* surface = NULL;
    struct wl_subsurface* subsurface = NULL;
    struct wp_viewport* viewport = NULL;

    if (window->surfaces.find(window->lastLayer) == window->surfaces.end()) {
        surface = wl_compositor_create_surface(mDisplay->compositor);
        subsurface = wl_subcompositor_get_subsurface(mDisplay->subcompositor,
                                                     surface,
                                                     window->surface);
        if (mDisplay->viewporter)
            viewport = wp_viewporter_get_viewport(mDisplay->viewporter, surface);
        window->surfaces[window->lastLayer] = surface;
        window->subsurfaces[window->lastLayer] = subsurface;
        window->viewports[window->lastLayer] = viewport;
    }

    hwc_rect_t sourceCrop = {
        .left = (int)lroundf(crop.left),
        .top = (int)lroundf(crop.top),
        .right = (int)lroundf(crop.right),
        .bottom = (int)lroundf(crop.bottom),
    };

    if ((static_cast<int>(transform) & HWC_TRANSFORM_ROT_90)) {
        sourceCrop.left = (int)lroundf(crop.top);
        sourceCrop.top = (int)lroundf(crop.left);
        sourceCrop.right = (int)lroundf(crop.bottom);
        sourceCrop.bottom = (int)lroundf(crop.right);
    }

    if (mDisplay->viewporter) {
        wp_viewport_set_source(window->viewports[window->lastLayer],
                               wl_fixed_from_double(fmax(0, mDisplay->viewporter ? sourceCrop.left : sourceCrop.left / mDisplay->scale)),
                               wl_fixed_from_double(fmax(0, mDisplay->viewporter ? sourceCrop.top : sourceCrop.top / mDisplay->scale)),
                               wl_fixed_from_double(fmax(1, mDisplay->viewporter ? (sourceCrop.right - sourceCrop.left) :
                                                                                        (sourceCrop.right - sourceCrop.left) / mDisplay->scale)),
                               wl_fixed_from_double(fmax(1, mDisplay->viewporter ? (sourceCrop.bottom - sourceCrop.top) :
                                                                                        (sourceCrop.bottom - sourceCrop.top) / mDisplay->scale)));

        setupViewportDestination(window->viewports[window->lastLayer], frame, mDisplay);
    }

    wl_subsurface_set_position(window->subsurfaces[window->lastLayer],
                               floor(frame.left * mDisplay->aosp_to_wl_scale_x),
                               floor(frame.top * mDisplay->aosp_to_wl_scale_y));

    mDisplay->layers[window->surfaces[window->lastLayer]] = {
        .x = frame.left,
        .y = frame.top };
    return window->surfaces[window->lastLayer];
}

static void feedback_sync_output(void*, struct wp_presentation_feedback*,
                                 struct wl_output*) {
}

static void feedback_presented(void* data,
           struct wp_presentation_feedback* feedback,
           uint32_t tv_sec_hi,
           uint32_t tv_sec_lo,
           uint32_t tv_nsec,
           uint32_t,
           uint32_t,
           uint32_t,
           uint32_t) {
    WaylandBackend* backend = static_cast<WaylandBackend*>(data);
    wp_presentation_feedback_destroy(feedback);

    if (backend->getDevice()) {
        backend->getDevice()->setVsyncTimestamp(
                (((uint64_t)tv_sec_hi << 32) + tv_sec_lo) * 1e9 + tv_nsec);
    }
}

static void feedback_discarded(void*, struct wp_presentation_feedback* feedback) {
    wp_presentation_feedback_destroy(feedback);
}

static const struct wp_presentation_feedback_listener feedback_listener = {
    feedback_sync_output,
    feedback_presented,
    feedback_discarded
};

Error WaylandBackend::present(Hwc2Display& display) {
    // The external display is presented on the secondary wl_output window.
    if (!display.isPrimary()) {
        return presentExternal(display);
    }
    char property[PROPERTY_VALUE_MAX];

    // The primary output's mode/scale changed at runtime: re-derive the
    // physical size and surface size, then resize the windows to match.
    if (mDisplay->output_dirty.exchange(false) && mDisplay->primary &&
        mDisplay->primary->pixel_width > 0 && mDisplay->primary->pixel_height > 0) {
        struct output* p = mDisplay->primary;
        mDisplay->full_width = p->pixel_width;
        mDisplay->full_height = p->pixel_height;
        if (!mDisplay->preferred_scale && p->logical_width > 0) {
            double scale = (double)p->pixel_width / p->logical_width;
            scale = round(scale * 100.0) / 100.0;
            if (scale == 1 && p->scale > 1)
                scale = p->scale;
            mDisplay->scale = scale;
            mDisplay->locally_calculated_scale = scale;
        }
        mDisplay->surface_width = (int)(mDisplay->full_width / mDisplay->scale);
        mDisplay->surface_height = (int)(mDisplay->full_height / mDisplay->scale);
        wl_update_scale(mDisplay);
        mDisplay->geo_changed = true;
        ALOGI("output changed: physical %dx%d scale %.2f surface %dx%d",
              mDisplay->full_width, mDisplay->full_height, mDisplay->scale,
              mDisplay->surface_width, mDisplay->surface_height);
        std::scoped_lock lock(mDisplay->windowsMutex);
        resizeWindows(mDisplay->surface_width, mDisplay->surface_height);
        // Re-assert fullscreen on the new output geometry (mirrors x11's
        // resizeX11Windows: the compositor sends a new configure on a mode
        // change, and the window geometry / viewport must be stretched to the
        // new logical size or the surface stays at its old, smaller size).
        resizeWindowsForOutput(p);
    }

    // Debounced: only after the surface size has been stable for 500ms.
    int64_t pending = mDisplay->target_request_ms.load();
    if (pending && mDevice && display.isPrimary() &&
        property_get_bool("persist.openfde.auto_resolution", 1)) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        int64_t now = ts.tv_sec * 1000LL + ts.tv_nsec / 1000000 + 1;
        if (now - pending >= 500 &&
            mDisplay->target_request_ms.compare_exchange_strong(pending, 0)) {
            int tw, th;
            if (screen_config_pick_nearest(mDisplay->surface_width, mDisplay->surface_height,
                                           &tw, &th) &&
                (tw != mDisplay->width || th != mDisplay->height)) {
                ALOGI("auto resolution: surface %dx%d -> request AOSP %dx%d",
                      mDisplay->surface_width, mDisplay->surface_height, tw, th);
                mDevice->notifyDisplayModeRequest(tw, th,
                    mDisplay->refresh > 1000 ? mDisplay->refresh / 1000.0f : 60.0f);
            }
        }
    }

    if (mDisplay->geo_changed) {
        for (auto it = mDisplay->buffer_map.begin(); it != mDisplay->buffer_map.end(); it++) {
            if (it->second) {
                destroy_buffer(it->second);
            }
        }
        mDisplay->buffer_map.clear();
    }

    auto layers = display.getLayersByZ();

    /*
     * Client-composited layers must be presented through the client target in
     * order to keep a correct z-ordering; the client target replaces the
     * range of client-composited layers, same as the HWC1 implementation did
     * with the HWC_SKIP_LAYER range and the framebuffer target layer.
     */
    std::pair<int, int> clientRange(-1, -1);
    if (mUseSubsurface && !mMultiWindows) {
        for (size_t i = 0; i < layers.size(); i++) {
            if (layers[i]->compositionType() != Composition::Client)
                continue;

            if (clientRange.first == -1)
                clientRange.first = i;
            clientRange.second = i;
        }
    }

    /*
     * In prop "persist.openfde.multi_windows" we detect HWC let SF rander layers
     * And just show the target client layer (single windows mode) or
     * render each layers in wayland surface and subsurfaces.
     * In prop "openfde.active_apps" we choose what to be shown in window
     * and here if HWC is in single mode we show the screen only if any task are in screen
     * and in multi windows mode we group layers with same task ID in a wayland window.
     * And in prop "openfde.blacklist_apps" we select apps to not show in display.
     *
     * "openfde.active_apps" prop can be:
     * "none": No windows
     * "Openfde": Shows android screen in a single window
     * "AppID": Shows apps in related windows as explained above
     */
    property_get("openfde.active_apps", property, "none");
    std::string active_apps = std::string(property);
    property_get("openfde.blacklist_apps", property, "com.android.launcher3");
    std::string blacklist_apps = std::string(property);
    std::string single_layer_tid;
    std::string single_layer_aid;

    if (active_apps != "Openfde" && !property_get_bool("openfde.background_start", true)) {
        for (auto* layer : layers) {
            if (layer->getName().rfind("BootAnimation#", 0) == 0) {
                // force single window mode during boot animation
                active_apps = "Openfde";
                break;
            }
        }
    }

    std::scoped_lock lock(mDisplay->windowsMutex);
    if (active_apps == "none") {
        // Clear all open windows
        for (auto it = mWindows.begin(); it != mWindows.end(); it++) {
            if (it->second)
                destroy_window(it->second);
        }
        mWindows.clear();

        property_set("openfde.open_windows", "0");
        return Error::None;
    } else if (active_apps == "Openfde") {
        // Clear all open windows if there's any and just keep "Openfde"
        if (mWindows.find(active_apps) == mWindows.end() || !mWindows[active_apps]->isActive) {
            for (auto it = mWindows.begin(); it != mWindows.end(); it++) {
                if (it->second) {
                    destroy_window(it->second);
                }
            }
            mWindows.clear();
        } else {
            mWindows[active_apps]->lastLayer = 0;
            mWindows[active_apps]->last_layer_buffer = nullptr;
        }
    } else if (!mMultiWindows) {
        // Single window mode, detecting if any unblacklisted app is on screen
        bool showWindow = false;
        for (auto* layer : layers) {
            const std::string& layer_name = layer->getName();
            if (layer_name.substr(0, 4) == "TID:") {
                std::string layer_tid = layer_name.substr(4, layer_name.find('#') - 4);
                std::string layer_aid = layer_name.substr(layer_name.find('#') + 1, layer_name.find('/') - layer_name.find('#') - 1);

                std::istringstream iss(blacklist_apps);
                std::string app;
                while (std::getline(iss, app, ':')) {
                    if (app == layer_aid) {
                        showWindow = false;
                        break;
                    } else {
                        showWindow = true;
                        if (!single_layer_tid.length()) {
                            single_layer_tid = layer_tid;
                            single_layer_aid = layer_aid;
                        }
                        if (mWindows.find(single_layer_tid) != mWindows.end()) {
                            mWindows[single_layer_tid]->lastLayer = 0;
                            mWindows[single_layer_tid]->last_layer_buffer = nullptr;
                        }
                    }
                }
            }
        }
        // Nothing to show on screen, so clear all open windows
        if (!showWindow) {
            for (auto it = mWindows.begin(); it != mWindows.end(); it++) {
                if (it->second)
                    destroy_window(it->second);
            }
            mWindows.clear();

            property_set("openfde.open_windows", "0");
            return Error::None;
        }
        bool shouldCloseLeftover = true;
        for (auto it = mWindows.cbegin(); it != mWindows.cend();) {
            if (it->second) {
                // This window is closed, but android is still showing leftover layers, we detect it here
                if (!it->second->isActive || it->first == "Openfde") {
                    for (auto* layer : layers) {
                        const std::string& layer_name = layer->getName();
                        if (layer_name.substr(0, 4) == "TID:") {
                            std::string layer_tid = layer_name.substr(4, layer_name.find('#') - 4);
                            if (layer_tid == it->first) {
                                shouldCloseLeftover = false;
                                break;
                            }
                        }
                    }
                    if (shouldCloseLeftover) {
                        destroy_window(it->second);
                        mWindows.erase(it++);
                        shouldCloseLeftover = true;
                        std::string windows_size_str = std::to_string(mWindows.size());
                        property_set("openfde.open_windows", windows_size_str.c_str());
                    } else
                        ++it;
                } else
                    ++it;
            } else
                ++it;
        }
    } else {
        // Multi window mode
        // Checking current open windows to detect and kill obsolete ones
        for (auto it = mWindows.cbegin(); it != mWindows.cend();) {
            bool foundApp = false;
            for (auto* layer : layers) {
                if (layer->compositionType() != Composition::Device)
                    continue;
                const std::string& layer_name = layer->getName();
                if (layer_name.substr(0, 4) == "TID:") {
                    std::string layer_tid = layer_name.substr(4, layer_name.find('#') - 4);
                    if (layer_tid == it->first) {
                        it->second->lastLayer = 0;
                        it->second->last_layer_buffer = nullptr;
                        foundApp = true;
                        break;
                    }
                } else {
                    std::string LayerRawName;
                    std::istringstream issLayer(layer_name);
                    std::getline(issLayer, LayerRawName, '#');
                    if (LayerRawName == it->first) {
                        it->second->lastLayer = 0;
                        it->second->last_layer_buffer = nullptr;
                        foundApp = true;
                        break;
                    }
                }
            }
            // This window ID doesn't match with any selected app IDs from prop, so kill it
            if (!foundApp || (it->second && !it->second->isActive)) {
                if (it->second)
                    destroy_window(it->second);
                mWindows.erase(it++);
                std::string windows_size_str = std::to_string(mWindows.size());
                property_set("openfde.open_windows", windows_size_str.c_str());
            } else {
                ++it;
            }
        }
    }

    bool hasClientTarget = display.clientTarget() != nullptr;

    // Presents one buffer, either a device-composited hwc2 layer or the
    // client target (which replaces the former HWC1 framebuffer target layer)
    auto presentOne = [&](buffer_handle_t handle, const handle_ext& ext, hwc_rect_t frame,
                          hwc_frect_t crop, Transform transform, const std::string& layer_name,
                          int acquireFence) {
        struct window* window = NULL;

        if (active_apps == "Openfde") {
            // Show everything in a single window
            if (mWindows.find(active_apps) == mWindows.end()) {
                mWindows[active_apps] = create_window(mDisplay, mUseSubsurface, active_apps, "0", {0, 0, 0, 255});
                std::string windows_size_str = std::to_string(mWindows.size());
                property_set("openfde.open_windows", windows_size_str.c_str());
            }
            window = mWindows[active_apps];
        } else if (!mMultiWindows) {
            if (single_layer_tid.length()) {
                if (mWindows.find(single_layer_tid) == mWindows.end()) {
                    mWindows[single_layer_tid] = create_window(mDisplay, mUseSubsurface, single_layer_aid, single_layer_tid, {0, 0, 0, 255});
                    std::string windows_size_str = std::to_string(mWindows.size());
                    property_set("openfde.open_windows", windows_size_str.c_str());
                }
                window = mWindows[single_layer_tid];
            }
        } else {
            // Create windows based on Task ID in layer name
            if (layer_name.substr(0, 4) == "TID:") {
                std::string layer_tid = layer_name.substr(4, layer_name.find('#') - 4);
                std::string layer_aid = layer_name.substr(layer_name.find('#') + 1, layer_name.find('/') - layer_name.find('#') - 1);

                bool showWindow = false;
                std::istringstream iss(blacklist_apps);
                std::string app;
                while (std::getline(iss, app, ':')) {
                    if (app == layer_aid) {
                        showWindow = false;
                        break;
                    } else
                        showWindow = true;
                }

                if (showWindow) {
                    if (mWindows.find(layer_tid) == mWindows.end()) {
                        mWindows[layer_tid] = create_window(mDisplay, mUseSubsurface, layer_aid, layer_tid, {0, 0, 0, 0});
                        std::string windows_size_str = std::to_string(mWindows.size());
                        property_set("openfde.open_windows", windows_size_str.c_str());
                    }
                    if (mWindows.find(layer_tid) != mWindows.end())
                        window = mWindows[layer_tid];
                }
            }
        }

        // Detecting cursor layer
        if (!window) {
            std::string LayerRawName;
            std::istringstream issLayer(layer_name);
            std::getline(issLayer, LayerRawName, '#');
            if (LayerRawName == "Sprite" && mDisplay->pointer_surface) {
                if (mDisplay->cursor_surface) {
                    struct buffer* buf = getWlBuffer(handle, ext, frame);
                    if (!buf) {
                        ALOGE("Failed to get wayland buffer");
                        if (acquireFence != -1) {
                            close(acquireFence);
                        }
                        return;
                    }

                    wl_surface_attach(mDisplay->cursor_surface, buf->buffer, 0, 0);
                    if (wl_surface_get_version(mDisplay->cursor_surface) >= WL_SURFACE_DAMAGE_BUFFER_SINCE_VERSION)
                        wl_surface_damage_buffer(mDisplay->cursor_surface, 0, 0, buf->width, buf->height);
                    else
                        wl_surface_damage(mDisplay->cursor_surface, 0, 0, buf->width, buf->height);
                    if (!mDisplay->viewporter && mDisplay->scale > 1) {
                        // With no viewporter the scale is guaranteed to be integer
                        wl_surface_set_buffer_scale(mDisplay->cursor_surface, (int)mDisplay->scale);
                    } else if (mDisplay->viewporter && mDisplay->scale != 1) {
                        setupViewportDestination(mDisplay->cursor_viewport, frame, mDisplay);
                    }

                    wl_surface_commit(mDisplay->cursor_surface);
                    if (acquireFence != -1) {
                        close(acquireFence);
                    }
                    return;
                } else {
                    for (auto it = mWindows.begin(); it != mWindows.end(); it++) {
                        if (it->second) {
                            if (it->second->surface == mDisplay->pointer_surface) {
                                window = it->second;
                                break;
                            }
                            for (auto itt = it->second->surfaces.begin(); itt != it->second->surfaces.end(); itt++) {
                                if (itt->second == mDisplay->pointer_surface) {
                                    window = it->second;
                                    break;
                                }
                            }
                        }
                    }
                }
            }
            if (LayerRawName == "InputMethod") {
                if (mWindows.find(LayerRawName) == mWindows.end()) {
                    mWindows[LayerRawName] = create_window(mDisplay, mUseSubsurface, LayerRawName, "none", {0, 0, 0, 0});
                    std::string windows_size_str = std::to_string(mWindows.size());
                    property_set("openfde.open_windows", windows_size_str.c_str());
                }
                if (mWindows.find(LayerRawName) != mWindows.end())
                    window = mWindows[LayerRawName];
            }
        }

        if (!window || !window->isActive) {
            if (acquireFence != -1) {
                close(acquireFence);
            }
            return;
        }

        struct buffer* buf = getWlBuffer(handle, ext, frame);
        if (!buf) {
            ALOGE("Failed to get wayland buffer");
            if (acquireFence != -1) {
                close(acquireFence);
            }
            return;
        }

        // The client target replaces the client-composited layer range
        struct wl_surface* surface = getSurface(frame, crop, transform, window,
                                                mUseSubsurface);
        if (!surface) {
            ALOGE("Failed to get surface");
            if (acquireFence != -1) {
                close(acquireFence);
            }
            return;
        }
        window->last_layer_buffer = buf;
        window->lastLayer++;

        wl_surface_attach(surface, buf->buffer, 0, 0);
        if (wl_surface_get_version(surface) >= WL_SURFACE_DAMAGE_BUFFER_SINCE_VERSION)
            wl_surface_damage_buffer(surface, 0, 0, buf->width, buf->height);
        else
            wl_surface_damage(surface, 0, 0, buf->width, buf->height);
        if (!mDisplay->viewporter && mDisplay->scale > 1) {
            // With no viewporter the scale is guaranteed to be integer
            wl_surface_set_buffer_scale(surface, (int)mDisplay->scale);
        }
        switch (transform) {
            case Transform::FlipH:
                wl_surface_set_buffer_transform(surface, WL_OUTPUT_TRANSFORM_FLIPPED_180);
                break;
            case Transform::FlipV:
                wl_surface_set_buffer_transform(surface, WL_OUTPUT_TRANSFORM_FLIPPED);
                break;
            case Transform::Rotate90:
                wl_surface_set_buffer_transform(surface, WL_OUTPUT_TRANSFORM_90);
                break;
            case Transform::Rotate180:
                wl_surface_set_buffer_transform(surface, WL_OUTPUT_TRANSFORM_180);
                break;
            case Transform::Rotate270:
                wl_surface_set_buffer_transform(surface, WL_OUTPUT_TRANSFORM_270);
                break;
            case Transform::FlipHRotate90:
                wl_surface_set_buffer_transform(surface, WL_OUTPUT_TRANSFORM_FLIPPED_270);
                break;
            case Transform::FlipVRotate90:
                wl_surface_set_buffer_transform(surface, WL_OUTPUT_TRANSFORM_FLIPPED_90);
                break;
            default:
                wl_surface_set_buffer_transform(surface, WL_OUTPUT_TRANSFORM_NORMAL);
                break;
        }

        struct wp_presentation* pres = window->display->presentation;
        if (pres) {
            buf->feedback = wp_presentation_feedback(pres, surface);
            wp_presentation_feedback_add_listener(buf->feedback,
                              &feedback_listener, this);
        }

        wl_surface_commit(surface);

        if (window->snapshot_buffer) {
            // Snapshot buffer should be detached by now, clean up
            destroy_buffer(window->snapshot_buffer);
            window->snapshot_buffer = nullptr;
        }

        const int kAcquireWarningMS = 100;
        int fenceErr = sync_wait(acquireFence, kAcquireWarningMS);
        if (fenceErr < 0 && errno == ETIME) {
            ALOGE("hwcomposer waited on fence %d for %d ms (%s)",
                acquireFence, kAcquireWarningMS,
                layer_name.empty() ? "<client target>" : layer_name.c_str());
        }
        if (acquireFence != -1) {
            close(acquireFence);
        }
    };

    for (size_t l = 0; l < layers.size(); l++) {
        Hwc2Layer* hwcLayer = layers[l];
        if ((int)l == clientRange.first && hasClientTarget) {
            // draw the client target instead of the client-composited layers
            int fence = hwcLayer->takeAcquireFence();
            if (fence != -1) {
                close(fence);
            }
            presentOne(display.clientTarget(), display.clientTargetExt(),
                       {0, 0, mDisplay->width, mDisplay->height},
                       {0.0f, 0.0f, (float)mDisplay->width, (float)mDisplay->height},
                       Transform::None, "", display.takeClientTargetAcquireFence());
            continue;
        }
        if (clientRange.first >= 0 && hwcLayer->compositionType() == Composition::Client) {
            // client-composited layers are already in the client target
            continue;
        }
        if (hwcLayer->compositionType() != Composition::Device || !hwcLayer->buffer()) {
            continue;
        }
        presentOne(hwcLayer->buffer(), hwcLayer->getHandleExt(), hwcLayer->displayFrame(),
                   hwcLayer->sourceCrop(), hwcLayer->transform(), hwcLayer->getName(),
                   hwcLayer->takeAcquireFence());
    }

    if (!mUseSubsurface && hasClientTarget) {
        // In non-subsurface mode only the client target is shown, as the
        // topmost layer, same as the former HWC1 framebuffer target
        presentOne(display.clientTarget(), display.clientTargetExt(),
                   {0, 0, mDisplay->width, mDisplay->height},
                   {0.0f, 0.0f, (float)mDisplay->width, (float)mDisplay->height},
                   Transform::None, "", display.takeClientTargetAcquireFence());
    }

    // Layers order is changed from SF so we rearrange wayland surfaces
    if (mDisplay->geo_changed) {
        for (auto it = mWindows.begin(); it != mWindows.end(); it++) {
            if (it->second) {
                // This window has no changes in layers, leaving it
                if (!it->second->lastLayer)
                    continue;
                // Neutralize unused surfaces
                for (size_t l = it->second->lastLayer; l < it->second->surfaces.size(); l++) {
                    if (it->second->surfaces.find(l) != it->second->surfaces.end()) {
                        wl_surface_attach(it->second->surfaces[l], NULL, 0, 0);
                        wl_surface_commit(it->second->surfaces[l]);
                    }
                }
            }
        }
        mDisplay->geo_changed = false;
    }

    if (!mMultiWindows && single_layer_tid.length() && active_apps != "Openfde") {
        for (auto const& [layer_tid, window] : mWindows) {
            // Replace inactive app window buffer with snapshot in staged mode
            if (layer_tid != single_layer_tid && !window->snapshot_buffer) {
                mDisplay->egl_work_queue.push_back(std::bind(snapshot_inactive_app_window, mDisplay, window));
            }
        }
        if (!mDisplay->egl_work_queue.empty()) {
            sem_post(&mDisplay->egl_go);
            sem_wait(&mDisplay->egl_done);
        }
    }

    if (mUseSubsurface)
        for (auto it = mWindows.begin(); it != mWindows.end(); it++)
            if (it->second)
                wl_surface_commit(it->second->surface);
    wl_display_flush(mDisplay->display);

    return Error::None;
}

Error WaylandBackend::presentExternal(Hwc2Display& display) {
    // The external display is shown as a single full-screen surface on the
    // secondary wl_output (mSecondaryWindow). We mirror the primary "Openfde"
    // single-window path but never touch mWindows / the primary output.
    if (!mSecondaryWindow) {
        return Error::None;
    }

    auto layers = display.getLayersByZ();
    bool hasClientTarget = display.clientTarget() != nullptr;

    int ext_w = mSecondaryOutput ? mSecondaryOutput->pixel_width : mDisplay->full_width;
    int ext_h = mSecondaryOutput ? mSecondaryOutput->pixel_height : mDisplay->full_height;

    buffer_handle_t handle = nullptr;
    const handle_ext* ext = nullptr;
    hwc_rect_t frame = {0, 0, ext_w, ext_h};
    int acquireFence = -1;

    if (hasClientTarget) {
        // The client target is the fully composited external-display frame.
        handle = display.clientTarget();
        ext = &display.clientTargetExt();
        acquireFence = display.takeClientTargetAcquireFence();
    } else {
        for (auto* layer : layers) {
            if (layer->compositionType() == Composition::Device && layer->buffer()) {
                handle = layer->buffer();
                ext = &layer->getHandleExt();
                frame = layer->displayFrame();
                acquireFence = layer->takeAcquireFence();
                break;
            }
        }
    }
    if (!handle) {
        if (acquireFence != -1) {
            close(acquireFence);
        }
        return Error::None;
    }

    struct buffer* buf = getWlBuffer(handle, *ext, frame);
    if (!buf) {
        ALOGE("presentExternal: failed to get wayland buffer");
        if (acquireFence != -1) {
            close(acquireFence);
        }
        return Error::None;
    }
    // Record handles imported while the external display is open so they can be
    // released precisely on close (see destroyExternalDisplay).
    mExternalBufferHandles.insert(handle);

    // Attach directly to the secondary window's toplevel surface. We intentionally
    // bypass getSurface() (which would re-fullscreen this window on the primary
    // output) and the subsurface machinery to keep the external path isolated.
    struct wl_surface* surface = mSecondaryWindow->surface;
    int logical_w = (mSecondaryOutput && mSecondaryOutput->logical_width > 0)
                            ? mSecondaryOutput->logical_width : ext_w;
    int logical_h = (mSecondaryOutput && mSecondaryOutput->logical_height > 0)
                            ? mSecondaryOutput->logical_height : ext_h;

    // Mirror x11's x11_update_scale stretch: the AOSP external-display client
    // target may be rendered at a different resolution than the wayland output
    // (e.g. after the host changes the external output from 1600x900 to
    // 1920x1080). Use a viewport to stretch the whole buffer onto the
    // fullscreen window geometry so it always fills the external output.
    // With subsurfaces enabled bg_surface is NULL and bg_viewport lives on
    // window->surface; otherwise window->viewport is created there on demand.
    struct wp_viewport* surf_viewport =
            mSecondaryWindow->bg_surface ? mSecondaryWindow->viewport
                                         : mSecondaryWindow->bg_viewport;
    if (mDisplay->viewporter) {
        if (!surf_viewport) {
            surf_viewport = wp_viewporter_get_viewport(mDisplay->viewporter, surface);
            if (mSecondaryWindow->bg_surface)
                mSecondaryWindow->viewport = surf_viewport;
            else
                mSecondaryWindow->bg_viewport = surf_viewport;
        }
        int src_w = buf->width > 0 ? buf->width : ext_w;
        int src_h = buf->height > 0 ? buf->height : ext_h;
        wp_viewport_set_source(surf_viewport, wl_fixed_from_int(0),
                               wl_fixed_from_int(0), wl_fixed_from_int(src_w),
                               wl_fixed_from_int(src_h));
        wp_viewport_set_destination(surf_viewport, logical_w, logical_h);
        if (mSecondaryWindow->xdg_surface) {
            xdg_surface_set_window_geometry(mSecondaryWindow->xdg_surface, 0, 0,
                                            logical_w, logical_h);
        }
    } else if (mSecondaryOutput && mSecondaryOutput->scale > 1) {
        // Without viewporter the output scale is integer.
        wl_surface_set_buffer_scale(surface, mSecondaryOutput->scale);
    }
    static int last_ext_logical_w = 0, last_ext_logical_h = 0;
    static int last_ext_buf_w = 0, last_ext_buf_h = 0;
    if (logical_w != last_ext_logical_w || logical_h != last_ext_logical_h ||
        buf->width != last_ext_buf_w || buf->height != last_ext_buf_h) {
        ALOGI("wayland ext present: output='%s' logical=%dx%d buf=%dx%d surface=%p",
              (mSecondaryOutput && mSecondaryOutput->name)
                      ? mSecondaryOutput->name : "<null>",
              logical_w, logical_h, buf->width, buf->height, (void*)surface);
        last_ext_logical_w = logical_w;
        last_ext_logical_h = logical_h;
        last_ext_buf_w = buf->width;
        last_ext_buf_h = buf->height;
    }
    wl_surface_attach(surface, buf->buffer, 0, 0);
    if (wl_surface_get_version(surface) >= WL_SURFACE_DAMAGE_BUFFER_SINCE_VERSION) {
        wl_surface_damage_buffer(surface, 0, 0, buf->width, buf->height);
    } else {
        wl_surface_damage(surface, 0, 0, buf->width, buf->height);
    }
    wl_surface_commit(surface);
    wl_display_flush(mDisplay->display);

    if (acquireFence != -1) {
        close(acquireFence);
    }
    return Error::None;
}

Error WaylandBackend::setActiveConfig(Hwc2Display& display, hwc2_config_t config) {
    if (!display.isPrimary()) {
        // External display has a single fixed config; nothing to resize.
        if (config != 0) {
            ALOGE("unsupported external active config %u", (unsigned)config);
            return Error::BadConfig;
        }
        return Error::None;
    }
    int target_width = 0;
    int target_height = 0;
    if (!screen_config_get_size(config, &target_width, &target_height)) {
        ALOGE("unsupported active config %u", (unsigned)config);
        return Error::BadConfig;
    }

    if (mDisplay->active_config == config) {
        return Error::None;
    }

    // full_* stays the physical resolution; the AOSP target is stretched to
    // the fullscreen surface through the viewport.
    mDisplay->width = target_width;
    mDisplay->height = target_height;
    mDisplay->geo_changed = true;
    mDisplay->surface_width = (int)(mDisplay->full_width / mDisplay->scale);
    mDisplay->surface_height = (int)(mDisplay->full_height / mDisplay->scale);
    wl_update_scale(mDisplay);
    mDisplay->primary_x = 0;
    mDisplay->primary_y = 0;
    {
        std::scoped_lock lock(mDisplay->windowsMutex);
        resizeWindows(mDisplay->surface_width, mDisplay->surface_height);
    }

    screen_config_publish_active_size(target_width, target_height);

    ALOGI("setActiveConfig: config=%u resized windows to %dx%d",
          (unsigned)config, target_width, target_height);

    mDisplay->active_config = config;

    return Error::None;
}

void WaylandBackend::resizeWindows(int target_width, int target_height) {
    // NOTE: called with display->windowsMutex held (see setActiveConfig).
    //
    // Do NOT destroy and recreate the Wayland windows here. The old
    // destroy/recreate approach raced with the wayland dispatch thread on the
    // same connection, and the wl_display_roundtrip() calls inside
    // create_window() made two threads dispatch the default event queue at
    // the same time. Either race kills the connection ("Wayland client was
    // disconnected") when switching resolution.
    //
    // Everything a window needs for the new size can be updated in place:
    // the xdg window geometry and the background viewport destination.
    // Layer subsurfaces re-derive their viewport destination and position
    // from the new displayFrame on the next present() pass.
    for (auto it = mWindows.begin(); it != mWindows.end(); ++it) {
        struct window* window = it->second;
        if (!window || !window->isActive) {
            // Inactive windows already had their Wayland objects destroyed.
            continue;
        }

        if (window->xdg_surface)
            xdg_surface_set_window_geometry(window->xdg_surface, 0, 0,
                                            target_width, target_height);

        // With subsurfaces enabled the background is attached directly to
        // the main surface, otherwise to the dedicated bg subsurface.
        struct wl_surface* bg_surface = window->bg_surface;
        if (!bg_surface)
            bg_surface = window->surface;

        if (window->bg_viewport && window->bg_buffer) {
            wl_surface_attach(bg_surface, window->bg_buffer, 0, 0);
            wl_surface_damage_buffer(bg_surface, 0, 0, 1, 1);
            wp_viewport_set_destination(window->bg_viewport,
                                        target_width, target_height);
        }
        wl_surface_commit(bg_surface);
        if (bg_surface != window->surface)
            // bg subsurface is in synchronized mode and the new window
            // geometry lives on the parent: commit the parent as well.
            wl_surface_commit(window->surface);
    }
    wl_display_flush(mDisplay->display);
}

void WaylandBackend::resizeWindowsForOutput(struct output* out) {
    // Mirrors x11's resizeX11Windows + x11_update_scale: on a mode change the
    // compositor reconfigures the output and sends a fresh fullscreen configure.
    // The window geometry and (for the external window) viewport destination
    // must be restretched to the output's new logical size, otherwise the
    // surface keeps its old (smaller) size and no longer fills the display.
    // Called with mDisplay->windowsMutex held (same as resizeWindows).
    if (!out || out->pixel_width <= 0 || out->pixel_height <= 0) {
        return;
    }
    int logical_w = out->logical_width > 0 ? out->logical_width : out->pixel_width;
    int logical_h = out->logical_height > 0 ? out->logical_height : out->pixel_height;

    std::vector<struct window*> targets;
    bool is_external = false;
    if (out == mDisplay->primary) {
        for (auto& kv : mWindows) {
            if (kv.second && kv.second->isActive)
                targets.push_back(kv.second);
        }
    } else if (out == mSecondaryOutput && mSecondaryWindow) {
        targets.push_back(mSecondaryWindow);
        is_external = true;
    }
    if (targets.empty()) {
        return;
    }

    for (auto* window : targets) {
        // A fresh explicit re-pin resets the configure-handler retry budget.
        window->fullscreen_reasserts = 0;
        if (window->xdg_surface) {
            xdg_surface_set_window_geometry(window->xdg_surface, 0, 0,
                                            logical_w, logical_h);
        }
        if (window->xdg_toplevel && out->wl_output) {
            // Do not unset_fullscreen before re-asserting: a temporary
            // unfullscreened toplevel can be placed on the primary output by
            // the compositor, then re-raised there as a black block.
            xdg_toplevel_set_fullscreen(window->xdg_toplevel, out->wl_output);
        }
        if (is_external) {
            // Viewport bound to the toplevel surface: with subsurfaces enabled
            // bg_surface is NULL so bg_viewport lives on window->surface;
            // otherwise presentExternal creates window->viewport there.
            struct wp_viewport* surf_viewport =
                    window->bg_surface ? window->viewport : window->bg_viewport;
            if (surf_viewport) {
                wp_viewport_set_destination(surf_viewport, logical_w, logical_h);
            }
            if (window->bg_viewport && window->bg_viewport != surf_viewport) {
                wp_viewport_set_destination(window->bg_viewport, logical_w, logical_h);
            }
        }
        wl_surface_commit(window->surface);
    }
    wl_display_flush(mDisplay->display);
    ALOGI("resizeWindowsForOutput: %s logical %dx%d pixel %dx%d windows=%zu",
          is_external ? "external" : "primary",
          logical_w, logical_h, out->pixel_width, out->pixel_height, targets.size());
}

Error WaylandBackend::getAttribute(Hwc2Display& display, hwc2_config_t config,
                                   Attribute attribute, int32_t* outValue) {
    if (!display.isPrimary()) {
        // External display: report the secondary wl_output's physical geometry
        // instead of the primary's shared full_width/full_height.
        if (config != 0 || !mSecondaryOutput) {
            return Error::BadConfig;
        }
        int width = mSecondaryOutput->pixel_width;
        int height = mSecondaryOutput->pixel_height;
        int density = 160;
        if (mSecondaryOutput->logical_width > 0) {
            double scale = (double)mSecondaryOutput->pixel_width /
                          mSecondaryOutput->logical_width;
            density = (int)(160 * scale + 0.5);
        }
        switch (attribute) {
            case Attribute::VsyncPeriod: {
                int32_t period = 1000 * 1000 * 1000 / 60;
                if (mDisplay->refresh > 1000 && mDisplay->refresh < 1000000)
                    period = 1000 * 1000 * 1000 / (mDisplay->refresh / 1000);
                *outValue = period;
                return Error::None;
            }
            case Attribute::Width: {
                char property[PROPERTY_VALUE_MAX];
                if (property_get("persist.openfde.width_padding", property, nullptr) > 0)
                    width -= atoi(property);
                // PointerChoreographer uses this to detect the external display's
                // right/left edge during cross-display motion (same as x11).
                property_set("openfde.external_display_width",
                             std::to_string(width).c_str());
                *outValue = width;
                return Error::None;
            }
            case Attribute::Height: {
                char property[PROPERTY_VALUE_MAX];
                if (property_get("persist.openfde.height_padding", property, nullptr) > 0)
                    height -= atoi(property);
                property_set("openfde.external_display_height",
                             std::to_string(height).c_str());
                *outValue = height;
                return Error::None;
            }
            case Attribute::DpiX:
            case Attribute::DpiY: {
                char property[PROPERTY_VALUE_MAX];
                if (property_get("ro.sf.lcd_density", property, nullptr) > 0)
                    density = atoi(property);
                *outValue = density * 1000;
                return Error::None;
            }
            default:
                ALOGE("unknown external display attribute %d",
                      static_cast<int32_t>(attribute));
                return Error::BadParameter;
        }
    }

    if (config >= (hwc2_config_t)gScreenConfigCount) {
        return Error::BadConfig;
    }

    char property[PROPERTY_VALUE_MAX];
    int width = mDisplay->full_width;
    int height = mDisplay->full_height;
    int density = 160;
    // config > 0 means a non-default (preset) resolution was selected,
    // override width/height/density from the table
    if (config > 0 && config < (hwc2_config_t)gScreenConfigCount) {
        width = screenConfigs[config].Width;
        height = screenConfigs[config].Height;
        density = screenConfigs[config].Density;
    }

    switch (attribute) {
        case Attribute::VsyncPeriod: {
            int32_t period = 1000 * 1000 * 1000 / 60;
            if (mDisplay->refresh > 1000 && mDisplay->refresh < 1000000)
                period = 1000 * 1000 * 1000 / (mDisplay->refresh / 1000);
            *outValue = period;
            return Error::None;
        }
        case Attribute::Width: {
            if (property_get("persist.openfde.width_padding", property, nullptr) > 0)
                width -= atoi(property);
            // Only publish the built-in property when the active config is
            // queried. SurfaceFlinger enumerates every config to build the
            // resolution list in Settings; publishing unconditionally would
            // let the last enumerated preset (e.g. 1280x720) clobber the
            // real resolution (1920x1080), leaving openfde.display_width
            // inconsistent with wm size.
            if (screen_config_is_active(true, mDisplay->active_config, (int)config)) {
                property_set("openfde.display_width", std::to_string(width).c_str());
            }
            *outValue = width;
            return Error::None;
        }
        case Attribute::Height: {
            if (property_get("persist.openfde.height_padding", property, nullptr) > 0)
                height -= atoi(property);
            // Same as above: only publish for the active config so other
            // enumerated resolutions cannot clobber it.
            if (screen_config_is_active(true, mDisplay->active_config, (int)config)) {
                property_set("openfde.display_height", std::to_string(height).c_str());
            }
            *outValue = height;
            return Error::None;
        }
        case Attribute::DpiX:
        case Attribute::DpiY:
            if (property_get("ro.sf.lcd_density", property, nullptr) > 0)
                density = atoi(property);
            *outValue = density * 1000;
            return Error::None;
        default:
            ALOGE("unknown display attribute %d", static_cast<int32_t>(attribute));
            return Error::BadParameter;
    }
}

Hwc2DumpState WaylandBackend::getDumpState(Hwc2Display& /*display*/) {
    Hwc2DumpState state;

    {
        std::scoped_lock lock(mDisplay->windowsMutex);
        state.windowCount = mWindows.size();
        state.bufferCount = mDisplay->buffer_map.size();
    }

    state.activeConfig = mDisplay->active_config;
    state.width = mDisplay->width;
    state.height = mDisplay->height;
    state.fullWidth = mDisplay->full_width;
    state.fullHeight = mDisplay->full_height;
    state.scale = mDisplay->scale;
    state.refresh = mDisplay->refresh;
    state.useSubsurface = mUseSubsurface;
    state.multiWindows = mMultiWindows;
    state.geoChanged = mDisplay->geo_changed;
    state.inputFdPtr = static_cast<const void*>(&mDisplay->input_fd[0]);
    state.inputFds.assign(mDisplay->input_fd, mDisplay->input_fd + INPUT_TOTAL);
    return state;
}

void* WaylandBackend::waylandThreadEntry(void* data) {
    WaylandBackend* backend = static_cast<WaylandBackend*>(data);
    int ret = 0;

    setpriority(PRIO_PROCESS, 0, HAL_PRIORITY_URGENT_DISPLAY);

    // Single-reader thread model: this thread exclusively reads the wayland fd
    // (prepare_read/read_events). Other threads (create_window calibration
    // wait / wl_wait_server_sync private queue) only do dispatch_pending +
    // flush and never call the default wl_display_dispatch /
    // wl_display_roundtrip (both would dispatch the same default queue
    // concurrently from a non-dispatch thread, which libwayland forbids and
    // causes occasional flicker when frequently opening/closing windows or the
    // external display).
    struct wl_display* wl = backend->mDisplay->display;
    int wl_fd = wl_display_get_fd(wl);
    while (ret != -1) {
        // Dispatch already-read but unhandled events (dispatch_pending is
        // thread-safe).
        wl_display_dispatch_pending(wl);
        wl_display_flush(wl);
        if (wl_display_get_error(wl) != 0)
            break;
        if (wl_display_prepare_read(wl) != 0)
            continue;   // Undispatched events remain; loop back to dispatch them first
        struct pollfd fds = { wl_fd, POLLIN, 0 };
        if (poll(&fds, 1, -1) <= 0) {
            wl_display_cancel_read(wl);
            continue;
        }
        ret = wl_display_read_events(wl);
    }

    ALOGE("*** %s: Wayland client was disconnected: %s", __PRETTY_FUNCTION__, strerror(ret));

    return NULL;
}

void* WaylandBackend::windowServiceThreadEntry(void* data) {
    WaylandBackend* backend = static_cast<WaylandBackend*>(data);
    sp<IOpenfdeWindow> openfdeWindow;
    status_t status;

    openfdeWindow = new OpenfdeWindow(backend->mDisplay);
    if (openfdeWindow == nullptr) {
        ALOGE("Can not create an instance of Openfde Window HAL, exiting.");
        goto shutdown;
    }

    status = openfdeWindow->registerAsService();
    if (status != OK) {
        ALOGE("Could not register service for Openfde Window HAL (%d / 0x%x).",
              status, status);
        goto shutdown;
    }

    ALOGI("Openfde Window HAL thread is ready.");
    joinRpcThreadpool();
    // Should not pass this line

shutdown:
    // In normal operation, we don't expect the thread pool to shutdown
    ALOGE("Openfde Window HAL service is shutting down.");
    return NULL;
}

void WaylandBackend::createInitialWindow() {
    auto first_window = create_window(mDisplay, mUseSubsurface, "Openfde", "0", {0, 0, 0, 255});
    if (!property_get_bool("openfde.background_start", true)) {
        mWindows["Openfde"] = first_window;
        property_set("openfde.active_apps", "Openfde");
        property_set("openfde.open_windows", "1");
    } else {
        destroy_window(first_window);
    }

    // Install the output-hotplug hook so support-state transitions and
    // auto-close work for the external display.
    mDisplay->on_external_display_changed = &WaylandBackend::onExternalDisplayChanged;
    mDisplay->external_display_changed_userdata = this;
    mDisplay->on_display_topology = &WaylandBackend::onDisplayTopology;
    mDisplay->display_topology_userdata = this;
    mDisplay->on_logical_geometry_changed = &WaylandBackend::onLogicalGeometryChanged;
    mDisplay->logical_geometry_changed_userdata = this;
    // Publish the initial support state (matching x11's initExternalSupport) so
    // the framework does not treat the external display as unsupported until
    // the first hotplug. By now create_display has finished primary selection
    // and the outputs' done events, and mDevice was set by hwc_open's
    // setDevice.
    onExternalDisplayChanged(this);
}

bool WaylandBackend::isExternalDisplaySupported() {
    if (!mDisplay) {
        return false;
    }
    // The external display is any non-primary wl_output (a second, extended
    // monitor). Mirrors x11's ">=2 outputs in extended mode" check.
    // Judge by "number of configured live outputs >= 2" instead of the old
    // out != primary pointer comparison: during hotplug primary may be NULL
    // (not yet re-selected in a done event), in which case that comparison
    // would misclassify the sole monitor as an external display. The live count
    // only increases after a done event, and find_primary guarantees primary is
    // re-selected first.
    int live_outputs = 0;
    for (int i = 0; i < mDisplay->num_outputs; i++) {
        struct output* out = &mDisplay->outputs[i];
        if (out->done && !out->removed) {
            live_outputs++;
        }
    }
    return live_outputs >= 2;
}

void WaylandBackend::updateSupported(bool supported) {
    if (supported == mLastSupported) {
        return;
    }
    mLastSupported = supported;
    if (mDevice) {
        mDevice->notifyExternalDisplayEvent(static_cast<int32_t>(
            supported ? Hwc2Device::ExternalDisplayEvent::kExternalDisplaySupported
                      : Hwc2Device::ExternalDisplayEvent::kExternalDisplayUnsupported));
    }
}

void WaylandBackend::createExternalDisplays(Hwc2Device& device) {
    mDevice = &device;
    // Capture the current support state without firing a transition.
    mLastSupported = isExternalDisplaySupported();

    // Pick the first non-primary output as the external display.
    // primary must be established: during hotplug primary may be NULL (waiting
    // for a done event to re-select it), in which case out != primary is true
    // for every output and the external display would wrongly land on the
    // primary output. Refuse to create the external display without a primary.
    mSecondaryOutput = nullptr;
    if (!mDisplay->primary) {
        ALOGE("wayland external display: primary output not established yet, refuse to create");
        return;
    }
    for (int i = 0; i < mDisplay->num_outputs; i++) {
        struct output* out = &mDisplay->outputs[i];
        if (out->done && !out->removed && out != mDisplay->primary) {
            mSecondaryOutput = out;
            break;
        }
    }
    if (!mSecondaryOutput) {
        ALOGE("wayland external display: no secondary output available");
        return;
    }

    // Create a dedicated fullscreen window on the secondary output.
    // map_with_empty_input=true: map with an empty input region so the window
    // does not first land on the primary output and trigger pointer_enter,
    // which would leave pointer_surface stuck on the secondary surface.
    // Pass mSecondaryOutput as target_output: create_window sets the window's
    // first fullscreen state directly on the secondary wl_output, never
    // fullscreening it on the primary output first (which left the window
    // positioned over the primary output on left/top layouts).
    mSecondaryWindow = create_window(mDisplay, mUseSubsurface, "Openfde", "0",
                                     {0, 0, 0, 255}, true, mSecondaryOutput);
    if (!mSecondaryWindow) {
        ALOGE("wayland external display: failed to create secondary window");
        mSecondaryOutput = nullptr;
        return;
    }
    // Restore the input region (empty during mapping, see create_window); only
    // then will pointer_enter fire when the pointer moves onto the external
    // display.
    {
        struct wl_region *full = wl_compositor_create_region(mDisplay->compositor);
        wl_region_add(full, 0, 0, 0x7ffffff0, 0x7ffffff0);
        wl_surface_set_input_region(mSecondaryWindow->surface, full);
        wl_region_destroy(full);
        wl_surface_commit(mSecondaryWindow->surface);
    }
    // Sync the window's owning output: pointer_handle_motion uses it to
    // reconstruct global coordinates.
    mSecondaryWindow->output = mSecondaryOutput;
    // Capture the Android external display config resolution (queried once at
    // hotplug from getAttribute -> mSecondaryOutput->pixel_width/height). The
    // host may later change the wayland output mode, which changes the surface
    // logical size but not Android's config, so input coordinates on the
    // external surface must be scaled against this frozen resolution.
    mDisplay->external_aosp_width = mSecondaryOutput->pixel_width;
    mDisplay->external_aosp_height = mSecondaryOutput->pixel_height;
    mSecondaryWindows["Openfde"] = mSecondaryWindow;
    {
        std::scoped_lock lock(mDisplay->windowsMutex);
        mDisplay->windows[mSecondaryWindow->surface] = mSecondaryWindow;
    }

    // Wait until the compositor has processed the set_fullscreen / input-region
    // restore commits before announcing the display, so the window is already
    // pinned to the target output when SF starts composing.
    wl_wait_server_sync(mDisplay, 100);

    // Publish the topology from the settled geometry right when the external
    // display opens, so the framework's first two-display layout matches the
    // physical Wayland arrangement even if it changed after boot.
    publishTopologyFromGeometry();

    // Announce the external display to the client. Hwc2Device::openExternalDisplay
    // fires the kExternalDisplayOpened event after this returns.
    device.createExternalDisplay(mSecondaryWindow);

    ALOGI("wayland external display created on output (%dx%d @ %d,%d)",
          mSecondaryOutput->pixel_width, mSecondaryOutput->pixel_height,
          mSecondaryOutput->logical_x, mSecondaryOutput->logical_y);
}

void WaylandBackend::destroyExternalDisplay(void* backendData) {
    // Release all wl_buffers imported while the external display was composing.
    // buffer_map is keyed by gralloc handle pointer; if not cleaned up on close,
    // addresses freed and recycled by SF will hit stale wl_buffers on the next
    // open (getWlBuffer takes the dmabuf reuse path and returns an orphaned
    // buffer), causing the external display to keep rendering old frames
    // (black/flickering). Clean up only handles imported by the external display.
    {
        std::scoped_lock lock(mDisplay->windowsMutex);
        for (auto handle : mExternalBufferHandles) {
            auto it = mDisplay->buffer_map.find(handle);
            if (it != mDisplay->buffer_map.end()) {
                if (it->second) {
                    destroy_buffer(it->second);
                }
                mDisplay->buffer_map.erase(it);
            }
        }
        mExternalBufferHandles.clear();
    }
    if (mSecondaryWindow) {
        std::scoped_lock lock(mDisplay->windowsMutex);
        mDisplay->windows.erase(mSecondaryWindow->surface);
        destroy_window(mSecondaryWindow);
        mSecondaryWindow = nullptr;
    }
    mSecondaryWindows.clear();
    mSecondaryOutput = nullptr;
    mDisplay->external_aosp_width = 0;
    mDisplay->external_aosp_height = 0;
    // Support state is intentionally left unchanged here; it is updated by
    // updateSupported() when the secondary output is added/removed (hotplug).
}

void WaylandBackend::onExternalDisplayChanged(void* userdata) {
    auto* self = static_cast<WaylandBackend*>(userdata);
    // Re-pick a valid secondary output from the current state; if none is
    // valid, leave it null and let closeExternalIfUnsupported below finish up.
    // Never pick while primary is NULL (hotplug window, not yet re-selected in
    // a done event), otherwise the primary output itself would be taken as the
    // secondary.
    self->mSecondaryOutput = nullptr;
    if (self->mDisplay->primary) {
        for (int i = 0; i < self->mDisplay->num_outputs; i++) {
            struct output* out = &self->mDisplay->outputs[i];
            if (out->done && !out->removed && out != self->mDisplay->primary) {
                self->mSecondaryOutput = out;
                break;
            }
        }
    }

    // Re-sync all window->output: slots are reused in bind order, so after
    // unplugging both and replugging in a different order the
    // "logical display ? slot" mapping changes (primary may reuse the former
    // secondary slot), while window->output still holds the slot from creation
    // time. Re-pointing all of them by this rule is idempotent and side-effect
    // free.
    for (auto& entry : self->mWindows) {
        if (entry.second)
            entry.second->output = self->mDisplay->primary;
    }
    if (self->mSecondaryWindow)
        self->mSecondaryWindow->output = self->mSecondaryOutput;

    // Re-pin the external window to the current secondary wl_output.
    // Changing the secondary display's resolution in the host settings makes
    // the compositor reconfigure that output (some compositors also destroy and
    // recreate the wl_output proxy on a mode change, or drop the toplevel's
    // fullscreen output association). The external window then loses its
    // fullscreen binding, falls back to the default (primary) output and
    // overlaps the primary window. Re-asserting set_fullscreen with the current
    // wl_output keeps the external window pinned to the secondary output.
    if (self->mSecondaryWindow && self->mSecondaryOutput &&
        self->mSecondaryWindow->xdg_toplevel &&
        self->mSecondaryOutput->wl_output) {
        xdg_toplevel_set_fullscreen(self->mSecondaryWindow->xdg_toplevel,
                                    self->mSecondaryOutput->wl_output);
        // Restore the input region (it may have been reset by the reconfigure)
        // and commit so the compositor applies the new fullscreen state.
        struct wl_region* full =
                wl_compositor_create_region(self->mDisplay->compositor);
        wl_region_add(full, 0, 0, 0x7ffffff0, 0x7ffffff0);
        wl_surface_set_input_region(self->mSecondaryWindow->surface, full);
        wl_region_destroy(full);
        wl_surface_commit(self->mSecondaryWindow->surface);
        wl_display_flush(self->mDisplay->display);
        ALOGI("wayland external display: re-pinned window to output '%s' (%dx%d @ %d,%d)",
              self->mSecondaryOutput->name ? self->mSecondaryOutput->name : "<null>",
              self->mSecondaryOutput->pixel_width,
              self->mSecondaryOutput->pixel_height,
              self->mSecondaryOutput->logical_x,
              self->mSecondaryOutput->logical_y);
    }

    // Restretch window geometry / viewport to the outputs' current logical size
    // (x11's resizeX11Windows + x11_update_scale equivalent). A host mode
    // change sends done events that land here; without this the surfaces keep
    // their old size and shrink relative to the new output resolution.
    {
        std::scoped_lock lock(self->mDisplay->windowsMutex);
        self->resizeWindowsForOutput(self->mDisplay->primary);
        self->resizeWindowsForOutput(self->mSecondaryOutput);
    }

    // Re-evaluate support and fire kSupported/kUnsupported on change.
    self->updateSupported(self->isExternalDisplaySupported());
    if (!self->isExternalDisplaySupported()) {
        self->closeExternalIfUnsupported();
    }

    self->publishTopologyFromGeometry();
}

void WaylandBackend::publishTopologyFromGeometry(bool repin) {
    // Publish the external display's relative topology (left/right/top/bottom)
    // with debounce so Android's DisplayTopology matches the physical layout
    // after a left/right/top/bottom arrangement change in Ubuntu settings.
    // Compute from the settled logical geometry here on the dispatch thread
    // (same overlap comparison as Android DisplayTopology.rearrange and x11):
    // a larger x-overlap means stacked vertically (top/bottom).
    if (!mDisplay || !mDisplay->primary) return;
    struct output* primary = mDisplay->primary;
    if (primary->logical_width <= 0 || primary->logical_height <= 0) return;
    struct output* other = mSecondaryOutput;
    if (!other || other == primary || other->removed || !other->done ||
        other->logical_width <= 0 || other->logical_height <= 0) {
        other = nullptr;
        for (int i = 0; i < mDisplay->num_outputs; i++) {
            struct output* out = &mDisplay->outputs[i];
            if (out->done && !out->removed && out != primary &&
                out->logical_width > 0 && out->logical_height > 0) {
                other = out;
                break;
            }
        }
    }
    if (!other || other == primary) return;
    const int xOverlap = std::min(primary->logical_x + primary->logical_width,
                                  other->logical_x + other->logical_width) -
                         std::max(primary->logical_x, other->logical_x);
    const int yOverlap = std::min(primary->logical_y + primary->logical_height,
                                  other->logical_y + other->logical_height) -
                         std::max(primary->logical_y, other->logical_y);
    const int32_t position = (xOverlap > yOverlap)
            ? ((other->logical_y < primary->logical_y) ? 3 /* top */ : 4 /* bottom */)
            : ((other->logical_x < primary->logical_x) ? 1 /* left */ : 2 /* right */);
    ALOGI("wayland topology geometry: primary '%s' [%d,%d %dx%d] other '%s' [%d,%d %dx%d] -> pos=%d",
          primary->name ? primary->name : "<null>",
          primary->logical_x, primary->logical_y, primary->logical_width, primary->logical_height,
          other->name ? other->name : "<null>",
          other->logical_x, other->logical_y, other->logical_width, other->logical_height,
          position);
    scheduleTopologyPublish(position, repin);
}

void WaylandBackend::onLogicalGeometryChanged(void* userdata) {
    auto* self = static_cast<WaylandBackend*>(userdata);
    if (self) {
        // Logical geometry moved: after the debounce settles, also force a
        // fresh map of the external window so the compositor cannot leave it
        // at the old global position overlapping the primary output.
        self->publishTopologyFromGeometry(true);
    }
}

static int64_t wayland_monotonic_ms_now() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void WaylandBackend::scheduleTopologyPublish(int32_t position, bool repin) {
    std::lock_guard<std::mutex> lock(mTopoMutex);
    if (mTopoExit) return;
    mTopoPosition = position;
    mTopoRepin = mTopoRepin || repin;
    mTopoPending = true;
    mTopoDueMs = wayland_monotonic_ms_now() + kTopologyDebounceMs;
    mTopoCv.notify_one();
}

void WaylandBackend::shutdownTopologyPublish() {
    {
        std::lock_guard<std::mutex> lock(mTopoMutex);
        mTopoExit = true;
    }
    mTopoCv.notify_all();
    if (mTopoThread.joinable()) {
        mTopoThread.join();
    }
}

void WaylandBackend::onDisplayTopology(int32_t position, void* userdata) {
    auto* self = static_cast<WaylandBackend*>(userdata);
    if (self && self->mDevice) {
        self->mDevice->notifyDisplayTopologyChanged(position);
    }
}

void WaylandBackend::repinSecondaryWindowForTopology() {
    if (!mDisplay || !mSecondaryWindow || !mSecondaryOutput ||
        mSecondaryOutput->removed || !mSecondaryOutput->wl_output ||
        !mSecondaryWindow->xdg_toplevel || !mSecondaryWindow->bg_buffer) {
        return;
    }
    struct window* win = mSecondaryWindow;
    struct output* out = mSecondaryOutput;
    const int w = out->logical_width > 0 ? out->logical_width : out->pixel_width;
    const int h = out->logical_height > 0 ? out->logical_height : out->pixel_height;
    if (w <= 0 || h <= 0) return;

    ALOGI("wayland external display: remap window on output '%s' (%dx%d @ %d,%d) after topology settle",
          out->name ? out->name : "<null>", w, h, out->logical_x, out->logical_y);

    // Unmap the toplevel first. On a right/bottom -> left/top swap the
    // compositor may keep the fullscreen window at its old global coordinates,
    // which after the layout change land on the primary output; clicking the
    // external window then raises that black window over the primary window.
    // Unmapping forces the compositor to discard the stale window position so
    // the next map with an explicit fullscreen wl_output hint creates it on the
    // correct monitor.
    {
        std::scoped_lock lock(mDisplay->windowsMutex);
        win->output = out;
        win->isExternal = true;
        xdg_toplevel_unset_fullscreen(win->xdg_toplevel);
        wl_surface_attach(win->surface, NULL, 0, 0);
        wl_surface_commit(win->surface);
        wl_display_flush(mDisplay->display);
    }
    wl_wait_server_sync(mDisplay, 100);

    // Map again on the target output with a real buffer so the window is
    // present even if SurfaceFlinger does not submit another frame right away.
    {
        std::scoped_lock lock(mDisplay->windowsMutex);
        if (!mSecondaryWindow || mSecondaryWindow != win || !mSecondaryOutput ||
            mSecondaryOutput->removed || mSecondaryOutput != out) {
            return;
        }
        struct wl_region* full =
                wl_compositor_create_region(mDisplay->compositor);
        wl_region_add(full, 0, 0, 0x7ffffff0, 0x7ffffff0);
        wl_surface_set_input_region(win->surface, full);
        wl_region_destroy(full);
        if (win->xdg_surface) {
            xdg_surface_set_window_geometry(win->xdg_surface, 0, 0, w, h);
        }
        xdg_toplevel_set_fullscreen(win->xdg_toplevel, out->wl_output);
        if (mDisplay->viewporter) {
            struct wp_viewport* vp =
                    win->bg_surface ? win->viewport : win->bg_viewport;
            if (!vp) {
                vp = wp_viewporter_get_viewport(mDisplay->viewporter, win->surface);
                if (win->bg_surface)
                    win->viewport = vp;
                else
                    win->bg_viewport = vp;
            }
            if (vp) {
                wp_viewport_set_source(vp, wl_fixed_from_int(0),
                                       wl_fixed_from_int(0),
                                       wl_fixed_from_int(1),
                                       wl_fixed_from_int(1));
                wp_viewport_set_destination(vp, w, h);
            }
            if (win->bg_viewport && win->bg_viewport != vp) {
                wp_viewport_set_destination(win->bg_viewport, w, h);
            }
            wl_surface_attach(win->surface, win->bg_buffer, 0, 0);
            wl_surface_damage(win->surface, 0, 0, w, h);
        }
        wl_surface_commit(win->surface);
        wl_display_flush(mDisplay->display);
        win->fullscreen_reasserts = 0;
    }
}

void* WaylandBackend::topologyPublishThreadEntry(void* data) {
    auto* self = static_cast<WaylandBackend*>(data);
    for (;;) {
        int32_t position = 0;
        bool repin = false;
        {
            std::unique_lock<std::mutex> lock(self->mTopoMutex);
            while (!self->mTopoExit) {
                if (!self->mTopoPending) {
                    self->mTopoCv.wait(lock, [&] {
                        return self->mTopoPending || self->mTopoExit;
                    });
                    continue;
                }
                const int64_t now = wayland_monotonic_ms_now();
                if (now >= self->mTopoDueMs) {
                    position = self->mTopoPosition;
                    repin = self->mTopoRepin;
                    self->mTopoRepin = false;
                    self->mTopoPending = false;
                    break;
                }
                self->mTopoCv.wait_for(
                        lock, std::chrono::milliseconds(self->mTopoDueMs - now),
                        [&] { return self->mTopoExit; });
            }
            if (self->mTopoExit) break;
        }

        const char* value = position == 1 ? "left" : position == 2 ? "right"
                          : position == 3 ? "top" : "bottom";
        property_set("openfde.external_position", value);
        ALOGI("wayland topology publish: pos=%d (%s)", position, value);
        // Always deliver the hook even if the value is unchanged: create_display
        // time publishes may have missed the framework listener registration.
        if (self->mDisplay->on_display_topology) {
            self->mDisplay->on_display_topology(
                    position, self->mDisplay->display_topology_userdata);
        }
        if (repin) {
            self->repinSecondaryWindowForTopology();
        }
    }
    return nullptr;
}

void WaylandBackend::closeExternalIfUnsupported() {
    if (mDevice) {
        // closeExternalDisplay() is idempotent: it is a no-op when the external
        // display is already closed, so calling it unconditionally is safe.
        mDevice->closeExternalDisplay();
    }
}

int WaylandBackend::startThreads() {
    mTopoThread = std::thread(topologyPublishThreadEntry, this);
    int ret = pthread_create(&mWaylandThread, NULL, waylandThreadEntry, this);
    if (ret) {
        ALOGE("openfde_hw_composer could not start wayland_thread\n");
    }

    ret = pthread_create(&mWindowServiceThread, NULL, windowServiceThreadEntry, this);
    if (ret) {
        ALOGE("openfde_hw_composer could not start window_service_thread\n");
    }

    ret = pthread_create(&mEglWorkerThread, NULL, egl_loop, mDisplay);
    if (ret) {
        ALOGE("openfde_hw_composer could not start egl_worker_thread");
    }

    return ret;
}

}  // namespace

static int hwc_open(const struct hw_module_t* module, const char* name,
                    struct hw_device_t** device) {
    int ret = 0;
    char property[PROPERTY_VALUE_MAX];

    if (strcmp(name, HWC_HARDWARE_COMPOSER)) {
        ALOGE("%s called with bad name %s", __FUNCTION__, name);
        return -EINVAL;
    }

    bool multi_windows = property_get_bool("persist.openfde.multi_windows", false);
    bool use_subsurface = property_get_bool("persist.openfde.use_subsurface", false) || multi_windows;

    if (property_get("openfde.xdg_runtime_dir", property, "/run/user/1000") > 0) {
        setenv("XDG_RUNTIME_DIR", property, 1);
    }
    if (property_get("openfde.wayland_display", property, "wayland-0") > 0) {
        setenv("WAYLAND_DISPLAY", property, 1);
    }

    struct display* wayland_display = nullptr;
    if (property_get("ro.hardware.gralloc", property, "default") > 0) {
        wayland_display = create_display(property, HWC_DISPLAY_PRIMARY);
    }
    if (!wayland_display) {
        ALOGE("failed to open wayland connection");
        return -ENODEV;
    }
    wayland_display->mouse_icon_addr = -1;

    // Initialize width and height with user-provided overrides if any
    choose_width_height(wayland_display, 0, 0);

    auto backend = std::make_unique<WaylandBackend>(wayland_display, use_subsurface,
                                                    multi_windows);
    // The device constructor also lets the backend create any extra display
    // it supports; the wayland backend creates the external display on hotplug
    // from a secondary wl_output.
    auto* dev = new Hwc2Device(std::move(backend), wayland_display);
    dev->common.module = const_cast<hw_module_t*>(module);

    auto* wlBackend = static_cast<WaylandBackend*>(&dev->backend());
    wlBackend->setDevice(dev);
    wlBackend->createInitialWindow();

    if (wayland_display->refresh > 1000 && wayland_display->refresh < 1000000)
        dev->setVsyncPeriod(1000 * 1000 * 1000 / (wayland_display->refresh / 1000));

    wayland_display->cursor_surface =
        wl_compositor_create_surface(wayland_display->compositor);
    if (wayland_display->viewporter) {
        wayland_display->cursor_viewport =
            wp_viewporter_get_viewport(wayland_display->viewporter, wayland_display->cursor_surface);
    }

    // Binderized HIDL services (IOpenfdeWindow / IOpenfdeDisplay) must have the
    // hwbinder RPC threadpool configured before they are registered, otherwise
    // hwservicemanager cannot validate/serve them and registerAsService() fails
    // with UNKNOWN_ERROR (-2147483648).
    configureRpcThreadpool(4, false);

    ret = wlBackend->startThreads();
    dev->startServices();

    *device = &dev->common;

    return ret;
}

static struct hw_module_methods_t hwc_module_methods = {
    .open = hwc_open,
};

hwc_module_t HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = HWC_MODULE_API_VERSION_0_1,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = HWC_HARDWARE_MODULE_ID,
        .name = "Openfde hwcomposer module",
        .author = "The Android Open Source Project",
        .methods = &hwc_module_methods,
    }
};
