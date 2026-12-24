/*
 * Copyright (C) 2012 The Android Open Source Project
 * Copyright (C) 2021 The Waydroid Project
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

// HWC2 composer device with an X11 backend. All display functions are
// per display as required by hwcomposer2.h; the protocol state machine lives
// in common/hwc2_device.cpp, this file only implements the backend that
// presents per-display layer lists through XRender.

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdlib.h>
#include <sys/time.h>
#include <sys/resource.h>
#include <unistd.h>
#include <wayland-client.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <string>
#include <sstream>
#include <functional>
#include <algorithm>

#include <log/log.h>
#include <cutils/properties.h>
#include <hardware/hwcomposer.h>
#include <hidl/HidlTransportSupport.h>
#include <system/graphics.h>
#include <ui/Rect.h>
#include <ui/GraphicBufferMapper.h>
#include <sync/sync.h>
#include <drm_fourcc.h>
#include <gralloc_handle.h>
#include <cros_gralloc/cros_gralloc_handle.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <xcb/xcb.h>
#include <xcb/dri3.h>
#include <xcb/present.h>
#include <xcb/shape.h>
#include <xcb/xproto.h>

#define ATRACE_TAG ATRACE_TAG_GRAPHICS
#include <cutils/trace.h>
#include <utils/Trace.h>

#include "../common/hwc2_device.h"
#include "../common/gralloc_handle_types.h"
#include "WaydroidWindow.h"
#include "egl-tools.h"
#include "x11-hybris.h"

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

int cancel_maximum(xcb_connection_t *conn,xcb_screen_t * screen, xcb_window_t main_win);

namespace {

class X11Backend : public Hwc2Backend {
  public:
    X11Backend(struct display* display, bool useSubsurface, bool multiWindows, bool is_nvidia)
        : mDisplay(display),
          mUseSubsurface(useSubsurface),
          mMultiWindows(multiWindows),
          mIsNvidia(is_nvidia) {
        mDisplay->x11_windows = &mWindows;
    }

    ~X11Backend() override {
        // Stop and join the topology debounce thread FIRST. It calls the HWC
        // hook (this backend); letting it run while the displays are destroyed
        // below would be a use-after-free. shutdown clears alive under the
        // hook mutex, so no call is in flight when we return.
        shutdown_topology_publish_thread();
        for (auto* disp : {mDisplay, mSecondaryDisplay}) {
            if (!disp) {
                continue;
            }
            for (auto& pair : disp->buffer_map) {
                if (pair.second) {
                    destroy_buffer(disp, pair.second);
                }
            }
            disp->buffer_map.clear();
            destroy_display(disp, mIsNvidia);
        }
    }

    // Hwc2Backend interface
    std::vector<hwc2_config_t> getConfigs(Hwc2Display& display) override {
        std::vector<hwc2_config_t> configs;
        if (!display.isPrimary()) {
            // The external display has one single fixed config
            configs.push_back(0);
            return configs;
        }
        // The primary display supports multiple resolutions: config 0 is the
        // real one, the rest are deduplicated presets
        for (int i = 0; i < gScreenConfigCount; i++) {
            configs.push_back((hwc2_config_t)i);
        }
        return configs;
    }

    Error getActiveConfig(Hwc2Display& display, hwc2_config_t* outConfig) override {
        *outConfig = resolve(display).disp->active_config;
        return Error::None;
    }

    Error setActiveConfig(Hwc2Display& display, hwc2_config_t config) override;
    Error getAttribute(Hwc2Display& display, hwc2_config_t config, Attribute attribute,
                       int32_t* outValue) override;
    Error validate(Hwc2Display& display) override;
    Error present(Hwc2Display& display) override;
    Hwc2DumpState getDumpState(Hwc2Display& display) override;

    // The external display is always available, as in the HWC1 backend
    void createExternalDisplays(Hwc2Device& device) override;
    void destroyExternalDisplay(void* backendData) override;
    bool isExternalDisplaySupported() override;

    // Registers the external-display support detection hook and pushes the
    // initial support state to the framework. Called once at backend init,
    // BEFORE the external display is ever opened, so support-state
    // notifications (kSupported / kUnsupported) are delivered up front rather
    // than only after the external display has been opened once.
    void initExternalSupport(Hwc2Device& device);

    // Auto-close the Android external display when the x11 external becomes
    // unsupported (unplugged or switched to mirror mode). Fired from the primary
    // display's event thread through the on_external_unsupported hook.
    static void onExternalUnsupported(void* userdata);
    void closeExternalIfUnsupported();

    // Called from the primary display's event thread after the X11 display
    // topology is debounced and settled. Bridges to Hwc2Device's topology
    // listener, which fan-outs to IOpenfdeDisplayCallback@1.4 subscribers.
    static void onDisplayTopology(int32_t position, void* userdata);

    // Creates the initial "Openfde" window matching the desktop file, for
    // the primary display and for the external one when present
    void createInitialWindows();

    // Backend threads: window service, egl workers and x11 event loops
    int startThreads();

  private:
    // Backend resources of one composer display
    struct BackendDisplay {
        struct display* disp;
        std::map<std::string, struct window*>* windows;
    };
    BackendDisplay resolve(Hwc2Display& display);

    struct buffer* getX11Buffer(struct display* disp, buffer_handle_t handle,
                                const handle_ext& ext, hwc_rect_t fallbackFrame,
                                struct window* window);
    void createDri3XRenderPicture(struct display* disp, buffer_handle_t handle,
                                  struct window* window, struct buffer* buf,
                                  int pixel_stride);
    void* produceBGRA8888(struct display* disp, sp<android::GraphicBuffer> src_gb,
                          sp<android::GraphicBuffer> dst_gb);
    bool updateCursorSurface(struct display* disp, Hwc2Layer& layer,
                             std::map<std::string, struct window*>& windows);
    void eraseCursorLayerBuffer(struct display* disp, buffer_handle_t handle);
    void setCustomCursor(struct display* disp, Picture xpicture, int hot_x, int hot_y,
                         std::map<std::string, struct window*>& windows);
    int setBlackBackground(struct display* disp, struct window* win);
    int adjustWindowGeo(struct display* disp, hwc_rect_t frame, hwc_frect_t crop,
                        Transform transform, struct buffer* buf,
                        struct window* window, bool useSubsurface);
    void resizeX11Windows(struct display* disp,
                          std::map<std::string, struct window*>& windows,
                          int target_width, int target_height);
    void createInitialWindow(struct display* disp,
                             std::map<std::string, struct window*>& windows);

    static void* windowServiceThreadEntry(void* data);

    struct display* mDisplay;
    std::map<std::string, struct window*> mWindows;
    // External display, always present in the x11 backend
    struct display* mSecondaryDisplay = nullptr;
    // Pointer to the owning Hwc2Device, set in createExternalDisplays(). Used to
    // proactively close the Android external display when x11 can no longer host
    // it (unplugged or mirror mode).
    Hwc2Device* mDevice = nullptr;
    // Tracks the last known x11 support state so we only fire support-state
    // transitions (kSupported / kUnsupported) on change, not on every RandR event.
    bool mLastSupported = false;
    std::map<std::string, struct window*> mSecondaryWindows;
    bool mUseSubsurface;
    bool mMultiWindows;
    bool mIsNvidia;

    pthread_t mWindowServiceThread = 0;
    pthread_t mEglWorkerThread = 0;
    pthread_t mEglSecondaryWorkerThread = 0;
    pthread_t mEventThreadPrimary = 0;
    pthread_t mEventThreadSecondary = 0;
};

static xcb_cursor_t g_empty_cursor = XCB_NONE;
static Display *g_empty_cursor_dpy = nullptr;
static xcb_cursor_t ensure_empty_cursor(struct display *display) {
    if (!display || !display->xcbconnection || !display->xcbscreen)
        return XCB_NONE;
    if (g_empty_cursor != XCB_NONE && g_empty_cursor_dpy == display->x11display)
        return g_empty_cursor;

    xcb_connection_t *c = display->xcbconnection;
    xcb_window_t root = display->xcbscreen->root;

    xcb_pixmap_t src = xcb_generate_id(c);
    xcb_pixmap_t mask = xcb_generate_id(c);
    xcb_gcontext_t gc = xcb_generate_id(c);
    xcb_cursor_t cid = xcb_generate_id(c);

    xcb_create_pixmap(c, 1, src, root, 1, 1);
    xcb_create_pixmap(c, 1, mask, root, 1, 1);

    xcb_create_gc(c, gc, mask, 0, NULL);

    uint8_t zero = 0;
    xcb_put_image(c, XCB_IMAGE_FORMAT_XY_BITMAP, mask, gc, 1, 1, 0, 0, 0, 1, 1, &zero);
    xcb_put_image(c, XCB_IMAGE_FORMAT_XY_BITMAP, src, gc, 1, 1, 0, 0, 0, 1, 1, &zero);

    xcb_create_cursor(c, cid, src, mask, 0, 0, 0, 0, 0, 0, 0, 0);

    xcb_free_gc(c, gc);
    xcb_free_pixmap(c, src);
    xcb_free_pixmap(c, mask);
    xcb_flush(c);

    g_empty_cursor = cid;
    g_empty_cursor_dpy = display->x11display;
    ALOGI("empty cursor created via xcb: 0x%x (transparent 1x1)", cid);
    return cid;
}

static bool x11_hide_cursor(struct display *display, xcb_window_t win) {
    if (!display || !display->xcbconnection || !win)
        return false;
    xcb_cursor_t cur = ensure_empty_cursor(display);
    if (cur == XCB_NONE)
        return false;
    xcb_change_window_attributes(display->xcbconnection, win, XCB_CW_CURSOR, &cur);
    xcb_flush(display->xcbconnection);
    return true;
}

Cursor create_empty_cursor(Display *display, Window root) {
    // Create a 1x1 empty pixmap (transparent)
    Pixmap empty_pixmap = XCreatePixmap(display, root, 1, 1, 1);

    // Create an empty mask (for transparency)
    Pixmap mask_pixmap = XCreatePixmap(display, root, 1, 1, 1);

    // Create a graphics context
    XGCValues xgc;
    GC gc = XCreateGC(display, empty_pixmap, 0, &xgc);

    // Clear both pixmaps (fill them with "0", meaning transparency)
    XSetForeground(display, gc, 0);
    XFillRectangle(display, empty_pixmap, gc, 0, 0, 1, 1);
    XFillRectangle(display, mask_pixmap, gc, 0, 0, 1, 1);

    // Create an empty cursor with the transparent pixmap and mask
    XColor black;
    black.red = black.green = black.blue = 0;
    Cursor cursor = XCreatePixmapCursor(display, empty_pixmap, mask_pixmap, &black, &black, 0, 0);

    // Free resources
    XFreeGC(display, gc);
    XFreePixmap(display, empty_pixmap);
    XFreePixmap(display, mask_pixmap);

    return cursor;
}

void X11Backend::setCustomCursor(struct display* disp, Picture xpicture, int hot_x,
                                 int hot_y, std::map<std::string, struct window*>& windows) {
    ALOGD("x11_set_custom_cursor hot_x: %d, hot_y: %d", hot_x, hot_y);

    if (!disp)
       return;

    Cursor previous = disp->current_cursor;

    if(!xpicture){
        ALOGE("error xpicture is null");
        if (mIsNvidia) {
            std::scoped_lock lock(disp->windowsMutex);
            for (auto it = windows.begin(); it != windows.end(); it++) {
                if (it->second) {
                    x11_hide_cursor(disp, it->second->xcbwindow);
                }
             }
            disp->current_cursor = None1;
        } else {
            Cursor empty_cursor = create_empty_cursor(disp->x11display, disp->xcbscreen->root);
            disp->current_cursor = empty_cursor;
            std::scoped_lock lock(disp->windowsMutex);
            for (auto it = windows.begin(); it != windows.end(); it++) {
                if (it->second){
                    XDefineCursor(disp->x11display, it->second->xcbwindow, empty_cursor);
                }
            }
        }
        if (previous != None1)
            XFreeCursor(disp->x11display, previous);
        return;
    }

    // Create the cursor from the picture
    Cursor cursor = XRenderCreateCursor(disp->x11display, xpicture, hot_x, hot_y);
    if(cursor == None1){
        return;
    }
    disp->current_cursor = cursor;

    std::scoped_lock lock(disp->windowsMutex);
    for (auto it = windows.begin(); it != windows.end(); it++) {
        if (it->second){
            XDefineCursor(disp->x11display, it->second->xcbwindow, cursor);
        }
    }
    if (previous != None1 && previous != cursor) {
        XFreeCursor(disp->x11display, previous);
    }
}

void X11Backend::eraseCursorLayerBuffer(struct display* disp, buffer_handle_t handle) {
    auto it = disp->buffer_map.find(handle);
    if (it != disp->buffer_map.end()) {
        destroy_buffer(disp, it->second);
        disp->buffer_map.erase(it);
    }
}

static bool isCursorLayer(const std::string& layerName) {
    return layerName.length() >= 12 && layerName.substr(0, 12) == "[BBQ] Sprite";
}

bool X11Backend::updateCursorSurface(struct display* disp, Hwc2Layer& layer,
                                     std::map<std::string, struct window*>& windows) {
    const std::string& layerName = layer.getName();

    if (!isCursorLayer(layerName)) {
        return false;
    }

    // The cursor layer is not participating in SurfaceFlinger GPU compositing
    int64_t mouse_icon_addr = property_get_int64("fde.mouse_icon_addr", 0);
    if (disp->mouse_icon_addr == mouse_icon_addr && !mIsNvidia) {
        return true;
    }
    disp->mouse_icon_addr = mouse_icon_addr;
    if (mIsNvidia) {
        // Keep the existing NVIDIA cursor buffer refresh behavior.
        eraseCursorLayerBuffer(disp, layer.buffer());
    }

    struct buffer *buf = getX11Buffer(disp, layer.buffer(), layer.getHandleExt(),
                                      layer.displayFrame(), NULL);
    if (!buf) {
        ALOGE("Failed to get x11 buffer");
        return false;
    }
    int32_t icon_hotspot_x = property_get_int32("fde.mouse_icon_hotspot_x", 5);
    int32_t icon_hotspot_y = property_get_int32("fde.mouse_icon_hotspot_y", 5);
    setCustomCursor(disp, buf->xpicture, icon_hotspot_x, icon_hotspot_y, windows);
    return true;
}

Error X11Backend::validate(Hwc2Display& display) {
    const BackendDisplay backend = resolve(display);
    struct display* disp = backend.disp;
    std::map<std::string, struct window*>& windows = *backend.windows;

    if (display.geometryChanged() && mUseSubsurface) {
        disp->geo_changed = true;
    }

    bool foundCursorLayer = false;
    for (auto* layer : display.getLayersByZ()) {
        if (isCursorLayer(layer->getName())) {
            // The cursor layer never goes through SurfaceFlinger GPU
            // compositing; it is presented as the X11 cursor.
            display.requestCompositionChange(*layer, Composition::Device);
            foundCursorLayer |= updateCursorSurface(disp, *layer, windows);
            continue;
        }

        Composition desired = mUseSubsurface ? Composition::Device : Composition::Client;
        if (display.colorTransformForced()) {
            desired = Composition::Client;
        }
        display.requestCompositionChange(*layer, desired);
    }

    if (!foundCursorLayer && disp->mouse_icon_addr != -1) {
        setCustomCursor(disp, 0, 0, 0, windows);
        disp->mouse_icon_addr = -1;
        ALOGI("x11 cursor hidden");
    }

    return Error::None;
}

int X11Backend::setBlackBackground(struct display* disp, struct window* win){
	if (win->rects.size() <= 1) {
		return 0;
	}
	int min_x = INT_MAX, min_y = INT_MAX , cropx = 0, cropy = 0;
	int max_right = INT_MIN, max_bottom = INT_MIN;
	// Calculate bounding box from all rectangles
	for (size_t i = 0; i < win->rects.size(); i++) {
		const auto& rect = win->rects[i];
		const auto& crop = win->crops[i];
		min_x = std::min(min_x, (int)rect.x);
		if (min_x == rect.x){
			cropx = crop.left;
		}
		min_y = std::min(min_y, (int)rect.y);
		if (min_y == rect.y) {
			cropy = crop.top;
		}
		max_right = std::max(max_right, (int)(rect.x + rect.width));
		max_bottom = std::max(max_bottom, (int)(rect.y + rect.height));
	}

	// Get outer frame dimensions
	int frame_x = min_x;
	int frame_y = min_y;
	int border = 10;
	int borderAndRadius = 14;
	int src_x = fmax(0, cropx);
	int src_y = fmax(0, cropy);
	int frame_width = max_right - min_x;
	int frame_height = max_bottom - min_y;
	if (frame_width < disp->width) {
		frame_x += (border - src_x);
	}
	frame_y += borderAndRadius;
	if (frame_width + frame_x >= disp->width + border) {
		frame_width -= (border - src_x);
	}else {
		frame_width -=(border + border - src_x);
	}
	frame_height -= 2* borderAndRadius;
	if ( src_x <= border ) {
		src_x = 0;
	}
	XRenderColor frame_color = {0, 0, 0, 0xFFFF}; // black

	// Create a temporary picture to store current backxpicture content
	Pixmap tempPixmap = XCreatePixmap(disp->x11display, win->xcbwindow, disp->width,disp->height, 32);
	Picture temp_picture = XRenderCreatePicture(disp->x11display, tempPixmap, disp->argb_format, 0, NULL);
	// Copy current backxpicture to temporary picture
	XRenderComposite(disp->x11display, PictOpSrc, win->backxpicture, None1, temp_picture,
		    0, 0, 0, 0, 0, 0, disp->width, disp->height);
	Picture solid_picture = XRenderCreateSolidFill(disp->x11display, &frame_color);
	XRenderComposite(disp->x11display, PictOpSrc, solid_picture, None1, win->backxpicture,
		    src_x, src_y, 0, 0, frame_x, frame_y, frame_width , frame_height);
	XRenderFreePicture(disp->x11display, solid_picture);
	// Blend the temporary picture back onto backxpicture with PictOpOver
	XRenderComposite(disp->x11display, PictOpOver, temp_picture, None1, win->backxpicture,
		    0, 0, 0, 0, 0, 0, disp->width, disp->height);
	XFreePixmap(disp->x11display, tempPixmap);
	// Clean up temporary picture
	XRenderFreePicture(disp->x11display, temp_picture);
	return 0;
}

static void update_shm_buffer(struct display* display, struct buffer *buffer)
{
    // Slower but always correct
    if (display->gtype != GRALLOC_DEFAULT) {
        display->egl_work_queue.push_back(std::bind(egl_render_to_pixels, display, buffer));
        sem_post(&display->egl_go);
        sem_wait(&display->egl_done);
        return;
    }

    // Fast path for when the buffer is guaranteed to be linear and 4bpp
    void *data;
    int shm_stride, src_stride;
    android::Rect bounds(buffer->width, buffer->height);
    if (android::GraphicBufferMapper::get().lock(buffer->handle, GRALLOC_USAGE_SW_READ_OFTEN, bounds, &data) == 0) {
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

static int update_shm_pixmap(struct display * display, struct buffer *buffer, struct window *window) {
	int width = buffer->width;
	int height = buffer->height;
	update_shm_buffer(display,buffer);
	if (window != NULL){
		xcb_put_image(display->xcbconnection, XCB_IMAGE_FORMAT_Z_PIXMAP,
		    buffer->xcbpixmap, window->xcbgc, width, height, 0, 0, 0, 32,
		    width * height * 4, (uint8_t*)buffer->shm_data);
	}else{
		xcb_gcontext_t gc = xcb_generate_id(display->xcbconnection);
		xcb_create_gc(display->xcbconnection, gc, buffer->xcbpixmap, 0, NULL);
		xcb_put_image(display->xcbconnection, XCB_IMAGE_FORMAT_Z_PIXMAP,
		    buffer->xcbpixmap, gc, width, height, 0, 0, 0, 32,
		    width * height * 4, (uint8_t*)buffer->shm_data);
		xcb_free_gc(display->xcbconnection, gc);
	}
	return 0;
}

void* X11Backend::produceBGRA8888(struct display* disp,
                                  sp<android::GraphicBuffer> src_gb,
                                  sp<android::GraphicBuffer> dst_gb) {
    disp->egl_work_queue.push_back(std::bind(egl_convert_buffer_to_BGRA_8888, disp, src_gb,dst_gb));
	sem_post(&disp->egl_go);
	sem_wait(&disp->egl_done);
	return (void *)dst_gb->getNativeBuffer()->handle;
}

#define __gbm_fourcc_code(a,b,c,d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | \
			      ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define GBM_FORMAT_ARGB8888	__gbm_fourcc_code('A', 'R', '2', '4') /* [31:0] A:R:G:B 8:8:8:8 little endian */
