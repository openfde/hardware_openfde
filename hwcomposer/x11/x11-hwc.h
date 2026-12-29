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

#pragma once

#include "../common/screen_config.h"
#include "../common/gralloc_handle_types.h"

#include <cutils/native_handle.h>
#include <utils/Timers.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <atomic>
#include <cmath>
#include <cstring>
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
#include <GLES2/gl2.h>

#include <functional>

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <xcb/xcb.h>
#include <xcb/dri3.h>
#include <xcb/present.h>
#include <xcb/xproto.h>
#include <Xlib-xcb.h>
#include <Xrender.h>

#include <xcb/xcb_aux.h>
#include <xcb-imdkit/encoding.h>
#include <xcb-imdkit/imclient.h>
#include <xcb-imdkit/ximproto.h>
#include <xcb-imdkit/imclient_p.h>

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
    GRALLOC_X100,
    GRALLOC_DEFAULT,
    GRALLOC_RANCHU,
    GRALLOC_FTG340
};

// Key up/down state for sim_send_key_event() now lives in the common
// scroll_touch_sim.h header as enum SimKeyState.


#define MAX_TOUCHPOINTS 10

struct layerFrame {
    int x;
    int y;
};

struct window;

struct display {
    xcb_visualid_t visualid;
    /*
     * 实际用于建窗口的 visual / depth。
     * NVIDIA 单窗口全屏时用 host EGLConfig 反推出的不透明 visual（通常 24 位，
     * 没有 alpha 通道），这样窗口天然不透明，合成器不可能把底下的 Linux
     * 桌面/面板混出来；subsurface / 多窗口模式仍用 ARGB32（圆角/透明靠它）。
     * 由 x11-hybris 在 x11_hybris_get_ready() 中选定，create_window() 使用。
     */
    xcb_visualid_t window_visualid = 0;
    int window_depth = 0;
    xcb_colormap_t colormap;
    Display * x11display;
    xcb_connection_t *xcbconnection;
    xcb_screen_t *xcbscreen;
    XRenderPictFormat *  argb_format;
    int screen_default_nbr;
    xcb_xic_t ic;
    xcb_xim_t *im;
    int gtype;
    double scale;
    int display_type;

    int input_fd[INPUT_TOTAL];
    int ptrPrvX;
    int ptrPrvY;
    double wheelAccumulatorX;
    double wheelAccumulatorY;
    bool wheelEvtIsDiscrete;
    bool reverseScroll;
    bool isTouchDown;
    // 模拟触摸的路由字段,见 wayland-hwc.h 同名注释。x11 在 create_display
    // 按 display_type 一次性设置(与旧 display_type 分支语义完全一致)。
    bool touch_on_external = false;
    bool isMouseLeftDown;
    int axisY;
    int axisX;
    int64_t lastAxisEventNanoSeconds;

    int                 touch_move = 0;
    bool                vertical_scroll = true;
    int                 timer_active = 0;
    int                 scroll_speed = 0;
    struct itimerval    timer;

    int touch_id[MAX_TOUCHPOINTS];
    std::map<struct wl_surface *, struct layerFrame> layers;
    std::map<struct wl_surface *, struct window *> windows;
    std::map<std::string, struct window *> *x11_windows;
    std::mutex windowsMutex;

    EGLDisplay egl_dpy;
    // Per-display EGL objects created in egl_init() and released in egl_loop()
    // on close. egl_dpy is the shared default display and must never be
    // eglTerminate()'d here (the primary display uses the same one).
    EGLContext egl_ctx = EGL_NO_CONTEXT;
    EGLSurface egl_surface = EGL_NO_SURFACE;
    std::list<std::function<void()>> egl_work_queue;
    sem_t egl_go;
    sem_t egl_done;
    GLuint shader_program = 0;
    GLuint VAO = 0, VBO = 0, EBO = 0;
    bool gl_initialized = false;

    // Thread lifecycle: the EGL worker and X event threads are bound to this
    // display and must be stopped and joined before the struct is freed (see
    // destroy_display). egl_exit is polled by egl_loop; event_exit marks the
    // event thread for shutdown (closing the X connection unblocks it).
    bool egl_exit = false;
    bool event_exit = false;
    pthread_t egl_thread = 0;
    pthread_t event_thread = 0;

    // Self-pipe used to wake event_loop_thread out of its poll() during
    // teardown, so pthread_join() in destroy_display() returns promptly instead
    // of hanging while the X connection closes (which used to freeze
    // SurfaceFlinger for seconds -> app dequeueBuffer -110). fds[0]=read,
    // fds[1]=write; both -1 when uninitialized.
    int event_wakeup_fds[2] = {-1, -1};

    // Topology diagnostics (read/write only on the owning event thread unless
    // noted). Filled by event_loop_thread / apply_placement_locked and used by
    // the runtime invariants + [TOPO#N] log probes; no functional effect.
    int event_thread_tid = 0;              // gettid() of this display's event loop
    int last_apply_decision = 0;           // decision id of the last apply
    int last_apply_monitor = -1;           // x-sorted monitor the window was moved to
    int last_apply_primary = -1;           // primary observed at that apply
    int last_apply_x = 0, last_apply_y = 0;   // geometry the window was configured to
    int last_apply_w = 0, last_apply_h = 0;

