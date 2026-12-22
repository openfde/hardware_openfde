/*
 * Copyright © 2011 Benjamin Franzke
 * Copyright © 2010 Intel Corporation
 * Copyright © 2014 Collabora Ltd.
 * Copyright © 2021 Waydroid Project.
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial
 * portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT.  IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS
 * BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
 * ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include "x11-hwc.h"
#include "egl-tools.h"
#include "x11-hybris.h"
#include "../common/scroll_touch_sim.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <atomic>
#include <assert.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/syscall.h>
#include <signal.h>
#include <time.h>
#include <fcntl.h>
#include <poll.h>
#include <getopt.h>
#include <errno.h>
#include <linux/input.h>
#include <linux/memfd.h>
#include <drm_fourcc.h>
#include <system/graphics.h>
#include <syscall.h>
#include <cmath>
#include <algorithm>
#include <new>

#include <libsync/sw_sync.h>
#include <sync/sync.h>
#include <hardware/gralloc.h>
#include <log/log.h>
#include <thread>
#include <chrono>
#include <mutex>
#include <condition_variable>

#define ATRACE_TAG ATRACE_TAG_GRAPHICS
#include <cutils/trace.h>
#include <cutils/properties.h>

#include <xkbcommon/xkbcommon.h>
#ifndef Status
#define Status int
#endif

#include <X11/XKBlib.h>
#include <xcb/xinput.h>
#include <xcb/randr.h>
#include <xcb/xcb_icccm.h>

#include "linux-dmabuf-unstable-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "presentation-time-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include "tablet-unstable-v2-client-protocol.h"
#include "pointer-constraints-unstable-v1-client-protocol.h"
#include "relative-pointer-unstable-v1-client-protocol.h"
#include "idle-inhibit-unstable-v1-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include <pointer-gestures-unstable-v1-client-protocol.h>

using ::android::hardware::hidl_string;

const int SCROLLING_STRIDE = 2560;
// Gesture-scaling parameters are platform-specific (x11 uses different
// step sizes than wayland). They live here, not in the common module.
#define GESTURE_SCALING_DOWN_STRIDE 22
#define GESTURE_SCALING_UP_STRIDE 720
#define GESTURE_SCALING_DOWN_START_DISTANCE 340.0
#define GESTURE_SCALING_UP_START_DISTANCE 10.0
#define XI_FP1616_TO_DOUBLE(val) ((double)(val) / 65536.0)

#define XCB_KEY_F11 95
#define XCB_KEY_LEFTCTRL 37
#define XCB_KEY_RIGHTCTRL 105

static double gesture_scaling_start_distance;
static int gesture_scaling_stride;
static uint8_t xi_opcode;
static int last_root_x = 960;
static int last_root_y = 540;
static int32_t last_display_id;

// Android 外部屏(display 1)是否真的打开。由 create_display/destroy_display
// 驱动,与 display 生命周期严格同步。跨屏强推只在这个标志为真时才有意义:
// 单屏时 x11 侧两块物理屏都属于同一个 Android 主屏窗口,鼠标在两屏之间移动
// 不能当成跨 Android 双屏,否则会错误地注入 REL_X 把 Android 推到外接屏。
static std::atomic<bool> g_android_external_display_open{false};

// 左键拖动状态必须是进程级:press/motion/release 会落在不同 display 的
// 事件线程上,per-display 的 mouse_left_btn_pressed 无法可靠描述一次拖动。
static std::atomic<bool> g_left_button_dragging{false};

// Topology debounce: ONE resident thread (not a thread per RandR event) waits
// on a condition variable until the layout has been stable for
// TOPOLOGY_DEBOUNCE_MS, then delivers the hook. schedule_topology_publish()
// only updates the pending state and wakes the thread; it never captures a
// display/hook/userdata pointer, so there is no detached-thread UAF and no
// thread storm during a drag.
static const int TOPOLOGY_DEBOUNCE_MS = 180;
static std::mutex g_publish_mutex;
static std::condition_variable g_publish_cv;
static bool g_publish_pending = false;
static int32_t g_publish_position = 0;
static int g_publish_decision = 0;
static int64_t g_publish_due_ms = 0;                  // monotonic ms deadline
static std::atomic<int32_t> g_published_topology_position{0};

// Lifetime guard: the hook runs under g_hook_mutex while g_hook_alive is true.
// shutdown_topology_publish_thread() takes the same mutex to clear the flag
// before joining, so a destructor can never race a hook call on freed backend
// state. hook/userdata are read from the LIVE primary display at fire time.
static std::mutex g_hook_mutex;
static bool g_hook_alive = false;
static void (*g_hook_fn)(int32_t, void*) = nullptr;
static void *g_hook_userdata = nullptr;
static pthread_t g_publish_thread = 0;
static std::atomic<bool> g_publish_thread_exit{false};

// Topology diagnostics: one id ties every log of a single decision together
// (decide / apply / hint / publish / hook), so a regression can be bisected by
// id instead of by timestamp. No functional effect on placement or publish.
static std::atomic<int> g_topology_decision_id{0};
static inline int current_tid() { return (int)syscall(SYS_gettid); }
#define TOPO_FMT "[TOPO#%d] "
// TIDs of the two X event threads. The topology hook must NOT run on either:
// it synchronously re-enters HWC framework state and would block placement.
static std::atomic<int> g_primary_event_tid{0};
static std::atomic<int> g_external_event_tid{0};
// Last-applied (decision, monitor) per display slot, guarded by
// g_topology_recalc_mutex. Used only to detect two windows landing on the same
// monitor for one decision (the "重叠" symptom).
struct ApplySlot { int decision = 0; int monitor = -1; };
static ApplySlot g_apply_slot[2];

static double relx = 0;
static double rely = 0;
static double prev_relx = 0;
static double prev_rely = 0;

#ifndef XCB_EVENT_RESPONSE_TYPE
#define XCB_EVENT_RESPONSE_TYPE 0x80
#endif

static int find_argb_visual(struct display *display) ;

// One atomic read of active monitor geometry + primary index, sorted by x.
// Used for the stability guard, decision-level PRIMARY/EXTERNAL target
// selection, direction publishing and retry bookkeeping. apply_placement_locked
// takes ONE fresh snapshot on the owning display thread for geometry; the
// fullscreen hint re-reads primary at delivery time and checks it against the
// apply snapshot (see set_fullscreen_on_monitor). All of this runs only after
// the RandR layout has been quiet for TOPOLOGY_SETTLE_MS.
struct TopologySnapshot {
    struct Monitor {
        int x = 0, y = 0;
        int width = 0, height = 0;           // logical (XCB CRTC, may be scaled)
        int phys_width = 0, phys_height = 0; // physical (mode size)
        bool is_primary = false;
    };
    Monitor monitors[16];
    int count = 0;
    int primary_index = 0;   // index into monitors[] after x-sort; 0 if none found
};

static bool collect_topology_snapshot(struct display *display, TopologySnapshot *out);
// Decision-level target selection from ONE snapshot: PRIMARY takes the real
// primary, EXTERNAL takes the first non-primary. The resolved targets are stored
// in g_placement_decision and consumed verbatim by apply_placement_locked().
static int monitor_index_for(const TopologySnapshot *snap, int display_type);
static void set_fullscreen_on_monitor(struct display *display, xcb_window_t win,
                                      int monitor_index);
static bool get_monitor_info(struct display *display, int monitor_index,
                             const TopologySnapshot *provided = nullptr);
static void publish_external_display_position(struct display *display,
                                              const TopologySnapshot *provided = nullptr);

void
destroy_buffer(struct display * display ,struct buffer* buf) {
    if (buf->xcbpixmap) {
        xcb_free_pixmap(display->xcbconnection, buf->xcbpixmap);
        buf->xcbpixmap = 0;
    }
    if (buf->xpicture) {
        XRenderFreePicture(display->x11display, buf->xpicture);
        buf->xpicture = 0;
    }
    if (buf->isShm)
        munmap(buf->shm_data, buf->size);
    /*if (buf->shm_data) {
	    free(buf->shm_data);
	    buf->shm_data = 0;
    }
    */
    delete buf;
}

static int
str_starts_with(const char *a, const char *b)
{
    return strncmp(a, b, strlen(b));
}


int
get_gralloc_type(const char *gralloc)
{
    if (strcmp(gralloc, "default") == 0) {
        return GRALLOC_DEFAULT;
    } else if (strcmp(gralloc, "gbm") == 0 || strcmp(gralloc, "gbm_proxy") == 0) {
        return GRALLOC_GBM;
    } else if (strcmp(gralloc, "ranchu") == 0) {
    return GRALLOC_RANCHU;
    } else if (str_starts_with(gralloc, "minigbm_") == 0) {
        return GRALLOC_CROS;
    } else if (strcmp(gralloc, "ft2004") == 0) {
        return GRALLOC_X100;
    } else if (strcmp(gralloc, "FTG340") == 0) {
        return GRALLOC_FTG340;
    } else {
        return GRALLOC_ANDROID;
    }
}


bool isFormatSupported(struct display *display, uint32_t format) {
    for (int i = 0; i < display->formats_count; i++) {
        if (format == display->formats[i])
            return true;
    }
    return false;
}

int ConvertHalFormatToDrm(struct display *display, uint32_t hal_format) {
    uint32_t fmt;

    switch (hal_format) {
        case HAL_PIXEL_FORMAT_RGB_888:
            fmt = DRM_FORMAT_BGR888;
            if (!isFormatSupported(display, fmt))
                fmt = DRM_FORMAT_RGB888;
            break;
        case HAL_PIXEL_FORMAT_BGRA_8888:
            fmt = DRM_FORMAT_ARGB8888;
            if (!isFormatSupported(display, fmt))
                fmt = DRM_FORMAT_ABGR8888;
            break;
        case HAL_PIXEL_FORMAT_RGBX_8888:
            fmt = DRM_FORMAT_XBGR8888;
            if (!isFormatSupported(display, fmt))
                fmt = DRM_FORMAT_XRGB8888;
            break;
        case HAL_PIXEL_FORMAT_RGBA_8888:
            fmt = DRM_FORMAT_ABGR8888;
            if (!isFormatSupported(display, fmt))
                fmt = DRM_FORMAT_ARGB8888;
            break;
        case HAL_PIXEL_FORMAT_RGB_565:
            fmt = DRM_FORMAT_BGR565;
            if (!isFormatSupported(display, fmt))
                fmt = DRM_FORMAT_RGB565;
            break;
        case HAL_PIXEL_FORMAT_YV12:
            fmt = DRM_FORMAT_YVU420;
            if (!isFormatSupported(display, fmt))
                fmt = DRM_FORMAT_GR88;
            break;
        default:
            ALOGE("Cannot convert hal format to drm format %u", hal_format);
            return -EINVAL;
    }
    if (!isFormatSupported(display, fmt)) {
        ALOGE("Current x11 display doesn't support hal format %u", hal_format);
        return -EINVAL;
    }
    return fmt;
}



static void
finished_computing_scale(struct display *d)
{
    char property[PROPERTY_VALUE_MAX];
    int default_density = 180;
    std::string display_scale = std::to_string(d->scale);
    property_set("openfde.display_scale", display_scale.c_str());
    if (property_get("ro.sf.lcd_density", property, nullptr) <= 0) {
        std::string lcd_density = std::to_string(int(default_density * d->scale));
        property_set("ro.sf.lcd_density", lcd_density.c_str());
    }
}

void choose_width_height(struct display* display, int32_t hint_width, int32_t hint_height) {
    char property[PROPERTY_VALUE_MAX];
    int width = hint_width;
    int height = hint_height;

    // Ignore hint it requested
    if (property_get("persist.openfde.width", property, nullptr) > 0) {
        display->isMaximized = false;
        width = atoi(property);
    }

    if (property_get("persist.openfde.height", property, nullptr) > 0) {
        display->isMaximized = false;
        height = atoi(property);
    }

    display->width = width;
    display->height = height;
}

void
destroy_window(struct window *window, bool is_nvidia, bool keep)
{
    if (is_nvidia)
        x11_hybris_release_window(window);
    if (window && window->display) {
        release_pointer_capture_for_window_locked(window->display, window->xcbwindow);
    }
    if (window->backxpicture) {
        XRenderFreePicture(window->display->x11display, window->backxpicture);
        window->backxpicture = 0;
    }
    if (!window->rects.empty()) {
        window->rects.clear();
    }
    if (!window->crops.empty()) {
        window->crops.clear();
    }
    if (window->backpixmap) {
        XFreePixmap(window->display->x11display, window->backpixmap);
        window->backpixmap = 0;
    }

    if (window->xcbgc) {
        xcb_free_gc(window->display->xcbconnection, window->xcbgc);
        window->xcbgc = 0;
    }
    if (window->dri3_fd > 0) {
        close(window->dri3_fd);
        window->dri3_fd = -1;
    }
    if (window->xpicture) {
        XRenderFreePicture(window->display->x11display, window->xpicture);
        window->xpicture = 0;
    }
     if (window->xcbwindow) {
        ALOGD("destroy window window->xcbwindow: %u", window->xcbwindow);
        for (auto it = window->display->x11_windows->begin(); it != window->display->x11_windows->end(); it++) {
            if (it->second->xcbwindow == window->xcbwindow){
                if (it->first != "Toast" && it->first.find("Application Not Responding:") ==  std::string::npos && !isStartWithSpecialSymbols(it->first)) {
                    ALOGI("destroy window window->xcbwindow: %u Task %s XAutoRepeatOn", window->xcbwindow, it->first.c_str());
                    enable_auto_repeat(window->display->x11display);
                }
            }
        }
        xcb_unmap_window(window->display->xcbconnection, window->xcbwindow);
        xcb_destroy_window(window->display->xcbconnection, window->xcbwindow);
        window->xcbwindow = 0;
    }
    xcb_flush(window->display->xcbconnection);
    if (keep)
        window->isActive = false;
    else
        delete window;
}



// The robust ensure_pipe (with EBADF reopen) lives in
// ../common/scroll_touch_sim.{h,cpp} as sim_ensure_pipe.
// send_key_event / ADD_EVENT macro are also in the common module.
// sim_pointer_button_to_touch_down / _up are also in the common module.

/*static void
pointer_handle_enter(void *data, struct wl_pointer *pointer,
                     uint32_t serial, struct wl_surface *surface,
                     wl_fixed_t, wl_fixed_t)
{
    struct display *display = (struct display *)data;
    display->pointer_surface = surface;
    if (display->cursor_surface){
        display->serial = serial;
        int32_t icon_hotspot_x = property_get_int32("fde.mouse_icon_hotspot_x", 5);
        int32_t icon_hotspot_y = property_get_int32("fde.mouse_icon_hotspot_y", 5);
        wl_pointer_set_cursor(pointer, serial,
                              display->cursor_surface, icon_hotspot_x, icon_hotspot_y);
    }
    //When the cursor is hidden, it will trigger a new hide request in hwcomposer's hwc_prepare.
    display->mouse_icon_addr = 0;
}

static void
pointer_handle_leave(void *data, struct wl_pointer *pointer,
                     uint32_t serial, struct wl_surface *)
{
    struct display *display = (struct display *)data;
    display->pointer_surface = NULL;
    display->mouse_icon_addr = -1;
    if (display->cursor_surface){
        wl_pointer_set_cursor(pointer, serial, NULL, 0, 0);
    }
}
*/

// pointer_cancel_axis_to_two_finger_touch is now
// sim_pointer_cancel_axis_to_two_finger_touch in
// ../common/scroll_touch_sim.{h,cpp}.

// min_scroll_distance / sim_pointer_cancel_axis_to_touch live in
// ../common/scroll_touch_sim.{h,cpp} as sim_min_scroll_distance /
// sim_pointer_cancel_axis_to_touch.

// update_scroll_gear / scroll_gear_multiplier / timer_handler / reset_timer /
// init_timer / pointer_axis_to_touch / sim_pointer_cancel_axis_to_touch all live in
// ../common/scroll_touch_sim.{h,cpp}.


typedef void (*KeyPressCallback)(void *data, xcb_key_press_event_t *event);
typedef void (*KeyReleaseCallback)(void *data, xcb_key_release_event_t *event);
typedef void (*ButtonPressCallback)(void *data, xcb_button_press_event_t *event);
typedef void (*ButtonReleaseCallback)(void *data, xcb_button_release_event_t *event);
typedef void (*MotionNotifyCallback)(void *data, xcb_motion_notify_event_t *event);

typedef struct {
    KeyPressCallback key_press_cb;
    KeyReleaseCallback key_release_cb;
    ButtonPressCallback button_press_cb;
    ButtonReleaseCallback button_release_cb;
    MotionNotifyCallback motion_notify_cb;
} EventDispatcher;

static EventDispatcher dispatcher = {0,0,0,0,0};

void register_key_press_callback(KeyPressCallback cb) { dispatcher.key_press_cb = cb; }
void register_key_release_callback(KeyReleaseCallback cb) { dispatcher.key_release_cb = cb; }
void register_button_press_callback(ButtonPressCallback cb) { dispatcher.button_press_cb = cb; }
void register_button_release_callback(ButtonReleaseCallback cb) { dispatcher.button_release_cb = cb; }
void register_motion_notify_callback(MotionNotifyCallback cb) { dispatcher.motion_notify_cb = cb; }

void on_key_press(void *data, xcb_key_press_event_t *event) {
    ALOGI("x11 keyboard press: keycode=%u\n", event->detail);
    uint32_t key = event->detail - 8;
    if (key == KEY_POWER)
        return;
    struct display* display = (struct display*)data;
    if(key == KEY_CAPSLOCK || key == KEY_NUMLOCK){
        return;
    }
    sim_send_key_event((struct display*)data, key, SIM_KEY_PRESSED);
}

void on_key_release(void *data, xcb_key_release_event_t *event) {
    ALOGI("x11 keyboard release: keycode=%u\n", event->detail);
    uint32_t key = event->detail - 8;
    if (key == KEY_POWER)
        return;
    struct display* display = (struct display*)data;

    if(key == KEY_CAPSLOCK){
        XkbStateRec state;
        XkbGetState(display->x11display, XkbUseCoreKbd, &state);
        bool externalCapsLockState = state.locked_mods & LockMask;
        if (externalCapsLockState) {
            ALOGD("on_key_release External Caps Lock is ON");
        }else{
            ALOGD("on_key_release External Caps Lock is OFF");
        }
        std::scoped_lock caps_lock(display->internalCapsLockStateMutex);
        if(display->internalCapsLockState != externalCapsLockState){
            display->internalCapsLockState = externalCapsLockState;
            ALOGD("on_key_release update display->internalCapsLockState: %d", display->internalCapsLockState);
            sim_send_key_event(display, KEY_CAPSLOCK, SIM_KEY_PRESSED);
            sim_send_key_event(display, KEY_CAPSLOCK, SIM_KEY_RELEASED);
        }
        return;
    }
    if(key == KEY_NUMLOCK){
        XkbStateRec state;
        XkbGetState(display->x11display, XkbUseCoreKbd, &state);
        bool externalNumLockState = state.locked_mods & Mod2Mask;
        if (externalNumLockState) {
            ALOGD("on_key_release External Num Lock is ON");
        }else{
            ALOGD("on_key_release External Num Lock is OFF");
        }
        std::scoped_lock num_lock(display->internalNumLockStateMutex);
        if(display->internalNumLockState != externalNumLockState){
            display->internalNumLockState = externalNumLockState;
            ALOGD("on_key_release update display->internalNumLockState: %d", display->internalNumLockState);
            sim_send_key_event(display, KEY_NUMLOCK, SIM_KEY_PRESSED);
            sim_send_key_event(display, KEY_NUMLOCK, SIM_KEY_RELEASED);
        }
        return;
    }
    sim_send_key_event((struct display*)data, key, SIM_KEY_RELEASED);
}