#define GBM_FORMAT_ABGR8888	__gbm_fourcc_code('A', 'B', '2', '4') /* [31:0] A:B:G:R 8:8:8:8 little endian */
#define GBM_FORMAT_XRGB8888	__gbm_fourcc_code('X', 'R', '2', '4') /* [31:0] x:R:G:B 8:8:8:8 little endian */
#define GBM_FORMAT_XBGR8888	__gbm_fourcc_code('X', 'B', '2', '4') /* [31:0] x:B:G:R 8:8:8:8 little endian */
#define GBM_FORMAT_RGB565      __gbm_fourcc_code('R', 'G', '1', '6') /* [15:0] R:G:B 5:6:5 little endian */
#define GBM_FORMAT_RGB888      __gbm_fourcc_code('R', 'G', '2', '4') /* [23:0] R:G:B little endian */
#define GBM_FORMAT_BGR888      __gbm_fourcc_code('B', 'G', '2', '4') /* [23:0] B:G:R little endian */

#define DRI3_MAX_X_MODIFIERS 32
static uint64_t s_dri3_x_modifiers[DRI3_MAX_X_MODIFIERS];
static int s_dri3_x_modifier_count = 0;

/*
 * NVIDIA 送显后端（x11-hybris）辅助函数。
 *
 * 与 hwcomposer.cpp 里既有的 DRI3+modifier 路径一样，NVIDIA 平台的 buffer
 * handle 使用 gralloc_handle_t 布局；这里取 dma-buf fd 和 modifier 给
 * eglCreateImageKHR 做零拷贝导入。
 */