    int width;
    int height;
    // full_*: real physical resolution of the monitor (RandR output mode).
    // virtual_*: logical size of the monitor in the X11 desktop (RandR CRTC),
    // which differs from full_* under X11 fractional scaling (e.g. a 1920x1080
    // panel is 3840x2160 when another screen runs at 2x). X11 windows and
    // pointer events live in the virtual size; AOSP keeps width x height.
    int full_width;
    int full_height;
    int virtual_width = 0;
    int virtual_height = 0;
    // Forward maps Android/AOSP coordinates to the X11 fullscreen window.
    // Reverse maps X11 input coordinates back to Android/AOSP.
    double aosp_to_x11_scale_x = 1.0;
    double aosp_to_x11_scale_y = 1.0;
    double x11_to_aosp_scale_x = 1.0;
    double x11_to_aosp_scale_y = 1.0;
    int refresh;
    uint32_t active_config;
    uint32_t *formats;
    int formats_count;
    std::map<uint32_t, std::vector<uint64_t>> modifiers;
    bool geo_changed;
    // Set by the X event thread after a RandR change; present() then reapplies
    // the Xlib scale transforms, since Xlib is only used from the present thread.
    std::atomic<bool> window_scale_dirty{false};
    // Monotonic ms of the last RandR change (0 = none pending). present()
    // publishes the target AOSP resolution once it stays quiet for a while.
    std::atomic<int64_t> target_request_ms{0};
    // Boot-time topology settle: X11 may finish arranging the dual-monitor
    // layout before hwcomposer starts, so no RandR event is delivered and the
    // external-position property can stay unset/stale. The primary event thread
    // runs one deferred topology publish shortly after startup (no window move).
    bool boot_topology_check_done = false;
    int64_t boot_topology_check_at_ms = 0;
    std::map<buffer_handle_t, struct buffer *> buffer_map;
    std::array<uint8_t, 239> keysDown;

    bool isMaximized;
    sp<IOpenfdeTask> task;
    uint32_t serial;
    int64_t mouse_icon_addr;
    int additional_refresh_cursor_times;     //In order to get the final cursor shape
    Cursor current_cursor;
    bool ctrl_key_pressed;
    wl_fixed_t gesture_scale;
    bool axis_simulation_two_finger_started;
    bool internalCapsLockState;
    bool internalNumLockState;
    std::mutex internalCapsLockStateMutex;
    std::mutex internalNumLockStateMutex;
    bool multi_windows;

    int primary_x = 0;      //primary display X offset
    int primary_y = 0;      //primary display Y offset
    bool is_fullscreen = true;  //Initially full screen (for toggle state tracking)
    int event_root_x = 0;
    int event_root_y = 0;
    bool mouse_left_btn_pressed = false;

    // OpenFDE pointer capture: the physical X pointer is confined to the
    // target app window via xcb_grab_pointer(). Input injection and cursor
    // rendering keep using the original X11 MotionNotify path.
    bool pointer_captured = false;
    xcb_window_t capture_window = XCB_NONE;

    // New addition: For mouse batch processing and frequency reduction
    nsecs_t last_mouse_send_time;      // Last sent time
    int accumulated_relx;              // Cumulative relative X-movement
    int accumulated_rely;              // Cumulative relative Y-movement
    bool pending_move;                 // Are there any pending mobile calls
    int   touch_x[MAX_TOUCHPOINTS];
    int   touch_y[MAX_TOUCHPOINTS];
    bool  touch_changed[MAX_TOUCHPOINTS];
    nsecs_t last_touch_frame_time;

    int next_tracking_id;
    int active_touch_count;
    bool need_send_touch_btn_down;
    bool need_send_touch_btn_up;
    long touch_tracking_id[MAX_TOUCHPOINTS];

    // Backend hook: invoked from the primary display's event thread when a RandR
    // screen/CRTC/output change is detected, so the backend can react (e.g. close
    // the Android external display when the x11 external becomes unsupported).
    // Only the primary display sets these, which guarantees the callback runs on
    // the primary event thread and never on the display being torn down (that
    // would self-join in destroy_display()).
    void (*on_external_unsupported)(void* userdata) = nullptr;
    void* external_unsupported_userdata = nullptr;

    // Backend hook: invoked (from publish_external_display_position, on the
    // primary event thread) after the external display's relative topology is
    // debounced and settled. position: 1=left, 2=right, 3=top, 4=bottom.
    void (*on_display_topology)(int32_t position, void* userdata) = nullptr;
    void* display_topology_userdata = nullptr;
};