static void handle_pinch_update(void *data, uint32_t time, wl_fixed_t dx, wl_fixed_t dy, wl_fixed_t scale, wl_fixed_t rotation)
{
    (void) data;
    (void) time;
    (void) dx;
    (void) dy;
    (void) scale;
    (void) rotation;
    struct display* display = (struct display*)data;
    struct input_event event[12];
    struct timespec rt;
    int x, y;
    ssize_t res;
    unsigned int n = 0;

    if(display->display_type == HWC_DISPLAY_PRIMARY){
    if (sim_ensure_pipe(display, INPUT_TOUCH))
            return;
    }else{
        if (sim_ensure_pipe(display, INPUT_TOUCH_EXTERNAL))
            return;
    }

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
       ALOGE("%s:%d error in touch clock_gettime: %s",
            __FILE__, __LINE__, strerror(errno));
    }
    x = wl_fixed_to_int(dx) + display->ptrPrvX;
    y = wl_fixed_to_int(dy) + display->ptrPrvY;


    double iscale = wl_fixed_to_double(scale);
    double irotation = 90;

    int x0 = x - (gesture_scaling_start_distance * iscale * cos(irotation));
    int y0 = y - (gesture_scaling_start_distance * iscale * sin(irotation));
    int x1 = x + (gesture_scaling_start_distance * iscale * cos(irotation));
    int y1 = y + (gesture_scaling_start_distance * iscale * sin(irotation));

    SIM_ADD_EVENT(EV_ABS, ABS_MT_SLOT, 0);
    SIM_ADD_EVENT(EV_ABS, ABS_MT_TRACKING_ID, 0);
    SIM_ADD_EVENT(EV_ABS, ABS_MT_POSITION_X, x0);
    SIM_ADD_EVENT(EV_ABS, ABS_MT_POSITION_Y, y0);
    SIM_ADD_EVENT(EV_ABS, ABS_MT_PRESSURE, 50);
    SIM_ADD_EVENT(EV_SYN, SYN_REPORT, 0);
    SIM_ADD_EVENT(EV_ABS, ABS_MT_SLOT, 1);
    SIM_ADD_EVENT(EV_ABS, ABS_MT_TRACKING_ID, 1);
    SIM_ADD_EVENT(EV_ABS, ABS_MT_POSITION_X, x1);
    SIM_ADD_EVENT(EV_ABS, ABS_MT_POSITION_Y, y1);
    SIM_ADD_EVENT(EV_ABS, ABS_MT_PRESSURE, 50);
    SIM_ADD_EVENT(EV_SYN, SYN_REPORT, 0);

    ALOGI("on_button_release write INPUT_TOUCH");
    if(display->display_type == HWC_DISPLAY_PRIMARY){
        res = write(display->input_fd[INPUT_TOUCH], &event, sizeof(event));
    }else{
        res = write(display->input_fd[INPUT_TOUCH_EXTERNAL], &event, sizeof(event));
    }

    if (res < sizeof(event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));

}


// pointer_axis_to_touch is now sim_pointer_axis_to_touch in
// ../common/scroll_touch_sim.{h,cpp}.


static void
x11_pointer_handle_axis(void *data,  uint32_t axis, int value)
{
    struct display* display = (struct display*)data;
    // Track the display that owns the current scroll session so the gear-based
    // wheel timer (in the common sim module) drips to the correct (possibly
    // external) display.
    sim_set_display(display);
    int touchMove = display->reverseScroll ? wl_fixed_to_int(value) : -wl_fixed_to_int(value);
    if (display->wheelEvtIsDiscrete) {
        touchMove *= 6;
    }

    struct input_event event[2];
    struct timespec rt;
    ssize_t res;
    unsigned int move, n = 0;
    double fVal = wl_fixed_to_double(value) / 10.0f;
    double step = 1.0f;

    if (sim_ensure_pipe(display, INPUT_POINTER))
        return;


    if (!display->reverseScroll) {
        fVal = -fVal;
    }

    if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) {
        display->wheelAccumulatorY += fVal;
        if (std::abs(display->wheelAccumulatorY) < step)
            return;
        move = (int)(display->wheelAccumulatorY / step);
        display->wheelAccumulatorY = display->wheelEvtIsDiscrete ? 0 :
                                     std::fmod(display->wheelAccumulatorY, step);
    } else {
        display->wheelAccumulatorX += fVal;
        if (std::abs(display->wheelAccumulatorX) < step)
            return;
        move = (int)(display->wheelAccumulatorX / step);
        display->wheelAccumulatorX = display->wheelEvtIsDiscrete ? 0 :
                                     std::fmod(display->wheelAccumulatorX, step);
    }

    if(property_get_bool("fde.click_as_touch", false)){
        if(display->ctrl_key_pressed){
            if(!display->axis_simulation_two_finger_started){
                display->axis_simulation_two_finger_started = true;
                if(touchMove > 0){
                    gesture_scaling_start_distance = GESTURE_SCALING_UP_START_DISTANCE;
                    gesture_scaling_stride = GESTURE_SCALING_UP_STRIDE;
                }else{
                    gesture_scaling_start_distance = GESTURE_SCALING_DOWN_START_DISTANCE;
                    gesture_scaling_stride = GESTURE_SCALING_DOWN_STRIDE;
                }
            }
            if(touchMove > 0){
                display->gesture_scale += gesture_scaling_stride;
            }else{
                display->gesture_scale -= gesture_scaling_stride;
                if(display->gesture_scale < gesture_scaling_stride){
                    display->gesture_scale = 5;
                }
            }
            if(display->lastAxisEventNanoSeconds != 0){
                sim_pointer_cancel_axis_to_touch(display, true, true);
            }
            handle_pinch_update(data,0,0,0,display->gesture_scale,0);
        }else{
            if(display->axis_simulation_two_finger_started){
                sim_pointer_cancel_axis_to_two_finger_touch(display);
            }
            // The common module handles gear detection, scaled accumulation,
            // and arms the drip-timer.
            sim_record_wheel_event(
                axis == WL_POINTER_AXIS_VERTICAL_SCROLL, touchMove);
        }
    }else{
        if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
            ALOGE("%s:%d error in touch clock_gettime: %s",
                  __FILE__, __LINE__, strerror(errno));
        }
        SIM_ADD_EVENT(EV_REL, (axis == WL_POINTER_AXIS_VERTICAL_SCROLL)
              ? REL_WHEEL : REL_HWHEEL, move);
        SIM_ADD_EVENT(EV_SYN, SYN_REPORT, 0);

        ALOGD("x11_pointer_handle_axis write INPUT_POINTER");
        res = write(display->input_fd[INPUT_POINTER], &event, sizeof(event));

        if (res < sizeof(event))
            ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
    }
}

static bool
is_x11_touch_begin(struct display *display)
{
    for (int i = 0; i < MAX_TOUCHPOINTS; i++) {
        if (display->touch_id[i] != -1) {
            return true;
        }
    }
    return false;
}


void on_button_press(void *data, xcb_button_press_event_t *xcb_button_event) {
    ALOGI("on_button_press: botton=%u, position=(%d, %d)\n",
           xcb_button_event->detail, xcb_button_event->event_x, xcb_button_event->event_y);
    struct display* display = (struct display*)data;
    if(is_x11_touch_begin(display)){
        ALOGI("on_button_press x11 touch started return");
        return;
    }
    if(xcb_button_event->detail == XCB_BUTTON_INDEX_4 || xcb_button_event->detail == XCB_BUTTON_INDEX_5
       || xcb_button_event->detail == 6 || xcb_button_event->detail == 7){
        ALOGD("on_button_press %d return", xcb_button_event->detail);
        sim_reset_timer();
        return;
    }
    ALOGI("display->ptrPrvX: %d, display->ptrPrvY: %d", display->ptrPrvX, display->ptrPrvY);
    if(xcb_button_event->detail == XCB_BUTTON_INDEX_1){
        property_set("fde.axis_converting_touch", "false");
        display->mouse_left_btn_pressed = true;
        g_left_button_dragging.store(true);
        last_display_id = property_get_int32("fde.last_display_id", 0);
    }

    sim_pointer_cancel_axis_to_touch(display, false, true);
    if(display->axis_simulation_two_finger_started){
        sim_pointer_cancel_axis_to_two_finger_touch(display);
    }

    // Left button convert to touch event, right button reserved mouse event
    if ( xcb_button_event->detail != 2 &&
            ((xcb_button_event->detail == 1 && property_get_bool("fde.click_as_touch", false)) || display->isTouchDown)
            && !display->isMouseLeftDown
    ) {
        struct timespec rt;
        if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
            ALOGE("%s:%d error in touch clock_gettime: %s",
                   __FILE__, __LINE__, strerror(errno));
        }
      // convert pointer event to touch event
        sim_pointer_button_to_touch_down(display);
    } else {
        struct input_event event[2];
        struct timespec rt;
        ssize_t res;
        unsigned int n = 0;

        if (sim_ensure_pipe(display, INPUT_POINTER))
            return;

        if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
            ALOGE("%s:%d error in touch clock_gettime: %s",
                   __FILE__, __LINE__, strerror(errno));
        }
        if(xcb_button_event->detail == 1){
            display->isMouseLeftDown = true;
            ALOGD("on_button_press isMouseLeftDown set true");
        }

        uint32_t button = 0;
        switch(xcb_button_event->detail){
            case XCB_BUTTON_INDEX_1:
                button = BTN_LEFT;
                break;
            case XCB_BUTTON_INDEX_3:
                button = BTN_RIGHT;
                break;
            case XCB_BUTTON_INDEX_2:
                button = BTN_MIDDLE;
                break;
        }
        if(button != 0){
            SIM_ADD_EVENT(EV_KEY, button, 1);
            SIM_ADD_EVENT(EV_SYN, SYN_REPORT, 0);
            ALOGD("on_button_press write INPUT_POINTER");
            res = write(display->input_fd[INPUT_POINTER], &event, sizeof(event));
        }
    }
}

void on_button_release(void *data, xcb_button_release_event_t *xcb_button_event) {
    struct display* display = (struct display*)data;
    // release 可能投递给与 press 不同的 display;进程级拖动标志必须在这里清,
    // 否则强推会一直被抑制或残留。先保存状态,供下面补最后的 ABS 同步使用。
    const bool wasDragging = (xcb_button_event->detail == XCB_BUTTON_INDEX_1)
            && g_left_button_dragging.load();
    if(xcb_button_event->detail == XCB_BUTTON_INDEX_1){
        g_left_button_dragging.store(false);
    }
    if(is_x11_touch_begin(display)){
        ALOGI("on_button_release x11 touch started return");
        return;
    }
    if(xcb_button_event->detail == XCB_BUTTON_INDEX_4 || xcb_button_event->detail == XCB_BUTTON_INDEX_5){
        uint32_t axis = 0;
        int value = (xcb_button_event->detail == XCB_BUTTON_INDEX_4) ? -SCROLLING_STRIDE : SCROLLING_STRIDE;
        display->wheelEvtIsDiscrete = true;
        x11_pointer_handle_axis(data, axis, value);
        return;
    }else if(xcb_button_event->detail == 6 || xcb_button_event->detail == 7){
        uint32_t axis = 1;
        int value = (xcb_button_event->detail == 6) ? -SCROLLING_STRIDE : SCROLLING_STRIDE;
        display->wheelEvtIsDiscrete = true;
        x11_pointer_handle_axis(data, axis, value);
        return;
    }
    sim_pointer_cancel_axis_to_touch(display, false, true);
    if(display->axis_simulation_two_finger_started){
        sim_pointer_cancel_axis_to_two_finger_touch(display);
    }

    // Left button convert to touch event, right button reserved mouse event
    if(((xcb_button_event->detail == 1 && property_get_bool("fde.click_as_touch", false)) || display->isTouchDown) && !display->isMouseLeftDown) {
        // convert pointer event to touch event
        sim_pointer_button_to_touch_up(display);
    }else{
        struct input_event event[4];
        struct timespec rt;
        ssize_t res;
        unsigned int n = 0;

        if (sim_ensure_pipe(display, INPUT_POINTER))
            return;

        //if (!display->pointer_surface)
        //    return;

        if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
            ALOGE("%s:%d error in touch clock_gettime: %s",
                   __FILE__, __LINE__, strerror(errno));
        }
        if(xcb_button_event->detail == 1){
            display->isMouseLeftDown = false;
        }

        uint32_t button = 0;
        switch(xcb_button_event->detail){
            case XCB_BUTTON_INDEX_1:
                button = BTN_LEFT;
                display->mouse_left_btn_pressed = false;
                // 松开左键时不再 warp 光标。强推方案下跨屏由 motion 路径的
                // 大 REL_X 完成,这里的回拉只会造成用户可见的回弹。
                break;
            case XCB_BUTTON_INDEX_3:
                button = BTN_RIGHT;
                break;
            case XCB_BUTTON_INDEX_2:
                button = BTN_MIDDLE;
                break;
        }
        if(button != 0){
            if (wasDragging) {
                // 松手前补一次与 motion 相同的 ABS 坐标同步。button 事件的
                // pointerCoords 在 CursorInputMapper 里是清空的,若不补 ABS,
                // 最终落点完全取决于拖动期间混合坐标系累积出来的内部位置,
                // 光标就会偏离按下标题栏的那一点。
                int x = xcb_button_event->event_x;
                int y = xcb_button_event->event_y;
                x = int(x * display->x11_to_aosp_scale_x);
                y = int(y * display->x11_to_aosp_scale_y);
                int android_abs_x = x;
                const int currentDisplayId = property_get_int32("fde.last_display_id", 0);
                if (last_display_id != currentDisplayId) {
                    if (display->display_type == HWC_DISPLAY_PRIMARY && currentDisplayId != 0) {
                        android_abs_x = x - display->width;
                    } else if (display->display_type == HWC_DISPLAY_EXTERNAL
                            && currentDisplayId == 0) {
                        android_abs_x = x + property_get_int32("openfde.display_width", 0);
                    }
                }
                SIM_ADD_EVENT(EV_ABS, ABS_X, android_abs_x);
                SIM_ADD_EVENT(EV_ABS, ABS_Y, y);
                ALOGI("x11 release final abs: local=(%d,%d) abs_x=%d display=%d drag=%d->%d",
                      x, y, android_abs_x, display->display_type,
                      last_display_id, currentDisplayId);
            }
            SIM_ADD_EVENT(EV_KEY, button, 0);
            SIM_ADD_EVENT(EV_SYN, SYN_REPORT, 0);
            res = write(display->input_fd[INPUT_POINTER], &event,
                        n * sizeof(struct input_event));
        }
    }
}

// x11 跨屏对齐改为 wayland 式"强推"：物理屏与 Android 焦点屏不一致时,
// 在同一批事件里注入带方向的大 REL_X,逼 InputFlinger 的 unconsumedDelta
// 沿真实方向切屏;ABS 仍是本屏局部坐标,负责切屏后的精确落点。
// 不再调用 xcb_warp_pointer 把光标拉回旧屏——拉回与用户继续推形成拉锯,
// 是 x11 端"回弹/卡顿"的根源。
static int g_last_motion_display = -1;   // 上一次收到 motion 的物理 display 类型
static bool g_cross_pending = false;     // 本轮跨屏尚未注入首帧
static int g_cross_boost_frames = 0;     // 跨屏后允许强推的剩余帧数(防异常 display id 持续推)