static void hybris_dma_from_handle(buffer_handle_t handle, int* dmabuf_fd,
                                   uint64_t* modifier)
{
    const struct gralloc_handle_t* h = (const struct gralloc_handle_t*)handle;
    *dmabuf_fd = h->prime_fd;
    *modifier = h->modifier;
}

/* 把一层 HWC2 layer 的元数据填进 buffer，供 x11-hybris 纹理缓存使用。 */
static void buffer_info_from_handle(struct display* disp, buffer_handle_t handle,
                                    const handle_ext& ext, struct buffer* buf)
{
    const struct gralloc_handle_t* h = (const struct gralloc_handle_t*)handle;
    buf->handle = handle;
    buf->width = (disp->gtype == GRALLOC_GBM && h->width) ? (int)h->width : (int)ext.width;
    buf->height = (disp->gtype == GRALLOC_GBM && h->height) ? (int)h->height : (int)ext.height;
    uint32_t stride_bytes = (disp->gtype == GRALLOC_GBM && h->stride) ? h->stride : ext.stride;
    buf->pixel_stride = stride_bytes > 0 ? stride_bytes / 4 : (unsigned long)buf->width;
    buf->format = (disp->gtype == GRALLOC_GBM && h->format) ? (int)h->format : (int)ext.format;
    buf->hal_format = (uint32_t)buf->format;
    buf->xpicture = 0;
    buf->xcbpixmap = 0;
    buf->isShm = false;
}

/*
 * dma-buf 的稳定标识，用作纹理缓存 key（x11-hybris 中是 16 项 LRU）。
 * 不能用 gralloc handle 指针（释放后地址会被复用），也不能用 fd（每帧 dup
 * 号码不同）；dma-buf 是 anon inode，只要缓存还持有引用，inode 就不会复用。
 */
static uint64_t dmabuf_id_from_fd(int fd)
{
    if (fd < 0)
        return 0;
    struct stat st;
    if (fstat(fd, &st) != 0)
        return 0;
    return (uint64_t)st.st_ino ^ (((uint64_t)st.st_dev) << 56);
}

/* 把一层 HWC2 layer 翻译成送显描述（源裁剪 + 目标矩形 + 变换）。 */
static void fill_present_layer(struct display* disp, hwc_rect_t frame, hwc_frect_t crop,
                               Transform transform, const struct buffer* buf,
                               struct x11_hybris_layer* out, bool use_subsurface)
{
    out->buf_w = buf->width;
    out->buf_h = buf->height;
    out->stride_px = buf->pixel_stride > 0 ? (int)buf->pixel_stride : buf->width;
    out->hal_format = buf->hal_format ? buf->hal_format : buf->format;
    out->transform = static_cast<uint32_t>(transform);

    /* RGBX / RGB 没有有效 alpha，片元直接输出 alpha=1，避免桌面透出来。 */
    switch (out->hal_format) {
        case HAL_PIXEL_FORMAT_RGBX_8888:
        case HAL_PIXEL_FORMAT_RGB_888:
        case HAL_PIXEL_FORMAT_RGB_565:
            out->opaque = true;
            break;
        default:
            out->opaque = false;
            break;
    }

    /* dma-buf 三项由调用方补（这里拿不到 handle 的 allocator 细节）。 */
    out->dmabuf_fd = -1;
    out->modifier = 0;
    out->buffer_id = 0;

    hwc_rect_t sourceCrop = {
        .left = (int)lroundf(crop.left),
        .top = (int)lroundf(crop.top),
        .right = (int)lroundf(crop.right),
        .bottom = (int)lroundf(crop.bottom),
    };
    if (static_cast<int>(transform) & HWC_TRANSFORM_ROT_90) {
        sourceCrop.left = (int)lroundf(crop.top);
        sourceCrop.top = (int)lroundf(crop.left);
        sourceCrop.right = (int)lroundf(crop.bottom);
        sourceCrop.bottom = (int)lroundf(crop.right);
    }

    int sx = sourceCrop.left;
    int sy = sourceCrop.top;
    int sw = sourceCrop.right - sourceCrop.left;
    int sh = sourceCrop.bottom - sourceCrop.top;
    if (sw <= 0 || sh <= 0) {
        sx = 0;
        sy = 0;
        sw = frame.right - frame.left;
        sh = frame.bottom - frame.top;
    }
    if (sx < 0) { sw += sx; sx = 0; }
    if (sy < 0) { sh += sy; sy = 0; }
    if (buf->width > 0 && sx + sw > buf->width)
        sw = buf->width - sx;
    if (buf->height > 0 && sy + sh > buf->height)
        sh = buf->height - sy;
    if (sw <= 0 || sh <= 0) {
        sx = 0;
        sy = 0;
        sw = buf->width;
        sh = buf->height;
    }
    out->src_x = sx;
    out->src_y = sy;
    out->src_w = sw;
    out->src_h = sh;

    if (use_subsurface) {
        out->dst_x = (int)floor(frame.left * disp->aosp_to_x11_scale_x);
        out->dst_y = (int)floor(frame.top * disp->aosp_to_x11_scale_y);
        out->dst_w = (int)fmax(1, ceil((frame.right - frame.left) * disp->aosp_to_x11_scale_x));
        out->dst_h = (int)fmax(1, ceil((frame.bottom - frame.top) * disp->aosp_to_x11_scale_y));
    } else {
        /* 非 subsurface 模式只有 client target，铺满整个窗口。 */
        out->dst_x = 0;
        out->dst_y = 0;
        out->dst_w = disp->virtual_width > 0
                ? disp->virtual_width : disp->width;
        out->dst_h = disp->virtual_height > 0
                ? disp->virtual_height : disp->height;
    }
}

/* 输入形状记账：等价 adjustWindowGeo 的尾部逻辑，但不碰任何 XRender picture。 */
static void record_present_geometry(struct window* window, const struct x11_hybris_layer* gl)
{
    if (window->lastLayer == 0) {
        window->rects.clear();
        window->crops.clear();
    }
    xcb_rectangle_t rect = {(int16_t)gl->dst_x, (int16_t)gl->dst_y,
                            (uint16_t)gl->dst_w, (uint16_t)gl->dst_h};
    window->rects.push_back(rect);

    hwc_rect_t crop;
    crop.left = gl->src_x;
    crop.top = gl->src_y;
    crop.right = gl->src_x + gl->src_w;
    crop.bottom = gl->src_y + gl->src_h;
    window->crops.push_back(crop);
}

static int dri3QueryXModifiers(struct display *display) {
    if (!display || !display->xcbconnection || !display->xcbscreen) {
        ALOGE("dri3Probe: X connection not ready, cannot query modifiers");
        return 0;
    }
    if (xcb_connection_has_error(display->xcbconnection)) {
        ALOGE("dri3Probe: XCB connection has error, skip modifier query");
        return 0;
    }

    xcb_connection_t *conn = display->xcbconnection;
    xcb_generic_error_t *mod_err = NULL;
    xcb_dri3_get_supported_modifiers_reply_t *mod_reply =
        xcb_dri3_get_supported_modifiers_reply(conn,
            xcb_dri3_get_supported_modifiers(conn, display->xcbscreen->root, 32, 32),
            &mod_err);
    if (!mod_reply) {
        ALOGE("dri3Probe: GetSupportedModifiers failed err=%d",
              mod_err ? mod_err->error_code : -1);
        free(mod_err);
        return 0;
    }
    free(mod_err);

    const uint64_t *scr_mods =
        xcb_dri3_get_supported_modifiers_screen_modifiers(mod_reply);
    s_dri3_x_modifier_count =
        xcb_dri3_get_supported_modifiers_screen_modifiers_length(mod_reply);

    for (int i = 0; i < s_dri3_x_modifier_count; i++) {
        ALOGI("dri3Probe: screen_modifiers[%d]=0x%llx", i,
              (unsigned long long)scr_mods[i]);
        if (i < DRI3_MAX_X_MODIFIERS)
            s_dri3_x_modifiers[i] = scr_mods[i];
    }

    ALOGI("dri3Probe: listed %d screen modifiers", s_dri3_x_modifier_count);
    free(mod_reply);
    return s_dri3_x_modifier_count;
}

static void dri3PublishModifiersToGralloc(struct display *display) {
    const int count = dri3QueryXModifiers(display);
    if (count <= 0) {
        ALOGW("dri3Publish: no X-declared modifiers, nothing to publish");
        return;
    }

    static const uint32_t kFormats[] = {
        GBM_FORMAT_ARGB8888,
        GBM_FORMAT_ABGR8888,
        GBM_FORMAT_XRGB8888,
        GBM_FORMAT_XBGR8888,
        GBM_FORMAT_RGB888,
        GBM_FORMAT_BGR888,
        GBM_FORMAT_RGB565,
    };
    const int nformats = (int)(sizeof(kFormats) / sizeof(kFormats[0]));

    for (int f = 0; f < nformats; ++f) {
        const unsigned int fourcc = (unsigned int)kFormats[f];
        for (int i = 0; i < count; ++i) {
            char name[128], value[64];
            snprintf(name, sizeof(name), "openfde.modifiers.%x.%d", fourcc, i);
            snprintf(value, sizeof(value), "%llx",
                     (unsigned long long)s_dri3_x_modifiers[i]);
            if (property_set(name, value) != 0)
                ALOGW("dri3Publish: property_set(%s) failed", name);
        }
    }
}

