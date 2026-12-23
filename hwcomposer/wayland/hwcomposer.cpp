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
#include <string>
#include <sstream>
#include <functional>
#include <memory>
#include <vector>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <linux/dma-buf.h>
#include <string.h>
#include <dlfcn.h>

#include <EGL/egl.h>
#define EGL_EGLEXT_PROTOTYPES
#include <EGL/eglext.h>
#define GL_GLEXT_PROTOTYPES
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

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

// Mesa GBM (libgbm_mesa.so) is a Make-prebuilt module not visible to Soong's
// shared_libs. Resolve its C ABI symbols via dlopen/dlsym at runtime instead,
// avoiding any Soong module dependency and avoiding minigbm's <gbm.h> header.
extern "C" {
struct gbm_device;
struct gbm_bo;

struct PrivateGbmApi {
    struct gbm_device* (*create_device)(int fd);
    void (*device_destroy)(struct gbm_device* gbm);
    struct gbm_bo* (*bo_create)(struct gbm_device* gbm, uint32_t width, uint32_t height,
                                uint32_t format, uint32_t flags);
    uint32_t (*bo_get_stride)(struct gbm_bo* bo);
    int (*bo_get_fd)(struct gbm_bo* bo);
    uint64_t (*bo_get_modifier)(struct gbm_bo* bo);
    void (*bo_destroy)(struct gbm_bo* bo);
};
}

#ifndef EGL_LINUX_DMA_BUF_EXT
#define EGL_LINUX_DMA_BUF_EXT 0x3270
#endif
#ifndef EGL_LINUX_DRM_FOURCC_EXT
#define EGL_LINUX_DRM_FOURCC_EXT 0x3271
#endif
#ifndef EGL_DMA_BUF_PLANE0_FD_EXT
#define EGL_DMA_BUF_PLANE0_FD_EXT 0x3272
#endif
#ifndef EGL_DMA_BUF_PLANE0_OFFSET_EXT
#define EGL_DMA_BUF_PLANE0_OFFSET_EXT 0x3273
#endif
#ifndef EGL_DMA_BUF_PLANE0_PITCH_EXT
#define EGL_DMA_BUF_PLANE0_PITCH_EXT 0x3274
#endif
#ifndef EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT
#define EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT 0x3443
#endif
#ifndef EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT
#define EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT 0x3444
#endif
#ifndef EGL_SYNC_NATIVE_FENCE_ANDROID
#define EGL_SYNC_NATIVE_FENCE_ANDROID 0x3144
#endif
#ifndef EGL_SYNC_NATIVE_FENCE_FD_ANDROID
#define EGL_SYNC_NATIVE_FENCE_FD_ANDROID 0x3145
#endif

namespace {

static const PrivateGbmApi* getPrivateGbm() {
    struct Holder {
        PrivateGbmApi api;
        bool valid = false;
    };
    static const Holder holder = []() {
        Holder h{};
        void* lib = dlopen("libgbm_mesa.so", RTLD_NOW | RTLD_LOCAL);
        if (!lib) {
            ALOGE("private-gpu: dlopen libgbm_mesa.so failed: %s", dlerror());
            return h;
        }
        PrivateGbmApi a{};
        a.create_device = (decltype(a.create_device))dlsym(lib, "gbm_create_device");
        a.device_destroy = (decltype(a.device_destroy))dlsym(lib, "gbm_device_destroy");
        a.bo_create = (decltype(a.bo_create))dlsym(lib, "gbm_bo_create");
        a.bo_get_stride = (decltype(a.bo_get_stride))dlsym(lib, "gbm_bo_get_stride");
        a.bo_get_fd = (decltype(a.bo_get_fd))dlsym(lib, "gbm_bo_get_fd");
        a.bo_get_modifier = (decltype(a.bo_get_modifier))dlsym(lib, "gbm_bo_get_modifier");
        a.bo_destroy = (decltype(a.bo_destroy))dlsym(lib, "gbm_bo_destroy");
        if (!a.create_device || !a.device_destroy || !a.bo_create ||
                !a.bo_get_stride || !a.bo_get_fd || !a.bo_get_modifier || !a.bo_destroy) {
            ALOGE("private-gpu: dlsym failed on libgbm_mesa.so");
            dlclose(lib);
            return h;
        }
        h.api = a;
        h.valid = true;
        // Keep dlopen handle open for the lifetime of the process.
        return h;
    }();
    return holder.valid ? &holder.api : nullptr;
}

constexpr uint32_t kGbmUseScanout = 1u << 0;
constexpr uint32_t kGbmUseRendering = 1u << 2;
constexpr uint32_t kGbmUseLinear = 1u << 4;

struct PrivateGpuSlot {
    struct gbm_bo* bo = nullptr;
    int prime_fd = -1;
    uint32_t byte_stride = 0;
    uint64_t modifier = DRM_FORMAT_MOD_INVALID;
    struct buffer* wl_buf = nullptr;
    GLuint dst_fbo = 0;
    GLuint dst_tex = 0;
};

enum class PrivateGpuPickAction {
    Ready,
    SkipFrame,
    Fallback,
};

struct PrivateGpuPick {
    PrivateGpuPickAction action = PrivateGpuPickAction::Fallback;
    PrivateGpuSlot* slot = nullptr;
    int retireFence = -1;
};

class WaylandBackend : public Hwc2Backend {
  public:
    WaylandBackend(struct display* display, bool useSubsurface, bool multiWindows)
        : mDisplay(display), mUseSubsurface(useSubsurface), mMultiWindows(multiWindows) {}