void on_motion_notify(void *data, xcb_motion_notify_event_t *xcb_event) {
    struct display* display = (struct display*)data;
    //ALOGI("display->ptrPrvX: %d, display->ptrPrvY: %d", display->ptrPrvX, display->ptrPrvY);
    //ALOGI("x11 mouse move: position=(%d, %d)\n",
     //      event->event_x, event->event_y);
    //ALOGI("鼠标移动: 窗口坐标 (%d, %d) -> 屏幕坐标 (%d, %d)\n", event->event_x, event->event_y, event->root_x, event->root_y);
    if(display->axis_simulation_two_finger_started){
        return;
    }
    int x, y;

    if (sim_ensure_pipe(display, INPUT_POINTER)){
        return;
    }

    x = xcb_event->event_x;
    y = xcb_event->event_y;
    ALOGD("on_motion_notify xcb_event->root_x: %d, xcb_event->root_y: %d, xcb_event->same_screen: %d", xcb_event->root_x, xcb_event->root_y, xcb_event->same_screen);

    // 物理跨屏检测。x11 每个 display 一个全屏窗口,事件只投递给指针所在
    // 屏的 event_loop_thread,所以"上一次与本次 motion 来自不同 display"
    // 就是可靠的物理跨屏信号,不再依赖 root_x 与 openfde.display_width 的
    // 比较(那个判据在单屏 + 双 x11 monitor 场景下会误判)。
    const bool cross_enabled = g_android_external_display_open.load();
    if (cross_enabled && g_last_motion_display != -1
            && g_last_motion_display != display->display_type) {
        g_cross_pending = true;
        // 拖动期间不备强推额度:大 REL_X 会让 PointerController 反复
        // setDisplayViewport,窗口跟着上下抖,且松手后位置对不上标题栏。
        g_cross_boost_frames = g_left_button_dragging.load() ? 0 : 12;
        ALOGI("x11 physical cross: %d -> %d (drag=%d)",
              g_last_motion_display, display->display_type,
              g_left_button_dragging.load() ? 1 : 0);
    }
    g_last_motion_display = display->display_type;

    x = int(x * display->x11_to_aosp_scale_x);
    y = int(y * display->x11_to_aosp_scale_y);
    struct timespec rt;
    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
        ALOGE("%s:%d error in touch clock_gettime: %s",
            __FILE__, __LINE__, strerror(errno));
        return;
    }

    nsecs_t now = rt.tv_sec * 1000000000LL + rt.tv_nsec;

    //downclocking and batch processing logic
    const nsecs_t MIN_INTERVAL = 16 * 1000000LL;

    //Cumulative movement
    int dx = x - display->ptrPrvX;
    int dy = y - display->ptrPrvY;

    display->accumulated_relx += dx;
    display->accumulated_rely += dy;
    display->pending_move = true;

    // If the time has not yet arrived, the data will be accumulated but not sent.
    if (now - display->last_mouse_send_time < MIN_INTERVAL) {
        display->ptrPrvX = x;
        display->ptrPrvY = y;
        return;
    }


    if (display->isTouchDown) {
        display->ptrPrvX = x;
        display->ptrPrvY = y;
        sim_pointer_button_to_touch_down(display);
        // Reset Accumulation
        display->accumulated_relx = 0;
        display->accumulated_rely = 0;
        display->pending_move = false;
        display->last_mouse_send_time = now;
        return;
    }

    if (display->pending_move && sim_pointer_cancel_axis_to_touch(display, false, false)) {
        struct input_event event[5];
        ssize_t res;
        unsigned int n = 0;

        int android_abs_x = x;
        // 必须用进程级拖动标志:跨屏后 motion 会落到目标 display 的线程,
        // 那里 mouse_left_btn_pressed 仍是 false,per-display 判据会让 ABS_X
        // 修正失效,窗口跑到另一屏而 ABS 仍指向旧屏,光标与窗口分家。
        if(g_left_button_dragging.load()){
            //Android跨屏了
            if(last_display_id != property_get_int32("fde.last_display_id", 0)){
                //起始屏幕是主屏
                if(display->display_type == HWC_DISPLAY_PRIMARY){
                    //Android焦点在扩展屏
                    if(property_get_int32("fde.last_display_id", 0) != 0){
                        android_abs_x = x - display->width;
                    }
                }
                //起始屏幕是扩展屏
                if(display->display_type == HWC_DISPLAY_EXTERNAL){
                    //Android焦点在主屏
                    if(property_get_int32("fde.last_display_id", 0) == 0){
                        android_abs_x = x + property_get_int32("openfde.display_width", 0);
                    }
                }
            }
        }
        // 不再根据 root_x 与 openfde.display_width 比较去 warp 光标。
        // 单屏时 x11 两块物理屏同属一个 Android 主屏,越过 root_x 边界只是
        // 普通移动;双屏时跨屏对齐交给下面的强推 REL 完成。

        if(display->accumulated_relx != 0){
            relx = display->accumulated_relx;
        }else if(x > 0 && display->width - x > 1){
            relx = 0;
        }else{
            if(abs(prev_relx) > 3){
                relx = prev_relx;
            }else{
                relx = prev_relx > 0 ? 3 : -3;
            }
        }
        if(display->accumulated_rely != 0){
            rely = display->accumulated_rely;
        }else if(y > 0 && display->height - y > 1){
            rely = 0;
        }else{
            if(abs(prev_rely) > 3){
                rely = prev_rely;
            }else{
                rely = prev_rely > 0 ? 3 : -3;
            }
        }

        int inject_relx = (int)relx;
        int inject_rely = (int)rely;
        // 外部屏相对主屏的方向由 x11 HWC 写入,Android 拓扑已按同一值
        // 重排。水平布局推 REL_X,垂直布局推 REL_Y,符号必须与拓扑一致。
        // 提到 cross_enabled 块外,拖动期间的 REL_Y 限幅也需要 vertical。
        char pos_prop[PROPERTY_VALUE_MAX] = {0};
        property_get("openfde.external_position", pos_prop, "right");
        const bool vertical = (strcmp(pos_prop, "top") == 0
                           || strcmp(pos_prop, "bottom") == 0);
        const bool external_positive = (strcmp(pos_prop, "right") == 0
                                    || strcmp(pos_prop, "bottom") == 0);
        if (cross_enabled) {
            const bool phys_on_primary = (display->display_type == HWC_DISPLAY_PRIMARY);
            const bool android_on_primary = (property_get_int32("fde.last_display_id", 0) == 0);

            if (g_cross_pending) {
                // 跨屏首帧的局部差值是"从上一屏边缘跳到本屏边缘"的假位移,
                // 用恰好越过边缘的小位移替代,确保 unconsumedDelta 方向正确。
                const bool entering_external = !phys_on_primary;
                const bool move_positive = external_positive ? entering_external : !entering_external;
                if (vertical) {
                    inject_rely = move_positive ? 8 : -8;
                    inject_relx = 0;
                } else {
                    inject_relx = move_positive ? 8 : -8;
                    inject_rely = 0;
                }
                g_cross_pending = false;
                ALOGI("x11 cross first frame: entering %s, pos=%s, axis=%s, delta=%d",
                      entering_external ? "external" : "primary", pos_prop,
                      vertical ? "Y" : "X", vertical ? inject_rely : inject_relx);
            }
            // 分叉兜底:物理屏与 Android 焦点屏不一致时,在同批事件里叠加
            // 一个大位移,逼 InputFlinger 沿真实方向切屏。ABS 恒为本屏局部
            // 坐标,切屏后的落点由同批/后续 ABS 精确纠正。
            // 帧数上限防止某个异常 fde.last_display_id(例如 7)导致一直推。
            if (g_cross_boost_frames > 0 && phys_on_primary != android_on_primary
                    && !g_left_button_dragging.load()) {
                const bool push_to_external = !phys_on_primary;
                const bool push_positive = external_positive ? push_to_external : !push_to_external;
                const int boost = push_positive ? 4500 : -4500;
                if (vertical) {
                    inject_rely += boost;
                } else {
                    inject_relx += boost;
                }
                g_cross_boost_frames--;
                ALOGI("x11 boost cross: phys=%s android=%s pos=%s axis=%s delta=%d frames=%d",
                      phys_on_primary ? "primary" : "external",
                      android_on_primary ? "primary" : "external",
                      pos_prop, vertical ? "Y" : "X", vertical ? inject_rely : inject_relx,
                      g_cross_boost_frames);
            }
        }
        if (g_left_button_dragging.load()) {
            // 拖动期间限制每帧 REL 的相对位移:太小(±8)会让窗口跟不上
            // 物理光标,太大又会在跨屏瞬间把窗口推到目标屏边缘。用可调
            // 上限兜底,ABS 仍由 root 坐标重建负责精确落点。
            int limit = property_get_int32("persist.openfde.drag_rel_limit", 128);
            if (limit <= 0) limit = 128;
            inject_relx = std::max(-limit, std::min(limit, inject_relx));
            // 垂直布局(上下拓扑)下强推走 REL_Y,同样需要限幅:±4500 会让
            // PointerController 反复 setDisplayViewport,窗口上下抖动且松手
            // 落点错位。水平布局沿用原行为,不对 REL_Y 做处理。
            if (vertical) {
                inject_rely = std::max(-limit, std::min(limit, inject_rely));
            }
        }

        SIM_ADD_EVENT(EV_ABS, ABS_X, android_abs_x);
        SIM_ADD_EVENT(EV_ABS, ABS_Y, y);
        SIM_ADD_EVENT(EV_REL, REL_X, inject_relx);
        SIM_ADD_EVENT(EV_REL, REL_Y, inject_rely);
        SIM_ADD_EVENT(EV_SYN, SYN_REPORT, 0);

        if(relx != 0){
            prev_relx = relx;
        }
        if(rely != 0){
            prev_rely = rely;
        }
        display->ptrPrvX = x;
        display->ptrPrvY = y;

        ALOGD("on_motion_notify write INPUT_POINTER, relx: %f, rely: %f", relx, rely);
        res = write(display->input_fd[INPUT_POINTER], &event, sizeof(event));

        if (res < sizeof(event))
            ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));

        // Reset Accumulation
        display->accumulated_relx = 0;
        display->accumulated_rely = 0;
        display->pending_move = false;
        display->last_mouse_send_time = now;


    }

    last_root_x = xcb_event->root_x;
    last_root_y = xcb_event->root_y;
}

bool isValidInteger(const std::string& str) {
    if (str.empty()) return false;
    size_t pos = 0;
    if (str[0] == '-' || str[0] == '+') pos = 1;
    if (pos == str.size()) return false;
    for (size_t i = pos; i < str.size(); ++i) {
        if (!std::isdigit(str[i])) return false;
    }
    return true;
}

void set_ic_values_callback(xcb_xim_t *im, xcb_xic_t ic, void *user_data) {
    ALOGD("set ic %d done\n", ic);
    (void) im;
    (void) ic;
    (void) user_data;
}


void update_spot_location(xcb_xim_t *im, xcb_xic_t ic, xcb_point_t spot) {
    if(!im){
        ALOGE("error im is null.");
        return;
    }
    xcb_xim_nested_list nested =
        xcb_xim_create_nested_list(im, XCB_XIM_XNSpotLocation, &spot, NULL);
    xcb_xim_set_ic_values(im, ic, set_ic_values_callback, NULL,
                              XCB_XIM_XNPreeditAttributes, &nested, NULL);
    free(nested.data);
}

// send_multi_touch_frame / get_touch_id / flush_touch_id all live in
// ../common/scroll_touch_sim.{h,cpp}.

 static void
 touch_handle_down(void *data, uint32_t id, int x, int y)
 {
     struct display* display = (struct display*)data;

     x = int(x * display->x11_to_aosp_scale_x);
     y = int(y * display->x11_to_aosp_scale_y);

     int slot = sim_get_touch_id(display, id);
     if (slot < 0) return;

     display->touch_x[slot] = x;
     display->touch_y[slot] = y;
     display->touch_changed[slot] = true;

     ALOGI("touch_handle_down slot=%d id=%d x=%d y=%d", slot, id, x, y);
     sim_send_multi_touch_frame(display);
 }

 static void
 touch_handle_motion(void *data, uint32_t id, int x, int y)
 {
    struct display* display = (struct display*)data;

    x = int(x * display->x11_to_aosp_scale_x);
    y = int(y * display->x11_to_aosp_scale_y);

    int slot = sim_get_touch_id(display, id);
    if (slot < 0) return;
    struct timespec rt;
    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
       ALOGE("%s:%d error in touch clock_gettime: %s",
            __FILE__, __LINE__, strerror(errno));
    }

    nsecs_t now = rt.tv_sec * 1000000000LL + rt.tv_nsec;

    const nsecs_t MIN_INTERVAL = 8 * 1000000LL;

    if (now - display->last_touch_frame_time < MIN_INTERVAL) {
        display->touch_x[slot] = x;
        display->touch_y[slot] = y;
        display->touch_changed[slot] = true;
        return;
    }

    display->touch_x[slot] = x;
    display->touch_y[slot] = y;
    display->touch_changed[slot] = true;

    display->last_touch_frame_time = now;

    ALOGD("touch_handle_motion slot=%d id=%d x=%d y=%d", slot, id, x, y);
    sim_send_multi_touch_frame(display);
 }

 static void
 touch_handle_up(void *data, uint32_t id)
 {
     struct display* display = (struct display*)data;
     int slot = sim_release_touch_id(display, id);
     if (slot < 0) return;

     ALOGI("touch_handle_up slot=%d id=%d", slot, id);
 }

static void
touch_handle_cancel(void *data)
{
    struct display* display = (struct display*)data;
    struct input_event event[6];
    struct timespec rt;
    ssize_t res;
    unsigned int n;
    int i, id;

    if(display->display_type == HWC_DISPLAY_PRIMARY){
    if (sim_ensure_pipe(display, INPUT_TOUCH))
        return;
    }else{
        if (sim_ensure_pipe(display, INPUT_TOUCH_EXTERNAL))
            return;
    }

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
       ALOGE("%s:%d error in touch clock_gettime: %s",
            __FILE__, __LINE__, strerror(errno));
    }

    // Cancel all touch points.
    for (i = 0; i < MAX_TOUCHPOINTS; i++) {
        if (display->touch_id[i] != -1) {
            id = display->touch_id[i];
            display->touch_id[i] = -1;

            n = 0;
            // Turn finger into palm.
            SIM_ADD_EVENT(EV_ABS, ABS_MT_SLOT, i);
            SIM_ADD_EVENT(EV_ABS, ABS_MT_TOOL_TYPE, MT_TOOL_PALM);
            SIM_ADD_EVENT(EV_SYN, SYN_REPORT, 0);
            // Lift off.
            SIM_ADD_EVENT(EV_ABS, ABS_MT_TOOL_TYPE, MT_TOOL_FINGER);
            SIM_ADD_EVENT(EV_ABS, ABS_MT_TRACKING_ID, -1);
            SIM_ADD_EVENT(EV_SYN, SYN_REPORT, 0);

            if(display->display_type == HWC_DISPLAY_PRIMARY){
                res = write(display->input_fd[INPUT_TOUCH], &event, sizeof(event));
            }else{
                res = write(display->input_fd[INPUT_TOUCH_EXTERNAL], &event, sizeof(event));
            }
            if (res < sizeof(event))
                ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
        }
    }
}

static xcb_atom_t get_atom(xcb_connection_t *conn, const char *name) {
    xcb_intern_atom_cookie_t cookie = xcb_intern_atom(conn, 0, strlen(name), name);
    xcb_intern_atom_reply_t *reply = xcb_intern_atom_reply(conn, cookie, NULL);
    if (!reply) {
        ALOGE("Failed to get atom %s\n", name);
        return 0;
    }
    xcb_atom_t atom = reply->atom;
    free(reply);
    return atom;
}

static void set_window_state(xcb_connection_t *conn, xcb_window_t window, xcb_window_t root,
                             xcb_atom_t net_wm_state_atom, xcb_atom_t state_atom, int action) {
    // action: 1 = add, 0 = remove
    xcb_client_message_event_t event = {0};
    event.response_type = XCB_EVENT_RESPONSE_TYPE | XCB_CLIENT_MESSAGE;
    event.format = 32;
    event.sequence = 0;
    event.window = window;
    event.type = net_wm_state_atom;
    event.data.data32[0] = action;  // 1: add, 0: remove
    event.data.data32[1] = state_atom;
    event.data.data32[2] = 0;  // No second state
    event.data.data32[3] = 1;  // Source: normal application
    event.data.data32[4] = 0;  // Timestamp or something

    xcb_send_event(conn, 0, root, XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                   (const char *)&event);
    xcb_flush(conn);
}

static void toggle_fullscreen_windowed(xcb_connection_t *conn, xcb_window_t window, xcb_window_t root,
                                      xcb_atom_t net_wm_state_atom, bool *is_fullscreen,
                                      struct display *display) {
    xcb_atom_t fullscreen_atom = get_atom(conn, "_NET_WM_STATE_FULLSCREEN");

    if (*is_fullscreen) {
        // from fullscreen to windowed
        set_window_state(conn, window, root, net_wm_state_atom, fullscreen_atom, 0);  // exit fullscreen
        add_title(conn, window);
        // Key point: Offset the Y position downwards to ensure the title bar is visible (not covered by the top panel).
        uint32_t pos_mask = XCB_CONFIG_WINDOW_Y;
        uint32_t pos_values[] = { (uint32_t)(display->primary_y)};
        xcb_configure_window(conn, window, pos_mask, pos_values);

        ALOGD("Switch to windowed mode: The title bar is visible and can be dragged to the secondary screen.");
        *is_fullscreen = false;
    } else {
        // from windowed to fullscreen
        remove_title(conn, window);
        set_window_state(conn, window, root, net_wm_state_atom, fullscreen_atom, 1);  // enter fullscreen
        *is_fullscreen = true;
    }
    xcb_flush(conn);
}

// Stretches the AOSP-sized back buffer to the fullscreen window and pins the
// window size hints to the fullscreen size. Must be re-applied whenever the
// AOSP resolution or the monitor's virtual size changes.
void x11_apply_window_scale(struct display *display, struct window *window)
{
    XTransform t;
    memset(&t, 0, sizeof(t));
    t.matrix[0][0] = XDoubleToFixed(display->x11_to_aosp_scale_x);
    t.matrix[1][1] = XDoubleToFixed(display->x11_to_aosp_scale_y);
    t.matrix[2][2] = XDoubleToFixed(1.0);
    XRenderSetPictureTransform(display->x11display, window->backxpicture, &t);
    x11_set_scale_filter(display->x11display, window->backxpicture,
                         display->x11_to_aosp_scale_x, display->x11_to_aosp_scale_y);
}

static void x11_apply_size_hints(struct display *display, struct window *window)
{
    xcb_size_hints_t hints;
    memset(&hints, 0, sizeof(hints));
    hints.flags = XCB_ICCCM_SIZE_HINT_P_MIN_SIZE | XCB_ICCCM_SIZE_HINT_P_MAX_SIZE;
    hints.min_width = hints.max_width = display->virtual_width;
    hints.min_height = hints.max_height = display->virtual_height;
    xcb_change_property(display->xcbconnection, XCB_PROP_MODE_REPLACE,
                        window->xcbwindow, XCB_ATOM_WM_NORMAL_HINTS,
                        XCB_ATOM_WM_SIZE_HINTS, 32, sizeof(hints) / 4, &hints);
}

// Guards the shared placement decision/version and serializes apply execution.
// Only the PRIMARY event thread subscribes to RandR and decides topology; the
// EXTERNAL thread reads the version and applies on its own event thread via the
// self-pipe. The snapshot is used for the stability guard, direction publishing
// and target selection -- not for final geometry or fullscreen hint.
// XCB calls stay on each display's owning thread (thread-affine).
static std::mutex g_topology_recalc_mutex;

// ONE placement decision for BOTH displays, guarded by g_topology_recalc_mutex.
// Monitor targets are resolved once from a single snapshot in handle_screen_change
// and stored here, so decision and execution cannot diverge. Geometry/fullscreen
// hint still use ONE fresh RandR observation on each owning display thread (XCB
// calls are thread-affine).
struct PlacementDecision {
    int version = 0;
    int decision = 0;        // [TOPO#N] diagnostics id
    int target[2] = {0, 0};  // slot 0 = PRIMARY, slot 1 = EXTERNAL
};
static PlacementDecision g_placement_decision;
static int g_placement_version = 0;

// A deferred topology decision must never silently disappear: X11 can emit a
// transient one-CRTC / mirrored state while the primary output is switching,
// and no further RandR event is guaranteed once the layout settles. The PRIMARY
// event thread owns the backoff; other threads only raise the request flag.
static std::atomic<bool> g_topology_recheck_requested{false};
static std::atomic<int64_t> g_topology_recheck_after_ms{0};
// Delay used for the latest request, so the settled gate can log the true quiet
// duration even when the request came from a transient-state retry backoff.
static std::atomic<int> g_topology_recheck_delay_ms{0};
// A request raised while a decision is running must survive that decision:
// e.g. a newly created external display may raise it after the snapshot was
// taken, so the decision that just finished must not clear the new request.
static std::atomic<uint32_t> g_topology_recheck_seq{0};
static int g_topology_recheck_backoff = 0;
static const int TOPOLOGY_RECHECK_BASE_MS = 250;
static const int TOPOLOGY_RECHECK_MAX_BACKOFF = 3;

// RandR emits bursts while dragging a monitor or switching the primary output.
// Do NOT decide or move windows on the first event of a burst: the X server may
// still be re-ordering its Xinerama screens, so an EWMH fullscreen hint sent at
// that point is interpreted against the old ordering and both windows end up on
// the opposite monitors (the "放反" symptom). RandR events now only mark the
// topology dirty; the PRIMARY event thread takes ONE snapshot and applies once
// after the layout has been quiet for this long. Larger than the 180ms publish
// debounce so RandR primary, Xinerama ordering and the WM have all settled.
static const int TOPOLOGY_SETTLE_MS = 800;

static int64_t monotonic_ms_now()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

static void request_topology_recheck(int delay_ms)
{
    g_topology_recheck_seq.fetch_add(1);
    g_topology_recheck_delay_ms.store(delay_ms);
    g_topology_recheck_after_ms.store(monotonic_ms_now() + delay_ms);
    g_topology_recheck_requested.store(true);
    ALOGI("topology re-check requested (delay=%dms)", delay_ms);
}

static void clear_topology_recheck()
{
    g_topology_recheck_requested.store(false);
    g_topology_recheck_after_ms.store(0);
    g_topology_recheck_delay_ms.store(0);
    g_topology_recheck_backoff = 0;
}

void x11_request_topology_recheck()
{
    request_topology_recheck(TOPOLOGY_SETTLE_MS);
}

// Set once the external display is fully created, cleared before it is torn
// down; lets the PRIMARY thread deliver placement tasks through the self-pipe.
static std::atomic<struct display *> g_external_display{nullptr};

static void apply_placement_locked(struct display *display, const PlacementDecision *decision);