void X11Backend::createDri3XRenderPicture(struct display* disp, buffer_handle_t handle,
                                          struct window *window, struct buffer *buf,
                                          int pixel_stride) {
	int width,height, stride, format, prime_fd, size;
	int usage = GRALLOC_USAGE_HW_TEXTURE;
	buffer_handle_t import_handle = handle;
    if (disp->gtype == GRALLOC_GBM) {
        struct gralloc_handle_t *drm_handle = (struct gralloc_handle_t *)handle;
        width = drm_handle->width;
        height = drm_handle->height;
        stride = drm_handle->stride;
        format = drm_handle->format;
        usage = drm_handle->usage;
        prime_fd = drm_handle->prime_fd;
    }else if (disp->gtype == GRALLOC_FTG340) {
        const gc_private_handle_t *gc_handle = (const gc_private_handle_t *)handle;
        width = gc_handle->width;
        height = gc_handle->height;
        stride = gc_handle->stride;
        format = gc_handle->format;
        prime_fd = gc_handle->prime_fd;
    }else if (disp->gtype == GRALLOC_X100) {
        const X100_native_handle_t *x100_handle = (const X100_native_handle_t *)handle;
        width = x100_handle->iWidth;
        height = x100_handle->iHeight;
        stride = pixel_stride * 4;
        format = x100_handle->iFormat;
        prime_fd = x100_handle->fd[0];
    }else {
	const struct cros_gralloc_handle *cros_handle = (const struct cros_gralloc_handle *)handle;
        width = cros_handle->width;
        height = cros_handle->height;
        stride = cros_handle->strides[0];
        format = cros_handle->droid_format;
        prime_fd = cros_handle->fds[0];
    }

	size = stride * height * 4;
    // Create destination GraphicBuffer for store HAL_PIXEL_FORMAT_BGRA_8888
    sp<android::GraphicBuffer> dst_gb = new android::GraphicBuffer(
       width, height, HAL_PIXEL_FORMAT_BGRA_8888,
       GRALLOC_USAGE_HW_TEXTURE | GRALLOC_USAGE_HW_RENDER);
    if (dst_gb->initCheck() != android::NO_ERROR) {
	ALOGE("Failed to create destination GraphicBuffer");
	return ;
    }
    if (format != HAL_PIXEL_FORMAT_BGRA_8888) {
	    sp<android::GraphicBuffer> gb_for_stride = new android::GraphicBuffer(width, height,
		format, 1, GRALLOC_USAGE_HW_COMPOSER |
		GRALLOC_USAGE_HW_TEXTURE, std::string("gb_for_stride") + std::to_string(getpid()));
	    if (gb_for_stride->initCheck() != android::NO_ERROR) {
		ALOGE("Failed to create gb_for_stride");
		return;
	    }

	    int stride_for_src_gb;
	    switch (format) {
		case HAL_PIXEL_FORMAT_RGBA_8888:
		case HAL_PIXEL_FORMAT_RGBX_8888:
		case HAL_PIXEL_FORMAT_BGRA_8888:
		    stride_for_src_gb = gb_for_stride->getStride() * 4;
		    break;
		case HAL_PIXEL_FORMAT_RGB_888:
		    stride_for_src_gb = gb_for_stride->getStride() * 3;
		    break;
		case HAL_PIXEL_FORMAT_RGB_565:
		    stride_for_src_gb = gb_for_stride->getStride() * 2;
		    break;
		default: //other formats need to test!!!
		    stride_for_src_gb = gb_for_stride->getStride();
	    }

	    // Create source GraphicBuffer from existing handle
	    sp<android::GraphicBuffer> src_gb = new android::GraphicBuffer(
		(native_handle_t*)handle, android::GraphicBuffer::WRAP_HANDLE,
		width, height, format, 1, uint64_t(usage), stride_for_src_gb);
	    if (src_gb->initCheck() != android::NO_ERROR) {
		ALOGE("Failed to create source GraphicBuffer from handle");
		return ;
	    }
            if (!produceBGRA8888(disp, src_gb, dst_gb)) {
                ALOGE("produce_BGRA_8888 failed");
                return ;
            }
		const native_handle_t* native_handle = dst_gb->getNativeBuffer()->handle;
		import_handle = native_handle;
		struct gralloc_handle_t * drm_handle = (struct gralloc_handle_t*)native_handle;
		prime_fd = drm_handle->prime_fd;
		size = dst_gb->getStride() * height * 4;
		stride = dst_gb->getStride() * 4 ;
    }
    if (window != NULL ) {
        xcb_window_t xcbwindow = window->xcbwindow;
        int x11_fd = dup(prime_fd);
        if (x11_fd >= 0) {
            fcntl(x11_fd, F_SETFD, FD_CLOEXEC);
        }else {
            ALOGE("dup fd failed");
            return ;
        }

        buf->xcbpixmap = xcb_generate_id(disp->xcbconnection);
        XRenderPictureAttributes pa;
        pa.repeat = False;
        xcb_generic_error_t *pixmap_error = NULL;
        if (mIsNvidia) {
            int32_t fds[1] = { (int32_t) x11_fd };
            xcb_void_cookie_t pixmap_cookie = xcb_dri3_pixmap_from_buffers_checked(disp->xcbconnection,
                buf->xcbpixmap, xcbwindow, 1, width, height, stride,
                0, 0, 0, 0, 0, 0, 0, 32, 32, ((const struct gralloc_handle_t *)import_handle)->modifier, fds);
            pixmap_error = xcb_request_check(disp->xcbconnection, pixmap_cookie);
        } else {
	        xcb_void_cookie_t pixmap_cookie = xcb_dri3_pixmap_from_buffer(disp->xcbconnection,
	            buf->xcbpixmap, xcbwindow, size, width, height, stride, 32, 32, x11_fd);
	        pixmap_error = xcb_request_check(disp->xcbconnection, pixmap_cookie);
        }
        if (pixmap_error) {
           ALOGE("XCB error in %s: %d, %dx%d",
                 mIsNvidia ? "xcb_dri3_pixmap_from_buffers_checked"
                                        : "xcb_dri3_pixmap_from_buffer",
                 pixmap_error->error_code, width, height);
           free(pixmap_error);
           return ;
        }
        buf->xpicture = XRenderCreatePicture(disp->x11display, buf->xcbpixmap,disp->argb_format, CPRepeat, &pa);
    }else{
        int x11_fd = dup(prime_fd);
        if (x11_fd >= 0) {
            fcntl(x11_fd, F_SETFD, FD_CLOEXEC);
        }else {
            ALOGE("dup fd failed");
            return ;
        }

        buf->xcbpixmap = xcb_generate_id(disp->xcbconnection);
        XRenderPictureAttributes pa;
        pa.repeat = False;
        xcb_generic_error_t *pixmap_error = NULL;
        if (mIsNvidia) {
            int32_t fds[1] = { (int32_t) x11_fd };
            xcb_void_cookie_t pixmap_cookie = xcb_dri3_pixmap_from_buffers_checked(disp->xcbconnection,
                buf->xcbpixmap, disp->xcbscreen->root, 1, width, height, stride,
                0, 0, 0, 0, 0, 0, 0, 32, 32, ((const struct gralloc_handle_t *)import_handle)->modifier, fds);
            pixmap_error = xcb_request_check(disp->xcbconnection, pixmap_cookie);
        } else {
	        xcb_void_cookie_t pixmap_cookie = xcb_dri3_pixmap_from_buffer(disp->xcbconnection,
	            buf->xcbpixmap, disp->xcbscreen->root, size, width, height, stride, 32, 32, x11_fd);
	        pixmap_error = xcb_request_check(disp->xcbconnection, pixmap_cookie);
        }
        if (pixmap_error) {
           ALOGE("No win XCB error in %s: %d",
                 mIsNvidia ? "xcb_dri3_pixmap_from_buffers_checked"
                                        : "xcb_dri3_pixmap_from_buffer",
                 pixmap_error->error_code);
           free(pixmap_error);
           return ;
        }
        buf->xpicture = XRenderCreatePicture(disp->x11display, buf->xcbpixmap,disp->argb_format, CPRepeat, &pa);
    }
}

struct buffer *X11Backend::getX11Buffer(struct display* disp, buffer_handle_t handle,
                                         const handle_ext& ext, hwc_rect_t fallbackFrame,
                                         struct window *window)
{
    uint32_t pixel_stride = ext.stride;
    uint32_t width = ext.width;
    uint32_t height = ext.height;

    if (!width)
        width = fallbackFrame.right - fallbackFrame.left;
    if (!height)
        height = fallbackFrame.bottom - fallbackFrame.top;

    auto it = disp->buffer_map.find(handle);
    if (it != disp->buffer_map.end()) {
        if (it->second->isShm) {
            if (width != (uint32_t)it->second->width || height != (uint32_t)it->second->height) {
                destroy_buffer(disp, it->second);
                disp->buffer_map.erase(it);
            } else {
                update_shm_pixmap(disp, it->second, window);
                return it->second;
            }
        } else {
            return it->second;
	}
    }

    /*
     * NVIDIA 走进程内 EGL + dma-buf 导入的送显路径：不需要 DRI3 pixmap /
     * XRender picture，只记录 buffer 元数据，真正上屏在 present() 末尾的
     * x11_hybris_flush() 中完成。光标层（window == NULL）仍走原来的
     * shm + XRender 路径，由 updateCursorSurface() 设置到 X 光标。
     */
    if (mIsNvidia) {
        if (window != NULL && x11_hybris_get_ready(disp)) {
            struct buffer* buf = new struct buffer();
            buffer_info_from_handle(disp, handle, ext, buf);
            disp->buffer_map[handle] = buf;
            return buf;
        }
    }

    struct buffer *buf;

    buf = new struct buffer();
    buf->xcbpixmap = 0;
    buf->xpicture = 0;

    if (disp->gtype == GRALLOC_GBM) {
        struct gralloc_handle_t *drm_handle = (struct gralloc_handle_t *)handle;
        buf->width=drm_handle->width;
        buf->height=drm_handle->height;
        buf->pixel_stride = pixel_stride;
        createDri3XRenderPicture(disp, handle, window, buf, pixel_stride);
        if (!buf->xpicture) {
            delete buf;
            return NULL;
        }
    } else if (disp->gtype == GRALLOC_CROS) {
        const struct cros_gralloc_handle *cros_handle = (const struct cros_gralloc_handle *)handle;
        buf->width=cros_handle->width;
        buf->height=cros_handle->height;
        createDri3XRenderPicture(disp, handle, window, buf, pixel_stride);
        if (!buf->xpicture) {
            delete buf;
            return NULL;
        }
    } else if (disp->gtype == GRALLOC_X100) {
        const X100_native_handle_t *x100_handle = (const X100_native_handle_t *)handle;
        buf->width=x100_handle->iWidth;
        buf->height=x100_handle->iHeight;
        createDri3XRenderPicture(disp, handle, window, buf, pixel_stride);
        if (! buf->xpicture) {
            delete buf;
            return NULL;
        }
    } else if (disp->gtype == GRALLOC_FTG340) {
        const gc_private_handle_t *gc_handle = (const gc_private_handle_t *)handle;
	    buf->width=gc_handle->width;
	    buf->height=gc_handle->height;
        createDri3XRenderPicture(disp, handle, window, buf, pixel_stride);
        if (!buf->xpicture) {
            delete buf;
            return NULL;
        }
    } else {
        ALOGE("unsupport gralloc type %d", disp->gtype);
        delete buf;
        return NULL;
    }

    disp->buffer_map[handle] = buf;
    return buf;
}