    ~WaylandBackend() override {
        releasePrivatePool();
        for (auto& pair : mDisplay->buffer_map) {
            if (pair.second) {
                destroy_buffer(pair.second);
            }
        }
        mDisplay->buffer_map.clear();
        destroy_display(mDisplay);
    }

    // Hwc2Backend interface
    std::vector<hwc2_config_t> getConfigs(Hwc2Display& /*display*/) override {
        // The primary display supports multiple resolutions: config 0 is the
        // real one, the rest are deduplicated presets
        std::vector<hwc2_config_t> configs;
        for (int i = 0; i < gScreenConfigCount; i++) {
            configs.push_back((hwc2_config_t)i);
        }
        return configs;
    }

    Error getActiveConfig(Hwc2Display& /*display*/, hwc2_config_t* outConfig) override {
        *outConfig = mDisplay->active_config;
        return Error::None;
    }

    Error setActiveConfig(Hwc2Display& display, hwc2_config_t config) override;
    Error getAttribute(Hwc2Display& display, hwc2_config_t config, Attribute attribute,
                       int32_t* outValue) override;
    Error validate(Hwc2Display& display) override;
    Error present(Hwc2Display& display) override;
    Hwc2DumpState getDumpState(Hwc2Display& display) override;

    // Creates the initial "Openfde" window matching the desktop file
    void createInitialWindow();

    // Backend threads: wayland dispatch, window service and egl worker
    int startThreads();

  public:
    void setDevice(Hwc2Device* device) { mDevice = device; }

  private:
    void resizeWindows(int target_width, int target_height);

    struct buffer* getWlBuffer(buffer_handle_t handle, const handle_ext& ext,
                               hwc_rect_t fallbackFrame);
    struct wl_surface* getSurface(hwc_rect_t frame, hwc_frect_t crop, Transform transform,
                                  struct window* window, bool multi);
    bool updateCursorSurface(Hwc2Layer& layer);
    void eraseCursorLayerBuffer(buffer_handle_t handle);

    buffer_handle_t mCursorWlBufHandle = nullptr;
    int64_t mCursorIconAddr = -2;
    int32_t mCursorHotspotX = -1;
    int32_t mCursorHotspotY = -1;
    uint32_t mCursorSerialApplied = 0;
    bool mCursorSetToPointer = false;

    bool ensurePrivateGpuGl();
    bool allocatePrivatePool(int w, int h, int count);
    void releasePrivatePool();
    PrivateGpuPick acquirePrivateGpuFrame(buffer_handle_t handle, int acquireFence);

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

    // HWC-owned private GBM dmabuf ring. Presented buffers never belong to SF.
    // All fields below are guarded by mDisplay->windowsMutex except GL fields,
    // which are only touched on mEglWorkerThread while the caller waits on
    // display->egl_done (CPU never waits for GPU completion).
    std::vector<std::unique_ptr<PrivateGpuSlot>> mPrivatePool;
    int mPrivatePoolW = 0;
    int mPrivatePoolH = 0;
    size_t mPoolScanStart = 0;
    uint64_t mPrivatePresented = 0;
    uint64_t mPrivateSkipped = 0;
    int64_t mLastSkipLogMs = 0;
    struct gbm_device* mGbm = nullptr;
    int mGbmFd = -1;
    bool mPrivateGpuChecked = false;
    bool mPrivateGpuSupported = false;
    GLuint mQuadProg = 0;
    GLint mQuadPosLoc = -1;
    GLint mQuadTexLoc = -1;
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

    buffer_handle_t handle = layer.buffer();
    if (!handle) {
        return false;
    }

    const int64_t mouse_icon_addr = property_get_int64("fde.mouse_icon_addr", 0);
    const int32_t icon_hotspot_x = property_get_int32("fde.mouse_icon_hotspot_x", 5);
    const int32_t icon_hotspot_y = property_get_int32("fde.mouse_icon_hotspot_y", 5);
    const uint32_t serial = mDisplay->serial;