static void handle_screen_change(struct display *display)
{
    const uint32_t recheck_seq = g_topology_recheck_seq.load();

    // Let the backend react to monitor topology changes (e.g. auto-close the
    // Android external display when it becomes unsupported). Only the primary
    // display carries the hook, so this always runs on the primary event thread.
    // This call may destroy the external display and JOIN its event thread;
    // that thread can itself be waiting on g_topology_recalc_mutex below, so it
    // must run BEFORE we take the lock (otherwise: deadlock).
    if (display->on_external_unsupported) {
        display->on_external_unsupported(display->external_unsupported_userdata);
    }

    std::lock_guard<std::mutex> recalc_lock(g_topology_recalc_mutex);

    // ONE snapshot, ONE decision for BOTH displays: one version and consistent
    // decision-level targets. Overlap avoidance comes from single RandR
    // subscription (only PRIMARY decides) plus the deferred retry below. Final
    // geometry/hint are re-read in apply_placement_locked(), not from this
    // snapshot.
    TopologySnapshot snap;
    if (!collect_topology_snapshot(display, &snap)) {
        ALOGE("Failed to collect topology snapshot after hotplug");
        if (g_android_external_display_open.load()) {
            request_topology_recheck(TOPOLOGY_RECHECK_BASE_MS);
        }
        return;
    }

    // Switching the primary output makes some X drivers momentarily drop one
    // CRTC or stack both CRTCs at the same geometry. In either transient state
    // a placement decision would assign both displays to the same monitor
    // (monitor_index_for() falls back to primary when count < 2, and identical
    // geometries look overlapped even on distinct CRTCs) -- exactly the
    // "both Android screens on one X11 monitor" symptom. Keep the previous,
    // already separated placement and schedule a guaranteed re-check on the
    // PRIMARY event thread; a later RandR event is not guaranteed.
    if (g_android_external_display_open.load()) {
        bool unsettled = (snap.count < 2);
        if (!unsettled) {
            bool same_geometry = true;
            for (int i = 1; i < snap.count; i++) {
                if (snap.monitors[i].x != snap.monitors[0].x ||
                    snap.monitors[i].y != snap.monitors[0].y) {
                    same_geometry = false;
                    break;
                }
            }
            unsettled = same_geometry;
        }
        if (unsettled) {
            const int backoff = g_topology_recheck_backoff < TOPOLOGY_RECHECK_MAX_BACKOFF
                    ? g_topology_recheck_backoff : TOPOLOGY_RECHECK_MAX_BACKOFF;
            const int delay = TOPOLOGY_RECHECK_BASE_MS * (backoff + 1);
            g_topology_recheck_backoff = backoff + 1;
            request_topology_recheck(delay);
            ALOGW("defer topology decision: transient %d-monitor/mirror state "
                  "during primary switch (primary=%d); retry in %dms (#%d)",
                  snap.count, snap.primary_index, delay, g_topology_recheck_backoff);
            return;
        }
    }

    // Do not clear a request that arrived while this decision was being made.
    if (g_topology_recheck_seq.load() == recheck_seq) {
        clear_topology_recheck();
    }

    const int primary = snap.primary_index;
    const int version = ++g_placement_version;
    const int decision = ++g_topology_decision_id;

    int primary_mon = monitor_index_for(&snap, HWC_DISPLAY_PRIMARY);
    int external_mon = monitor_index_for(&snap, HWC_DISPLAY_EXTERNAL);
    if (primary_mon < 0 || primary_mon >= snap.count) primary_mon = primary;
    if (external_mon < 0 || external_mon >= snap.count) external_mon = primary;

    // Resolve BOTH targets once from this snapshot. Execution consumes these
    // exact indices; it no longer derives its own target from a second read.
    g_placement_decision.version = version;
    g_placement_decision.decision = decision;
    g_placement_decision.target[0] = primary_mon;
    g_placement_decision.target[1] = external_mon;

    ALOGI(TOPO_FMT "decide: v=%d primary=%d count=%d "
          "primary->monitor %d, external->monitor %d, tid=%d",
          decision, version, primary, snap.count,
          g_placement_decision.target[0], g_placement_decision.target[1], current_tid());

    // PRIMARY executes on this thread: its XCB connection is thread-affine.
    apply_placement_locked(display, &g_placement_decision);

    // Hand EXTERNAL its half of the SAME decision. 'T' = placement task,
    // 'E' = exit (see destroy_display); both are drained in event_loop_thread.
    struct display *ext = g_external_display.load();
    if (ext && ext != display && ext->event_wakeup_fds[1] >= 0) {
        const char c = 'T';
        if (write(ext->event_wakeup_fds[1], &c, 1) < 0) {
            ALOGW("failed to wake external event thread for placement v=%d", version);
        }
    }

    // Publish direction from the same snapshot. framework only listens to the
    // HWC hook (property polling was removed).
    publish_external_display_position(display, &snap);
}

// Called under g_topology_recalc_mutex. Applies one display's half of the shared
// placement decision. XCB calls stay on the calling (owner) event thread.
static void apply_placement_locked(struct display *display, const PlacementDecision *decision_data)
{
    // ONE fresh RandR observation on this (owning) thread for geometry, taken
    // after the settled gate so the WM cannot see a mid-transition layout. The
    // TARGET monitor comes from the decision made in handle_screen_change --
    // no second "which monitor?" derivation here (that was the
    // decision/execution drift).
    TopologySnapshot snap;
    if (!collect_topology_snapshot(display, &snap)) {
        ALOGE("apply placement: fresh RandR read failed, skip moving windows");
        return;
    }
    const int primary = snap.primary_index;
    const int slot = (display->display_type == HWC_DISPLAY_PRIMARY) ? 0 : 1;
    int monitor_index = decision_data->target[slot];

    // The topology may have changed between decision (PRIMARY thread) and
    // delivery (EXTERNAL thread via self-pipe). Never apply a stale/out-of-range
    // target: log the invariant, fall back to the fresh observation, and force
    // a re-check so the next decision converges.
    if (monitor_index < 0 || monitor_index >= snap.count) {
        ALOGE(TOPO_FMT "INVARIANT decision/apply target out of range: "
              "decided=%d count=%d type=%d, fallback to fresh selection",
              decision_data->decision, monitor_index, snap.count, display->display_type);
        monitor_index = monitor_index_for(&snap, display->display_type);
        request_topology_recheck(TOPOLOGY_RECHECK_BASE_MS);
    }

    if (!get_monitor_info(display, monitor_index, &snap)) {
        ALOGE("apply placement: failed to refresh monitor info, skip moving windows");
        return;
    }

    const int decision = decision_data->decision;
    display->last_apply_decision = decision;
    display->last_apply_monitor = monitor_index;
    display->last_apply_primary = primary;
    display->last_apply_x = display->primary_x;
    display->last_apply_y = display->primary_y;
    display->last_apply_w = display->virtual_width;
    display->last_apply_h = display->virtual_height;

    // Invariant: for one decision the two displays must land on DIFFERENT
    // monitors. Same monitor == the "重叠" symptom. Check when both slots have
    // reported for this decision (caller holds g_topology_recalc_mutex).
    g_apply_slot[slot] = {decision, monitor_index};
    const int other_slot = 1 - slot;
    if (g_apply_slot[other_slot].decision == decision &&
        g_apply_slot[other_slot].monitor == monitor_index) {
        ALOGE(TOPO_FMT "INVARIANT overlap: both displays applied to "
              "monitor %d (type=%d)", decision, monitor_index, display->display_type);
    }

    ALOGI(TOPO_FMT "apply: type=%d v=%d -> monitor %d, primary=%d, "
          "pos=(%d,%d), size=%dx%d, tid=%d",
          decision, display->display_type, decision_data->version, monitor_index, primary,
          display->primary_x, display->primary_y,
          display->virtual_width, display->virtual_height, current_tid());
    x11_update_scale(display, display->width, display->height);

    // 2. 遍历属于这个 display 的所有窗口，重新定位 + 重新全屏
    std::lock_guard<std::mutex> lock(display->windowsMutex);

    if (display->x11_windows) {
        for (auto &pair : *display->x11_windows) {
            struct window *win = pair.second;
            if (!win || !win->isActive || !win->xcbwindow)
                continue;

            // 虚拟分辨率可能变了(X11 分数缩放):更新尺寸提示和缩放矩阵
            x11_apply_size_hints(display, win);

            // 移动窗口到新位置
            uint32_t values[] = {
                (uint32_t)display->primary_x,
                (uint32_t)display->primary_y,
                (uint32_t)display->virtual_width,
                (uint32_t)display->virtual_height
            };
            xcb_configure_window(display->xcbconnection, win->xcbwindow,
                                 XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
                                 XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT,
                                 values);

            // 重新请求全屏到正确的 Monitor. The hint re-reads primary at
            // delivery time (the known-good behavior) so it matches WM state.
            set_fullscreen_on_monitor(display, win->xcbwindow, monitor_index);
        }
    }

    xcb_flush(display->xcbconnection);
    display->window_scale_dirty = true;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    display->target_request_ms = ts.tv_sec * 1000LL + ts.tv_nsec / 1000000 + 1;
}

// Invoked on the EXTERNAL event thread when 'T' arrives on its self-pipe.
static void apply_pending_placement(struct display *display)
{
    std::lock_guard<std::mutex> lock(g_topology_recalc_mutex);
    // Both displays consume the SAME decision. No per-slot task and no version
    // check here: a coalesced 'T' simply reapplies the latest single decision.
    if (g_placement_decision.version <= 0)
        return;
    apply_placement_locked(display, &g_placement_decision);
}


void *event_loop_thread(void *arg) {
    ALOGI("input_loop_event start");
    struct display* display = (struct display*)arg;
    xcb_connection_t *connection = display->xcbconnection;

    display->event_thread_tid = current_tid();
    if (display->display_type == HWC_DISPLAY_PRIMARY) {
        g_primary_event_tid.store(display->event_thread_tid);
    } else {
        g_external_event_tid.store(display->event_thread_tid);
    }
    ALOGI("event_loop tid=%d type=%d", display->event_thread_tid, display->display_type);

    xcb_generic_event_t *event;
    while (!display->event_exit) {
        // Wait on BOTH the X connection fd and a self-pipe. destroy_display()
        // writes the pipe when it wants this thread to exit, so we wake instantly
        // instead of blocking in xcb_wait_for_event() until the X connection is
        // torn down (which used to take seconds and made pthread_join() in
        // destroy_display() hang while mStateMutex was held, freezing
        // SurfaceFlinger -> app dequeueBuffer -110). event_exit is also checked
        // every poll as a backstop. Never touch `connection` after
        // destroy_display() frees it (use-after-free).
        struct pollfd pfds[2];
        pfds[0].fd = xcb_get_file_descriptor(connection);
        pfds[0].events = POLLIN;
        pfds[1].fd = display->event_wakeup_fds[0];
        pfds[1].events = POLLIN;
        int rc = poll(pfds, 2, 250 /*ms*/);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pfds[1].revents & POLLIN) {
            // Self-pipe carries two byte commands:
            //   'E' = teardown (destroy_display), 'T' = topology placement task
            //         queued by the PRIMARY event thread (see handle_screen_change).
            char buf[16];
            ssize_t n;
            bool placement_task = false;
            while ((n = read(display->event_wakeup_fds[0], buf, sizeof(buf))) > 0) {
                for (ssize_t i = 0; i < n; i++) {
                    if (buf[i] == 'T') placement_task = true;
                }
            }
            if (placement_task && !display->event_exit) {
                apply_pending_placement(display);
            }
            if (display->event_exit) break;
        }
        if (xcb_connection_has_error(connection)) break;
        event = xcb_poll_for_event(connection);
        if (!event) {
            // THE settled decision point. RandR events no longer call
            // handle_screen_change() directly: they only set the recheck deadline
            // (TOPOLOGY_SETTLE_MS after the last event). Once the XCB queue is
            // drained (xcb_poll_for_event()==null) AND the layout has been quiet
            // past that deadline, decide and apply ONCE, here on the PRIMARY
            // event thread (XCB calls are thread-affine). This guarantees the
            // snapshot, the window geometry and the EWMH hint all observe the
            // same settled RandR/Xinerama state -- no hint sent against a
            // half-switched topology.
            if (display->display_type == HWC_DISPLAY_PRIMARY
                    && g_topology_recheck_requested.load()
                    && monotonic_ms_now() >= g_topology_recheck_after_ms.load()) {
                // Do NOT clear the request here: a RandR event arriving during
                // handle_screen_change() must increment the seq and survive (the
                // function's own seq-guarded clear handles the normal case).
                // after_ms - request delay == last request time (usually the
                // last RandR event), so the logged quiet duration proves the
                // settle gate was actually honored.
                const int64_t requested_ms = g_topology_recheck_after_ms.load()
                        - g_topology_recheck_delay_ms.load();
                const int64_t quiet_ms = monotonic_ms_now() - requested_ms;
                ALOGI("running settled topology decision (quiet=%lldms, settle=%dms, backoff=%d)",
                      (long long)quiet_ms, g_topology_recheck_delay_ms.load(),
                      g_topology_recheck_backoff);
                handle_screen_change(display);
                continue;
            }
            // Boot-time topology settle. X11 may finish arranging the dual-monitor
            // layout before hwcomposer starts, so no RandR event is delivered and
            // the external-position property can stay unset/stale, breaking
            // cross-screen input. Run ONE deferred topology publish on the primary
            // event thread after the layout settles. This deliberately does NOT
            // move/resize any window (that caused flicker when the placement was
            // already correct); a real RandR event still requests a settled
            // handle_screen_change() and repositions if needed.
            if (display->display_type == HWC_DISPLAY_PRIMARY
                    && !display->boot_topology_check_done) {
                struct timespec now_ts;
                clock_gettime(CLOCK_MONOTONIC, &now_ts);
                const int64_t now_ms = now_ts.tv_sec * 1000LL + now_ts.tv_nsec / 1000000;
                if (display->boot_topology_check_at_ms == 0) {
                    display->boot_topology_check_at_ms = now_ms;
                } else if (now_ms - display->boot_topology_check_at_ms >= 1500) {
                    display->boot_topology_check_done = true;
                    ALOGI("boot topology self-check: publishing settled X11 topology (no window move)");
                    TopologySnapshot snap;
                    if (collect_topology_snapshot(display, &snap)) {
                        std::lock_guard<std::mutex> topo_lock(g_topology_recalc_mutex);
                        publish_external_display_position(display, &snap);
                    }
                }
            }
            // No event pending right now (poll timed out, or only the wakeup
            // pipe fired); re-loop to re-check event_exit.
            continue;
        }
        if (display->event_exit) {
            free(event);
            break;
        }
        uint8_t event_type = event->response_type & ~0x80;
        ALOGD("Processing event: type=%d", event_type);
        const xcb_query_extension_reply_t *randr_ext =
            xcb_get_extension_data(display->xcbconnection, &xcb_randr_id);

        if (randr_ext && randr_ext->present) {
            // Do NOT decide/apply here: a drag or primary
            // switch emits a burst and the X server is still re-ordering Xinerama
            // screens. Only mark the topology dirty; the PRIMARY event thread
            // re-checks once the queue drains and the layout is quiet for
            // TOPOLOGY_SETTLE_MS (see the deferred branch above).
            if (event_type == randr_ext->first_event + XCB_RANDR_SCREEN_CHANGE_NOTIFY) {
                ALOGI("RandR ScreenChangeNotify: settle in %dms", TOPOLOGY_SETTLE_MS);
                request_topology_recheck(TOPOLOGY_SETTLE_MS);
            }
            // CRTC 或 Output 变化
            else if (event_type == randr_ext->first_event + XCB_RANDR_NOTIFY) {
                xcb_randr_notify_event_t *re = (xcb_randr_notify_event_t *)event;

                if (re->subCode == XCB_RANDR_NOTIFY_CRTC_CHANGE ||
                    re->subCode == XCB_RANDR_NOTIFY_OUTPUT_CHANGE) {
                    ALOGI("RandR Notify subCode=%d: settle in %dms",
                          re->subCode, TOPOLOGY_SETTLE_MS);
                    request_topology_recheck(TOPOLOGY_SETTLE_MS);
                }
            }
        }
        if(display->multi_windows){
            if(display->im){
                if (!xcb_xim_filter_event(display->im, event)) {
                    // Forward event to input method if IC is created.
                    if (display->ic && (((event->response_type & ~0x80) == XCB_KEY_PRESS) ||
                               ((event->response_type & ~0x80) == XCB_KEY_RELEASE))) {
                        xcb_xim_forward_event(display->im, display->ic, (xcb_key_press_event_t *)event);
                        free(event);
                        continue;
                    }
                }else{
                    ALOGI("event has been consumed by input method. ");
                    free(event);
                    continue;
                }
            }else{
                ALOGE("error im is null. ");
            }
        }

        switch (event_type) {
            case XCB_FOCUS_IN:{
                xcb_focus_in_event_t *focus = (xcb_focus_in_event_t *)event;
                xcb_window_t focused_win = focus->event;
                int taskId = -1;
                {
                    std::scoped_lock lock(display->windowsMutex);
                    for (auto it = display->x11_windows->begin(); it != display->x11_windows->end(); it++) {
                        ALOGI("Task : %s", it->first.c_str());
                        if (it->second->xcbwindow == focused_win){
                            ALOGI("Task %s focus_in", it->first.c_str());
                            if (display->task != nullptr) {
                                if (it->first != "Openfde" && it->first != "none" && it->first != "0") {
                                    if(isValidInteger(it->first)){
                                        taskId = stoi(it->first);
                                    }
                                }
                            }
                            if (it->first != "Toast" && it->first.find("Application Not Responding:") ==  std::string::npos && !isStartWithSpecialSymbols(it->first)) {
                                ALOGI("XCB_FOCUS_IN focus_win: %u task %s XAutoRepeatOff", focused_win, it->first.c_str());
                                disable_auto_repeat(display->x11display);
                            }
                        }
                    }
                }
                if(taskId != -1){
                    display->task->setFocusedTask(taskId);
                    ALOGI("display->task->setFocusedTask: %d", taskId);
                }
                XkbStateRec state;
                XkbGetState(display->x11display, XkbUseCoreKbd, &state);
                bool externalCapsLockState = state.locked_mods & LockMask;
                if (externalCapsLockState) {
                    ALOGD("XCB_FOCUS_IN External Caps Lock is ON");
                }else{
                    ALOGD("XCB_FOCUS_IN External Caps Lock is OFF");
                }
                {
                    std::scoped_lock caps_lock(display->internalCapsLockStateMutex);
                    if(display->internalCapsLockState != externalCapsLockState){
                        display->internalCapsLockState = externalCapsLockState;
                        ALOGD("XCB_FOCUS_IN update display->internalCapsLockState: %d", display->internalCapsLockState);
                        sim_send_key_event(display, KEY_CAPSLOCK, SIM_KEY_PRESSED);
                        sim_send_key_event(display, KEY_CAPSLOCK, SIM_KEY_RELEASED);
                    }
                }

                bool externalNumLockState = state.locked_mods & Mod2Mask;
                if (externalNumLockState) {
                    ALOGD("XCB_FOCUS_IN External Num Lock is ON");
                }else{
                    ALOGD("XCB_FOCUS_IN External Num Lock is OFF");
                }
                {
                    std::scoped_lock num_lock(display->internalNumLockStateMutex);
                    if(display->internalNumLockState != externalNumLockState){
                        display->internalNumLockState = externalNumLockState;
                        ALOGD("XCB_FOCUS_IN update display->internalNumLockState: %d", display->internalNumLockState);
                        sim_send_key_event(display, KEY_NUMLOCK, SIM_KEY_PRESSED);
                        sim_send_key_event(display, KEY_NUMLOCK, SIM_KEY_RELEASED);
                    }
                }
                break;
            }
            case XCB_FOCUS_OUT:{
                xcb_focus_out_event_t *focus_out = (xcb_focus_out_event_t *)event;
                xcb_window_t focus_out_win = focus_out->event;
                {
                    std::scoped_lock lock(display->windowsMutex);
                    for (auto it = display->x11_windows->begin(); it != display->x11_windows->end(); it++) {
                        if (it->second->xcbwindow == focus_out_win){
                            ALOGI("Task : %s focus_out", it->first.c_str());
                            if (it->first != "Toast" && it->first.find("Application Not Responding:") ==  std::string::npos && !isStartWithSpecialSymbols(it->first)) {
                                ALOGI("XCB_FOCUS_OUT focus_out_win: %u task %s XAutoRepeatOn", focus_out_win, it->first.c_str());
                                enable_auto_repeat(display->x11display);
                            }
                        }
                    }
                }
                if(display->ctrl_key_pressed){
                    display->ctrl_key_pressed = false;
                }
                for (size_t i = 0; i < display->keysDown.size(); i++) {
                    if (display->keysDown[i] == SIM_KEY_PRESSED) {
                        sim_send_key_event(display, i, SIM_KEY_RELEASED);
                    }
                }
                break;
            }
            case XCB_CLIENT_MESSAGE: {
                xcb_client_message_event_t *cm = (xcb_client_message_event_t *)event;
                ALOGI("cm->type: %d, cm->data.data32[0]: %d", cm->type, cm->data.data32[0]);
                xcb_window_t focused_win = cm ->window;
                int taskId = -1;
                {
                    std::scoped_lock lock(display->windowsMutex);
                    for (auto it = display->x11_windows->begin(); it != display->x11_windows->end(); it++) {
                        ALOGI("Task : %s", it->first.c_str());
                        if (it->second->xcbwindow == focused_win){
                            ALOGI("it->second->wm_protocols: %d, it->second->wm_delete_window: %d",
                                it->second->wm_protocols, it->second->wm_delete_window);
                            if (cm->type == it->second->wm_protocols && cm->data.data32[0] == it->second->wm_delete_window) {
                                if (display->task != nullptr) {
                                    if (it->first != "Openfde" && it->first != "none" && it->first != "0") {
                                        ALOGI("remove task %s", it->first.c_str());
                                        if(isValidInteger(it->first)){
                                            property_set(("fde_running_task_" + it->first).c_str(), "false");
                                            taskId = stoi(it->first);
                                        }
                                    }else{
                                        ALOGE("Received XCB_CLIENT_MESSAGE, ignoring\n");
                                    }
                                    if (it->first != "Toast" && it->first.find("Application Not Responding:") ==  std::string::npos && !isStartWithSpecialSymbols(it->first)) {
                                        ALOGI("XCB_CLIENT_MESSAGE delete window: %u task %s XAutoRepeatOn", focused_win, it->first.c_str());
                                        enable_auto_repeat(display->x11display);
                                    }
                                }
                            }
                            break;
                        }
                    }
                }
                if(taskId != -1){
                    display->task->removeTask(taskId);
                    ALOGI("display->task->removeTask: %d", taskId);
                }
                break;
            }
            case XCB_BUTTON_PRESS:{
                    ALOGV("XCB_BUTTON_PRESS received");
                    xcb_button_press_event_t *xcb_button_event = (xcb_button_press_event_t *)event;
                    xcb_window_t focus_window = xcb_button_event->event;
                    int taskId = -1;
                    {
                        std::scoped_lock lock(display->windowsMutex);
                        for (auto it = display->x11_windows->begin(); it != display->x11_windows->end(); it++) {
                            ALOGI("XCB_BUTTON_PRESS Task : %s", it->first.c_str());
                            if (it->second->xcbwindow == focus_window){
                                ALOGI("XCB_BUTTON_PRESS Task %s gained focus", it->first.c_str());
                                if (display->task != nullptr) {
                                    if (it->first != "Openfde" && it->first != "none" && it->first != "0") {
                                        if(isValidInteger(it->first)){
                                            taskId = stoi(it->first);
                                        }
                                    }
                                }
                            }
                        }
                    }
                    if(taskId != -1){
                        display->task->setFocusedTask(taskId);
                    }
                    if (dispatcher.button_press_cb) {
                        dispatcher.button_press_cb(arg, (xcb_button_press_event_t *)event);
                    }
                    if(display->multi_windows){
                        xcb_button_press_event_t *xcb_button_event = (xcb_button_press_event_t *)event;
                        if(display->im){
                            xcb_point_t spot = {xcb_button_event->root_x, xcb_button_event->root_y};
                            ALOGI("on button press update_spot_location x: %d, y: %d", spot.x, spot.y);
                            update_spot_location(display->im, display->ic, spot);
                        }
                    }
                    break;
                }
            case XCB_BUTTON_RELEASE:
                ALOGD("XCB_BUTTON_RELEASE received");
                if (dispatcher.button_release_cb) {
                    dispatcher.button_release_cb(arg, (xcb_button_release_event_t *)event);
                }
                break;
            case XCB_MOTION_NOTIFY:
                if (dispatcher.motion_notify_cb) {
                    dispatcher.motion_notify_cb(arg, (xcb_motion_notify_event_t *)event);
                }
                break;
            case XCB_KEY_PRESS:
                ALOGD("XCB_KEY_PRESS received");
                if (((xcb_key_press_event_t *)event)->detail == XCB_KEY_LEFTCTRL || ((xcb_key_press_event_t *)event)->detail == XCB_KEY_RIGHTCTRL) {
                    display->ctrl_key_pressed = true;
                }
                if (((xcb_key_press_event_t *)event)->detail == XCB_KEY_F11 && display->ctrl_key_pressed && !display->multi_windows) {
                    xcb_key_press_event_t *xcb_key_event = (xcb_key_press_event_t *)event;
                    //xcb_window_t focus_window = xcb_key_event->event;
                    xcb_atom_t net_wm_state_atom = get_atom(display->xcbconnection, "_NET_WM_STATE");
                    toggle_fullscreen_windowed(display->xcbconnection,
                                               xcb_key_event->event,
                                               xcb_key_event->root,
                                               net_wm_state_atom,
                                               &display->is_fullscreen,  //Use the state in the display
                                               display);
                    break;
                }
                if (dispatcher.key_press_cb) {
                    dispatcher.key_press_cb(arg, (xcb_key_press_event_t *)event);
                }else{
                    ALOGE("error dispatcher.key_press_cb is null.");
                }
                break;
            case XCB_KEY_RELEASE:
                ALOGD("XCB_KEY_RELEASE received");
                if (((xcb_key_press_event_t *)event)->detail == XCB_KEY_LEFTCTRL || ((xcb_key_press_event_t *)event)->detail == XCB_KEY_RIGHTCTRL) {
                    display->ctrl_key_pressed = false;
                }
                if (dispatcher.key_release_cb) {
                    dispatcher.key_release_cb(arg, (xcb_key_release_event_t *)event);
                }else{
                    ALOGE("error dispatcher.key_release_cb is null.");
                }
                break;
            case XCB_CONFIGURE_NOTIFY: {
                xcb_configure_notify_event_t *config_event = (xcb_configure_notify_event_t *)event;
                ALOGD("Window size adjustment: Width = %d, Height = %d", config_event->width, config_event->height);
                break;
            }
            case XCB_GE_GENERIC:
                xcb_ge_generic_event_t *ge = (xcb_ge_generic_event_t *)event;

                if (ge->extension == xi_opcode) {
                    switch (ge->event_type) {
                        case XCB_INPUT_TOUCH_BEGIN: {
                            xcb_input_touch_begin_event_t *tb = (xcb_input_touch_begin_event_t *)ge;
                            double x = XI_FP1616_TO_DOUBLE(tb->event_x);
                            double y = XI_FP1616_TO_DOUBLE(tb->event_y);
                            ALOGD("Touch Begin: touchid=%" PRIu32 ", x=%.2f, y=%.2f, deviceid=%d\n", tb->detail, x, y, tb->deviceid);
                            touch_handle_down(display, tb->detail, (int)x, (int)y);
                            break;
                        }
                        case XCB_INPUT_TOUCH_UPDATE: {
                            xcb_input_touch_update_event_t *tu = (xcb_input_touch_update_event_t *)ge;
                            double x = XI_FP1616_TO_DOUBLE(tu->event_x);
                            double y = XI_FP1616_TO_DOUBLE(tu->event_y);
                            ALOGD("Touch Update: touchid=%" PRIu32 ", x=%.2f, y=%.2f, deviceid=%d\n", tu->detail, x, y, tu->deviceid);
                            touch_handle_motion(display, tu->detail, (int)x, (int)y);
                            break;
                        }
                        case XCB_INPUT_TOUCH_END: {
                            xcb_input_touch_end_event_t *te = (xcb_input_touch_end_event_t *)ge;
                            double x = XI_FP1616_TO_DOUBLE(te->event_x);
                            double y = XI_FP1616_TO_DOUBLE(te->event_y);
                            ALOGD("Touch End: touchid=%" PRIu32 ", x=%.2f, y=%.2f, deviceid=%d\n", te->detail, x, y, te->deviceid);
                            touch_handle_up(display, te->detail);
                            break;
                        }
                    }
                }
                break;
        }
        free(event);
    }
    if(display->multi_windows){
        if(display->im){
            xcb_xim_close(display->im);
            xcb_xim_destroy(display->im);
            display->im = NULL;
        }
    }

    ALOGE("Exiting XCB event loop");
    return NULL;
}