int X11Backend::adjustWindowGeo(struct display* disp, hwc_rect_t frame, hwc_frect_t crop,
                                Transform transform, struct buffer *buf,
                                struct window *window, bool useSubsurface){
    if (!useSubsurface)
        return  0;
    hwc_rect_t sourceCrop = {
        .left = (int)lroundf(crop.left),
        .top = (int)lroundf(crop.top),
        .right = (int)lroundf(crop.right),
        .bottom = (int)lroundf(crop.bottom),
    };

    if (static_cast<int>(transform) & HWC_TRANSFORM_ROT_90) {
        sourceCrop.left = (int)lroundf(crop.top);
        sourceCrop.top = (int)lroundf(crop.left);
        sourceCrop.right = (int)lroundf(crop.bottom);
        sourceCrop.bottom = (int)lroundf(crop.right);
    }
    xcb_configure_window_value_list_t values;
    values.x = floor(frame.left / disp->scale);
    values.y = floor(frame.top / disp->scale);
    // Calculate source crop dimensions
    int src_x = fmax(0, sourceCrop.left);
    int src_y = fmax(0, sourceCrop.top);
    int src_width = fmax(1, sourceCrop.right - sourceCrop.left);
    int src_height = fmax(1, sourceCrop.bottom - sourceCrop.top);

    // Calculate destination dimensions (scaled)
    int dst_width = fmax(1, ceil((frame.right - frame.left) / disp->scale));
    int dst_height = fmax(1, ceil((frame.bottom - frame.top) / disp->scale));


     // Check if scaling is needed
    if (src_width != dst_width || src_height != dst_height) {
        // Set scale transform for the picture
        XTransform scale_transform;
        scale_transform.matrix[0][0] = XDoubleToFixed((double)src_width / dst_width);
        scale_transform.matrix[0][1] = XDoubleToFixed(0.0);
        scale_transform.matrix[0][2] = XDoubleToFixed(0.0);
        scale_transform.matrix[1][0] = XDoubleToFixed(0.0);
        scale_transform.matrix[1][1] = XDoubleToFixed((double)src_height / dst_height);
        scale_transform.matrix[1][2] = XDoubleToFixed(0.0);
        scale_transform.matrix[2][0] = XDoubleToFixed(0.0);
        scale_transform.matrix[2][1] = XDoubleToFixed(0.0);
        scale_transform.matrix[2][2] = XDoubleToFixed(1.0);
        XRenderSetPictureTransform(disp->x11display, buf->xpicture, &scale_transform);
        x11_set_scale_filter(disp->x11display, buf->xpicture,
                             (double)src_width / dst_width, (double)src_height / dst_height);
    }else {
        // Reset to identity transform when no scaling is needed
        XTransform identity_transform;
        identity_transform.matrix[0][0] = XDoubleToFixed(1.0);
        identity_transform.matrix[0][1] = XDoubleToFixed(0.0);
        identity_transform.matrix[0][2] = XDoubleToFixed(0.0);
        identity_transform.matrix[1][0] = XDoubleToFixed(0.0);
        identity_transform.matrix[1][1] = XDoubleToFixed(1.0);
        identity_transform.matrix[1][2] = XDoubleToFixed(0.0);
        identity_transform.matrix[2][0] = XDoubleToFixed(0.0);
        identity_transform.matrix[2][1] = XDoubleToFixed(0.0);
        identity_transform.matrix[2][2] = XDoubleToFixed(1.0);
        XRenderSetPictureTransform(disp->x11display, buf->xpicture, &identity_transform);
    }

    if (useSubsurface) {
	if (window->lastLayer == 0) {
		window->rects.clear();
		window->crops.clear();
	}
        xcb_rectangle_t rect;
        rect = {static_cast<int16_t>(values.x), static_cast<int16_t>(values.y), static_cast<uint16_t>(dst_width),static_cast<uint16_t>(dst_height)};
        window->rects.push_back(rect);
        window->crops.push_back(sourceCrop);
    }

    XRenderComposite(disp->x11display, PictOpOver, buf->xpicture, None1, window->backxpicture,
                  src_x, src_y, 0, 0, values.x, values.y, dst_width, dst_height);

    return 0;
}