    if (mouse_icon_addr != mCursorIconAddr) {
        mCursorIconAddr = mouse_icon_addr;
        mDisplay->mouse_icon_addr = mouse_icon_addr;
        mDisplay->additional_refresh_cursor_times = 0;
    }

    const bool hotspotOrSerialChanged =
            !mCursorSetToPointer || icon_hotspot_x != mCursorHotspotX ||
            icon_hotspot_y != mCursorHotspotY || serial != mCursorSerialApplied;
    // Re-attach a few times right after an icon change to catch Android's
    // async Sprite draw; pure mouse motion never touches cursor_surface.
    const bool imageChanged = handle != mCursorWlBufHandle ||
            mDisplay->additional_refresh_cursor_times < 4;

    if (!imageChanged && !hotspotOrSerialChanged) {
        return true;
    }

    struct buffer* buf = getWlBuffer(handle, layer.getHandleExt(),
                                     layer.displayFrame());
    if (!buf) {
        ALOGE("Failed to get wayland cursor buffer");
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
    if (hotspotOrSerialChanged && mDisplay->pointer) {
        wl_pointer_set_cursor(mDisplay->pointer, serial, mDisplay->cursor_surface,
                              icon_hotspot_x, icon_hotspot_y);
    }
    mCursorWlBufHandle = handle;
    mCursorHotspotX = icon_hotspot_x;
    mCursorHotspotY = icon_hotspot_y;
    mCursorSerialApplied = serial;
    mCursorSetToPointer = true;
    mDisplay->additional_refresh_cursor_times++;

    return true;
}

Error WaylandBackend::validate(Hwc2Display& display) {
    if (display.geometryChanged() && mUseSubsurface) {
        mDisplay->geo_changed = true;
    }

    bool foundCursorLayer = false;
    for (auto* layer : display.getLayersByZ()) {
        if (isCursorLayer(layer->getName())) {
            // The cursor layer never goes through SurfaceFlinger GPU
            // compositing; it is presented on the wayland cursor surface.
            display.requestCompositionChange(*layer, Composition::Device);
            foundCursorLayer |= updateCursorSurface(*layer);
            continue;
        }

        Composition desired = mUseSubsurface ? Composition::Device : Composition::Client;
        if (display.colorTransformForced()) {
            desired = Composition::Client;
        }
        display.requestCompositionChange(*layer, desired);
    }

    if (!foundCursorLayer && (mDisplay->mouse_icon_addr != -1 || mCursorSetToPointer)) {
        if (mDisplay->pointer) {
            wl_pointer_set_cursor(mDisplay->pointer, mDisplay->serial, NULL, 0, 0);
        }
        mDisplay->mouse_icon_addr = -1;
        mCursorSetToPointer = false;
        mCursorWlBufHandle = nullptr;
        mCursorIconAddr = -2;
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

static EGLImageKHR createDmabufEglImage(EGLDisplay dpy, int width, int height,
                                        uint32_t fourcc, int fd, uint32_t pitch,
                                        uint64_t modifier) {
    EGLint attrs[28];
    int n = 0;
    attrs[n++] = EGL_WIDTH;
    attrs[n++] = width;
    attrs[n++] = EGL_HEIGHT;
    attrs[n++] = height;
    attrs[n++] = EGL_LINUX_DRM_FOURCC_EXT;
    attrs[n++] = (EGLint)fourcc;
    attrs[n++] = EGL_DMA_BUF_PLANE0_FD_EXT;
    attrs[n++] = fd;
    attrs[n++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT;
    attrs[n++] = 0;
    attrs[n++] = EGL_DMA_BUF_PLANE0_PITCH_EXT;
    attrs[n++] = (EGLint)pitch;
    if (modifier != DRM_FORMAT_MOD_INVALID) {
        attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT;
        attrs[n++] = (EGLint)(modifier & 0xffffffffu);
        attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT;
        attrs[n++] = (EGLint)((modifier >> 32) & 0xffffffffu);
    }
    attrs[n++] = EGL_NONE;
    return eglCreateImageKHR(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attrs);
}

static const char kPrivateQuadVs[] =
        "attribute vec2 a_pos;\n"
        "varying vec2 v_uv;\n"
        "void main() {\n"
        "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
        "  v_uv = a_pos * 0.5 + 0.5;\n"
        "}\n";

static const char kPrivateQuadFs[] =
        "precision mediump float;\n"
        "varying vec2 v_uv;\n"
        "uniform sampler2D s_tex;\n"
        "void main() {\n"
        "  gl_FragColor = texture2D(s_tex, v_uv);\n"
        "}\n";

static GLuint compilePrivateShader(GLenum type, const char* src) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &src, nullptr);
    glCompileShader(shader);
    GLint ok = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (ok != GL_TRUE) {
        char info[512];
        GLsizei len = 0;
        glGetShaderInfoLog(shader, sizeof(info), &len, info);
        info[len < (GLsizei)sizeof(info) ? len : (GLsizei)sizeof(info) - 1] = '\0';
        ALOGE("private-gpu: shader compile failed: %s", info);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

// Private pool (blink-fix path) runs only when ro.hardware.gpu.model=v3d.
static bool privateGpuEnabledByProp() {
    char val[PROPERTY_VALUE_MAX];
    property_get("ro.hardware.gpu.model", val, "");
    return strcmp(val, "v3d") == 0;
}

// Runs on the EGL worker thread. Only queues GPU commands; never blocks on GPU.
bool WaylandBackend::ensurePrivateGpuGl() {
    if (!privateGpuEnabledByProp())
        return false;

    if (mPrivateGpuChecked)
        return mPrivateGpuSupported;
    mPrivateGpuChecked = true;
    mPrivateGpuSupported = false;

    const char* exts = eglQueryString(mDisplay->egl_dpy, EGL_EXTENSIONS);
    const bool hasDmabuf = exts && strstr(exts, "EGL_EXT_image_dma_buf_import") != nullptr;
    const bool hasFence = exts && strstr(exts, "EGL_ANDROID_native_fence_sync") != nullptr;
    const bool hasWait = exts && strstr(exts, "EGL_KHR_wait_sync") != nullptr;
    if (!hasDmabuf || !hasFence || !hasWait) {
        ALOGE("private-gpu: missing EGL extensions (dmabuf=%d fence=%d wait=%d)",
              (int)hasDmabuf, (int)hasFence, (int)hasWait);
        return false;
    }

    GLuint vs = compilePrivateShader(GL_VERTEX_SHADER, kPrivateQuadVs);
    GLuint fs = compilePrivateShader(GL_FRAGMENT_SHADER, kPrivateQuadFs);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return false;
    }
    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint linked = GL_FALSE;
    glGetProgramiv(prog, GL_LINK_STATUS, &linked);
    if (linked != GL_TRUE) {
        char info[512];
        GLsizei len = 0;
        glGetProgramInfoLog(prog, sizeof(info), &len, info);
        info[len < (GLsizei)sizeof(info) ? len : (GLsizei)sizeof(info) - 1] = '\0';
        ALOGE("private-gpu: program link failed: %s", info);
        glDeleteProgram(prog);
        return false;
    }
    mQuadProg = prog;
    mQuadPosLoc = glGetAttribLocation(prog, "a_pos");
    mQuadTexLoc = glGetUniformLocation(prog, "s_tex");
    if (mQuadPosLoc < 0 || mQuadTexLoc < 0) {
        ALOGE("private-gpu: missing shader attributes/uniforms");
        return false;
    }
    mPrivateGpuSupported = true;
    ALOGW("private-gpu: ACTIVE (HWC-owned GBM dmabuf pool + GPU async blit, non-blocking present)");
    return true;
}

void WaylandBackend::releasePrivatePool() {
    if (mPrivatePool.empty() && !mGbm)
        return;

    auto slots = std::make_shared<std::vector<std::unique_ptr<PrivateGpuSlot>>>(
            std::move(mPrivatePool));
    mPrivatePool.clear();
    mPrivatePoolW = 0;
    mPrivatePoolH = 0;
    mPoolScanStart = 0;

    for (auto& s : *slots) {
        if (s->wl_buf) {
            destroy_buffer(s->wl_buf);
            s->wl_buf = nullptr;
        }
    }
    wl_display_flush(mDisplay->display);

    const PrivateGbmApi* g = getPrivateGbm();
    if (mEglWorkerThread != 0) {
        mDisplay->egl_work_queue.push_back([this, slots, g]() mutable {
            if (!g)
                return;
            for (auto& s : *slots) {
                if (s->dst_fbo) {
                    glDeleteFramebuffers(1, &s->dst_fbo);
                    s->dst_fbo = 0;
                }
                if (s->dst_tex) {
                    glDeleteTextures(1, &s->dst_tex);
                    s->dst_tex = 0;
                }
                if (s->bo) {
                    g->bo_destroy(s->bo);
                    s->bo = nullptr;
                }
            }
            if (mGbm) {
                g->device_destroy(mGbm);
                mGbm = nullptr;
            }
        });
        sem_post(&mDisplay->egl_go);
        sem_wait(&mDisplay->egl_done);
    } else if (g) {
        for (auto& s : *slots) {
            if (s->bo) {
                g->bo_destroy(s->bo);
                s->bo = nullptr;
            }
        }
        if (mGbm) {
            g->device_destroy(mGbm);
            mGbm = nullptr;
        }
    }
    for (auto& s : *slots) {
        if (s->prime_fd >= 0) {
            close(s->prime_fd);
            s->prime_fd = -1;
        }
    }
    if (mGbmFd >= 0) {
        close(mGbmFd);
        mGbmFd = -1;
    }
}

bool WaylandBackend::allocatePrivatePool(int w, int h, int count) {
    releasePrivatePool();

    auto cand = std::make_shared<std::vector<std::unique_ptr<PrivateGpuSlot>>>();
    for (int i = 0; i < count; i++)
        cand->emplace_back(new PrivateGpuSlot());

    if (mEglWorkerThread != 0) {
        mDisplay->egl_work_queue.push_back([this, w, h, cand]() mutable {
            const PrivateGbmApi* g = getPrivateGbm();
            if (!g || !ensurePrivateGpuGl())
                return;
            if (!mGbm) {
                char path[PROPERTY_VALUE_MAX];
                property_get("gralloc.gbm.device", path, "/dev/dri/renderD128");
                mGbmFd = open(path, O_RDWR | O_CLOEXEC);
                if (mGbmFd < 0 || !(mGbm = g->create_device(mGbmFd))) {
                    ALOGE("private-gpu: failed to create GBM device on %s (%s)",
                          path, strerror(errno));
                    if (mGbmFd >= 0) close(mGbmFd);
                    mGbmFd = -1;
                    mGbm = nullptr;
                    return;
                }
            }

            GLint prevFbo = 0, prevTex = 0;
            glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFbo);
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);

            for (auto& s : *cand) {
                s->bo = g->bo_create(mGbm, (uint32_t)w, (uint32_t)h, DRM_FORMAT_ARGB8888,
                                     kGbmUseRendering | kGbmUseScanout | kGbmUseLinear);
                if (!s->bo)
                    s->bo = g->bo_create(mGbm, (uint32_t)w, (uint32_t)h, DRM_FORMAT_ARGB8888,
                                         kGbmUseRendering | kGbmUseLinear);
                if (!s->bo)
                    s->bo = g->bo_create(mGbm, (uint32_t)w, (uint32_t)h, DRM_FORMAT_ARGB8888,
                                         kGbmUseRendering);
                if (!s->bo) {
                    ALOGE("private-gpu: gbm_bo_create failed %dx%d", w, h);
                    continue;
                }
                s->prime_fd = g->bo_get_fd(s->bo);
                s->byte_stride = g->bo_get_stride(s->bo);
                s->modifier = g->bo_get_modifier(s->bo);
                if (s->prime_fd < 0 || s->byte_stride < (uint32_t)(w * 4)) {
                    ALOGE("private-gpu: invalid BO fd/stride: fd=%d stride=%u",
                          s->prime_fd, s->byte_stride);
                    if (s->prime_fd >= 0) close(s->prime_fd);
                    s->prime_fd = -1;
                    g->bo_destroy(s->bo);
                    s->bo = nullptr;
                    continue;
                }

                EGLImageKHR img = createDmabufEglImage(mDisplay->egl_dpy, w, h,
                        DRM_FORMAT_ARGB8888, s->prime_fd, s->byte_stride, s->modifier);
                if (img == EGL_NO_IMAGE_KHR) {
                    ALOGE("private-gpu: dst eglCreateImageKHR failed: 0x%x", eglGetError());
                    close(s->prime_fd);
                    s->prime_fd = -1;
                    g->bo_destroy(s->bo);
                    s->bo = nullptr;
                    continue;
                }
                glGenTextures(1, &s->dst_tex);
                glBindTexture(GL_TEXTURE_2D, s->dst_tex);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, img);
                eglDestroyImageKHR(mDisplay->egl_dpy, img);

                glGenFramebuffers(1, &s->dst_fbo);
                glBindFramebuffer(GL_FRAMEBUFFER, s->dst_fbo);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                       GL_TEXTURE_2D, s->dst_tex, 0);
                if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
                    ALOGE("private-gpu: dst FBO incomplete");
                    glDeleteFramebuffers(1, &s->dst_fbo);
                    s->dst_fbo = 0;
                    glDeleteTextures(1, &s->dst_tex);
                    s->dst_tex = 0;
                    close(s->prime_fd);
                    s->prime_fd = -1;
                    g->bo_destroy(s->bo);
                    s->bo = nullptr;
                }
            }

            glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prevFbo);
            glBindTexture(GL_TEXTURE_2D, (GLuint)prevTex);
        });
        sem_post(&mDisplay->egl_go);
        sem_wait(&mDisplay->egl_done);
    }

    for (auto& s : *cand) {
        if (!s->bo || s->prime_fd < 0 || !s->dst_fbo || !s->dst_tex)
            continue;
        struct buffer* wbuf = new struct buffer();
        int ret = create_dmabuf_wl_buffer(mDisplay, wbuf, w, h, HAL_PIXEL_FORMAT_BGRA_8888,
                                          (int)DRM_FORMAT_ARGB8888, s->prime_fd,
                                          (int)(s->byte_stride / 4), (int)s->byte_stride,
                                          0, s->modifier, nullptr);
        if (ret != 0 || !wbuf->buffer) {
            ALOGE("private-gpu: failed to create private wl_buffer");
            destroy_buffer(wbuf);
            continue;
        }
        wbuf->isShm = false;
        s->wl_buf = wbuf;
        mPrivatePool.push_back(std::move(s));
    }

    // Free resources for candidate slots that did not make it into the pool.
    bool hasLeftover = false;
    for (auto& s : *cand)
        if (s->bo || s->dst_fbo || s->dst_tex)
            hasLeftover = true;
    if (hasLeftover) {
        const PrivateGbmApi* g = getPrivateGbm();
        if (mEglWorkerThread != 0 && g) {
            mDisplay->egl_work_queue.push_back([cand, g]() mutable {
                for (auto& s : *cand) {
                    if (s->dst_fbo) glDeleteFramebuffers(1, &s->dst_fbo);
                    if (s->dst_tex) glDeleteTextures(1, &s->dst_tex);
                    if (s->bo) g->bo_destroy(s->bo);
                    s->dst_fbo = 0;
                    s->dst_tex = 0;
                    s->bo = nullptr;
                }
            });
            sem_post(&mDisplay->egl_go);
            sem_wait(&mDisplay->egl_done);
        }
        for (auto& s : *cand) {
            if (s->prime_fd >= 0) close(s->prime_fd);
            s->prime_fd = -1;
        }
    }

    mPrivatePoolW = w;
    mPrivatePoolH = h;
    mPoolScanStart = 0;
    ALOGW("private-gpu: pool allocated %zu/%d private GBM dmabufs %dx%d",
          mPrivatePool.size(), count, w, h);
    return !mPrivatePool.empty();
}