void forward_event(xcb_xim_t *im, xcb_xic_t ic, xcb_key_press_event_t *event,
                   void *user_data) {
    (void) im;
    (void) ic;
    //(void) user_data;
    struct display* display = (struct display*)user_data;
    ALOGD("Key %s Keycode %u, State %u\n",
            event->response_type == XCB_KEY_PRESS ? "press" : "release",
            event->detail, event->state);
    if(!display){
        ALOGE("error display is null.");
        return;
    }
    if(event->response_type == XCB_KEY_PRESS){
        if (dispatcher.key_press_cb) {
            dispatcher.key_press_cb(display, (xcb_key_press_event_t *)event);
        }else{
            ALOGE("error dispatcher.key_press_cb is null.");
        }
    }else if(event->response_type == XCB_KEY_RELEASE){
        if (dispatcher.key_release_cb) {
            dispatcher.key_release_cb(display, (xcb_key_release_event_t *)event);
        }else{
            ALOGE("error dispatcher.key_release_cb is null.");
        }
    }
}

void commit_string(xcb_xim_t *im, xcb_xic_t ic, uint32_t flag, char *str,
                   uint32_t length, uint32_t *keysym, size_t nKeySym,
                   void *user_data) {
    (void) im;
    (void) ic;
    (void) flag;
    (void) keysym;
    (void) nKeySym;
    //(void) user_data;
    struct display* display = (struct display*)user_data;
    if(!display){
        ALOGE("commit_string error display is NULL");
        return;
    }
    android::hardware::hidl_string text;
    if (xcb_xim_get_encoding(im) == XCB_XIM_UTF8_STRING) {
        ALOGE("key commit utf8: %.*s", length, str);
        if (length > 0) {
            int l = length;
            text.setToExternal(str, length);
            ALOGE("display->task->commitText: %.*s",l, str);
            display->task->commitText(text);
        }
    } else if (xcb_xim_get_encoding(im) == XCB_XIM_COMPOUND_TEXT) {
        size_t newLength = 0;
        char *utf8 = xcb_compound_text_to_utf8(str, length, &newLength);
        if (utf8) {
            int l = newLength;
            ALOGE("key commit: %.*s", l, utf8);
            if (newLength > 0) {
                text.setToExternal(utf8, newLength);
                ALOGE("display->task->commitText: %.*s",l, utf8);
                display->task->commitText(text);
            }
        }
    }
}

void disconnected(xcb_xim_t *im, void *user_data) {
    (void) im;
    (void) user_data;
    ALOGE("disconnected from input method server.");
}

xcb_xim_im_callback callback = {
    .forward_event = forward_event,
    .commit_string = commit_string,
    .disconnected = disconnected,
};

void create_ic_callback(xcb_xim_t *im, xcb_xic_t new_ic, void *user_data) {
    ALOGD("create_ic_callback called");
    //(void) user_data;
    struct display* display = (struct display*)user_data;
    if(!display){
        ALOGE("error display is NULL");
        return;
    }
    display->ic = new_ic;
    if (display->ic) {
        ALOGE("new ic id:%u ", display->ic);
        xcb_xim_set_ic_focus(im, display->ic);
    }
}

void open_im_callback(xcb_xim_t *im, void *user_data) {
    ALOGD("open_callback called");
    //(void)user_data;
    struct display* display = (struct display*)user_data;
    if(!display){
        ALOGE("error display is NULL");
        return;
    }
    uint32_t input_style = XCB_IM_PreeditPosition | XCB_IM_StatusArea;
    xcb_point_t spot;
    spot.x = 800;
    spot.y = 500;
    xcb_xim_nested_list nested =
        xcb_xim_create_nested_list(im, XCB_XIM_XNSpotLocation, &spot, NULL);
    xcb_xim_create_ic(im, create_ic_callback, display, XCB_XIM_XNInputStyle,
                      &input_style, XCB_XIM_XNClientWindow, &display->xcbscreen->root,
                      XCB_XIM_XNFocusWindow, &display->xcbscreen->root, XCB_XIM_XNPreeditAttributes,
                      &nested, NULL);
    free(nested.data);
}

void set_window_title(xcb_connection_t *connection, xcb_window_t window, const std::string &title) {
    ALOGD("set_window_title %s", title.c_str());

    const char *utf8_title = title.c_str();

    // set WM_NAME (STRING type, compatible with old window managers)
    xcb_change_property(connection,
                        XCB_PROP_MODE_REPLACE,
                        window,
                        XCB_ATOM_WM_NAME,
                        XCB_ATOM_STRING,
                        8, // 8-bit encoding
                        strlen(utf8_title),
                        utf8_title);

    // set _NET_WM_NAME (UTF8_STRING type, supports Chinese)
    xcb_intern_atom_cookie_t utf8_string_cookie = xcb_intern_atom(connection, 0, strlen("UTF8_STRING"), "UTF8_STRING");
    xcb_intern_atom_cookie_t net_wm_name_cookie = xcb_intern_atom(connection, 0, strlen("_NET_WM_NAME"), "_NET_WM_NAME");
    xcb_intern_atom_reply_t *utf8_string_reply = xcb_intern_atom_reply(connection, utf8_string_cookie, NULL);
    xcb_intern_atom_reply_t *net_wm_name_reply = xcb_intern_atom_reply(connection, net_wm_name_cookie, NULL);

    if (utf8_string_reply && net_wm_name_reply) {
        xcb_change_property(connection,
                            XCB_PROP_MODE_REPLACE,
                            window,
                            net_wm_name_reply->atom,
                            utf8_string_reply->atom,
                            8, // UTF-8 Use 8-bit encoding
                            strlen(utf8_title),
                            utf8_title);
    } else {
        ALOGE("unable to obtain UTF8_STRING or _NET_WM_NAME atom");
    }

    free(utf8_string_reply);
    free(net_wm_name_reply);

    xcb_flush(connection);
}

void set_window_class(xcb_connection_t *connection, xcb_window_t window, const std::string &instance_name, const std::string &class_name) {
    std::string wm_class = instance_name + '\0' + class_name + "_fde" + '\0';
    xcb_change_property(connection,
                        XCB_PROP_MODE_REPLACE,
                        window,
                        XCB_ATOM_WM_CLASS,
                        XCB_ATOM_STRING,
                        8,
                        wm_class.length(),
                        wm_class.c_str());
    xcb_flush(connection);
}

bool isStartWithSpecialSymbols(const std::string& layer_name) {
    return !layer_name.empty() && layer_name[0] == '#';
}

bool isStartWithTidSymbols(const std::string& layer_name){
    return !layer_name.empty() && layer_name.find("TID") != std::string::npos;
}

static void set_fullscreen_on_monitor(struct display *display, xcb_window_t win,
                                      int monitor_index)
{
    xcb_connection_t *conn = display->xcbconnection;
    xcb_window_t root = display->xcbscreen->root;

    // Restore the known-good (da387e6) semantics: re-read the primary HERE, at
    // hint delivery, and convert the x-sorted target into EWMH/Xinerama numbering.
    // The WM interprets _NET_WM_FULLSCREEN_MONITORS by its CURRENT primary; a
    // precomputed index from an earlier snapshot can disagree with WM state and
    // put the window on the opposite monitor (the "放反" symptom). This is a
    // hint-time read only -- it does NOT affect which monitor the geometry was
    // applied to (that still comes from apply_placement_locked's single snapshot).
    TopologySnapshot hint_snap;
    const int primary = collect_topology_snapshot(display, &hint_snap)
            ? hint_snap.primary_index : 0;
    const int xinerama_index = (monitor_index == primary)
            ? 0
            : (monitor_index < primary ? monitor_index + 1 : monitor_index);
    ALOGI(TOPO_FMT
          "hint: type=%d x-sorted=%d primary=%d -> Xinerama=%d, tid=%d",
          display->last_apply_decision, display->display_type,
          monitor_index, primary, xinerama_index, current_tid());

    // Invariant guard: two independent RandR reads (geometry at apply time,
    // primary at hint time) must observe the same primary. A mismatch means the
    // primary changed mid-flight -- exactly the "放反" symptom -- so make it
    // visible in logs instead of silently placing the window on the wrong monitor.
    if (primary != display->last_apply_primary && display->last_apply_primary >= 0) {
        ALOGE(TOPO_FMT
              "INVARIANT hint/apply primary mismatch: apply=%d hint=%d "
              "(type=%d, monitor=%d)",
              display->last_apply_decision, display->last_apply_primary, primary,
              display->display_type, monitor_index);
    }

    xcb_intern_atom_cookie_t c1 = xcb_intern_atom(conn, 0, strlen("_NET_WM_STATE"), "_NET_WM_STATE");
    xcb_intern_atom_cookie_t c2 = xcb_intern_atom(conn, 0, strlen("_NET_WM_STATE_FULLSCREEN"), "_NET_WM_STATE_FULLSCREEN");
    xcb_intern_atom_cookie_t c3 = xcb_intern_atom(conn, 0, strlen("_NET_WM_FULLSCREEN_MONITORS"), "_NET_WM_FULLSCREEN_MONITORS");

    xcb_intern_atom_reply_t *r1 = xcb_intern_atom_reply(conn, c1, NULL);
    xcb_intern_atom_reply_t *r2 = xcb_intern_atom_reply(conn, c2, NULL);
    xcb_intern_atom_reply_t *r3 = xcb_intern_atom_reply(conn, c3, NULL);

    if (!r1 || !r2 || !r3) {
        free(r1); free(r2); free(r3);
        return;
    }

    // 1. 请求全屏
    xcb_client_message_event_t ev = {0};
    ev.response_type = XCB_CLIENT_MESSAGE;
    ev.window = win;
    ev.type = r1->atom;
    ev.format = 32;
    ev.data.data32[0] = 1;               // _NET_WM_STATE_ADD
    ev.data.data32[1] = r2->atom;        // _NET_WM_STATE_FULLSCREEN
    ev.data.data32[2] = 0;
    ev.data.data32[3] = 1;               // source = application
    xcb_send_event(conn, 0, root,
                   XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                   (const char *)&ev);

    // 2. 指定只在目标 Monitor 上全屏
    ev.type = r3->atom;
    ev.data.data32[0] = xinerama_index;   // top
    ev.data.data32[1] = xinerama_index;   // bottom
    ev.data.data32[2] = xinerama_index;   // left
    ev.data.data32[3] = xinerama_index;   // right
    ev.data.data32[4] = 1;
    xcb_send_event(conn, 0, root,
                   XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                   (const char *)&ev);

    xcb_flush(conn);
    free(r1); free(r2); free(r3);
}