Error X11Backend::present(Hwc2Display& display) {
    char property[PROPERTY_VALUE_MAX];

    const BackendDisplay backend = resolve(display);
    struct display* disp = backend.disp;
    std::map<std::string, struct window*>& windows = *backend.windows;

    if (disp->geo_changed) {
        for (auto it = disp->buffer_map.begin(); it != disp->buffer_map.end(); it++) {
            if (it->second) {
                destroy_buffer(disp, it->second);
            }
        }
        disp->buffer_map.clear();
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
     * render each layers in X11 windows.
     * In prop "openfde.active_apps" we choose what to be shown in window
     * and here if HWC is in single mode we show the screen only if any task are in screen
     * and in multi windows mode we group layers with same task ID in a X11 window.
     * And in prop "openfde.blacklist_apps" we select apps to not show in display.
     *
     * "openfde.active_apps" prop can be:
     * "none": No windows
     * "Openfde": Shows android screen in a single window
     * "AppID": Shows apps in related windows as explained above
     */
    // The external display tracks its own set of active apps
    property_get(disp->display_type == HWC_DISPLAY_EXTERNAL ? "openfde1.active_apps"
                                                           : "openfde.active_apps",
                 property, "none");
    std::string active_apps = std::string(property);
    std::string blacklist_apps = std::string("com.android.launcher3");
    property_get("openfde.blacklist_apps", property, "");
    if (strlen(property) > 0 && strncmp(property, "com.android.launcher3", strlen("com.android.launcher3")) != 0) {
        blacklist_apps = blacklist_apps + ":" + std::string(property);
    }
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

    // Debounced: only after the X11 size has been stable for 500ms.
    int64_t pending = disp->target_request_ms.load();
    if (pending && disp->display_type == HWC_DISPLAY_PRIMARY &&
        property_get_bool("persist.openfde.auto_resolution", 1)) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        int64_t now = ts.tv_sec * 1000LL + ts.tv_nsec / 1000000 + 1;
        if (now - pending >= 500 &&
            disp->target_request_ms.compare_exchange_strong(pending, 0)) {
            int tw, th;
            if (screen_config_pick_nearest(disp->virtual_width, disp->virtual_height, &tw, &th) &&
                (tw != disp->width || th != disp->height)) {
                ALOGI("auto resolution: virtual %dx%d -> request AOSP %dx%d",
                      disp->virtual_width, disp->virtual_height, tw, th);
                if (mDevice)
                    mDevice->notifyDisplayModeRequest(tw, th, disp->refresh > 0 ? disp->refresh / 1000.0f : 60.0f);
            }
        }
    }

    std::scoped_lock lock(disp->windowsMutex);
    if (disp->window_scale_dirty.exchange(false)) {
        for (auto& w : windows) {
            if (w.second && w.second->backxpicture)
                x11_apply_window_scale(disp, w.second);
        }
    }
    if (active_apps == "none") {
        // Clear all open windows
        for (auto it = windows.begin(); it != windows.end(); it++) {
            if (it->second)
                destroy_window(it->second, mIsNvidia);
        }
        windows.clear();

        property_set("openfde.open_windows", "0");
        return Error::None;
    } else if (active_apps == "Openfde") {
        // Clear all open windows if there's any and just keep "Openfde"
        if (windows.find(active_apps) == windows.end() || !windows[active_apps]->isActive) {
            for (auto it = windows.begin(); it != windows.end(); it++) {
                if (it->second) {
                    destroy_window(it->second, mIsNvidia);
                }
            }
            windows.clear();
        } else {
            windows[active_apps]->lastLayer = 0;
            windows[active_apps]->last_layer_buffer = nullptr;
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
                        if (windows.find(single_layer_tid) != windows.end()) {
                            windows[single_layer_tid]->lastLayer = 0;
                            windows[single_layer_tid]->last_layer_buffer = nullptr;
                        }
                    }
                }
            }
        }
        // Nothing to show on screen, so clear all open windows
        if (!showWindow) {
            for (auto it = windows.begin(); it != windows.end(); it++) {
                if (it->second)
                    destroy_window(it->second, mIsNvidia);
            }
            windows.clear();

            property_set("openfde.open_windows", "0");
            return Error::None;
        }
        bool shouldCloseLeftover = true;
        for (auto it = windows.cbegin(); it != windows.cend();) {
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
                        destroy_window(it->second, mIsNvidia);
                        windows.erase(it++);
                        shouldCloseLeftover = true;
                        std::string windows_size_str = std::to_string(windows.size());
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
        for (auto it = windows.cbegin(); it != windows.cend();) {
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
                    destroy_window(it->second, mIsNvidia);
                windows.erase(it++);
                std::string windows_size_str = std::to_string(windows.size());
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
        struct window *window = NULL;

        if (active_apps == "Openfde") {
            // Show everything in a single window
            if (windows.find(active_apps) == windows.end()) {
                windows[active_apps] = create_window(disp, mUseSubsurface, active_apps, "0",
                                                     {0, 0, 0, 255}, mIsNvidia);
                std::string windows_size_str = std::to_string(windows.size());
                property_set("openfde.open_windows", windows_size_str.c_str());
            }
            window = windows[active_apps];
        } else if (!mMultiWindows) {
            if (single_layer_tid.length()) {
                if (windows.find(single_layer_tid) == windows.end()) {
                    windows[single_layer_tid] = create_window(disp, mUseSubsurface, single_layer_aid,
                                                              single_layer_tid, {0, 0, 0, 255}, mIsNvidia);
                    std::string windows_size_str = std::to_string(windows.size());
                    property_set("openfde.open_windows", windows_size_str.c_str());
                }
                window = windows[single_layer_tid];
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
                    if (windows.find(layer_tid) == windows.end()) {
                        windows[layer_tid] = create_window(disp, mUseSubsurface, layer_aid,
                                                           layer_tid, {0, 0, 0, 0}, mIsNvidia);
                        std::string windows_size_str = std::to_string(windows.size());
                        property_set("openfde.open_windows", windows_size_str.c_str());
                    }
                    if (windows.find(layer_tid) != windows.end())
                        window = windows[layer_tid];
                }
            }
        }
        // Detecting toast and ANR layers
        if (!window) {
            std::string LayerRawName;
            std::istringstream issLayer(layer_name);
            std::getline(issLayer, LayerRawName, '#');
            if (mMultiWindows && ((LayerRawName == "Toast")
                || (LayerRawName.find("Application Not Responding:") !=  std::string::npos))) {
                if (windows.find(LayerRawName) == windows.end()) {
                    windows[LayerRawName] = create_window(disp, mUseSubsurface, LayerRawName,
                                                          "none", {0, 0, 0, 0}, mIsNvidia);
                    std::string windows_size_str = std::to_string(windows.size());
                    property_set("openfde.open_windows", windows_size_str.c_str());
                }
                if (windows.find(LayerRawName) != windows.end()) {
                    window = windows[LayerRawName];
                }
            }
        }

        if (!window || !window->isActive) {
            if (acquireFence != -1) {
                close(acquireFence);
            }
            return;
        }

        struct buffer *buf = getX11Buffer(disp, handle, ext, frame, window);
        if (!buf) {
            ALOGE("Failed to get x11 buffer");
            if (acquireFence != -1) {
               close(acquireFence);
            }
            return;
        }

        if (mIsNvidia) {
            if (x11_hybris_get_ready(disp)) {
                /*
                * NVIDIA: dma-buf 直接导入 host EGL 做零拷贝上屏，不走 DRI3
                * pixmap + XRender。交换 fence 在这里等（和原 XRender 路径时机
                * 一致），随后只把这一层排进窗口的送显队列，swap 延到本帧末尾。
                */
                if (acquireFence > 0) {
                    const int kAcquireWarningMS = 100;
                    int err = sync_wait(acquireFence, kAcquireWarningMS);
                    if (err < 0 && errno == ETIME) {
                        ALOGE("EGL: sync_wait timeout on fence %d for %d ms",
                            acquireFence, kAcquireWarningMS);
                    }
                    close(acquireFence);
                    acquireFence = -1;
                }

                struct x11_hybris_layer gl;
                fill_present_layer(disp, frame, crop, transform, buf, &gl, mUseSubsurface);

                /*
                * buffer_id（dma-buf inode）是纹理缓存的 key —— 同一块 buffer
                * 多帧复用只 import 一次；取不到 fd 时该层会被 add_layer 跳过。
                */
                int dmabuf_fd = -1;
                uint64_t modifier = 0;
                hybris_dma_from_handle(handle, &dmabuf_fd, &modifier);
                gl.dmabuf_fd = dmabuf_fd;
                gl.modifier = modifier;
                gl.buffer_id = dmabuf_id_from_fd(dmabuf_fd);

                if (!x11_hybris_add_layer(window, &gl)) {
                    ALOGE("x11_hybris_add_layer fail, app=%s %dx%d",
                        window->appID.c_str(), gl.buf_w, gl.buf_h);
                }
                if (mUseSubsurface)
                    record_present_geometry(window, &gl);

                window->last_layer_buffer = buf;
                window->lastLayer++;

                if (window->snapshot_buffer) {
                    destroy_buffer(disp, window->snapshot_buffer);
                    window->snapshot_buffer = nullptr;
                }
                return;
            }
        }

	XTransform xtransform;
        switch (transform) {
            case Transform::FlipH:
                xtransform.matrix[0][0] = XDoubleToFixed(-1.0); // scale x by -1
                xtransform.matrix[0][1] = XDoubleToFixed(0.0);
                xtransform.matrix[0][2] = XDoubleToFixed(buf->width);
                xtransform.matrix[1][0] = XDoubleToFixed(0.0);
                xtransform.matrix[1][1] = XDoubleToFixed(1.0);
                xtransform.matrix[1][2] = XDoubleToFixed(0.0);
                xtransform.matrix[2][0] = XDoubleToFixed(0.0);
                xtransform.matrix[2][1] = XDoubleToFixed(0.0);
                xtransform.matrix[2][2] = XDoubleToFixed(1.0);
                XRenderSetPictureTransform(disp->x11display, buf->xpicture, &xtransform);
	        break;
            case Transform::FlipV:
                xtransform.matrix[0][0] = XDoubleToFixed(1.0);
                xtransform.matrix[0][1] = XDoubleToFixed(0.0);
                xtransform.matrix[0][2] = XDoubleToFixed(0.0);
                xtransform.matrix[1][0] = XDoubleToFixed(0.0);
                xtransform.matrix[1][1] = XDoubleToFixed(-1.0); // scale y by -1
                xtransform.matrix[1][2] = XDoubleToFixed(buf->height);
                xtransform.matrix[2][0] = XDoubleToFixed(0.0);
                xtransform.matrix[2][1] = XDoubleToFixed(0.0);
                xtransform.matrix[2][2] = XDoubleToFixed(1.0);
                XRenderSetPictureTransform(disp->x11display, buf->xpicture, &xtransform);
                break;
            case Transform::Rotate90:
                xtransform.matrix[0][0] = XDoubleToFixed(0.0);
                xtransform.matrix[0][1] = XDoubleToFixed(-1.0);
                xtransform.matrix[0][2] = XDoubleToFixed(buf->height);
                xtransform.matrix[1][0] = XDoubleToFixed(1.0);
                xtransform.matrix[1][1] = XDoubleToFixed(0.0);
                xtransform.matrix[1][2] = XDoubleToFixed(0.0);
                xtransform.matrix[2][0] = XDoubleToFixed(0.0);
                xtransform.matrix[2][1] = XDoubleToFixed(0.0);
                xtransform.matrix[2][2] = XDoubleToFixed(1.0);
                XRenderSetPictureTransform(disp->x11display, buf->xpicture, &xtransform);
                break;
            case Transform::Rotate180:
                xtransform.matrix[0][0] = XDoubleToFixed(-1.0);
                xtransform.matrix[0][1] = XDoubleToFixed(0.0);
                xtransform.matrix[0][2] = XDoubleToFixed(buf->width);
                xtransform.matrix[1][0] = XDoubleToFixed(0.0);
                xtransform.matrix[1][1] = XDoubleToFixed(-1.0);
                xtransform.matrix[1][2] = XDoubleToFixed(buf->height);
                xtransform.matrix[2][0] = XDoubleToFixed(0.0);
                xtransform.matrix[2][1] = XDoubleToFixed(0.0);
                xtransform.matrix[2][2] = XDoubleToFixed(1.0);
                XRenderSetPictureTransform(disp->x11display, buf->xpicture, &xtransform);
                break;
            case Transform::Rotate270:
                xtransform.matrix[0][0] = XDoubleToFixed(1.0);
                xtransform.matrix[0][1] = XDoubleToFixed(0.0);
                xtransform.matrix[0][2] = XDoubleToFixed(0.0);
                xtransform.matrix[1][0] = XDoubleToFixed(0.0);
                xtransform.matrix[1][1] = XDoubleToFixed(0.0);
                xtransform.matrix[1][2] = XDoubleToFixed(0.0);
                xtransform.matrix[2][0] = XDoubleToFixed(0.0);
                xtransform.matrix[2][1] = XDoubleToFixed(-1.0);
                xtransform.matrix[2][2] = XDoubleToFixed(buf->width);
                XRenderSetPictureTransform(disp->x11display, buf->xpicture, &xtransform);
                break;
            case Transform::FlipHRotate90:
                xtransform.matrix[0][0] = XDoubleToFixed(0.0);
                xtransform.matrix[0][1] = XDoubleToFixed(1.0);
                xtransform.matrix[0][2] = XDoubleToFixed(0.0);
                xtransform.matrix[1][0] = XDoubleToFixed(1.0);
                xtransform.matrix[1][1] = XDoubleToFixed(0.0);
                xtransform.matrix[1][2] = XDoubleToFixed(0.0);
                xtransform.matrix[2][0] = XDoubleToFixed(0.0);
                xtransform.matrix[2][1] = XDoubleToFixed(0.0);
                xtransform.matrix[2][2] = XDoubleToFixed(1.0);
                XRenderSetPictureTransform(disp->x11display, buf->xpicture, &xtransform);
                break;
            case Transform::FlipVRotate90:
                xtransform.matrix[0][0] = XDoubleToFixed(0.0);
                xtransform.matrix[0][1] = XDoubleToFixed(-1.0);
                xtransform.matrix[0][2] = XDoubleToFixed(buf->height);
                xtransform.matrix[1][0] = XDoubleToFixed(-1.0);
                xtransform.matrix[1][1] = XDoubleToFixed(0.0);
                xtransform.matrix[1][2] = XDoubleToFixed(buf->width);
                xtransform.matrix[2][0] = XDoubleToFixed(0.0);
                xtransform.matrix[2][1] = XDoubleToFixed(0.0);
                xtransform.matrix[2][2] = XDoubleToFixed(1.0);
                XRenderSetPictureTransform(disp->x11display, buf->xpicture, &xtransform);
                break;
            default:
                break;
	}

        if (mUseSubsurface ) {
        	    adjustWindowGeo(disp, frame, crop, transform, buf, window, mUseSubsurface);
        }else {
            // Stretch the AOSP-sized buffer to the X11 fullscreen window
            const int dstW = disp->virtual_width > 0 ? disp->virtual_width : disp->width;
            const int dstH = disp->virtual_height > 0 ? disp->virtual_height : disp->height;
            if (transform == Transform::None) {
                XTransform stretch;
                memset(&stretch, 0, sizeof(stretch));
                stretch.matrix[0][0] = XDoubleToFixed(disp->x11_to_aosp_scale_x);
                stretch.matrix[1][1] = XDoubleToFixed(disp->x11_to_aosp_scale_y);
                stretch.matrix[2][2] = XDoubleToFixed(1.0);
                XRenderSetPictureTransform(disp->x11display, buf->xpicture, &stretch);
                x11_set_scale_filter(disp->x11display, buf->xpicture,
                                     disp->x11_to_aosp_scale_x, disp->x11_to_aosp_scale_y);
            }
            XRenderComposite(disp->x11display, PictOpOver, buf->xpicture, None1, window->xpicture,
                             0, 0, 0, 0, 0, 0, dstW, dstH);
        }
        window->last_layer_buffer = buf;
        window->lastLayer++;

        if (window->snapshot_buffer) {
           // Snapshot buffer should be detached by now, clean up
            destroy_buffer(disp,window->snapshot_buffer);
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
        if (isCursorLayer(hwcLayer->getName())) {
            // Cursor is presented via updateCursorSurface (X cursor);
            // never composite it into main windows from this pass.
            int cursorFence = hwcLayer->takeAcquireFence();
            if (cursorFence != -1) {
                close(cursorFence);
            }
            continue;
        }
        if ((int)l == clientRange.first && hasClientTarget) {
            // draw the client target instead of the client-composited layers
            int fence = hwcLayer->takeAcquireFence();
            if (fence != -1) {
                close(fence);
            }
            presentOne(display.clientTarget(), display.clientTargetExt(),
                       {0, 0, disp->width, disp->height},
                       {0.0f, 0.0f, (float)disp->width, (float)disp->height},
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
                   {0, 0, disp->width, disp->height},
                   {0.0f, 0.0f, (float)disp->width, (float)disp->height},
                   Transform::None, "", display.takeClientTargetAcquireFence());
    }

    // Layers order is changed from SF so we rearrange window contents
    if (mIsNvidia) {
        if (x11_hybris_get_ready(disp)) {
            /*
             * 逐窗口 make current -> clear -> 贴层 -> eglSwapBuffers。
             * swap 会整帧覆盖窗口内容，所以必须是这一帧对窗口的最后一个绘制
             * 动作；输入形状用 XCB 发在 swap 之后。
             */
            for (auto it = windows.begin(); it != windows.end(); it++) {
                if (!it->second)
                    continue;
                x11_hybris_flush(it->second);
                if (mUseSubsurface && !it->second->rects.empty()) {
                    xcb_shape_rectangles(disp->xcbconnection,
                                         XCB_SHAPE_SO_SET,
                                         XCB_SHAPE_SK_INPUT,
                                         XCB_CLIP_ORDERING_UNSORTED,
                                         it->second->xcbwindow,
                                         0, 0,
                                         it->second->rects.size(),
                                         it->second->rects.data());
                }
            }
        }
    } else if (mUseSubsurface)
        for (auto it = windows.begin(); it != windows.end(); it++)
            if (it->second){
                if (it->second->rects.size() > 1)
                {
                    setBlackBackground(disp, it->second);
                }
                XRenderComposite(disp->x11display, PictOpSrc, it->second->backxpicture, None1, it->second->xpicture,
                        0, 0, 0, 0, 0, 0,
                        disp->virtual_width > 0 ? disp->virtual_width : disp->width,
                        disp->virtual_height > 0 ? disp->virtual_height : disp->height);
                if (!it->second->rects.empty()) {
                    xcb_shape_rectangles(disp->xcbconnection,
                                        XCB_SHAPE_SO_SET,
                                        XCB_SHAPE_SK_INPUT,
                                        XCB_CLIP_ORDERING_UNSORTED,
                                        it->second->xcbwindow,
                                        0, 0,
                                        it->second->rects.size(),
                                        it->second->rects.data());
                }
	}
    XFlush(disp->x11display);
    if (disp->geo_changed) {
        for (auto it = windows.begin(); it != windows.end(); it++) {
            if (it->second) {
                // This window has no changes in layers, leaving it
                if (!it->second->lastLayer)
                    continue;
                // Clear the window's back xpicture
		if (!mIsNvidia && it->second->backxpicture) {
			XRenderColor clear_color = {0, 0, 0, 0}; // Transparent black
			XRenderFillRectangle(disp->x11display, PictOpClear, it->second->backxpicture, &clear_color,
			    0, 0, disp->width, disp->height);
		}
            }
        }
        disp->geo_changed = false;
    }
    xcb_flush(disp->xcbconnection);

    return Error::None;
}

void X11Backend::resizeX11Windows(struct display* disp,
                                  std::map<std::string, struct window*>& windows,
                                  int target_width, int target_height) {
    if (!disp) {
        return;
    }

    // The X11 window stays fullscreen on the monitor at its virtual size
    // (RandR CRTC, which is larger than the physical size under X11 fractional
    // scaling); AOSP renders at target size and is stretched to it.
    x11_update_scale(disp, target_width, target_height);
    const int x11_width = disp->virtual_width;
    const int x11_height = disp->virtual_height;

    ALOGI("resizeX11Windows: AOSP=%dx%d X11-fullscreen=%dx%d matrix=(%.6fx,%.6fy)",
          target_width, target_height, x11_width, x11_height,
          disp->aosp_to_x11_scale_x, disp->aosp_to_x11_scale_y);

    struct window_snapshot {
        std::string key;
        std::string app_id;
        std::string task_id;
        bool is_active;
        hwc_color_t color;
    };

    std::vector<window_snapshot> snapshots;
    snapshots.reserve(windows.size());

    for (auto it = windows.begin(); it != windows.end(); ++it) {
        struct window* window = it->second;
        if (!window) {
            continue;
        }

        uint8_t alpha = (window->appID == "Openfde" || !mMultiWindows) ? 255 : 0;
        snapshots.push_back(window_snapshot{
                it->first,
                window->appID,
                window->taskID,
                window->isActive,
                {0, 0, 0, alpha}});
    }

    for (auto it = windows.begin(); it != windows.end(); ++it) {
        if (it->second) {
            destroy_window(it->second, mIsNvidia);
        }
    }
    windows.clear();

    for (const auto& snapshot : snapshots) {
        struct window* new_window = create_window(
                disp,
                mUseSubsurface,
                snapshot.app_id,
                snapshot.task_id,
                snapshot.color,
                mIsNvidia);
        if (!new_window) {
            ALOGE("failed to recreate window for key=%s app=%s task=%s size=%dx%d",
                  snapshot.key.c_str(),
                  snapshot.app_id.c_str(),
                  snapshot.task_id.c_str(),
                  target_width,
                  target_height);
            continue;
        }
        new_window->isActive = snapshot.is_active;
        windows[snapshot.key] = new_window;
    }

    XFlush(disp->x11display);
    xcb_flush(disp->xcbconnection);
    disp->geo_changed = true;
}

Error X11Backend::setActiveConfig(Hwc2Display& display, hwc2_config_t config) {
    if (!display.isPrimary()) {
        // Only the primary display supports switching resolution; the
        // external display is a single fixed config
        return Error::BadConfig;
    }

    int target_width = 0;
    int target_height = 0;
    if (!screen_config_get_size(config, &target_width, &target_height)) {
        ALOGE("unsupported active config %u", (unsigned)config);
        return Error::BadConfig;
    }

    const BackendDisplay backend = resolve(display);
    struct display* disp = backend.disp;
    std::map<std::string, struct window*>& windows = *backend.windows;

    if (disp->active_config == config) {
        return Error::None;
    }
    disp->geo_changed = true;
    disp->active_config = config;
    disp->width = target_width;
    disp->height = target_height;
    // primary_x/primary_y is the physical monitor's offset in the X11 virtual
    // desktop (queried from RandR by get_monitor_info() in create_display(),
    // e.g. (1920,0) when the primary monitor is on the right). It describes
    // monitor geometry, NOT the current Android config size, so it must be
    // preserved across a config switch. Resetting it to (0,0) makes
    // resizeX11Windows() recreate the window at the virtual desktop origin
    // (the left monitor), while the fullscreen hint still targets the Xinerama
    // primary monitor - the window ends up on the wrong screen / not filling it.
    ALOGI("setActiveConfig: keep primary offset (%d,%d) while resizing to %dx%d",
          disp->primary_x, disp->primary_y, target_width, target_height);

    // Grab is bound to the old X window; release it before taking the lock and
    // destroying/recreating windows.
    release_pointer_capture(disp);

    {
        std::scoped_lock lock(disp->windowsMutex);
        resizeX11Windows(disp, windows, target_width, target_height);
    }

    ALOGI("setActiveConfig: config=%u resized windows to %dx%d",
          (unsigned)config, target_width, target_height);

    screen_config_publish_active_size(target_width, target_height);

    return Error::None;
}

Error X11Backend::getAttribute(Hwc2Display& display, hwc2_config_t config,
                               Attribute attribute, int32_t* outValue) {
    ALOGD("getAttribute: isPrimary=%d config=%u attribute=%d",
      display.isPrimary(), config, static_cast<int32_t>(attribute));
    // The external display is a single fixed config; ignore the requested one
    if (!display.isPrimary()) {
        config = 0;
    }

    if (config >= (hwc2_config_t)gScreenConfigCount) {
        return Error::BadConfig;
    }

    const BackendDisplay backend = resolve(display);
    struct display* disp = backend.disp;

    char property[PROPERTY_VALUE_MAX];
    int width = disp->full_width;
    int height = disp->full_height;
    int density = screen_config_density_for_width(width);
    // The shared table describes the primary display. External displays use
    // their own physical width for the OpenFDE density policy.
    if (!display.isPrimary()) {
        density = screen_config_density_for_width(width);
    } else if (config > 0 && config < (hwc2_config_t)gScreenConfigCount) {
        // A preset resolution was selected; use its table density.
        width = screenConfigs[config].Width;
        height = screenConfigs[config].Height;
        density = screenConfigs[config].Density;
    } else if (config < (hwc2_config_t)gScreenConfigCount) {
        density = screenConfigs[config].Density;
    }

    switch (attribute) {
        case Attribute::VsyncPeriod: {
            int32_t period = 1000 * 1000 * 1000 / 60;
            if (disp->refresh > 1000 && disp->refresh < 1000000)
                period = 1000 * 1000 * 1000 / (disp->refresh / 1000);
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
            if (screen_config_is_active(display.isPrimary(), disp->active_config, (int)config)) {
                if (disp->display_type == HWC_DISPLAY_PRIMARY) {
                    property_set("openfde.display_width", std::to_string(width).c_str());
                } else {
                    property_set("openfde.external_display_width", std::to_string(width).c_str());
                }
            }
            *outValue = width;
            return Error::None;
        }
        case Attribute::Height: {
            if (property_get("persist.openfde.height_padding", property, nullptr) > 0)
                height -= atoi(property);
            // Same as above: only publish for the active config so other
            // enumerated resolutions cannot clobber it.
            if (screen_config_is_active(display.isPrimary(), disp->active_config, (int)config)) {
                if (disp->display_type == HWC_DISPLAY_PRIMARY) {
                    property_set("openfde.display_height", std::to_string(height).c_str());
                } else {
                    property_set("openfde.external_display_height", std::to_string(height).c_str());
                }
            }
            *outValue = height;
            return Error::None;
        }
        case Attribute::DpiX:
        case Attribute::DpiY:
            // OpenFDE density policy wins over the build-time property; the
            // framework reads this value as its logical density input.
            if (!screen_config_density_by_width_enabled()
                    && property_get("ro.sf.lcd_density", property, nullptr) > 0) {
                density = atoi(property);
            }
            ALOGD("X11Backend::getAttribute density: %d", density);
            *outValue = density * 1000;
            return Error::None;
        default:
            ALOGE("unknown display attribute %d", static_cast<int32_t>(attribute));
            return Error::BadParameter;
    }
}

Hwc2DumpState X11Backend::getDumpState(Hwc2Display& display) {
    const BackendDisplay backend = resolve(display);
    struct display* disp = backend.disp;
    std::map<std::string, struct window*>& windows = *backend.windows;
    Hwc2DumpState state;

    {
        std::scoped_lock lock(disp->windowsMutex);
        state.windowCount = windows.size();
        state.bufferCount = disp->buffer_map.size();
    }

    state.activeConfig = disp->active_config;
    state.width = disp->width;
    state.height = disp->height;
    state.fullWidth = disp->full_width;
    state.fullHeight = disp->full_height;
    state.scale = disp->scale;
    state.refresh = disp->refresh;
    state.useSubsurface = mUseSubsurface;
    state.multiWindows = mMultiWindows;
    state.geoChanged = disp->geo_changed;
    state.inputFdPtr = static_cast<const void*>(&disp->input_fd[0]);
    state.inputFds.assign(disp->input_fd, disp->input_fd + INPUT_TOTAL);
    return state;
}

void X11Backend::createInitialWindow(struct display* disp,
                                     std::map<std::string, struct window*>& windows) {
    const char* activeProp = disp->display_type == HWC_DISPLAY_EXTERNAL
                                     ? "openfde1.active_apps"
                                     : "openfde.active_apps";
    if (mIsNvidia) {
        // NVIDIA 等第一帧有效画面出现后再建窗，否则会先闪一个全黑窗口。
        // 清掉上一次会话残留的路由属性。
        property_set(activeProp, "none");
        property_set("openfde.open_windows", "0");
        return;
    }

    auto first_window = create_window(disp, mUseSubsurface, "Openfde", "0",
                                      {0, 0, 0, 255}, mIsNvidia);
    if (!property_get_bool("openfde.background_start", true)) {
        windows["Openfde"] = first_window;
        property_set(activeProp, "Openfde");
        property_set("openfde.open_windows", "1");
    } else {
        destroy_window(first_window, mIsNvidia);
    }
}

void X11Backend::createInitialWindows() {
    createInitialWindow(mDisplay, mWindows);
    if (mSecondaryDisplay) {
        createInitialWindow(mSecondaryDisplay, mSecondaryWindows);
    }
}

X11Backend::BackendDisplay X11Backend::resolve(Hwc2Display& display) {
    if (display.isPrimary() || !mSecondaryDisplay) {
        return {mDisplay, &mWindows};
    }
    return {mSecondaryDisplay, &mSecondaryWindows};
}

void X11Backend::createExternalDisplays(Hwc2Device& device) {
    char property[PROPERTY_VALUE_MAX];
    property_get("ro.hardware.gralloc", property, "default");

    mSecondaryDisplay = create_display(property, HWC_DISPLAY_EXTERNAL, mIsNvidia);
    if (!mSecondaryDisplay) {
        ALOGE("failed to open x11 secondary connection");
        return;
    }
    mSecondaryDisplay->x11_windows = &mSecondaryWindows;
    mSecondaryDisplay->mouse_icon_addr = -1;

    // NOTE: the on_external_unsupported hook (which drives support-state
    // notifications and auto-close) is registered once at backend init in
    // initExternalSupport(), so it is active before the external display is
    // first opened. Do not re-register it here.

    // The external display is announced to the client with a hotplug event,
    // which makes it usable through its own hwc2_display_t id
    device.createExternalDisplay(mSecondaryDisplay);

    if (pthread_create(&mEglSecondaryWorkerThread, NULL, egl_loop, mSecondaryDisplay) != 0) {
        ALOGE("openfde_hw_composer could not start egl_secondary_worker_thread");
    }
    mSecondaryDisplay->egl_thread = mEglSecondaryWorkerThread;
    if (pthread_create(&mEventThreadSecondary, NULL, event_loop_thread, mSecondaryDisplay) != 0) {
        ALOGE("Failed to create secondary event_loop_thread");
    }
    mSecondaryDisplay->event_thread = mEventThreadSecondary;

    // ========== 新增：为外部屏创建初始窗口 ==========
    createInitialWindow(mSecondaryDisplay, mSecondaryWindows);
}

void X11Backend::destroyExternalDisplay(void* backendData) {
    struct display* disp = static_cast<struct display*>(backendData);
    if (!disp) {
        return;
    }

    {
        std::scoped_lock lock(disp->windowsMutex);
        for (auto& pair : mSecondaryWindows) {
            if (pair.second) {
                destroy_window(pair.second, mIsNvidia);
            }
        }
        mSecondaryWindows.clear();
    }

    for (auto& pair : disp->buffer_map) {
        if (pair.second) {
            destroy_buffer(disp, pair.second);
        }
    }
    disp->buffer_map.clear();
    destroy_display(disp, mIsNvidia);

    if (disp == mSecondaryDisplay) {
        mSecondaryDisplay = nullptr;
    }
}

bool X11Backend::isExternalDisplaySupported() {
    if (!mDisplay) {
        return false;
    }
    return ::is_external_display_supported(mDisplay);
}

void X11Backend::closeExternalIfUnsupported() {
    ALOGI("X11Backend::closeExternalIfUnsupported called");
    if (!mDevice) {
        return;
    }
    bool supported = ::is_external_display_supported(mDisplay);
    // Fire support-state transitions regardless of whether the display is open.
    if (supported != mLastSupported) {
        mLastSupported = supported;
        mDevice->notifyExternalDisplayEvent(static_cast<int32_t>(
            supported ? Hwc2Device::ExternalDisplayEvent::kExternalDisplaySupported
                      : Hwc2Device::ExternalDisplayEvent::kExternalDisplayUnsupported));
        ALOGI("notifyExternalDisplayEvent: x11 external display support state changed: %s",
              supported ? "supported" : "unsupported");
    }
    // External display open AND x11 can no longer host it (unplugged or switched
    // to mirror mode) -> proactively close the Android external display.
    if (mDevice->isExternalDisplayOpen() && !supported) {
        ALOGI("x11 external display unsupported (unplugged or mirror mode); "
              "closing Android external display");
        mDevice->closeExternalDisplay();
    }
}

void X11Backend::initExternalSupport(Hwc2Device& device) {
    mDevice = &device;
    mLastSupported = ::is_external_display_supported(mDisplay);

    // Register the auto-close / support-state hook on the PRIMARY display so it
    // fires from the primary event thread on every RandR screen change, starting
    // immediately -- before any external display has been opened. Previously this
    // was done only inside createExternalDisplays(), which meant the framework
    // could not receive "external display supported/unsupported" notifications
    // until the external display had been opened at least once.
    mDisplay->on_external_unsupported = &X11Backend::onExternalUnsupported;
    mDisplay->external_unsupported_userdata = this;

    // Register the settled-topology hook so framework can re-arrange the
    // Android DisplayTopology for both horizontal and vertical layouts.
    mDisplay->on_display_topology = &X11Backend::onDisplayTopology;
    mDisplay->display_topology_userdata = this;

    // Push the initial support state to the framework right away so the UI knows
    // whether opening is currently possible (later topology changes also deliver
    // a transition event).
    if (mDevice) {
        mDevice->notifyExternalDisplayEvent(static_cast<int32_t>(
            mLastSupported ? Hwc2Device::ExternalDisplayEvent::kExternalDisplaySupported
                          : Hwc2Device::ExternalDisplayEvent::kExternalDisplayUnsupported));
    }
}

void X11Backend::onExternalUnsupported(void* userdata) {
    static_cast<X11Backend*>(userdata)->closeExternalIfUnsupported();
}

void X11Backend::onDisplayTopology(int32_t position, void* userdata) {
    X11Backend* self = static_cast<X11Backend*>(userdata);
    if (self && self->mDevice) {
        self->mDevice->notifyDisplayTopologyChanged(position);
    }
}

void* X11Backend::windowServiceThreadEntry(void* data) {
    X11Backend* backend = static_cast<X11Backend*>(data);
    sp<IOpenfdeWindow> openfdeWindow;
    status_t status;

    openfdeWindow = new OpenfdeWindow(backend->mDisplay, &backend->mWindows);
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

int X11Backend::startThreads() {
    int ret = pthread_create(&mWindowServiceThread, NULL, windowServiceThreadEntry, this);
    if (ret) {
        ALOGE("openfde_hw_composer could not start window_service_thread\n");
    }

    ret = pthread_create(&mEglWorkerThread, NULL, egl_loop, mDisplay);
    if (ret) {
        ALOGE("openfde_hw_composer could not start egl_worker_thread");
    }
    mDisplay->egl_thread = mEglWorkerThread;

    if (pthread_create(&mEventThreadPrimary, NULL, event_loop_thread, mDisplay) != 0) {
        ALOGE("Failed to create primary event_loop_thread");
    }
    mDisplay->event_thread = mEventThreadPrimary;

    // One resident debounce thread for topology publish. It must start after
    // the displays and the topology hook are ready, and is joined in ~X11Backend
    // before the displays are destroyed (no detached-thread UAF).
    start_topology_publish_thread();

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

    bool is_nvidia = false;
    if (property_get("ro.hardware.gpu.model", property, "default") > 0) {
        if (strcmp(property, "nvidia") == 0) {
            ALOGD("GPU Model : NVIDIA");
            is_nvidia = true;
        }
    }
    if (multi_windows) {
        if (property_get("openfde.xmodifiers", property, "@im=fcitx") > 0) {
            setenv("XMODIFIERS", property, 1);
        }
        // Init global state for compound text encoding.
        xcb_compound_text_init();
    }

    if (property_get("openfde.xdg_runtime_dir", property, "/run/user/1000") > 0) {
        setenv("XDG_RUNTIME_DIR", property, 1);
    }
    if (property_get("openfde.x11_display", property, ":0") > 0) {
        setenv("DISPLAY", property, 1);
    }

    struct display* x11_display = nullptr;
    if (property_get("ro.hardware.gralloc", property, "default") > 0) {
        x11_display = create_display(property, HWC_DISPLAY_PRIMARY, is_nvidia);
    }
    if (!x11_display) {
        ALOGE("failed to open x11 connection");
        return -ENODEV;
    }
    x11_display->mouse_icon_addr = -1;

    // NVIDIA: 先把 X server 支持的 modifiers 发布给 gralloc，再创建窗口 /
    // 送显，保证 host EGL 与 buffer 使用同一套 modifier。
    if (is_nvidia) {
        dri3PublishModifiersToGralloc(x11_display);
    }

    auto backend = std::make_unique<X11Backend>(x11_display, use_subsurface, multi_windows, is_nvidia);
    // The device constructor also lets the backend create the external
    // display, which is reported to the client with a hotplug event
    auto* dev = new Hwc2Device(std::move(backend), x11_display);
    dev->common.module = const_cast<hw_module_t*>(module);

    auto* x11Backend = static_cast<X11Backend*>(&dev->backend());
    x11Backend->createInitialWindows();

    // Register the external-display support detection hook up front so the
    // framework receives support-state notifications before the external display
    // is ever opened (previously this only happened inside createExternalDisplays,
    // i.e. after the first open).
    x11Backend->initExternalSupport(*dev);

    if (x11_display->refresh > 1000 && x11_display->refresh < 1000000)
        dev->setVsyncPeriod(1000 * 1000 * 1000 / (x11_display->refresh / 1000));

    // Binderized HIDL services (IOpenfdeWindow / IOpenfdeDisplay) must have the
    // hwbinder RPC threadpool configured before they are registered, otherwise
    // hwservicemanager cannot validate/serve them and registerAsService() fails
    // with UNKNOWN_ERROR (-2147483648).
    configureRpcThreadpool(4, false);

    ret = x11Backend->startThreads();
    dev->startServices();

    *device = &dev->common;

    return ret;
}

static struct hw_module_methods_t hwc_module_methods = {
    .open = hwc_open,
};

int cancel_maximum(xcb_connection_t *conn,xcb_screen_t * screen, xcb_window_t main_win){
    // 取消窗口最大化（移除 _NET_WM_STATE_MAXIMIZED_HORZ 和 _NET_WM_STATE_MAXIMIZED_VERT）
    xcb_intern_atom_cookie_t state_cookie = xcb_intern_atom(conn, 0, strlen("_NET_WM_STATE"), "_NET_WM_STATE");
    xcb_intern_atom_cookie_t max_horz_cookie = xcb_intern_atom(conn, 0, strlen("_NET_WM_STATE_MAXIMIZED_HORZ"), "_NET_WM_STATE_MAXIMIZED_HORZ");
    xcb_intern_atom_cookie_t max_vert_cookie = xcb_intern_atom(conn, 0, strlen("_NET_WM_STATE_MAXIMIZED_VERT"), "_NET_WM_STATE_MAXIMIZED_VERT");

    xcb_intern_atom_reply_t *state_atom = xcb_intern_atom_reply(conn, state_cookie, NULL);
    xcb_intern_atom_reply_t *max_horz_atom = xcb_intern_atom_reply(conn, max_horz_cookie, NULL);
    xcb_intern_atom_reply_t *max_vert_atom = xcb_intern_atom_reply(conn, max_vert_cookie, NULL);

    if (state_atom && max_horz_atom && max_vert_atom) {
        xcb_client_message_event_t ev ;
        ev.response_type = XCB_CLIENT_MESSAGE;
        ev.format = 32;
        ev.window = main_win;
        ev.type = state_atom->atom;
        ev.data.data32[0] = 0; // _NET_WM_STATE_REMOVE
        ev.data.data32[1] = max_horz_atom->atom;
        ev.data.data32[2] = max_vert_atom->atom;
        ev.data.data32[3] = 1;
        ev.data.data32[4] = 0;
        xcb_send_event(conn, 0, screen->root,
            XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
            (const char *)&ev);
    }
    return 0;
}

hwc_module_t HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = HWC_MODULE_API_VERSION_0_1,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = HWC_HARDWARE_MODULE_ID,
        .name = "openfde hwcomposer module",
        .author = "The Android Open Source Project",
        .methods = &hwc_module_methods,
    }
};