PrivateGpuPick WaylandBackend::acquirePrivateGpuFrame(buffer_handle_t handle,
                                                      int acquireFence) {
    PrivateGpuPick out;
    if (!handle || !mDisplay->dmabuf)
        return out;

    const struct gralloc_handle_t* sh = (const struct gralloc_handle_t*)handle;
    uint32_t fourcc = 0;
    switch (sh->format) {
        case HAL_PIXEL_FORMAT_BGRA_8888: fourcc = DRM_FORMAT_ARGB8888; break;
        case HAL_PIXEL_FORMAT_RGBA_8888: fourcc = DRM_FORMAT_ABGR8888; break;
        case HAL_PIXEL_FORMAT_RGBX_8888: fourcc = DRM_FORMAT_XBGR8888; break;
        default:
            return out;
    }
    const int w = (int)sh->width;
    const int h = (int)sh->height;
    const uint32_t pitch = sh->stride;
    const uint64_t mod = sh->modifier;
    const int srcFd = sh->prime_fd;
    if (srcFd < 0 || w <= 0 || h <= 0 || pitch < (uint32_t)(w * 4))
        return out;

    int poolSize = property_get_int32("fde.hwc.private_gpu_pool", 5);
    if (poolSize < 3) poolSize = 3;
    if (poolSize > 8) poolSize = 8;

    if (mPrivatePool.empty() || mPrivatePoolW != w || mPrivatePoolH != h ||
            (int)mPrivatePool.size() != poolSize) {
        if (!allocatePrivatePool(w, h, poolSize))
            return out;
    }

    size_t poolSz = mPrivatePool.size();
    size_t idx = poolSz;
    for (size_t k = 0; k < poolSz; k++) {
        size_t i = (mPoolScanStart + k) % poolSz;
        if (mPrivatePool[i]->wl_buf &&
                mPrivatePool[i]->wl_buf->released.load(std::memory_order_acquire)) {
            idx = i;
            break;
        }
    }

    if (idx == poolSz) {
        // Compositor is holding every private buffer right now. Drop this
        // present without sleeping/blocking SF and without touching any buffer
        // the compositor can see. The last committed frame stays on screen.
        mPrivateSkipped++;
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        int64_t nowMs = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
        if (nowMs - mLastSkipLogMs >= 2000) {
            mLastSkipLogMs = nowMs;
            ALOGW("private-gpu: pool busy, skip frame (skipped=%llu presented=%llu pool=%zu)",
                  (unsigned long long)mPrivateSkipped,
                  (unsigned long long)mPrivatePresented, poolSz);
        }
        out.action = PrivateGpuPickAction::SkipFrame;
        return out;
    }
    mPoolScanStart = (idx + 1) % poolSz;

    PrivateGpuSlot* slot = mPrivatePool[idx].get();
    auto retireFd = std::make_shared<int>(-1);
    auto ok = std::make_shared<bool>(false);

    mDisplay->egl_work_queue.push_back(
            [this, slot, srcFd, fourcc, w, h, pitch, mod, acquireFence, retireFd, ok]() mutable {
        EGLDisplay dpy = mDisplay->egl_dpy;
        (void)glGetError();

        GLint prevFbo = 0, prevTex = 0, prevProg = 0;
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFbo);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
        glGetIntegerv(GL_CURRENT_PROGRAM, &prevProg);
        GLboolean prevBlend = glIsEnabled(GL_BLEND);

        EGLImageKHR srcImg = createDmabufEglImage(dpy, w, h, fourcc, srcFd, pitch, mod);
        if (srcImg == EGL_NO_IMAGE_KHR) {
            ALOGE("private-gpu: src eglCreateImageKHR failed: 0x%x", eglGetError());
            return;
        }
        GLuint srcTex = 0;
        glGenTextures(1, &srcTex);
        glBindTexture(GL_TEXTURE_2D, srcTex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, srcImg);
        eglDestroyImageKHR(dpy, srcImg);
        if (glGetError() != GL_NO_ERROR) {
            ALOGE("private-gpu: source texture binding failed");
            glDeleteTextures(1, &srcTex);
            glBindTexture(GL_TEXTURE_2D, (GLuint)prevTex);
            return;
        }

        // Honor SurfaceFlinger's acquire fence on the GPU timeline only: the
        // CPU thread never sleeps on it. EGLSyncKHR takes ownership of dup'd fd.
        if (acquireFence >= 0) {
            int afd = dup(acquireFence);
            if (afd >= 0) {
                EGLint aattrs[] = { EGL_SYNC_NATIVE_FENCE_FD_ANDROID, (EGLint)afd, EGL_NONE };
                EGLSyncKHR async = eglCreateSyncKHR(dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, aattrs);
                if (async != EGL_NO_SYNC_KHR) {
                    (void)eglWaitSyncKHR(dpy, async, 0);
                    eglDestroySyncKHR(dpy, async);
                } else {
                    close(afd);
                }
            }
        }

        glBindFramebuffer(GL_FRAMEBUFFER, slot->dst_fbo);
        glViewport(0, 0, mPrivatePoolW, mPrivatePoolH);
        glDisable(GL_BLEND);
        glUseProgram(mQuadProg);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, srcTex);
        glUniform1i(mQuadTexLoc, 0);

        static const float kQuadVerts[12] = {
            -1.f, -1.f,  1.f, -1.f, -1.f,  1.f,
            -1.f,  1.f,  1.f, -1.f,  1.f,  1.f
        };
        glEnableVertexAttribArray((GLuint)mQuadPosLoc);
        glVertexAttribPointer((GLuint)mQuadPosLoc, 2, GL_FLOAT, GL_FALSE, 0, kQuadVerts);
        glDrawArrays(GL_TRIANGLES, 0, 6);
        glDisableVertexAttribArray((GLuint)mQuadPosLoc);

        *ok = (glGetError() == GL_NO_ERROR);

        if (*ok) {
            // Native fence sync right after draw: signals only once the GPU
            // finishes this blit (source read done + private dmabuf written).
            EGLint rattrs[] = { EGL_NONE };
            EGLSyncKHR rsync = eglCreateSyncKHR(dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, rattrs);
            if (rsync != EGL_NO_SYNC_KHR) {
                int rf = eglDupNativeFenceFDANDROID(dpy, rsync);
                eglDestroySyncKHR(dpy, rsync);
                if (rf >= 0) {
                    // 1) Implicit sync for mutter / KMS on our private dmabuf:
                    // do not sample until our GPU write completes.
                    struct dma_buf_import_sync_file imp;
                    memset(&imp, 0, sizeof(imp));
                    imp.flags = 0;
                    imp.fd = rf;
                    (void)ioctl(slot->prime_fd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &imp);
                    // 2) Hand a ref to SF as present/retire fence so SF never
                    // reuses the client target buffer before our blit read it.
                    *retireFd = rf;
                }
            }
        }

        glDeleteTextures(1, &srcTex);
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prevFbo);
        glBindTexture(GL_TEXTURE_2D, (GLuint)prevTex);
        glUseProgram((GLuint)prevProg);
        if (prevBlend == GL_TRUE)
            glEnable(GL_BLEND);
    });

    sem_post(&mDisplay->egl_go);
    sem_wait(&mDisplay->egl_done);

    if (*ok && slot->wl_buf) {
        mPrivatePresented++;
        out.action = PrivateGpuPickAction::Ready;
        out.slot = slot;
        out.retireFence = *retireFd;  // fd ownership moves to caller/SF
        *retireFd = -1;
        return out;
    }
    if (*retireFd >= 0) {
        close(*retireFd);
        *retireFd = -1;
    }
    return PrivateGpuPick();
}