struct window *
create_window(struct display *display, bool use_subsurfaces, std::string appID, std::string taskID,
              hwc_color_t color, bool is_nvidia)
{
    struct window *window = new struct window();
    if (!window)
        return NULL;

    std::string appID_title;
    window->display = display;
    window->appID = appID;
    window->taskID = taskID;
    window->isActive = true;
    window->xcbwindow = 0;

    bool calibrating = !display->height || !display->width;

        const hidl_string appID_hidl(appID);
        hidl_string appName_hidl(appID);
	//rename the appid to Openfde to match the desktop file name openfde.desktop 
        if (appID != "Openfde" && display->task)
            display->task->getAppName(appID_hidl, [&](const hidl_string &value)
                                      {
				       appID_title = value;
                    });
        else{
	     appID_title = appID;
	}

        if (appID != "Openfde")
            appID = "openfde." + appID;
   
    finished_computing_scale(display);

    if (calibrating) {
        // If we did not receive a window size from the compositor we have to fall back to using the whole output size
        // At the time of writing this happens on wlroots compositors
        if (!display->height)
            display->height = display->full_height / display->scale;
        if (!display->width)
            display->width = display->full_width / display->scale;
    }
    /*
     * 选窗口 visual —— 决定窗口是否天然不透明。
     *
     * NVIDIA 上 glSwapBuffers 写进 presented buffer 的 alpha 不可靠，原来的
     * ARGB32（32 位 / visual 0x23）窗口会让合成器按每像素 alpha 混合，桌面/
     * 面板会从 alpha 不是 255 的像素透出来。改用 host EGLConfig 反推出来的
     * 24 位不透明 visual 后，窗口没有 alpha 通道，桌面没有机会透出来。
     * EGL_NATIVE_VISUAL_ID 必须等于窗口 visual，否则 eglCreateWindowSurface
     * 只会返回 EGL_BAD_MATCH，所以必须沿用 x11-hybris 选好的 visual。
     * subsurface / 多窗口模式仍保留 ARGB32（圆角/透明依赖 alpha）。
     */
    xcb_visualid_t win_visual = display->visualid;
    int win_depth = 32;
    if (is_nvidia) {
        if (!use_subsurfaces && !display->multi_windows && display->window_visualid) {
            win_visual = display->window_visualid;
            win_depth = display->window_depth ? display->window_depth : 24;
        }
        display->window_visualid = win_visual;
        display->window_depth = win_depth;
    }

    display->colormap = xcb_generate_id(display->xcbconnection);
    xcb_create_colormap(display->xcbconnection, XCB_COLORMAP_ALLOC_NONE,
                        display->colormap, display->xcbscreen->root, win_visual);

    uint32_t value_mask = XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL | XCB_CW_EVENT_MASK | XCB_CW_COLORMAP;
    uint32_t value_list[] = {
        0, 
        0,
        XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_KEY_PRESS | XCB_EVENT_MASK_KEY_RELEASE |
        XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE | XCB_EVENT_MASK_POINTER_MOTION | XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_FOCUS_CHANGE,
        display->colormap
    };
    ALOGD("create window for taskID: %s", taskID.c_str());
    window->xcbwindow = xcb_generate_id(display->xcbconnection);
    ALOGD("xcb create window window->xcbwindow: %u", window->xcbwindow);

    // Keep the X11 window at its fullscreen size across AOSP resolution
    // switches; only the layer buffers follow display->width/height.
    if (display->width > 0 && display->height > 0) {
        x11_update_scale(display, display->width, display->height);
    }
    const int x11_win_width = display->virtual_width > 0
            ? display->virtual_width : display->width;
    const int x11_win_height = display->virtual_height > 0
            ? display->virtual_height : display->height;

    xcb_create_window(display->xcbconnection,
                    win_depth,
                    window->xcbwindow,
                    display->xcbscreen->root,
                    display->primary_x, display->primary_y, x11_win_width, x11_win_height, 0,
                    XCB_WINDOW_CLASS_INPUT_OUTPUT,
                    win_visual,
                    value_mask, value_list);
    if (!use_subsurfaces) {
	    // 设置窗口全屏
    xcb_intern_atom_cookie_t fullscreen_cookie = xcb_intern_atom(display->xcbconnection, 0, strlen("_NET_WM_STATE_FULLSCREEN"), "_NET_WM_STATE_FULLSCREEN");
    xcb_intern_atom_reply_t *fullscreen_reply = xcb_intern_atom_reply(display->xcbconnection, fullscreen_cookie, NULL);
    xcb_intern_atom_cookie_t state_cookie = xcb_intern_atom(display->xcbconnection, 0, strlen("_NET_WM_STATE"), "_NET_WM_STATE");
    xcb_intern_atom_reply_t *state_reply = xcb_intern_atom_reply(display->xcbconnection, state_cookie, NULL);

    if (fullscreen_reply && state_reply) {
        xcb_change_property(display->xcbconnection,
                            XCB_PROP_MODE_REPLACE,
                            window->xcbwindow,
                            state_reply->atom,
                            XCB_ATOM_ATOM,
                            32,
                            1,
                            &fullscreen_reply->atom);
        free(fullscreen_reply);
        free(state_reply);
    }
    }
	if (use_subsurfaces) {
		xcb_shape_rectangles(display->xcbconnection,
		XCB_SHAPE_SO_SET,        // 设置操作（替换现有形状）
		XCB_SHAPE_SK_INPUT,
		XCB_CLIP_ORDERING_UNSORTED,
		window->xcbwindow,
		0, 0, 0, NULL);          // 0个矩形，NULL数组
	}
    XRenderPictureAttributes pa;
    pa.repeat = False;
    /*
     * 窗口 picture 的格式必须和窗口 depth 一致，否则 XRenderCreatePicture
     * 报 BadMatch（Xlib 默认错误处理会直接退出进程）。24 位 visual 时按
     * visual 查格式，不能无条件用 ARGB32。
     */
    XRenderPictFormat *win_fmt = display->argb_format;
    if (is_nvidia) {
        XVisualInfo vtmpl;
        memset(&vtmpl, 0, sizeof(vtmpl));
        vtmpl.visualid = win_visual;
        int nvi = 0;
        XVisualInfo *vi = XGetVisualInfo(display->x11display, VisualIDMask, &vtmpl, &nvi);
        if (vi) {
            XRenderPictFormat *f = XRenderFindVisualFormat(display->x11display, vi->visual);
            if (f)
                win_fmt = f;
            XFree(vi);
        }
    }
    window->xpicture = XRenderCreatePicture(display->x11display, window->xcbwindow, win_fmt, CPRepeat, &pa);
    window->backpixmap = XCreatePixmap(display->x11display, window->xcbwindow, display->width, display->height, 32);
    if (window->backpixmap == None1) {
        return NULL;
    }
    window->backxpicture = XRenderCreatePicture(display->x11display, window->backpixmap,display->argb_format, CPRepeat, &pa);
        // 用透明填充backpixmap
    XRenderColor transparent_color = {0, 0, 0, 0};  // RGBA all zero for transparent
    XRenderFillRectangle(display->x11display, PictOpSrc, window->backxpicture, &transparent_color, 0, 0, display->width, display->height);
    x11_apply_window_scale(display, window);

    window->xcbgc = xcb_generate_id(display->xcbconnection);
    xcb_create_gc(display->xcbconnection,window->xcbgc, window->xcbwindow, 0, NULL);
    remove_title(display->xcbconnection, window->xcbwindow);

    // === Force size limit: min = max = primary display size ===
    // First, obtain the WM_SIZE_HINTS atom (ICCCM standard type).
    xcb_intern_atom_cookie_t wm_size_hints_cookie = xcb_intern_atom(display->xcbconnection, 0, strlen("WM_SIZE_HINTS"), "WM_SIZE_HINTS");
    xcb_intern_atom_reply_t *wm_size_hints_reply = xcb_intern_atom_reply(display->xcbconnection, wm_size_hints_cookie, NULL);

    xcb_atom_t wm_size_hints_atom = XCB_NONE;
    if (wm_size_hints_reply) {
        wm_size_hints_atom = wm_size_hints_reply->atom;
        free(wm_size_hints_reply);
    }
    if (wm_size_hints_atom == XCB_NONE) {
        ALOGE("Failed to get WM_SIZE_HINTS atom, size hints will not work");
    }

    xcb_size_hints_t size_hints;
    memset(&size_hints, 0, sizeof(size_hints));

    size_hints.flags = XCB_ICCCM_SIZE_HINT_P_MIN_SIZE | XCB_ICCCM_SIZE_HINT_P_MAX_SIZE;
    size_hints.min_width = size_hints.max_width = x11_win_width;
    size_hints.min_height = size_hints.max_height = x11_win_height;

    if (wm_size_hints_atom != XCB_NONE) {
        xcb_change_property(display->xcbconnection,
                            XCB_PROP_MODE_REPLACE,
                            window->xcbwindow,
                            XCB_ATOM_WM_NORMAL_HINTS,  // predefined property
                            wm_size_hints_atom,         // type: WM_SIZE_HINTS
                            32,
                            sizeof(size_hints) / 4,
                            &size_hints);
    }

    xcb_flush(display->xcbconnection);

    xcb_dri3_open_cookie_t dri3_cookie = xcb_dri3_open(display->xcbconnection, window->xcbwindow, 0);
    xcb_dri3_open_reply_t *dri3_reply = xcb_dri3_open_reply(display->xcbconnection, dri3_cookie, NULL);
    if (!dri3_reply) {
        ALOGE("Cannot open DRI3 connection");
        return NULL;
    }
    window->dri3_fd = dri3_reply->nfd > 0 ? xcb_dri3_open_reply_fds(display->xcbconnection, dri3_reply)[0] : -1;
    free(dri3_reply);
    if (window->dri3_fd < 0) {
        ALOGE("Cannot get DRI3 file descriptor");
        return NULL;
    }

    //Register WM_PROTOCOLS and WM_DELETE_WINDOW
    xcb_intern_atom_cookie_t wm_protocols_cookie = xcb_intern_atom(display->xcbconnection, 0, strlen("WM_PROTOCOLS"), "WM_PROTOCOLS");
    xcb_intern_atom_cookie_t wm_delete_cookie = xcb_intern_atom(display->xcbconnection, 0, strlen("WM_DELETE_WINDOW"), "WM_DELETE_WINDOW");
    xcb_intern_atom_reply_t *wm_protocols_reply = xcb_intern_atom_reply(display->xcbconnection, wm_protocols_cookie, NULL);
    xcb_intern_atom_reply_t *wm_delete_reply = xcb_intern_atom_reply(display->xcbconnection, wm_delete_cookie, NULL);
    if(wm_protocols_reply || wm_delete_reply){
        xcb_atom_t wm_protocols = wm_protocols_reply->atom;
        xcb_atom_t wm_delete_window = wm_delete_reply->atom;
        window->wm_protocols = wm_protocols;
        window->wm_delete_window = wm_delete_window;
        free(wm_protocols_reply);
        free(wm_delete_reply);

        //Set the WM_PROTOCOLS property to declare support for WM_DELETE_WINDOW
        xcb_change_property(display->xcbconnection, XCB_PROP_MODE_REPLACE, window->xcbwindow,
                            wm_protocols, XCB_ATOM_ATOM, 32,
                            1, &wm_delete_window);
    }

    // hide Toast window in taskbar
    if (appID_title == "Toast" || isStartWithSpecialSymbols(appID_title)) {
        xcb_intern_atom_cookie_t cookie_net_wm_state =
            xcb_intern_atom(display->xcbconnection, 0, strlen("_NET_WM_STATE"), "_NET_WM_STATE");
        xcb_intern_atom_cookie_t cookie_skip_taskbar =
            xcb_intern_atom(display->xcbconnection, 0, strlen("_NET_WM_STATE_SKIP_TASKBAR"), "_NET_WM_STATE_SKIP_TASKBAR");
        xcb_intern_atom_reply_t *reply_net_wm_state =
            xcb_intern_atom_reply(display->xcbconnection, cookie_net_wm_state, NULL);
        xcb_intern_atom_reply_t *reply_skip_taskbar =
            xcb_intern_atom_reply(display->xcbconnection, cookie_skip_taskbar, NULL);
        if (reply_net_wm_state || reply_skip_taskbar) {
            free(reply_net_wm_state);
            free(reply_skip_taskbar);

            xcb_atom_t atoms[] = { reply_skip_taskbar->atom };
            xcb_change_property(
                display->xcbconnection,
                XCB_PROP_MODE_REPLACE,
                window->xcbwindow,
                reply_net_wm_state->atom,
                XCB_ATOM_ATOM,
                32,
                sizeof(atoms) / sizeof(xcb_atom_t),
                atoms
            );
        }
    }

    set_window_title(display->xcbconnection, window->xcbwindow, appID_title);
    set_window_class(display->xcbconnection, window->xcbwindow, window->appID, window->appID);

    xcb_map_window(display->xcbconnection, window->xcbwindow);
    ALOGI("xcreate xcb window %s color %d, width %d height %d",appID_title.c_str(),color.a, display->width,display->height);

    // One snapshot decides both the target monitor and the primary index. The
    // old code read RandR up to twice here, so during a topology switch it could
    // pick the primary as both displays' target and overlap the two windows.
    TopologySnapshot snap;
    if (!collect_topology_snapshot(display, &snap)) {
        ALOGW("create_window: no topology snapshot, fallback to monitor 0");
    }
    const int monitor_index = snap.count
            ? monitor_index_for(&snap, display->display_type)
            : 0;
    set_fullscreen_on_monitor(display, window->xcbwindow, monitor_index);

    /* Check the XInput extension and get the opcode. */
    const xcb_query_extension_reply_t *ext_reply =
        xcb_get_extension_data(display->xcbconnection, &xcb_input_id);
    if (!ext_reply || !ext_reply->present) {
        ALOGE("XInput extension is unavailable.");
        return window;
    }
    xi_opcode = ext_reply->major_opcode;

    xcb_input_xi_query_version_reply_t *ver_reply =
        xcb_input_xi_query_version_reply(display->xcbconnection,
                                         xcb_input_xi_query_version(display->xcbconnection, 2, 2),
                                         NULL);
    if (!ver_reply || ver_reply->major_version < 2 ||
        (ver_reply->major_version == 2 && ver_reply->minor_version < 2)) {
        ALOGE("XInput version is too low and does not support touch events.");
        free(ver_reply);
        return window;
    }
    free(ver_reply);
    ALOGD("XInput version: %d.%d\n", ver_reply->major_version, ver_reply->minor_version);

    uint32_t touch_mask = XCB_INPUT_XI_EVENT_MASK_TOUCH_BEGIN |
                          XCB_INPUT_XI_EVENT_MASK_TOUCH_UPDATE |
                          XCB_INPUT_XI_EVENT_MASK_TOUCH_END;
    // Optional：add XCB_INPUT_XI_EVENT_MASK_TOUCH_OWNERSHIP to handle ownership

    struct {
        xcb_input_event_mask_t head;
        uint32_t               mask;
    } event_select;

    memset(&event_select, 0, sizeof(event_select));

    event_select.head.deviceid = XCB_INPUT_DEVICE_ALL_MASTER;
    event_select.head.mask_len = 1;
    event_select.mask = touch_mask;

    xcb_input_xi_select_events(display->xcbconnection, window->xcbwindow, 1, &event_select.head);
    xcb_flush(display->xcbconnection);

    return window;
}

void disable_auto_repeat(Display *display) {
    ALOGD("disable keyboard auto_repeat_mode");
    XAutoRepeatOff(display);
    XFlush(display);
}

void enable_auto_repeat(Display *display) {
    ALOGD("enable keyboard auto_repeat_mode");
    XAutoRepeatOn(display);
    XFlush(display);
}

// Physical (mode) size of a CRTC. The CRTC itself reports the logical size,
// which differs from the mode under X11 fractional scaling.
static bool crtc_mode_size(xcb_randr_get_screen_resources_current_reply_t *res,
                           xcb_randr_get_crtc_info_reply_t *crtc,
                           int *w, int *h)
{
    xcb_randr_mode_info_t *modes = xcb_randr_get_screen_resources_current_modes(res);
    int n = xcb_randr_get_screen_resources_current_modes_length(res);
    for (int i = 0; i < n; i++) {
        if (modes[i].id != crtc->mode) continue;
        const bool rotated = crtc->rotation &
            (XCB_RANDR_ROTATION_ROTATE_90 | XCB_RANDR_ROTATION_ROTATE_270);
        *w = rotated ? modes[i].height : modes[i].width;
        *h = rotated ? modes[i].width : modes[i].height;
        return *w > 0 && *h > 0;
    }
    return false;
}

// EWMH _NET_WM_FULLSCREEN_MONITORS uses Xinerama screen numbers, where screen 0
// is the primary output. This primary-first conversion is shared by the hint
// (set_fullscreen_on_monitor) and diagnostic logging.
static int ewmh_index_for_xsorted(int monitor_index, int primary_index)
{
    return (monitor_index == primary_index)
            ? 0
            : (monitor_index < primary_index ? monitor_index + 1 : monitor_index);
}

