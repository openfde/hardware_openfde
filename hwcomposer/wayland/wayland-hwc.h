/*
 * Copyright © 2011 Benjamin Franzke
 * Copyright © 2010 Intel Corporation
 * Copyright © 2014 Collabora Ltd.
 * Copyright © 2021 Openfde Project.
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

#pragma once

#include "../common/screen_config.h"
#include "../common/gralloc_handle_types.h"

#include <cutils/native_handle.h>
#include <utils/Timers.h>

#include <atomic>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <stdbool.h>
#include <assert.h>
#include <unistd.h>
#include <sys/mman.h>
#include <signal.h>
#include <fcntl.h>
#include <getopt.h>
#include <errno.h>
#include <map>
#include <list>
#include <pthread.h>
#include <semaphore.h>
#include <hardware/hwcomposer.h>
#include <vendor/openfde/task/1.0/IOpenfdeTask.h>
#include <wayland-util.h>

#define EGL_EGLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>

#include <functional>

#define MAX_OUTPUTS 16
#define SCALING_FACTOR_DENOMINATOR 120.0

using ::android::sp;
using ::vendor::openfde::task::V1_0::IOpenfdeTask;

enum {
    INPUT_TOUCH,
    INPUT_TOUCH_EXTERNAL,
    INPUT_KEYBOARD,
    INPUT_POINTER,
    INPUT_TABLET,
    INPUT_TOTAL
};

static const char *INPUT_PIPE_NAME[INPUT_TOTAL] = {
    "/dev/input/wl_touch_events",
    "/dev/input/wl_touch_external_events",
    "/dev/input/wl_keyboard_events",
    "/dev/input/wl_pointer_events",
    "/dev/input/wl_tablet_events"
};

enum {
    GRALLOC_ANDROID,
    GRALLOC_GBM,
    GRALLOC_CROS,
    GRALLOC_DEFAULT,
    GRALLOC_X100,
    GRALLOC_FTG340
};

#define MAX_TOUCHPOINTS 10

struct layerFrame {
    int x;
    int y;
};

struct window;

struct output {
    uint32_t registry_id;
    struct wl_output *wl_output;
    struct zxdg_output_v1 *xdg_output;
    int32_t logical_x, logical_y;
    int32_t logical_width, logical_height;
    int32_t scale;
    char *name;
    char *description;
    // EDID make/model from wl_output.geometry (stored alongside xdg_output's
    // name/description so output identity can be inspected/logged centrally).
    char *make;
    char *model;
    int32_t phys_width_mm;   // Physical width (mm)
    int32_t phys_height_mm;  // Physical height (mm)
    int32_t pixel_width;     // pixel width (physical pixel resolution) of the current mode.
    int32_t pixel_height;    // Pixel height (physical pixel resolution) of the current mode.
    int done;
    // Hotplug removal flag: outputs[] slots are fixed and never shifted
    // (shifting would dangle pointers to array elements such as d->primary,
    // mSecondaryOutput and window->output). On removal only set removed and
    // clear done; iterators skip it and a new output reuses the slot.
    bool removed = false;
    int32_t refresh;
    // Back-pointer to the owning display: wl_output/xdg_output listener data is
    // the output itself, so re-selecting primary and firing the change callback
    // on done need it to find the display.
    struct display *display = nullptr;   // owner, used to report runtime mode changes
};


struct display {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_subcompositor *subcompositor;
    struct wl_seat *seat;
    struct wl_shell *shell;
    struct wl_shm *shm;
    struct wl_pointer *pointer;
    struct wl_keyboard *keyboard;
    struct wl_touch *touch;
    struct wl_output *output;
    struct wp_presentation *presentation;
    struct wp_viewporter *viewporter;
    struct android_wlegl *android_wlegl;
    struct zwp_linux_dmabuf_v1 *dmabuf;
    struct xdg_wm_base *wm_base;
    struct zwp_tablet_manager_v2* tablet_manager;
    struct zwp_tablet_seat_v2 *tablet_seat;
    struct zwp_pointer_constraints_v1 *pointer_constraints;
    struct zwp_relative_pointer_manager_v1 *relative_pointer_manager;
    struct zwp_relative_pointer_v1 *relative_pointer;
    // Whether pointer lock (game capture) is active. Only in this mode does the
    // host stop sending wl_pointer.motion and leave only raw deltas from
    // zwp_relative_pointer. Normally relative_motion and wl_pointer.motion are
    // delivered in parallel; injecting REL from both paths would give Android
    // double relative motion. The cursor is pinned by ABS each frame so this is
    // invisible, but windows dragged by REL delta would move at 2x speed and
    // drift progressively away from the cursor.
    bool pointer_locked = false;
    struct zwp_idle_inhibit_manager_v1 *idle_manager;
    struct wp_fractional_scale_manager_v1 *fractional_scale_manager;
    struct zwp_pointer_gestures_v1 *pointer_gestures;
    struct zwp_pointer_gesture_swipe_v1 *pointer_gestures_swipe;
    struct zwp_pointer_gesture_pinch_v1 *pointer_gestures_pinch;
    int gtype;
    double scale;
    int display_type;
    double locally_calculated_scale;

    bool four_finger_gesture_active;
    bool four_finger_app_launcher_triggered;

    int input_fd[INPUT_TOTAL];
    int ptrPrvX;
    int ptrPrvY;
    // Physical output the pointer was on in the previous frame: used for
    // cross-screen frame detection (synthesizing the REL overflow amount) and
    // for the "physical screen vs Android focused screen" divergence check
    // that triggers the boosted REL fallback.
    struct output *ptrOutput = nullptr;
    // Remaining frames allowed to inject the strong cross-screen REL fallback
    // (mirrors x11's g_cross_boost_frames: bounded to prevent a stale
    // fde.last_display_id from pushing forever, and zeroed during drags).
    int cross_boost_frames = 0;
    double wheelAccumulatorX;
    double wheelAccumulatorY;
    bool wheelEvtIsDiscrete;
    bool reverseScroll;
    bool isTouchDown;
    // 模拟触摸(click_as_touch / 滚轮转触摸)写哪个设备:主屏设备被 EventHub
    // 绑到 display 0,外接屏设备绑到外接屏 viewport。x11 每屏一个 display,
    // 创建时按 display_type 定死;wayland 单 display,由 pointer_handle_motion
    // 按指针所在物理屏动态更新。
    bool touch_on_external = false;
    bool isMouseLeftDown;
    int axisY;
    int axisX;
    int64_t lastAxisEventNanoSeconds;
    int touch_id[MAX_TOUCHPOINTS];
    std::map<struct wl_surface *, struct layerFrame> layers;
    std::map<struct wl_surface *, struct window *> windows;
    std::mutex windowsMutex;
    std::map<int, struct wl_surface *> touch_surfaces;
    struct wl_surface *pointer_surface;
    struct wl_surface *cursor_surface;
    struct wp_viewport *cursor_viewport;
    struct wl_surface *tablet_surface;
    std::list<struct zwp_tablet_tool_v2 *> tablet_tools;
    std::map<struct zwp_tablet_tool_v2 *, uint16_t> tablet_tools_evt;

    EGLDisplay egl_dpy;
    std::list<std::function<void()>> egl_work_queue;
    sem_t egl_go;
    sem_t egl_done;

    int width;
    int height;
    // full_*: real physical resolution of the output (never changed by a
    // resolution switch). width/height: the active AOSP resolution.
    // surface_*: size of the fullscreen surface in Wayland surface
    // coordinates (full_* / scale; Wayland has no virtual resolution); AOSP
    // is stretched to it via the viewport. aosp_to_wl_* maps AOSP pixels to
    // surface coordinates and wl_to_aosp_* maps input coordinates back; they
    // are 1/scale and scale when AOSP equals the physical resolution.
    int full_width;
    int full_height;
    int surface_width = 0;
    // Set once create_display() finished; output events before that are init.
    bool output_ready = false;
    // Set by the wayland dispatch thread when the primary output mode/size
    // changed; present() re-derives full_*, scale and surface_* from it.
    std::atomic<bool> output_dirty{false};
    // Monotonic ms (+1) of the last scale change, 0 = none pending. present()
    // requests the nearest AOSP preset once it stays quiet for a while.
    std::atomic<int64_t> target_request_ms{0};
    int surface_height = 0;
    double aosp_to_wl_scale_x = 1.0;
    double aosp_to_wl_scale_y = 1.0;
    double wl_to_aosp_scale_x = 1.0;
    double wl_to_aosp_scale_y = 1.0;
    // Android's external display config resolution, captured when the external
    // display is created. Android does not re-query getAttribute when the host
    // changes the wayland output mode, so input coordinates on the external
    // surface (whose logical size follows the current output mode) must be
    // scaled by external_aosp_width / output->logical_width rather than by the
    // primary display's wl_to_aosp_scale_* (mirrors x11's per-display scale).
    int32_t external_aosp_width = 0;
    int32_t external_aosp_height = 0;
    int refresh;
    uint32_t *formats;
    int formats_count;
    std::map<uint32_t, std::vector<uint64_t>> modifiers;
    bool geo_changed;
    std::map<buffer_handle_t, struct buffer *> buffer_map;
    std::array<uint8_t, 239> keysDown;

    bool isMaximized;
    sp<IOpenfdeTask> task;
    uint32_t serial;
    int64_t mouse_icon_addr;
    int additional_refresh_cursor_times;     //In order to get the final cursor shape
    // Global cursor show/hide arbitration: the wl_pointer cursor is a single
    // resource shared by all displays' validate() calls. One display having no
    // cursor layer this frame must not hide the cursor, because another display
    // may be holding the cursor layer and showing it every frame; otherwise the
    // two fight and flicker. cursor_found_round records the validate sequence of
    // the most recent "any display saw a cursor layer", so the cursor is hidden
    // only after several (>=2) consecutive validate calls see none.
    int64_t validate_seq = 0;
    int64_t cursor_found_round = -1;
    bool ctrl_key_pressed;
    wl_fixed_t gesture_scale;
    bool axis_simulation_two_finger_started;

    bool multi_windows;
    bool preferred_scale;
    struct zxdg_output_manager_v1 *xdg_output_manager;
    struct zxdg_output_v1 *xdg_output;
    struct output outputs[MAX_OUTPUTS];
    int num_outputs;
    struct output *primary;

    // Hook invoked when the set of wayland outputs changes (hotplug). The
    // backend installs it to re-evaluate external-display support and to
    // auto-close the Android external display when the secondary output goes.
    void (*on_external_display_changed)(void*) = nullptr;
    void *external_display_changed_userdata = nullptr;
    // Backend hook: invoked after the external display's relative topology
    // settles. position: 1=left, 2=right, 3=top, 4=bottom (same as x11).
    void (*on_display_topology)(int32_t position, void* userdata) = nullptr;
    void *display_topology_userdata = nullptr;
    // Backend hook invoked whenever zxdg_output_v1 logical position/size
    // changes. Some compositors send logical geometry updates without
    // zxdg_output_v1.done / wl_output.done when the Ubuntu monitor arrangement
    // changes, so topology must be re-evaluated from these events too.
    void (*on_logical_geometry_changed)(void* userdata) = nullptr;
    void *logical_geometry_changed_userdata = nullptr;
    // Stable primary binding: the zxdg_output name of the output chosen as the
    // Android primary display. Host "primary display" switches or logical-origin
    // changes must not remap Android display 0 to another physical monitor.
    std::string primary_output_name;

    int   touch_x[MAX_TOUCHPOINTS];
    int   touch_y[MAX_TOUCHPOINTS];
    bool  touch_changed[MAX_TOUCHPOINTS];
    nsecs_t last_touch_frame_time;

    int next_tracking_id;
    int active_touch_count;
    bool need_send_touch_btn_down;
    bool need_send_touch_btn_up;
    long touch_tracking_id[MAX_TOUCHPOINTS];

    int primary_x = 0;      //primary display X offset
    int primary_y = 0;      //primary display Y offset

    // HWC 1.4: index of the currently active screen configuration
    // (0 == the real/native resolution).
    int active_config;
};

struct buffer {
    struct wl_buffer *buffer;
    struct wp_presentation_feedback *feedback;

    buffer_handle_t handle;
    int width;
    int height;
    unsigned long pixel_stride;
    int format;
    uint32_t hal_format;

    bool isShm;
    void *shm_data;
    int size;
};

struct window {
    struct display *display;
    struct wl_surface *surface;
    // Output this window is fullscreen on (the source of the xdg_output logical
    // desktop offset). pointer_handle_motion uses it to reconstruct global
    // coordinates from surface-local ones, equivalent to root_x/root_y in the
    // x11 backend (the wayland protocol has no global coordinates).
    struct output *output = nullptr;
    // Set once create_window() has finished; configure events dispatched during
    // creation must not trigger a fullscreen re-assert with a default output.
    bool output_bound = false;
    // Guards re-asserting set_fullscreen from xdg_toplevel.configure when the
    // compositor refuses to honor the bound output (prevents a configure loop).
    int fullscreen_reasserts = 0;
    // True for the dedicated external-display toplevel (distinguishes its
    // configure events from primary windows in diagnostics / re-pinning).
    bool isExternal = false;
    struct wp_viewport *viewport;
    struct wl_shell_surface *shell_surface;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *xdg_toplevel;
    struct wp_viewport *bg_viewport;
    struct wl_buffer *bg_buffer;
    struct wl_surface *bg_surface;
    struct wl_subsurface *bg_subsurface;
    struct zwp_locked_pointer_v1 *locked_pointer;
    struct zwp_idle_inhibitor_v1 *idle_inhibitor;
    std::map<size_t, struct wl_surface *> surfaces;
    std::map<size_t, struct wl_subsurface *> subsurfaces;
    std::map<size_t, struct wp_viewport *> viewports;
    struct wl_callback *callback;
    struct buffer *last_layer_buffer;
    struct buffer *snapshot_buffer;
    int lastLayer;
    std::string appID;
    std::string taskID;
    bool isActive;
    struct wp_fractional_scale_v1 *fractional_scale;
};

// The HWC 1.4 screen-configuration table (ScreenConfig / screenConfigs /
// gScreenConfigCount / screen_configs_* ) lives in ../common/screen_config.h.

void
handle_relative_motion(void *data, struct zwp_relative_pointer_v1*,
        uint32_t, uint32_t, wl_fixed_t dx, wl_fixed_t dy, wl_fixed_t, wl_fixed_t);

void
destroy_buffer(struct buffer* buf);

int
create_android_wl_buffer(struct display *display, struct buffer *buffer,
             int width, int height, int format,
             int pixel_stride, buffer_handle_t target);

int
create_dmabuf_wl_buffer(struct display *display, struct buffer *buffer,
             int width, int height, int hal_format, int format,
             int prime_fd, int pixel_stride, int byte_stride,
             int offset, uint64_t modifier, buffer_handle_t target);

int
create_shm_wl_buffer(struct display *display, struct buffer *buffer,
             int width, int height, int format, int pixel_stride, buffer_handle_t target);

void
snapshot_inactive_app_window(struct display *display, struct window *window);

// Recomputes the AOSP<->surface scale factors from the physical size, the
// compositor scale and the active AOSP resolution.
static inline void
wl_update_scale(struct display *display)
{
    const double scale = display->scale > 0 ? display->scale : 1.0;
    const int aosp_w = display->width > 0 ? display->width : display->full_width;
    const int aosp_h = display->height > 0 ? display->height : display->full_height;
    if (aosp_w <= 0 || aosp_h <= 0 || display->full_width <= 0 || display->full_height <= 0) {
        display->aosp_to_wl_scale_x = display->aosp_to_wl_scale_y = 1.0 / scale;
        display->wl_to_aosp_scale_x = display->wl_to_aosp_scale_y = scale;
        return;
    }
    const double surface_w = display->full_width / scale;
    const double surface_h = display->full_height / scale;
    display->aosp_to_wl_scale_x = surface_w / aosp_w;
    display->aosp_to_wl_scale_y = surface_h / aosp_h;
    display->wl_to_aosp_scale_x = aosp_w / surface_w;
    display->wl_to_aosp_scale_y = aosp_h / surface_h;
}

struct display *
create_display(const char* gralloc,int target);
void
destroy_display(struct display *display);

void
destroy_window(struct window *window, bool keep = false);
struct window *
create_window(struct display *display, bool with_dummy, std::string appID, std::string taskID, hwc_color_t color,
              bool map_with_empty_input = false, struct output *target_output = nullptr);
// Thread-safely wait until the compositor has processed all requests submitted
// so far (a wl_display_sync round trip). The sync callback is attached to a
// private event queue so it does not conflict with the wayland dispatch
// thread's default queue; the done event is distributed by the dispatch
// thread's read_events. Returns false on timeout (dispatch thread stuck or
// compositor unresponsive); the caller should proceed but not assume the
// placement has taken effect.
bool
wl_wait_server_sync(struct display *display, int timeout_ms);
void
choose_width_height(struct display* display, int32_t hint_width, int32_t hint_height);

void find_primary(struct display *d);