struct buffer {
    struct wl_buffer *buffer;
    struct wp_presentation_feedback *feedback;
    xcb_pixmap_t xcbpixmap;
    Picture xpicture;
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
    xcb_window_t xcbwindow;
    xcb_atom_t wm_protocols;
    xcb_atom_t wm_delete_window;
    xcb_gcontext_t xcbgc;
    Picture xpicture;
    Picture backxpicture;
    Pixmap backpixmap;
    int dri3_fd;
    std::vector<xcb_rectangle_t> rects;
    std::vector<hwc_rect_t> crops;
    
    struct buffer *last_layer_buffer;
    struct buffer *snapshot_buffer;
    int lastLayer;
    std::string appID;
    std::string taskID;
    bool isActive;
};

// The HWC 1.4 screen-configuration table (ScreenConfig / screenConfigs /
// gScreenConfigCount / screen_configs_* ) lives in ../common/screen_config.h.

// Uses bilinear for every AOSP<->window stretch. Convolution filters are
// evaluated on the CPU by the X server and make the system stutter, so
// downscaling intentionally does not switch to them.
static inline void
x11_set_scale_filter(Display *dpy, Picture pic, double, double)
{
    XRenderSetPictureFilter(dpy, pic, FilterBilinear, NULL, 0);
}

void x11_apply_window_scale(struct display *display, struct window *window);

// Recomputes the AOSP<->X11 scale factors between an AOSP display of
// aosp_w x aosp_h and the fullscreen window (the virtual monitor size,
// falling back to the physical size).
static inline void
x11_update_scale(struct display *display, int aosp_w, int aosp_h)
{
    if (display->virtual_width <= 0) display->virtual_width = display->full_width;
    if (display->virtual_height <= 0) display->virtual_height = display->full_height;
    if (display->virtual_width <= 0) display->virtual_width = aosp_w;
    if (display->virtual_height <= 0) display->virtual_height = aosp_h;
    const int x11_w = display->virtual_width;
    const int x11_h = display->virtual_height;
    display->aosp_to_x11_scale_x = aosp_w > 0 ? (double)x11_w / aosp_w : 1.0;
    display->aosp_to_x11_scale_y = aosp_h > 0 ? (double)x11_h / aosp_h : 1.0;
    display->x11_to_aosp_scale_x = x11_w > 0 ? (double)aosp_w / x11_w : 1.0;
    display->x11_to_aosp_scale_y = x11_h > 0 ? (double)aosp_h / x11_h : 1.0;
}

void
handle_relative_motion(void *data, struct zwp_relative_pointer_v1*,
        uint32_t, uint32_t, wl_fixed_t dx, wl_fixed_t dy, wl_fixed_t, wl_fixed_t);

void
destroy_buffer(struct display *display ,struct buffer* buf);

void
snapshot_inactive_app_window(struct display *display, struct window *window);

struct display *
create_display(const char* gralloc, int target, bool is_nvidia);
bool is_external_display_supported(struct display* display);
void *event_loop_thread(void *arg);

// Single resident topology debounce thread. Start once after the displays are
// created; shutdown MUST be called before X11Backend releases the displays or
// the device, otherwise the thread can call a freed hook/userdata.
void start_topology_publish_thread();
void shutdown_topology_publish_thread();

void
destroy_display(struct display *display, bool is_nvidia);
void release_pointer_capture(struct display *display);
void release_pointer_capture_for_window_locked(struct display *display,
                                               xcb_window_t window);
int remove_title(xcb_connection_t *conn, xcb_window_t main_win);

void
destroy_window(struct window *window, bool is_nvidia, bool keep = false);
struct window *
create_window(struct display *display, bool with_dummy, std::string appID, std::string taskID,
              hwc_color_t color, bool is_nvidia);
void
choose_width_height(struct display* display, int32_t hint_width, int32_t hint_height);

void forward_event(xcb_xim_t *im, xcb_xic_t ic, xcb_key_press_event_t *event, void *user_data);
void commit_string(xcb_xim_t *im, xcb_xic_t ic, uint32_t flag, char *str,
                   uint32_t length, uint32_t *keysym, size_t nKeySym,
                   void *user_data);
void disconnected(xcb_xim_t *im, void *user_data);
void create_ic_callback(xcb_xim_t *im, xcb_xic_t new_ic, void *user_data);
void open_im_callback(xcb_xim_t *im, void *user_data);
void update_spot_location(xcb_xim_t *im, xcb_xic_t ic, xcb_point_t spot);
void set_window_title(xcb_connection_t *connection, xcb_window_t window, const std::string &title);
void set_window_class(xcb_connection_t *connection, xcb_window_t window, const std::string &instance_name, const std::string &class_name);
void disable_auto_repeat(Display *display);
void enable_auto_repeat(Display *display);
int create_shm_buffer(struct buffer *buffer, int width, int height, int format, int pixel_stride, buffer_handle_t target);
bool isValidInteger(const std::string& str);
bool isStartWithSpecialSymbols(const std::string& layer_name);
bool isStartWithTidSymbols(const std::string& layer_name);
int add_title(xcb_connection_t *conn, xcb_window_t main_win);
void init_timer();