// One atomic read: all active monitors (logical + physical geometry) and which
// one is the primary output, sorted by x. Used for guard, decision-level target
// selection and direction publishing; NOT for final window geometry/hint.
static bool collect_topology_snapshot(struct display *display, TopologySnapshot *out) {
    if (!out) {
        return false;
    }
    xcb_connection_t *conn = display->xcbconnection;
    xcb_window_t root = display->xcbscreen->root;

    xcb_randr_get_output_primary_reply_t *primary_reply =
        xcb_randr_get_output_primary_reply(conn,
            xcb_randr_get_output_primary(conn, root), NULL);
    if (!primary_reply || primary_reply->output == XCB_NONE) {
        free(primary_reply);
        return false;
    }
    const xcb_randr_output_t primary_output = primary_reply->output;
    free(primary_reply);

    xcb_randr_get_screen_resources_current_reply_t *res_reply =
        xcb_randr_get_screen_resources_current_reply(conn,
            xcb_randr_get_screen_resources_current(conn, root), NULL);
    if (!res_reply) {
        return false;
    }

    xcb_randr_crtc_t *crtcs = xcb_randr_get_screen_resources_current_crtcs(res_reply);
    const int ncrtc = xcb_randr_get_screen_resources_current_crtcs_length(res_reply);
    for (int i = 0; i < ncrtc && out->count < 16; i++) {
        xcb_randr_get_crtc_info_reply_t *ci = xcb_randr_get_crtc_info_reply(conn,
            xcb_randr_get_crtc_info(conn, crtcs[i], XCB_CURRENT_TIME), NULL);
        if (ci && ci->mode != XCB_NONE && ci->width > 0 && ci->height > 0) {
            TopologySnapshot::Monitor &m = out->monitors[out->count];
            m.x = ci->x; m.y = ci->y;
            m.width = ci->width; m.height = ci->height;
            m.is_primary = false;
            xcb_randr_output_t *outputs = xcb_randr_get_crtc_info_outputs(ci);
            const int nout = xcb_randr_get_crtc_info_outputs_length(ci);
            for (int j = 0; j < nout; j++) {
                if (outputs[j] == primary_output) { m.is_primary = true; break; }
            }
            // Raw CRTC geometry; x-sort and diagnostic EWMH log happen below.
            ALOGI("collect topology: crtc#%d out0=0x%x nout=%d geo=(%d,%d %dx%d) primary=%d",
                  i, nout > 0 ? (unsigned)outputs[0] : 0, nout,
                  m.x, m.y, m.width, m.height, m.is_primary);
            if (!crtc_mode_size(res_reply, ci, &m.phys_width, &m.phys_height)) {
                m.phys_width = ci->width; m.phys_height = ci->height;
            }
            out->count++;
        }
        free(ci);
    }
    free(res_reply);

    if (out->count == 0) {
        return false;
    }
    // x-sort, so index space matches get_monitor_info / set_fullscreen_on_monitor.
    for (int i = 0; i < out->count - 1; i++) {
        for (int j = i + 1; j < out->count; j++) {
            if (out->monitors[j].x < out->monitors[i].x) {
                auto tmp = out->monitors[i];
                out->monitors[i] = out->monitors[j];
                out->monitors[j] = tmp;
            }
        }
    }
    for (int i = 0; i < out->count; i++) {
        if (out->monitors[i].is_primary) { out->primary_index = i; break; }
    }
    // Diagnostic EWMH mapping after x-sort (same formula the hint uses).
    for (int i = 0; i < out->count; i++) {
        const int ewmh = ewmh_index_for_xsorted(i, out->primary_index);
        ALOGI("collect topology: crtc#%d geo=(%d,%d %dx%d) primary=%d -> ewmh_monitor=%d (log)",
              i, out->monitors[i].x, out->monitors[i].y,
              out->monitors[i].width, out->monitors[i].height,
              out->monitors[i].is_primary, ewmh);
    }
    return true;
}

static int monitor_index_for(const TopologySnapshot *snap, int display_type)
{
    if (display_type == HWC_DISPLAY_PRIMARY)
        return snap->primary_index;
    // EXTERNAL: first non-primary monitor. Works for 2+ monitors and, unlike
    // the old (primary == 0) ? 1 : 0, does not run out of range in single-monitor
    // setups (falls back to primary instead).
    for (int i = 0; i < snap->count; i++) {
        if (i != snap->primary_index) return i;
    }
    return snap->primary_index;
}

// 根据 monitor_index 获取对应 Output 的几何信息
// monitor_index: 0 = 第一个 Monitor，1 = 第二个...
static bool get_monitor_info(struct display *display, int monitor_index,
                             const TopologySnapshot *provided)
{
    // Reuse the caller's snapshot when given (apply_placement_locked takes ONE
    // fresh read for both geometry and hint). Otherwise read RandR here. Query
    // failures leave display-> geometry unchanged -- never fall back to the
    // merged virtual desktop size, which used to inflate app icons.
    TopologySnapshot local;
    const TopologySnapshot *snap = provided;
    if (!snap) {
        if (!collect_topology_snapshot(display, &local)) {
            ALOGE("No active CRTCs / primary output found");
            return false;
        }
        snap = &local;
    }

    if (monitor_index < 0 || monitor_index >= snap->count) {
        ALOGW("monitor_index %d out of range (total %d), fallback to primary %d",
              monitor_index, snap->count, snap->primary_index);
        monitor_index = snap->primary_index;
    }

    const TopologySnapshot::Monitor &m = snap->monitors[monitor_index];
    display->primary_x   = m.x;
    display->primary_y   = m.y;
    display->full_width  = m.phys_width;
    display->full_height = m.phys_height;
    display->virtual_width  = m.width;
    display->virtual_height = m.height;

    ALOGI("Selected monitor %d: physical %dx%d virtual %dx%d @ (%d,%d)  (total monitors: %d)",
          monitor_index,
          display->full_width, display->full_height,
          display->virtual_width, display->virtual_height,
          display->primary_x, display->primary_y,
          snap->count);

    return true;
}

// Query whether an external (secondary) display can currently be opened.
// Supported only when the X11 side exposes at least two active CRTCs whose
// geometries differ, i.e. two monitors arranged in extended (non-mirror) mode.
// Mirror mode collapses the monitors onto a single identical CRTC geometry, so
// it does not satisfy the condition.
bool is_external_display_supported(struct display *display) {
    if (!display || !display->xcbconnection || !display->xcbscreen) {
        return false;
    }
    xcb_connection_t *conn = display->xcbconnection;
    xcb_window_t root = display->xcbscreen->root;

    const xcb_query_extension_reply_t *randr_ext =
        xcb_get_extension_data(conn, &xcb_randr_id);
    if (!randr_ext || !randr_ext->present) {
        ALOGW("RandR extension not available; cannot determine external display support");
        return false;
    }

    xcb_randr_get_screen_resources_current_reply_t *res_reply = nullptr;
    xcb_randr_get_screen_resources_current_cookie_t res_cookie =
        xcb_randr_get_screen_resources_current(conn, root);
    res_reply = xcb_randr_get_screen_resources_current_reply(conn, res_cookie, nullptr);
    if (!res_reply) {
        ALOGE("Failed to get screen resources for external display support query");
        return false;
    }

    xcb_randr_crtc_t *crtcs = xcb_randr_get_screen_resources_current_crtcs(res_reply);
    int ncrtc = xcb_randr_get_screen_resources_current_crtcs_length(res_reply);

    struct { int x, y, width, height; } geo[16];
    int n = 0;
    for (int i = 0; i < ncrtc && n < 16; i++) {
        xcb_randr_get_crtc_info_cookie_t c_cookie =
            xcb_randr_get_crtc_info(conn, crtcs[i], XCB_CURRENT_TIME);
        xcb_randr_get_crtc_info_reply_t *c_info =
            xcb_randr_get_crtc_info_reply(conn, c_cookie, nullptr);
        if (c_info && c_info->mode != XCB_NONE &&
            c_info->width > 0 && c_info->height > 0) {
            geo[n].x = c_info->x;
            geo[n].y = c_info->y;
            geo[n].width = c_info->width;
            geo[n].height = c_info->height;
            n++;
        }
        free(c_info);
    }
    free(res_reply);

    // Need at least two active outputs.
    if (n < 2) {
        ALOGI("External display NOT supported: only %d active CRTC(s)", n);
        return false;
    }

    // Mirror mode: every active CRTC shares identical geometry.
    bool mirror = true;
    for (int i = 1; i < n; i++) {
        if (geo[i].x != geo[0].x || geo[i].y != geo[0].y ||
            geo[i].width != geo[0].width || geo[i].height != geo[0].height) {
            mirror = false;
            break;
        }
    }

    if (mirror) {
        ALOGI("External display NOT supported: monitors in mirror mode");
        return false;
    }

    ALOGI("External display supported: %d monitors in extended mode", n);
    return true;
}


static bool get_primary_info(struct display *display)
{
    xcb_connection_t *conn = display->xcbconnection;
    xcb_window_t root = display->xcbscreen->root;

    // Default value (fallback)
    display->primary_x = 0;
    display->primary_y = 0;
    display->full_width = display->xcbscreen->width_in_pixels;
    display->full_height = display->xcbscreen->height_in_pixels;
    display->virtual_width = display->full_width;
    display->virtual_height = display->full_height;

    const xcb_query_extension_reply_t *randr_ext = xcb_get_extension_data(conn, &xcb_randr_id);
    if (!randr_ext || !randr_ext->present) {
        ALOGE("RandR extension not available");
        return false;
    }

    xcb_randr_get_screen_resources_current_reply_t *res_reply = NULL;
    xcb_randr_get_output_primary_reply_t *primary_reply = NULL;
    xcb_randr_get_output_info_reply_t *output_info = NULL;
    xcb_randr_get_crtc_info_reply_t *crtc_info = NULL;

    bool success = false;

    // Get the total size of virtual desktops and the number of CRTCs.
    int total_width = 0;
    int total_height = 0;
    int ncrtc = 0;

    {
        xcb_randr_get_screen_resources_current_cookie_t res_cookie =
            xcb_randr_get_screen_resources_current(conn, root);

        res_reply = xcb_randr_get_screen_resources_current_reply(conn, res_cookie, NULL);
        if (!res_reply) {
            ALOGE("Failed to get screen resources");
            goto cleanup;
        }

        xcb_randr_crtc_t *crtcs = xcb_randr_get_screen_resources_current_crtcs(res_reply);
        ncrtc = xcb_randr_get_screen_resources_current_crtcs_length(res_reply);

        for (int i = 0; i < ncrtc; i++) {
            xcb_randr_get_crtc_info_cookie_t c_cookie =
                xcb_randr_get_crtc_info(conn, crtcs[i], XCB_CURRENT_TIME);
            xcb_randr_get_crtc_info_reply_t *c_info =
                xcb_randr_get_crtc_info_reply(conn, c_cookie, NULL);

            if (c_info && c_info->width > 0 && c_info->height > 0) {
                int right = c_info->x + c_info->width;
                int bottom = c_info->y + c_info->height;
                if (right > total_width) total_width = right;
                if (bottom > total_height) total_height = bottom;
            }
            free(c_info);
        }

        ALOGI("Virtual desktop total size: %dx%d, CRTC count: %d",
              total_width, total_height, ncrtc);
    }

    // Get Primary Output
    {
        xcb_randr_get_output_primary_cookie_t primary_cookie =
            xcb_randr_get_output_primary(conn, root);
        primary_reply = xcb_randr_get_output_primary_reply(conn, primary_cookie, NULL);

        if (!primary_reply || primary_reply->output == XCB_NONE) {
            ALOGE("No primary output found");
            goto cleanup;
        }
    }

    // Get Primary CRTC Information
    {
        xcb_randr_get_output_info_cookie_t output_cookie =
            xcb_randr_get_output_info(conn, primary_reply->output, XCB_CURRENT_TIME);
        output_info = xcb_randr_get_output_info_reply(conn, output_cookie, NULL);

        if (!output_info || output_info->crtc == XCB_NONE) {
            ALOGE("Primary output has no active CRTC");
            goto cleanup;
        }

        xcb_randr_get_crtc_info_cookie_t crtc_cookie =
            xcb_randr_get_crtc_info(conn, output_info->crtc, XCB_CURRENT_TIME);
        crtc_info = xcb_randr_get_crtc_info_reply(conn, crtc_cookie, NULL);

        if (crtc_info && crtc_info->status == XCB_RANDR_SET_CONFIG_SUCCESS &&
            crtc_info->width > 0 && crtc_info->height > 0) {

            bool suspicious = false;

            if (ncrtc > 1) {
                // Multi-screen mode: If the primary CRTC is close to the entire virtual desktop size, it is suspicious.
                if (crtc_info->width >= total_width - 64 &&
                    crtc_info->height >= total_height - 64) {
                    ALOGW("Multi-monitor: CRTC size (%dx%d) ≈ virtual desktop (%dx%d), suspicious!",
                          crtc_info->width, crtc_info->height, total_width, total_height);
                    suspicious = true;
                }
            } else {
                // Single-screen mode: Only protects the maximum resolution.
                if (crtc_info->width > 7680 || crtc_info->height > 4320) {
                    ALOGW("Single monitor: CRTC size (%dx%d) exceeds reasonable limit",
                          crtc_info->width, crtc_info->height);
                    suspicious = true;
                }
            }

            if (!suspicious) {
                display->virtual_width = crtc_info->width;
                display->virtual_height = crtc_info->height;
                if (!crtc_mode_size(res_reply, crtc_info,
                                    &display->full_width, &display->full_height)) {
                    display->full_width = crtc_info->width;
                    display->full_height = crtc_info->height;
                }
                display->primary_x = crtc_info->x;
                display->primary_y = crtc_info->y;

                ALOGI("Primary monitor success: %dx%d @ (%d,%d) | Total: %dx%d | CRTCs: %d",
                      display->full_width, display->full_height,
                      display->primary_x, display->primary_y,
                      total_width, total_height, ncrtc);

                success = true;
            }
        }
    }

cleanup:
    free(res_reply);
    free(primary_reply);
    free(output_info);
    free(crtc_info);

    if (!success) {
        ALOGE("Failed to get reliable primary monitor info, using fallback values");
    }

    return success;
}

// 打开 Android 外部屏时,把 x11 外部 monitor 相对主 monitor 的左右位置发布
// 给 framework。framework 据此重排 Android DisplayTopology,让 Android 逻辑
// 左右与 x11 物理左右一致;输入强推的方向也读同一个 property。
// HAL 接口没有"外部屏位置"参数,用 system property 是最省事且跨进程可靠的通道。
static void publish_external_display_position(struct display *display,
                                              const TopologySnapshot *provided)
{
    TopologySnapshot local;
    const TopologySnapshot *snap = provided;
    if (!snap) {
        if (!collect_topology_snapshot(display, &local)) {
            ALOGW("publish_external_position: no snapshot, keep last value");
            return;
        }
        snap = &local;
    }

    // Android started with only one X11 screen: there is no "external relative
    // to primary" direction yet. Never fall back to the legacy default "right",
    // which would pin Android to a wrong topology before the 2nd monitor exists.
    if (snap->count < 2) {
        ALOGI("publish_external_position: single monitor (%d), skip", snap->count);
        return;
    }

    const TopologySnapshot::Monitor &primary = snap->monitors[snap->primary_index];
    int other_index = -1;
    for (int i = 0; i < snap->count; i++) {
        if (i != snap->primary_index) { other_index = i; break; }
    }
    if (other_index < 0) {
        ALOGW("publish_external_position: no external monitor, skip");
        return;
    }
    const TopologySnapshot::Monitor &other = snap->monitors[other_index];

    // Same overlap comparison as Android DisplayTopology.rearrange(): a larger
    // x-overlap means stacked vertically (TOP/BOTTOM), otherwise side by side.
    const int xOverlap = std::min(primary.x + primary.width, other.x + other.width)
                       - std::max(primary.x, other.x);
    const int yOverlap = std::min(primary.y + primary.height, other.y + other.height)
                       - std::max(primary.y, other.y);
    int32_t position;
    if (xOverlap > yOverlap) {
        position = (other.y < primary.y) ? 3 /* top */ : 4 /* bottom */;
    } else {
        position = (other.x < primary.x) ? 1 /* left */ : 2 /* right */;
    }

    const int decision = g_topology_decision_id.load();
    ALOGI(TOPO_FMT
          "pub-sched: primary[%d](%d,%d %dx%d) other[%d](%d,%d %dx%d) -> pos=%d, tid=%d",
          decision, snap->primary_index, primary.x, primary.y, primary.width, primary.height,
          other_index, other.x, other.y, other.width, other.height, position, current_tid());

    // Refresh the hook from the LIVE primary display. EXTERNAL create_display()
    // also publishes but carries no hook; only a PRIMARY publish may replace the
    // hook, otherwise an EXTERNAL publish could make framework miss the callback.
    // Done under g_hook_mutex (separate from g_publish_mutex: no lock nesting).
    if (display->display_type == HWC_DISPLAY_PRIMARY && display->on_display_topology) {
        std::lock_guard<std::mutex> lock(g_hook_mutex);
        if (g_hook_alive) {
            g_hook_fn = display->on_display_topology;
            g_hook_userdata = display->display_topology_userdata;
        }
    }

    // Schedule only: update the pending state under the mutex and wake the one
    // resident debounce thread. No thread is created here and no display/hook
    // pointer is captured by the thread, so a drag can generate any number of
    // events without a thread storm and without a detached-thread UAF.
    {
        std::lock_guard<std::mutex> lock(g_publish_mutex);
        g_publish_pending = true;
        g_publish_position = position;
        g_publish_decision = decision;
        g_publish_due_ms = monotonic_ms_now() + TOPOLOGY_DEBOUNCE_MS;
    }
    g_publish_cv.notify_one();
}

// The single resident debounce thread. Waits until the pending layout has been
// stable for TOPOLOGY_DEBOUNCE_MS, then delivers the hook from the LIVE primary
// display under g_hook_mutex. Runs on a private thread, never on an X event
// thread (a2e4fe1's mistake that blocked placement -> overlap / reversed window).
static void *topology_publish_thread(void *)
{
    ALOGI("topology publish thread start tid=%d", current_tid());
    for (;;) {
        int32_t position = 0;
        int decision = 0;
        {
            std::unique_lock<std::mutex> lock(g_publish_mutex);

            // Two-phase wait. First wait for a schedule; then wait for its
            // debounce deadline with a TIMED wait. The timed wait is essential:
            // after the last RandR event of a burst no further notify_one()
            // arrives, so an untimed cv.wait() would sleep forever and the final
            // topology (property + hook) would never be published. That left
            // Android's display topology stale after a screen crossing and the
            // pointer controller was torn down -> cursor disappeared.
            while (!g_publish_thread_exit.load()) {
                if (!g_publish_pending) {
                    g_publish_cv.wait(lock, [] {
                        return g_publish_pending || g_publish_thread_exit.load();
                    });
                    continue;
                }
                const int64_t now_ms = monotonic_ms_now();
                if (now_ms >= g_publish_due_ms) {
                    position = g_publish_position;
                    decision = g_publish_decision;
                    g_publish_pending = false;
                    break;
                }
                // A reschedule notifies us early; the loop then re-reads the
                // pushed-back deadline. With no further notify this still wakes
                // exactly at the deadline and delivers the settled layout.
                g_publish_cv.wait_for(
                    lock,
                    std::chrono::milliseconds(g_publish_due_ms - now_ms),
                    [] { return g_publish_thread_exit.load(); });
            }
            if (g_publish_thread_exit.load()) break;
        }

        // Always deliver the hook even when the value is unchanged. EXTERNAL
        // create_display() also publishes but carries no hook; deduplicating
        // here would suppress the later PRIMARY publish and framework would
        // never be notified (it no longer polls the property).
        const bool changed = (position != g_published_topology_position.load());
        g_published_topology_position.store(position);
        const char *value = position == 1 ? "left" : position == 2 ? "right"
                          : position == 3 ? "top" : "bottom";
        property_set("openfde.external_position", value);
        const int tid = current_tid();
        ALOGI(TOPO_FMT "pub-fire: pos=%d (%s) changed=%d tid=%d",
              decision, position, value, changed, tid);

        if (tid == g_primary_event_tid.load() || tid == g_external_event_tid.load()) {
            ALOGE(TOPO_FMT "INVARIANT hook on X event thread: tid=%d "
                  "(primary=%d external=%d)",
                  decision, tid, g_primary_event_tid.load(), g_external_event_tid.load());
        }

        // Lifetime guard: read hook/userdata from the live PRIMARY display, then
        // call under g_hook_mutex while alive. shutdown() takes the same mutex
        // to clear alive before join, so no call can touch a freed backend.
        std::lock_guard<std::mutex> hook_lock(g_hook_mutex);
        if (!g_hook_alive) continue;
        if (g_hook_fn) {
            ALOGI(TOPO_FMT "hook: pos=%d tid=%d", decision, position, tid);
            g_hook_fn(position, g_hook_userdata);
        }
    }
    ALOGI("topology publish thread exit tid=%d", current_tid());
    return nullptr;
}