Error WaylandBackend::present(Hwc2Display& display) {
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
    const bool usePrivateGpu = privateGpuEnabledByProp() &&
            !mUseSubsurface && mDisplay->dmabuf != nullptr &&
            mDisplay->gtype == GRALLOC_GBM;
    if (!usePrivateGpu && !mPrivatePool.empty()) {
        releasePrivatePool();
    }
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
                          int acquireFence, bool isClientTarget) {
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

        struct buffer* buf = nullptr;
        PrivateGpuSlot* privateSlot = nullptr;
        int privateRetireFence = -1;
        if (usePrivateGpu && isClientTarget) {
            PrivateGpuPick pick = acquirePrivateGpuFrame(handle, acquireFence);
            if (pick.action == PrivateGpuPickAction::SkipFrame) {
                // Pool exhausted: never block SF and never overwrite a buffer
                // mutter still owns. Last committed frame stays on screen.
                if (acquireFence != -1) {
                    close(acquireFence);
                }
                return;
            }
            if (pick.action == PrivateGpuPickAction::Ready) {
                buf = pick.slot->wl_buf;
                privateSlot = pick.slot;
                privateRetireFence = pick.retireFence;
            }
        }
        if (!buf) {
            buf = getWlBuffer(handle, ext, frame);
            if (!buf) {
                ALOGE("Failed to get wayland buffer");
                if (privateRetireFence >= 0) close(privateRetireFence);
                if (acquireFence != -1) {
                    close(acquireFence);
                }
                return;
            }
        }

        // The client target replaces the client-composited layer range
        struct wl_surface* surface = getSurface(frame, crop, transform, window,
                                                mUseSubsurface);
        if (!surface) {
            ALOGE("Failed to get surface");
            if (privateRetireFence >= 0) close(privateRetireFence);
            if (acquireFence != -1) {
                close(acquireFence);
            }
            return;
        }
        window->last_layer_buffer = buf;
        window->lastLayer++;

        if (privateSlot)
            buf->released.store(false, std::memory_order_release);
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

        if (privateSlot) {
            // GPU draw is already queued and mutter waits on the dmabuf write
            // fence. Give SF the post-blit native fence as retire fence so it
            // only reuses the source client target after our blit finished.
            if (privateRetireFence >= 0) {
                if (mDevice) {
                    mDevice->setPresentFenceFd(privateRetireFence);
                } else {
                    close(privateRetireFence);
                }
                privateRetireFence = -1;
            }
        }

        if (window->snapshot_buffer) {
            // Snapshot buffer should be detached by now, clean up
            destroy_buffer(window->snapshot_buffer);
            window->snapshot_buffer = nullptr;
        }

        const int kAcquireWarningMS = 100;
        int fenceErr = privateSlot ? 0 : sync_wait(acquireFence, kAcquireWarningMS);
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
                       Transform::None, "", display.takeClientTargetAcquireFence(), true);
            continue;
        }
        if (clientRange.first >= 0 && hwcLayer->compositionType() == Composition::Client) {
            // client-composited layers are already in the client target
            continue;
        }
        // Cursor layers are presented exclusively on mDisplay->cursor_surface
        // by updateCursorSurface(); never attach them to the main window surface.
        if (hwcLayer->compositionType() != Composition::Device || !hwcLayer->buffer() ||
                isCursorLayer(hwcLayer->getName())) {
            continue;
        }
        presentOne(hwcLayer->buffer(), hwcLayer->getHandleExt(), hwcLayer->displayFrame(),
                   hwcLayer->sourceCrop(), hwcLayer->transform(), hwcLayer->getName(),
                   hwcLayer->takeAcquireFence(), false);
    }

    if (!mUseSubsurface && hasClientTarget) {
        // In non-subsurface mode only the client target is shown, as the
        // topmost layer, same as the former HWC1 framebuffer target
        presentOne(display.clientTarget(), display.clientTargetExt(),
                   {0, 0, mDisplay->width, mDisplay->height},
                   {0.0f, 0.0f, (float)mDisplay->width, (float)mDisplay->height},
                   Transform::None, "", display.takeClientTargetAcquireFence(), true);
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

Error WaylandBackend::setActiveConfig(Hwc2Display& /*display*/, hwc2_config_t config) {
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

Error WaylandBackend::getAttribute(Hwc2Display& /*display*/, hwc2_config_t config,
                                   Attribute attribute, int32_t* outValue) {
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

    while (ret != -1)
        ret = wl_display_dispatch(backend->mDisplay->display);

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
}

int WaylandBackend::startThreads() {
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
    // it supports; the wayland backend only has the primary one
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