void start_topology_publish_thread()
{
    if (g_publish_thread) return;
    {
        std::lock_guard<std::mutex> lock(g_hook_mutex);
        g_hook_alive = true;
    }
    g_publish_thread_exit.store(false);
    if (pthread_create(&g_publish_thread, nullptr, topology_publish_thread, nullptr) != 0) {
        ALOGE("failed to start topology publish thread");
        g_publish_thread = 0;
        std::lock_guard<std::mutex> lock(g_hook_mutex);
        g_hook_alive = false;
    }
}

void shutdown_topology_publish_thread()
{
    // Clear alive under the same mutex the thread holds while calling the hook:
    // once we acquire it, no hook call is in flight and none can start.
    {
        std::lock_guard<std::mutex> lock(g_hook_mutex);
        g_hook_alive = false;
        g_hook_fn = nullptr;
        g_hook_userdata = nullptr;
    }
    g_publish_thread_exit.store(true);
    g_publish_cv.notify_all();
    if (g_publish_thread) {
        pthread_join(g_publish_thread, nullptr);
        g_publish_thread = 0;
    }
}

struct display *
create_display(const char *gralloc, int target, bool is_nvidia)
{
    struct display *display = new struct display();
    if (display == NULL) {
        ALOGE("out of memory");
        return NULL;
    }
    display->gtype = get_gralloc_type(gralloc);
    display->refresh = 0;
    display->isMaximized = true;
    display->display_type = target;

    display->x11display = NULL;
    ALOGI("x11 display env %s", getenv("DISPLAY"));
    const char* display_env = getenv("DISPLAY");
    std::string display_path = "unix:/tmpx11/X0";
    if (display_env && strlen(display_env) > 0) {
        std::string display_str(display_env);
        // remove the colon from :0
        display_str.erase(std::remove(display_str.begin(), display_str.end(), ':'), display_str.end());
        display_path = "unix:/tmpx11/X" + display_str;
    }
    display->x11display = XOpenDisplay(display_path.c_str());
    if (!display->x11display){
        ALOGE("Couldn't connect to X11 display.");
	return NULL;
    }
	display->xcbconnection = XGetXCBConnection(display->x11display);
    if (xcb_connection_has_error(display->xcbconnection)) {
        ALOGE("Couldn't connect to X11 display.");
        xcb_disconnect(display->xcbconnection);
        delete display;
        return NULL;
    }
    ALOGD("XMODIFIERS: %s", getenv("XMODIFIERS"));
    XSetEventQueueOwner(display->x11display, XCBOwnsEventQueue);
    display->xcbscreen = xcb_setup_roots_iterator(xcb_get_setup(display->xcbconnection)).data;
    display->screen_default_nbr = XDefaultScreen(display->x11display);
    ALOGD("XDefaultScreen display->screen_default_nbr: %d", display->screen_default_nbr);

    // One snapshot for both the topology publish and the geometry selection
    // below. Reading RandR twice during a transition could publish a direction
    // derived from a different state than the monitor used for sizing.
    TopologySnapshot snap;
    const bool have_snap = collect_topology_snapshot(display, &snap);
    if (target == HWC_DISPLAY_EXTERNAL && have_snap) {
        publish_external_display_position(display, &snap);
    }

    display->multi_windows = property_get_bool("persist.openfde.multi_windows", false);
    if(display->multi_windows){
        display->im = xcb_xim_create(display->xcbconnection, display->screen_default_nbr, NULL);
        xcb_xim_set_im_callback(display->im, &callback, display);
        xcb_xim_set_use_compound_text(display->im, true);
        xcb_xim_set_use_utf8_string(display->im, true);

        // Open connection to XIM server.
        bool result = xcb_xim_open(display->im, open_im_callback, true, display);
        ALOGD("xcb_xim_open result = %d", result);
        if(!result){
            return NULL;
        }
    }

    display->internalCapsLockState = false;
    display->internalNumLockState = false;
    property_set("openfde.x11.display", "1");
    sem_init(&display->egl_go, 0, 0);
    sem_init(&display->egl_done, 0, 0);

    umask(0);
    mkdir("/dev/input", S_IRWXO | S_IRWXG | S_IRWXU);
    chown("/dev/input", 1000, 1000);
    display->task = IOpenfdeTask::getService();
    display->isTouchDown = false;
    display->lastAxisEventNanoSeconds = 0;
    display->gesture_scale = 160;
    // Get screen resolution and scale
    display->scale = 1;

    // One snapshot for both target and geometry: PRIMARY follows the X11
    // primary, EXTERNAL takes the first non-primary monitor. This avoids the
    // old (primary == 0) ? 1 : 0 which breaks on 3+ monitors and in single-
    // monitor mode, and avoids two RandR reads that could disagree.
    TopologySnapshot init_snap;
    const bool have_init_snap = collect_topology_snapshot(display, &init_snap);
    const int monitor_index = have_init_snap
            ? monitor_index_for(&init_snap, target)
            : 0;

    // use randr to get the primary display resolution (prioritize the primary display when using multiple display device).
    if (!get_monitor_info(display, monitor_index, have_init_snap ? &init_snap : nullptr)) {
        // fallback to root window（single display or randr not available）
        display->full_width = display->xcbscreen->width_in_pixels;
        display->full_height = display->xcbscreen->height_in_pixels;
        display->virtual_width = display->full_width;
        display->virtual_height = display->full_height;
        display->primary_x = 0;
        display->primary_y = 0;
        ALOGI("fallback to root window size: %dx%d", display->full_width, display->full_height);
    }
    ALOGD("create_display target: %d", target);

    // 屏幕配置表是进程级全局状态，只能按主屏分辨率构建；扩展屏是单一固定
    // 配置，若也调用 screen_configs_init 会把主屏的配置表覆盖掉。
    if (target == HWC_DISPLAY_PRIMARY) {
        screen_configs_init(display->full_width, display->full_height);
        display->active_config =
            screen_config_set_and_get_index(display->full_width, display->full_height);
    }
    display->width = display->full_width /display->scale;
    display->height = display->full_height /display->scale;
    ALOGI("final display size: %dx%d (scale=%f), primary offset (%d,%d)",
          display->width, display->height, display->scale, display->primary_x, display->primary_y);

    ALOGI("create_display: type=%d → monitor %d, size %dx%d, offset (%d,%d)",
          target, monitor_index,
          display->width, display->height,
          display->primary_x, display->primary_y);

    struct display *d = (struct display*)display;
    d->ptrPrvX = 0;
    d->ptrPrvY = 0;
    d->reverseScroll = property_get_bool("persist.waydroid.reverse_scrolling", false);

    d->input_fd[INPUT_POINTER] = -1;
    mkfifo(INPUT_PIPE_NAME[INPUT_POINTER], S_IRWXO | S_IRWXG | S_IRWXU);
    chown(INPUT_PIPE_NAME[INPUT_POINTER], 1000, 1000);

    
    // for emulate touch input event
    // 模拟触摸路由:x11 每屏一个 display,按本 display 的类型定死
    // (与下方 INPUT_TOUCH/INPUT_TOUCH_EXTERNAL 的创建分支语义一致)。
    d->touch_on_external = (target != HWC_DISPLAY_PRIMARY);
    if(target == HWC_DISPLAY_PRIMARY){
        d->input_fd[INPUT_TOUCH] = -1;
        mkfifo(INPUT_PIPE_NAME[INPUT_TOUCH], S_IRWXO | S_IRWXG | S_IRWXU);
        chown(INPUT_PIPE_NAME[INPUT_TOUCH], 1000, 1000);
    }else{
        d->input_fd[INPUT_TOUCH_EXTERNAL] = -1;
        mkfifo(INPUT_PIPE_NAME[INPUT_TOUCH_EXTERNAL], S_IRWXO | S_IRWXG | S_IRWXU);
        chown(INPUT_PIPE_NAME[INPUT_TOUCH_EXTERNAL], 1000, 1000);
    }
    
    
    for (int i = 0; i < MAX_TOUCHPOINTS; i++)
            d->touch_id[i] = -1;

    d->input_fd[INPUT_KEYBOARD] = -1;
    d->input_fd[INPUT_TABLET] = -1;
    mkfifo(INPUT_PIPE_NAME[INPUT_KEYBOARD], S_IRWXO | S_IRWXG | S_IRWXU);
    chown(INPUT_PIPE_NAME[INPUT_KEYBOARD], 1000, 1000);
    register_key_press_callback(on_key_press);
    register_key_release_callback(on_key_release);
    register_button_press_callback(on_button_press);
    register_button_release_callback(on_button_release);
    register_motion_notify_callback(on_motion_notify);
    if (! find_argb_visual(display)){
	    ALOGE("can't find argb visualid");
	    return NULL;
    }

    display->argb_format = XRenderFindStandardFormat(display->x11display, PictStandardARGB32);

    /*
     * 送显后端探测（visual 已确定后立刻做，结果缓存）。
     * 必须在 event_loop_thread 启动之前完成：宿主 EGL 初始化要收发 X 请求并
     * 等 reply，和事件线程抢读同一个连接会卡死。
     */
    if (is_nvidia)
        (void)x11_hybris_get_ready(display);

    // Only the PRIMARY connection subscribes to RandR. It is the single source
    // of topology decisions: one snapshot produces both displays' placement,
    // and the EXTERNAL thread receives its task through the self-pipe. If both
    // connections subscribed, each thread could act on a different mid-transition
    // state and put the two windows on the same monitor (the residual overlap).
    if (target == HWC_DISPLAY_PRIMARY) {
        xcb_randr_select_input(display->xcbconnection,
                               display->xcbscreen->root,
                               XCB_RANDR_NOTIFY_MASK_SCREEN_CHANGE |
                               XCB_RANDR_NOTIFY_MASK_CRTC_CHANGE |
                               XCB_RANDR_NOTIFY_MASK_OUTPUT_CHANGE);
    }
    xcb_flush(display->xcbconnection);

    // Hwc 1.4: initialize batching/touch state
    display->last_mouse_send_time = 0;
    display->accumulated_relx = 0;
    display->accumulated_rely = 0;
    display->pending_move = false;

    display->next_tracking_id = 0;
    display->active_touch_count = 0;
    display->need_send_touch_btn_down = false;
    display->need_send_touch_btn_up = false;
    for (int i = 0; i < MAX_TOUCHPOINTS; i++) {
        display->touch_x[i] = 0;
        display->touch_y[i] = 0;
        display->touch_changed[i] = false;
        display->touch_tracking_id[i] = -1;
    }

    /*pthread_t event_thread;
    if (pthread_create(&event_thread, NULL, event_loop_thread, display) != 0) {
        ALOGE("Unable to create event processing thread\n");
    }*/

    sim_init_timer();
    sim_set_display(display);

    // Self-pipe used to wake event_loop_thread during teardown (see
    // destroy_display). Created here so it exists before the event thread
    // starts polling it.
    if (pipe(display->event_wakeup_fds) != 0) {
        ALOGE("create_display: pipe() for event wakeup failed");
        display->event_wakeup_fds[0] = display->event_wakeup_fds[1] = -1;
    } else {
        for (int i = 0; i < 2; i++) {
            int fl = fcntl(display->event_wakeup_fds[i], F_GETFL, 0);
            fcntl(display->event_wakeup_fds[i], F_SETFL, fl | O_NONBLOCK);
        }
    }

    // 只有在 create_display 全程成功、display 真正可用后才打开跨屏门控。
    // 放在这里可以避免 XOpenDisplay 失败或 gralloc 分配失败时标志被置真,
    // 导致 Android 单屏仍走双屏强推逻辑。
    if (target == HWC_DISPLAY_EXTERNAL) {
        g_android_external_display_open.store(true);
        // PRIMARY thread needs this to deliver shared placement tasks via pipe.
        g_external_display.store(display);
        ALOGI("create_display: Android external display opened (cross guard ON)");
    }

    return display;
}

void
destroy_display(struct display *display, bool is_nvidia)
{
    // Stop new placement tasks from being queued for a display being torn down.
    // The self-pipe itself stays open until the event thread is joined, so a
    // racing write from PRIMARY remains harmless.
    if (display->display_type == HWC_DISPLAY_EXTERNAL) {
        g_external_display.store(nullptr);
    }

    // 1. Stop the EGL worker thread. It owns the offscreen GL context bound to
    //    this display and loops on egl_go until egl_exit is set. Join before
    //    freeing anything it touches.
    if (display->egl_thread) {
        display->egl_exit = true;
        sem_post(&display->egl_go);
        pthread_join(display->egl_thread, nullptr);
        display->egl_thread = 0;
    }

    // 2. Wake the X event thread out of its poll() immediately (write the
    //    self-pipe) and mark event_exit, so the join below returns at once
    //    instead of blocking until the X connection is torn down. Closing the
    //    connection was the old (unreliable) wakeup and used to hang
    //    pthread_join() for seconds while mStateMutex was held, freezing
    //    SurfaceFlinger -> app dequeueBuffer -110.
    display->event_exit = true;

    if (display->event_wakeup_fds[1] >= 0) {
        const char dummy = 'E';
        if (write(display->event_wakeup_fds[1], &dummy, 1) < 0) {
            // Non-fatal: the thread also re-checks event_exit on its poll timeout.
        }
    }

    // Now the event thread is unblocked and will return; join it.
    if (display->event_thread) {
        pthread_join(display->event_thread, nullptr);
        display->event_thread = 0;
    }

    // Event thread is gone; safe to close the wakeup pipe.
    if (display->event_wakeup_fds[0] >= 0) {
        close(display->event_wakeup_fds[0]);
        display->event_wakeup_fds[0] = -1;
    }
    if (display->event_wakeup_fds[1] >= 0) {
        close(display->event_wakeup_fds[1]);
        display->event_wakeup_fds[1] = -1;
    }

    if (display->ic) {
        display->ic = 0;
    }
    if(display->multi_windows){
        if (display->im) {
            xcb_xim_close(display->im);
            xcb_xim_destroy(display->im);
            display->im = NULL;
        }
    }

    if (display->colormap) {
        xcb_free_colormap(display->xcbconnection, display->colormap);
        display->colormap = 0;
    }

    /* 进程内上屏的 EGL 上下文/纹理/glibc X 连接必须在 X 资源拆掉之前释放 */
    if (is_nvidia)
        x11_hybris_display_destroy(display);

    /*if (display->xcbconnection) {
        xcb_flush(display->xcbconnection);
        xcb_disconnect(display->xcbconnection);
        display->xcbconnection = NULL;
    }*/

    release_pointer_capture(display);

    if (display->x11display) {
        XCloseDisplay(display->x11display);
        display->x11display = NULL;
    }

    // xcbconnection 由 XCloseDisplay 一起关掉，只需置空
    display->xcbconnection = NULL;
    if (display->xcbscreen) {
        display->xcbscreen = NULL;
    }

    // Screen configs are process-global (shared by all displays). Only free
    // them when the primary display is torn down; never on external-display
    // hot-unplug, or the still-live primary would lose its configs.
    if (display->display_type == HWC_DISPLAY_PRIMARY) {
        screen_configs_destroy();
    }
    if (display->display_type == HWC_DISPLAY_EXTERNAL) {
        g_android_external_display_open.store(false);
        g_last_motion_display = -1;
        g_cross_pending = false;
        g_cross_boost_frames = 0;
        ALOGI("destroy_display: Android external display closed (cross guard OFF)");
    }

    delete display;
}

int add_title(xcb_connection_t *conn, xcb_window_t main_win) {
    xcb_intern_atom_cookie_t hints_cookie = xcb_intern_atom(conn, 0, strlen("_MOTIF_WM_HINTS"), "_MOTIF_WM_HINTS");
    xcb_intern_atom_reply_t *hints_reply = xcb_intern_atom_reply(conn, hints_cookie, NULL);
    if (hints_reply) {
        struct {
            uint32_t flags;
            uint32_t functions;
            uint32_t decorations;
            int32_t input_mode;
            uint32_t status;
        } motif_hints = {2, 0, 1, 0, 0}; // flags=2, decorations=1（enable decoration）

        xcb_change_property(conn, XCB_PROP_MODE_REPLACE, main_win,
                           hints_reply->atom, hints_reply->atom, 32,
                           sizeof(motif_hints) / 4, &motif_hints);
        free(hints_reply);

        // force the window manager to reapply properties
        xcb_configure_notify_event_t event = {
            .response_type = XCB_CONFIGURE_NOTIFY,
            .event = main_win,
            .window = main_win,
            .above_sibling = XCB_NONE,
            .x = 0,
            .y = 0,
            .width = 0,
            .height = 0,
            .border_width = 0,
            .override_redirect = 0
        };

        xcb_send_event(conn, 0, main_win, XCB_EVENT_MASK_STRUCTURE_NOTIFY, (const char *)&event);
        xcb_flush(conn);
    }
    return 0;
}


int remove_title(xcb_connection_t *conn, xcb_window_t main_win){
    xcb_intern_atom_cookie_t hints_cookie = xcb_intern_atom(conn, 0, strlen("_MOTIF_WM_HINTS"), "_MOTIF_WM_HINTS");
    xcb_intern_atom_reply_t *hints_reply = xcb_intern_atom_reply(conn, hints_cookie, NULL);
    if (hints_reply) {
	struct {
	    uint32_t flags;
	    uint32_t functions;
	    uint32_t decorations;
	    int32_t input_mode;
	    uint32_t status;
	} motif_hints = {2, 0, 0, 0, 0}; // flags=2, decorations=0
	xcb_change_property(conn, XCB_PROP_MODE_REPLACE, main_win,
			    hints_reply->atom, hints_reply->atom, 32,
			    sizeof(motif_hints) / 4, &motif_hints);
	free(hints_reply);
    }
    return 0;
}

static int find_argb_visual(struct display *display) {
    XVisualInfo vinfo_template = { .screen = DefaultScreen(display->x11display), .depth = 32, .c_class = TrueColor };
    int n_vinfo;
    XVisualInfo *vinfo = XGetVisualInfo(display->x11display, VisualScreenMask | VisualDepthMask | VisualClassMask, &vinfo_template, &n_vinfo);

    if (!vinfo) {
        ALOGE("visual with 32depth not found");
        return 0;
    }

    for (int i = 0; i < n_vinfo; i++) {
        XRenderPictFormat *format = XRenderFindVisualFormat(display->x11display, vinfo[i].visual);
        if (format && format->type == PictTypeDirect && format->direct.alphaMask) {
            ALOGE("found ARGB Visual: id=0x%lx", vinfo[i].visualid);
            display->visualid  = vinfo[i].visualid;
            XFree(vinfo);
            return 1;
        }
    }

    ALOGE("visual with alpha channel not found");
    XFree(vinfo);
    return 0;
}

int
create_shm_buffer(struct buffer *buffer, int width, int height, int format, int pixel_stride, buffer_handle_t target)
{
    // Assume 4bpp formats or none of this is going to work
    int shm_stride = width * 4;
    int size = shm_stride * height;

    buffer->size = size;
    buffer->hal_format = format;
    buffer->format = format;
    assert(buffer->format >= 0);
    buffer->width = width;
    buffer->height = height;
    buffer->pixel_stride = pixel_stride;
    buffer->handle = target;
    buffer->isShm = true;
    int fd = syscall(__NR_memfd_create, "buffer", MFD_ALLOW_SEALING);
    ftruncate(fd, size);
    buffer->shm_data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (buffer->shm_data == MAP_FAILED) {
        ALOGE("mmap failed");
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

