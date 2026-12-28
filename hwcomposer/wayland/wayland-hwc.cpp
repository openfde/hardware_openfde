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

#include "wayland-hwc.h"
#include "egl-tools.h"
#include "../common/scroll_touch_sim.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <assert.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <signal.h>
#include <time.h>
#include <fcntl.h>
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

#define ATRACE_TAG ATRACE_TAG_GRAPHICS
#include <cutils/trace.h>
#include <cutils/properties.h>

#include <xkbcommon/xkbcommon.h>

#include <wayland-client.h>
#include <wayland-android-client-protocol.h>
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

#include "xdg-output-unstable-v1-client-protocol.h"

using ::android::hardware::hidl_string;

// Gesture-scaling start distance / stride are platform-specific (wayland vs
// x11 use different step sizes) so they live here, not in the common
// scroll_touch_sim module. The pinch update handler reads
// gesture_scaling_start_distance directly.
#define GESTURE_SCALING_DOWN_STRIDE 30
#define GESTURE_SCALING_UP_STRIDE 480
#define GESTURE_SCALING_DOWN_START_DISTANCE 180.0
#define GESTURE_SCALING_UP_START_DISTANCE 10.0
static double gesture_scaling_start_distance;
static int gesture_scaling_stride;

struct buffer;
static void handle_pinch_update(void *data, struct zwp_pointer_gesture_pinch_v1 *gesture, uint32_t time, wl_fixed_t dx, wl_fixed_t dy, wl_fixed_t scale, wl_fixed_t rotation);
static void handle_pinch_end(void *data, struct zwp_pointer_gesture_pinch_v1 *gesture, uint32_t serial, uint32_t time, int cancelled);

// Dump every output's collected identity info once per distinct state. Called
// from find_primary (which always runs after the initial registry roundtrips and
// on every output geometry change), so it does not depend on zxdg_output.done.
static void dump_outputs(struct display *d) {
    std::string sig;
    char line[512];
    for (int i = 0; i < d->num_outputs; i++) {
        struct output *out = &d->outputs[i];
        snprintf(line, sizeof(line),
                 "WAYLAND_OUTPUT_ID slot=%d id=%u done=%d removed=%d "
                 "name='%s' description='%s' make='%s' model='%s' "
                 "logical=[%d,%d %dx%d] pixel=%dx%d phys=%dx%dmm scale=%d",
                 i, out->registry_id, out->done, out->removed ? 1 : 0,
                 out->name ? out->name : "<null>",
                 out->description ? out->description : "<null>",
                 out->make ? out->make : "<null>",
                 out->model ? out->model : "<null>",
                 out->logical_x, out->logical_y, out->logical_width, out->logical_height,
                 out->pixel_width, out->pixel_height,
                 out->phys_width_mm, out->phys_height_mm, out->scale);
        sig += line;
        sig += '\n';
    }
    static std::string last_sig;
    if (sig == last_sig) return;
    last_sig = sig;
    ALOGI("WAYLAND_OUTPUT_ID dump:\n%s", sig.c_str());
}

void find_primary(struct display *d) {
    dump_outputs(d);
    // Route 2: Android's primary display is pinned to one physical output by its
    // zxdg_output name. Once bound, a host "primary display" switch or a logical
    // desktop origin moving to another monitor must not remap Android display 0.
    // Only re-bind if the bound output is actually removed.
    if (!d->primary_output_name.empty()) {
        for (int i = 0; i < d->num_outputs; i++) {
            struct output *out = &d->outputs[i];
            if (out->done && !out->removed && out->name &&
                d->primary_output_name == out->name) {
                d->primary = out;
                return;
            }
        }
        ALOGW("find_primary: bound output '%s' gone, re-binding",
              d->primary_output_name.c_str());
        d->primary_output_name.clear();
    }

    // First discovery on boot: bind Android display 0 to the top-left monitor
    // of the logical desktop -- leftmost for a side-by-side (horizontal)
    // layout, topmost for a stacked (vertical) layout. The compositor's logical
    // origin (0,0) is not necessarily on the left/top monitor (Ubuntu may put
    // the right monitor at (0,0)), so never rely on (0,0). Orientation uses the
    // same xOverlap > yOverlap rule as topology publish / DisplayTopology.
    struct output *live[MAX_OUTPUTS];
    int n = 0;
    bool all_ready = true;
    for (int i = 0; i < d->num_outputs && n < MAX_OUTPUTS; i++) {
        struct output *out = &d->outputs[i];
        if (out->done && !out->removed && out->pixel_width > 0 && out->pixel_height > 0) {
            live[n++] = out;
            // wl_output.done fires before zxdg_output_v1 logical_position/size
            // and name arrive. Selecting/pinning primary from incomplete logical
            // geometry (all zeros) would bind the wrong (e.g. right) monitor.
            // When xdg_output_manager is present, wait until every live output
            // has its logical size and name; otherwise keep primary NULL so a
            // later done event / create_display's final find_primary re-runs.
            if (d->xdg_output_manager &&
                (out->logical_width <= 0 || out->logical_height <= 0 ||
                 !out->name || !out->name[0])) {
                all_ready = false;
            }
        }
    }
    d->primary = NULL;
    if (n > 0 && all_ready) {
        bool vertical = false;
        if (n >= 2) {
            struct output *a = live[0], *b = live[1];
            const int xOverlap = std::min(a->logical_x + a->logical_width,
                                          b->logical_x + b->logical_width) -
                                 std::max(a->logical_x, b->logical_x);
            const int yOverlap = std::min(a->logical_y + a->logical_height,
                                          b->logical_y + b->logical_height) -
                                 std::max(a->logical_y, b->logical_y);
            vertical = (xOverlap > yOverlap);
        }
        struct output *best = live[0];
        for (int i = 1; i < n; i++) {
            struct output *o = live[i];
            const bool better = vertical
                    ? (o->logical_y < best->logical_y ||
                       (o->logical_y == best->logical_y && o->logical_x < best->logical_x))
                    : (o->logical_x < best->logical_x ||
                       (o->logical_x == best->logical_x && o->logical_y < best->logical_y));
            if (better) best = o;
        }
        d->primary = best;
        ALOGW("find_primary picked %s monitor at logical (%d,%d)",
              vertical ? "top" : "left", best->logical_x, best->logical_y);
    }
    // Never latch the boot primary before create_display() has finished
    // collecting all initial wl_output / zxdg_output events. wl_output.done
    // arrives per-output; pinning on the first completed monitor (e.g. the
    // right HDMI-1 before the left VGA-1) permanently locks the wrong monitor
    // and makes the first external topology reversed.
    if (d->output_ready && d->primary && d->primary->name && d->primary->name[0]) {
        d->primary_output_name = d->primary->name;
        ALOGW("find_primary bound to '%s'", d->primary_output_name.c_str());
    }
}


// Called on the dispatch thread when an output reports new mode/size data.
static void output_geometry_changed(struct output *out) {
    struct display *d = out->display;
    if (!d || !d->output_ready)
        return;
    find_primary(d);
    if (d->primary != out)
        return;
    d->output_dirty = true;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    d->target_request_ms = ts.tv_sec * 1000LL + ts.tv_nsec / 1000000 + 1;
}

static void notify_logical_geometry_changed(struct output *out) {
    if (!out->display) return;
    // If an initial event was late, this re-runs find_primary once all
    // outputs are ready; after pinning it is a no-op (name-bound).
    find_primary(out->display);
    // Ubuntu's monitor arrangement changes may only emit logical_position /
    // logical_size (zxdg_output_v1.done never fired on the target compositor).
    // Re-pin the external window and restretch the surfaces too: on a
    // left/right swap the compositor drops the toplevel's fullscreen output
    // association, and without re-asserting set_fullscreen the external
    // window falls back onto the primary output and overlaps its window.
    if (out->display->output_ready && out->display->on_external_display_changed) {
        out->display->on_external_display_changed(
                out->display->external_display_changed_userdata);
    }
    if (out->display->on_logical_geometry_changed) {
        out->display->on_logical_geometry_changed(
                out->display->logical_geometry_changed_userdata);
    }
}

static void xdg_output_logical_position(void *data, struct zxdg_output_v1 *xdg_output,
                                        int32_t x, int32_t y) {
    struct output *out = (struct output *)data;
    if (out->logical_x == x && out->logical_y == y) return;
    ALOGW("xdg_output_logical_position name='%s' logical_x: %d, logical_y: %d",
          out->name ? out->name : "<null>", x, y);
    out->logical_x = x;
    out->logical_y = y;
    notify_logical_geometry_changed(out);
}

static void xdg_output_logical_size(void *data, struct zxdg_output_v1 *xdg_output,
                                    int32_t width, int32_t height) {
    struct output *out = (struct output *)data;
    if (out->logical_width == width && out->logical_height == height) return;
    ALOGW("xdg_output_logical_size name='%s' logical_width: %d, logical_height: %d",
          out->name ? out->name : "<null>", width, height);
    out->logical_width = width;
    out->logical_height = height;
    notify_logical_geometry_changed(out);
}

static void xdg_output_done(void *data, struct zxdg_output_v1 *xdg_output) {
    ALOGW("xdg_output_done");
    (void)xdg_output;
    struct output *out = (struct output *)data;
    out->done = 1;
    output_geometry_changed(out);
    // Wrap-up for hotplug re-plug: after all outputs are unplugged primary is
    // NULL, and on replug nothing re-selects it, causing
    // isExternalDisplaySupported to misclassify the sole monitor as external.
    // Also, the change callback fired at bind time sees done == 0, so the
    // support state cannot flip once configuration completes; do an extra
    // re-select + callback here (when the output is truly ready). The callback's
    // updateSupported dedups, so repeated triggering is harmless.
    if (out->display) {
        if (!out->display->primary)
            find_primary(out->display);
        if (out->display->on_external_display_changed)
            out->display->on_external_display_changed(
                    out->display->external_display_changed_userdata);
    }
}

static void xdg_output_name(void *data, struct zxdg_output_v1 *xdg_output,
                            const char *name) {
    struct output *out = (struct output *)data;
    if (name) {
        free(out->name);
        out->name = strdup(name);
    }
    // Do NOT pin primary_output_name here. xdg_output_name can arrive while
    // d->primary is still an early pick made before logical positions landed
    // (wl_output.done fires first), which would lock the wrong monitor (e.g.
    // the right one). find_primary pins the name only after selecting the
    // correct top-left monitor from complete logical geometry.
    notify_logical_geometry_changed(out);
}

static void xdg_output_description(void *data, struct zxdg_output_v1 *xdg_output,
                                   const char *description) {
    ALOGW("xdg_output_description");
    struct output *out = (struct output *)data;
    if (description) out->description = strdup(description);
}


static const struct zxdg_output_v1_listener xdg_output_listener = {
    .logical_position = xdg_output_logical_position,
    .logical_size     = xdg_output_logical_size,
    .done             = xdg_output_done,
    .name             = xdg_output_name,
    .description      = xdg_output_description
};


void
destroy_buffer(struct buffer* buf) {
    wl_buffer_destroy(buf->buffer);
    if (buf->isShm)
        munmap(buf->shm_data, buf->size);
    delete buf;
}

static void
buffer_release(void *, struct wl_buffer *)
{
}

static const struct wl_buffer_listener buffer_listener = {
    buffer_release
};

int
create_android_wl_buffer(struct display *display, struct buffer *buffer,
             int width, int height, int format,
             int pixel_stride, buffer_handle_t target)
{
    struct android_wlegl_handle *wlegl_handle;
    struct wl_array ints;
    int *the_ints;

    buffer->width = width;
    buffer->height = height;
    buffer->format = buffer->hal_format = format;
    buffer->pixel_stride = pixel_stride;
    buffer->handle = target;

    wl_array_init(&ints);
    the_ints = (int *)wl_array_add(&ints, target->numInts * sizeof(int));
    memcpy(the_ints, target->data + target->numFds, target->numInts * sizeof(int));
    wlegl_handle = android_wlegl_create_handle(display->android_wlegl, target->numFds, &ints);
    wl_array_release(&ints);

    for (int i = 0; i < target->numFds; i++) {
        android_wlegl_handle_add_fd(wlegl_handle, target->data[i]);
    }

    buffer->buffer = android_wlegl_create_buffer(display->android_wlegl, buffer->width, buffer->height, buffer->pixel_stride, buffer->format, GRALLOC_USAGE_HW_RENDER, wlegl_handle);
    android_wlegl_handle_destroy(wlegl_handle);

    wl_buffer_add_listener(buffer->buffer, &buffer_listener, buffer);

    return 0;
}

static void
create_succeeded(void *data,
         struct zwp_linux_buffer_params_v1 *params,
         struct wl_buffer *new_buffer)
{
    struct buffer *buffer = (struct buffer*)data;

    buffer->buffer = new_buffer;
    wl_buffer_add_listener(buffer->buffer, &buffer_listener, buffer);

    zwp_linux_buffer_params_v1_destroy(params);
}

static void
create_failed(void *data, struct zwp_linux_buffer_params_v1 *params)
{
    struct buffer *buffer = (struct buffer*)data;

    buffer->buffer = NULL;

    zwp_linux_buffer_params_v1_destroy(params);

    ALOGE("%s: zwp_linux_buffer_params.create failed.", __func__);
}

static const struct zwp_linux_buffer_params_v1_listener params_listener = {
    create_succeeded,
    create_failed
};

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
        ALOGE("Current wayland display doesn't support hal format %u", hal_format);
        return -EINVAL;
    }
    return fmt;
}

int
create_dmabuf_wl_buffer(struct display *display, struct buffer *buffer,
             int width, int height, int hal_format, int format,
             int prime_fd, int pixel_stride, int byte_stride,
             int offset, uint64_t modifier, buffer_handle_t target)
{
    struct zwp_linux_buffer_params_v1 *params;

    assert(prime_fd >= 0);
    buffer->hal_format = hal_format;
    buffer->format = (format >= 0) ? format : ConvertHalFormatToDrm(display, hal_format);
    assert(buffer->format >= 0);
    buffer->width = width;
    buffer->height = height;
    buffer->pixel_stride = pixel_stride;
    buffer->handle = target;

    params = zwp_linux_dmabuf_v1_create_params(display->dmabuf);
    zwp_linux_buffer_params_v1_add(params, prime_fd, 0, offset, byte_stride, modifier >> 32, modifier & 0xffffffff);
    zwp_linux_buffer_params_v1_add_listener(params, &params_listener, buffer);

    buffer->buffer = zwp_linux_buffer_params_v1_create_immed(params, buffer->width, buffer->height, buffer->format, 0);
    wl_buffer_add_listener(buffer->buffer, &buffer_listener, buffer);

    return 0;
}

static int 
ConvertHalFormatToShm(uint32_t hal_format) {
    uint32_t fmt;

    switch (hal_format) {
        case HAL_PIXEL_FORMAT_RGBX_8888:
            fmt = WL_SHM_FORMAT_XRGB8888;
            break;
        case HAL_PIXEL_FORMAT_RGBA_8888:
            fmt = WL_SHM_FORMAT_ARGB8888;
            break;
        default:
            ALOGE("Cannot convert hal format to shm format %u", hal_format);
            return -EINVAL;
    }
    return fmt;
}

int
create_shm_wl_buffer(struct display *display, struct buffer *buffer,
             int width, int height, int format, int pixel_stride, buffer_handle_t target)
{
    // Assume 4bpp formats or none of this is going to work
    int shm_stride = width * 4;
    int size = shm_stride * height;

    buffer->size = size;
    buffer->hal_format = format;
    buffer->format = ConvertHalFormatToShm(format);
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
    struct wl_shm_pool *pool = wl_shm_create_pool(display->shm, fd, size);
    buffer->buffer = wl_shm_pool_create_buffer(pool, 0, width, height, shm_stride, buffer->format);
    wl_buffer_add_listener(buffer->buffer, &buffer_listener, buffer);
    wl_shm_pool_destroy(pool);
    close(fd);

    return 0;
}

// Call me from egl_worker_thread only!
void snapshot_inactive_app_window(struct display *display, struct window *window) {
    if (!window->surface || !window->last_layer_buffer
        || window->last_layer_buffer->isShm || window->snapshot_buffer) {
        // Need a surface to draw and a non-SHM buffer to make snapshot from
        return;
    }

    ALOGI("Making inactive window snapshot for %s", window->taskID.c_str());

    struct buffer *old_buf = window->last_layer_buffer;
    struct buffer *new_buf = new struct buffer();
    // FIXME won't work as expected if there are multiple surfaces
    struct wl_surface *surface = window->surface;

    int ret = create_shm_wl_buffer(display, new_buf, old_buf->width, old_buf->height,
                                    HAL_PIXEL_FORMAT_RGBA_8888, old_buf->pixel_stride, old_buf->handle);
    if (ret) {
        ALOGE("failed to create a wayland buffer for window snapshot");
        return;
    }

    egl_render_to_pixels(display, new_buf);

    wl_surface_attach(surface, new_buf->buffer, 0, 0);
    if (wl_surface_get_version(surface) >= WL_SURFACE_DAMAGE_BUFFER_SINCE_VERSION)
        wl_surface_damage_buffer(surface, 0, 0, new_buf->width, new_buf->height);
    else
        wl_surface_damage(surface, 0, 0, new_buf->width, new_buf->height);
    if (!display->viewporter && display->scale > 1) {
        // With no viewporter the scale is guaranteed to be integer
        wl_surface_set_buffer_scale(surface, (int)display->scale);
    }
    wl_surface_commit(surface);

    window->snapshot_buffer = new_buf;
}

static void
xdg_surface_handle_configure(void *, struct xdg_surface *surface,
                 uint32_t serial)
{
    xdg_surface_ack_configure(surface, serial);
}

static const struct xdg_surface_listener xdg_surface_listener = {
    xdg_surface_handle_configure,
};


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

    display->surface_width = width;
    display->surface_height = height;
}

static void
xdg_toplevel_handle_configure(void *data, struct xdg_toplevel *,
                              int32_t width, int32_t height,
                              struct wl_array *)
{
    struct window *window = (struct window *)data;
    ALOGW("xdg_toplevel_handle_configure: width: %d, height: %d ext=%d output='%s' bound=%d surface=%p",
          width, height,
          (window && window->isExternal) ? 1 : 0,
          (window && window->output && window->output->name)
                  ? window->output->name : "<null>",
          (window && window->output_bound) ? 1 : 0,
          (window && window->surface) ? (void*)window->surface : nullptr);
    if (width == 0 || height == 0) {
        // Compositor is deferring to us.
        return;
    }
    if (!window || !window->display || !window->output_bound ||
        !window->output || !window->xdg_toplevel) {
        return;
    }
    struct output *out = window->output;
    if (out->logical_width <= 0 || out->logical_height <= 0) {
        return;
    }
    // On a Wayland monitor arrangement change (e.g. left/right swap) the
    // compositor may reconfigure a toplevel AFTER all output events have been
    // dispatched, dropping its fullscreen output association and placing it on
    // the default/primary output (configure reports the primary's size).
    // Re-assert set_fullscreen with this window's bound wl_output right here,
    // bounded so an uncooperative compositor cannot cause a configure loop.
    if (width == out->logical_width && height == out->logical_height) {
        window->fullscreen_reasserts = 0;
        return;
    }
    if (window->fullscreen_reasserts >= 3 || !out->wl_output) {
        return;
    }
    window->fullscreen_reasserts++;
    ALOGI("xdg_toplevel_handle_configure: re-assert fullscreen on '%s' (%dx%d, got %dx%d, attempt=%d)",
          out->name ? out->name : "<null>",
          out->logical_width, out->logical_height, width, height,
          window->fullscreen_reasserts);
    // Unset first: if the compositor already considers this toplevel fullscreen
    // (possibly on the wrong/default output) a bare set_fullscreen with the
    // same hint can be treated as a no-op, leaving the black external window
    // mapped on the primary output where a click raises it over the primary.
    xdg_toplevel_unset_fullscreen(window->xdg_toplevel);
    xdg_toplevel_set_fullscreen(window->xdg_toplevel, out->wl_output);
    if (window->xdg_surface) {
        xdg_surface_set_window_geometry(window->xdg_surface, 0, 0,
                                        out->logical_width, out->logical_height);
    }
    wl_surface_commit(window->surface);
    wl_display_flush(window->display->display);
}

// sim_send_key_event is declared in ../common/scroll_touch_sim.h

static void
xdg_toplevel_handle_close(void *data, struct xdg_toplevel *)
{
    struct window *window = (struct window *)data;

    // simulate user input to restart idle timeout (TODO: find a better way)
    sim_send_key_event(window->display, 0, SIM_KEY_PRESSED);
    sim_send_key_event(window->display, 0, SIM_KEY_RELEASED);

    if (window->display->task != nullptr) {
        if (window->taskID != "none") {
            if (window->taskID == "0") {
                property_set("openfde.active_apps", "none");
                window->display->task->removeAllVisibleRecentTasks();
            } else {
                window->display->task->removeTask(stoi(window->taskID));
            }
        }
    }

    std::scoped_lock lock(window->display->windowsMutex);
    destroy_window(window, true);
}

static const struct xdg_toplevel_listener xdg_toplevel_listener = {
    xdg_toplevel_handle_configure,
    xdg_toplevel_handle_close,
};

void
shell_surface_ping(void *, struct wl_shell_surface *shell_surface, uint32_t serial)
{
    wl_shell_surface_pong(shell_surface, serial);
}

void
shell_surface_configure(void *data, struct wl_shell_surface *, uint32_t, int32_t width, int32_t height)
{
    ALOGW("shell_surface_configure: width: %d, height: %d",width, height);
    struct window *window = (struct window *)data;
    struct display *display = window->display;

    if (width == 0 || height == 0) {
		/* Compositor is deferring to us */
		return;
	}

    if (!display->surface_width || !display->surface_height) {
        choose_width_height(display, width, height);
    }
}

void
shell_surface_popup_done(void *, struct wl_shell_surface *)
{
}

struct wl_shell_surface_listener shell_surface_listener = {
	&shell_surface_ping,
	&shell_surface_configure,
	&shell_surface_popup_done
};

void
destroy_window(struct window *window, bool keep)
{
    if (window->isActive) {
        if (window->fractional_scale) {
            wp_fractional_scale_v1_destroy(window->fractional_scale);
            window->fractional_scale = NULL;
        }
        if (window->callback)
            wl_callback_destroy(window->callback);

        for (auto it = window->surfaces.begin(); it != window->surfaces.end(); it++) {
            if (window->viewports[it->first])
                wp_viewport_destroy(window->viewports[it->first]);
            wl_subsurface_destroy(window->subsurfaces[it->first]);
            wl_surface_destroy(it->second);
        }
        if (window->xdg_toplevel)
            xdg_toplevel_destroy(window->xdg_toplevel);
        if (window->xdg_surface)
            xdg_surface_destroy(window->xdg_surface);
        if (window->shell_surface)
            wl_shell_surface_destroy(window->shell_surface);
        if (window->bg_viewport)
            wp_viewport_destroy(window->bg_viewport);
        if (window->bg_subsurface)
            wl_subsurface_destroy(window->bg_subsurface);
        if (window->bg_surface)
            wl_surface_destroy(window->bg_surface);
        if (window->bg_buffer)
            wl_buffer_destroy(window->bg_buffer);
        if (window->viewport)
            wp_viewport_destroy(window->viewport);

        wl_surface_destroy(window->surface);
        wl_display_flush(window->display->display);

        // Clear all surface entries of this window from the global reverse
        // lookup maps. Both layers/windows are keyed by wl_surface pointer, and
        // the wayland connection's allocator recycles addresses of freed
        // proxies: when frequently toggling the external display / app windows,
        // a newly created surface (especially the secondary window's toplevel)
        // can easily collide with a stale entry from a destroyed window, so
        // pointer_handle_motion's layers[pointer_surface] offset lookup returns
        // the old window's layer position, globally shifting reconstructed
        // coordinates and splitting click-target display detection (left half
        // of the external display works, right half clicks into primary). Erase
        // the toplevel/bg/all subsurfaces one by one.
        struct display *d = window->display;
        d->windows.erase(window->surface);
        d->layers.erase(window->surface);
        if (window->bg_surface) {
            d->windows.erase(window->bg_surface);
            d->layers.erase(window->bg_surface);
        }
        for (auto it = window->surfaces.begin(); it != window->surfaces.end(); it++) {
            d->windows.erase(it->second);
            d->layers.erase(it->second);
        }
    }
    if (keep)
        window->isActive = false;
    else
        delete window;
}

bool
wl_wait_server_sync(struct display *display, int timeout_ms)
{
    struct wl_event_queue *queue = wl_display_create_queue(display->display);
    if (!queue)
        return false;
    struct wl_callback *cb = wl_display_sync(display->display);
    if (!cb) {
        wl_event_queue_destroy(queue);
        return false;
    }
    // Attach the sync callback to a private queue: this thread only dispatches
    // already-read events on that queue, without interfering with the wayland
    // dispatch thread's default queue (dispatch_queue_pending is thread-safe).
    // The done event is distributed to the private queue by the dispatch
    // thread's read_events; its arrival means the server has processed all
    // requests before sync in order (fullscreen, commit, etc.).
    wl_proxy_set_queue((struct wl_proxy *)cb, queue);
    int waited = 0;
    bool done = false;
    while (waited < timeout_ms) {
        if (wl_display_dispatch_queue_pending(display->display, queue) > 0) {
            done = true;
            break;
        }
        usleep(1000);
        waited++;
    }
    wl_callback_destroy(cb);
    wl_event_queue_destroy(queue);
    return done;
}

static void fractional_scale_handle_preferred_scale(void *data, struct wp_fractional_scale_v1 *,
            uint32_t scale_times_120) {
    ALOGW("fractional_scale_handle_preferred_scale scale_times_120: %d", scale_times_120);
    struct display *display = (struct display *)data;
    if (!display->viewporter) {
        // We should always have the viewporter if we have the fractional scale manager
        // but for debugging purpuses we may decide to disable one
        return;
    }
    double scale = scale_times_120 / SCALING_FACTOR_DENOMINATOR;
    if(display->scale != scale){
        display->scale = scale;
        display->locally_calculated_scale = scale;
        wl_update_scale(display);
        {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            display->target_request_ms = ts.tv_sec * 1000LL + ts.tv_nsec / 1000000 + 1;
        }
        ALOGW("fractional_scale_handle_preferred_scale display->scale: %f", display->scale);
        display->preferred_scale = true;
    }
}

static const struct wp_fractional_scale_v1_listener fractional_scale_listener = {
    .preferred_scale = fractional_scale_handle_preferred_scale
};

struct window *
create_window(struct display *display, bool use_subsurfaces, std::string appID, std::string taskID, hwc_color_t color,
              bool map_with_empty_input, struct output *target_output)
{
    struct window *window = new struct window();
    if (!window)
        return NULL;

    window->callback = NULL;
    window->display = display;
    window->surface = wl_compositor_create_surface(display->compositor);
    window->appID = appID;
    window->taskID = taskID;
    window->isActive = true;
    window->isExternal = (target_output != nullptr);
    window->bg_viewport = NULL;
    window->bg_buffer = NULL;
    window->bg_surface = NULL;
    window->bg_subsurface = NULL;

    bool calibrating = !display->surface_height || !display->surface_width;

    if (display->wm_base) {
        window->xdg_surface =
                xdg_wm_base_get_xdg_surface(display->wm_base, window->surface);
        assert(window->xdg_surface);
        
        xdg_surface_add_listener(window->xdg_surface,
                                     &xdg_surface_listener, window);

        window->xdg_toplevel = xdg_surface_get_toplevel(window->xdg_surface);
        assert(window->xdg_toplevel);
        xdg_toplevel_add_listener(window->xdg_toplevel, &xdg_toplevel_listener, window);
        // A window bound to a specific output must never start maximized on
        // the compositor's default output: changing fullscreen output afterwards
        // can resize the toplevel without moving it off the primary output.
        if (!target_output &&
            (display->isMaximized || !display->surface_height || !display->surface_width))
            xdg_toplevel_set_maximized(window->xdg_toplevel);
        const hidl_string appID_hidl(appID);
        hidl_string appName_hidl(appID);
        if (appID != "Openfde" && display->task)
            display->task->getAppName(appID_hidl, [&](const hidl_string &value)
                                      { xdg_toplevel_set_title(window->xdg_toplevel, value.c_str()); });
        else
            xdg_toplevel_set_title(window->xdg_toplevel, appID.c_str());
        if (map_with_empty_input) {
            // For the secondary window only: map with an empty input region.
            // create_window commits the mapped window before returning; with a
            // non-empty input region the window first appears as a normal window
            // on the primary output (right under the pointer) ->
            // pointer_enter(secondary surface); when set_fullscreen then moves
            // it to the external output, the compositor sends no leave, so
            // pointer_surface stays stuck on the secondary surface forever —
            // global coordinate reconstruction maps primary-screen pointers to
            // the external display, all mouse events route to the external
            // display, and phys_on_primary being permanently false makes the
            // divergence-boost push Android's pointer there too, never
            // recovering. An empty input region produces no pointer events
            // during mapping; the caller restores the input region after the
            // window is moved to the external output.
            struct wl_region *empty = wl_compositor_create_region(display->compositor);
            wl_surface_set_input_region(window->surface, empty);
            wl_region_destroy(empty);
        }
        if(!display->multi_windows){
            struct wl_output *fullscreen_out = NULL;
            if (target_output) {
                fullscreen_out = target_output->wl_output;
            } else if (display->primary) {
                fullscreen_out = display->primary->wl_output;
            }
            // The external window's FIRST fullscreen state must name its own
            // wl_output. Fullscreening on primary and re-fullscreening later
            // makes Mutter keep the window at the primary output's position
            // (only changing its size), which shows up as a black block over
            // the primary window when external is placed left/top.
            xdg_toplevel_set_fullscreen(window->xdg_toplevel, fullscreen_out);
        }
        // Record the window's owning output: defaults to primary; an external
        // window is bound to target_output from creation.
        window->output = target_output ? target_output : display->primary;

        if (appID != "Openfde")
            appID = "openfde." + appID;
        xdg_toplevel_set_app_id(window->xdg_toplevel, appID.c_str());
    } else if (display->shell) {
        window->shell_surface =
            wl_shell_get_shell_surface(display->shell, window->surface);
        assert(window->shell_surface);

        wl_shell_surface_add_listener(window->shell_surface, &shell_surface_listener, window);
        wl_shell_surface_set_toplevel(window->shell_surface);
        if (display->isMaximized || !display->surface_height || !display->surface_width)
            wl_shell_surface_set_maximized(window->shell_surface, display->output);
        const hidl_string appID_hidl(appID);
        hidl_string appName_hidl(appID);
        if (appID != "Openfde" && display->task)
            display->task->getAppName(appID_hidl, [&](const hidl_string &value)
                                      { wl_shell_surface_set_title(window->shell_surface, value.c_str()); });
        else
            wl_shell_surface_set_title(window->shell_surface, appID.c_str());
    } else {
        assert(0);
    }

    wl_surface_commit(window->surface);

    if (calibrating && display->fractional_scale_manager) {
        // We only support one global scale
        window->fractional_scale = wp_fractional_scale_manager_v1_get_fractional_scale(
                display->fractional_scale_manager, window->surface);
        wp_fractional_scale_v1_add_listener(window->fractional_scale, &fractional_scale_listener, display);
        // The old implementation used wl_display_roundtrip to synchronously
        // dispatch preferred_scale on this thread, concurrently dispatching the
        // same queue as the wayland dispatch thread (forbidden by libwayland),
        // causing occasional flicker when frequently opening/closing windows.
        // Switch to single-reader cooperation: wait for the server to process
        // the requests (preferred_scale emitted), then wait for the dispatch
        // thread to handle the event; on timeout, fall back in
        // finished_computing_scale just as when the compositor does not emit it.
        int waited = 0;
        while (!display->preferred_scale && waited < 500) {
            wl_wait_server_sync(display, 50);
            usleep(2000);
            waited += 2;
        }
    }
    finished_computing_scale(display);

    /* Wait until the server has processed the commit and all previous requests
     * (formerly a roundtrip, see above). The configure size callback is handled
     * asynchronously on the dispatch thread and does not affect this — the
     * calibrating size-fallback logic stays as before. */
    wl_wait_server_sync(display, 100);
    wl_surface_commit(window->surface);

    if (calibrating) {
        // If we did not receive a window size from the compositor we have to fall back to using the whole output size
        // At the time of writing this happens on wlroots compositors
        if (!display->surface_height)
            display->surface_height = display->full_height / display->scale;
        if (!display->surface_width)
            display->surface_width = display->full_width / display->scale;
    }

    // No subsurface background for us!
    if (!use_subsurfaces && !display->subcompositor)
        return window;

    int fd = syscall(SYS_memfd_create, "buffer", 0);
    ftruncate(fd, 4);
    void *shm_data = mmap(NULL, 4, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (shm_data == MAP_FAILED) {
        ALOGE("mmap failed");
        close(fd);
        exit(1);
    }
    uint32_t *buf = (uint32_t*)shm_data;
    *buf = color.a << 24 | color.r << 16 | color.g << 8 | color.b;

    struct wl_shm_pool *pool = wl_shm_create_pool(display->shm, fd, 4);
    window->bg_buffer = wl_shm_pool_create_buffer(pool, 0, 1, 1, 4, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);

    struct wl_surface *surface = window->surface;
    if (!use_subsurfaces) {
        surface = wl_compositor_create_surface(display->compositor);
        struct wl_subsurface *subsurface = wl_subcompositor_get_subsurface(display->subcompositor, surface, window->surface);
        wl_subsurface_place_below(subsurface, window->surface);
        window->bg_surface = surface;
        window->bg_subsurface = subsurface;
    }

    wl_surface_attach(surface, window->bg_buffer, 0, 0);
    wl_surface_damage_buffer(surface, 0, 0, 1, 1);

    int win_w = display->surface_width;
    int win_h = display->surface_height;
    if (target_output) {
        if (target_output->logical_width > 0) win_w = target_output->logical_width;
        if (target_output->logical_height > 0) win_h = target_output->logical_height;
    }

    if (display->viewporter) {
        window->bg_viewport = wp_viewporter_get_viewport(display->viewporter, surface);
        wp_viewport_set_source(window->bg_viewport, wl_fixed_from_int(0), wl_fixed_from_int(0), wl_fixed_from_int(1), wl_fixed_from_int(1));
        wp_viewport_set_destination(window->bg_viewport, win_w, win_h);
        ALOGE("create_window bg_viewport width: %d, height: %d", win_w, win_h);
    }

    if (display->wm_base)
        xdg_surface_set_window_geometry(window->xdg_surface, 0, 0, win_w, win_h);

    struct wl_region *region = wl_compositor_create_region(display->compositor);
    if (color.a == 0) {
        wl_surface_set_input_region(surface, region);
    }
    if (color.a == 255) {
        wl_region_add(region, 0, 0, win_w, win_h);
        wl_surface_set_opaque_region(surface, region);
    }
    wl_region_destroy(region);

    wl_surface_commit(surface);
    window->output_bound = true;

    return window;
}

// send_key_event / ADD_EVENT macro / ensure_pipe are now provided by
// ../common/scroll_touch_sim.{h,cpp}.

static void
keyboard_handle_keymap(void *, struct wl_keyboard *,
               uint32_t format, int fd, uint32_t size)
{
    if (format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
        char* keymap_shm = (char*)mmap(NULL, size - 1, PROT_READ, MAP_PRIVATE, fd, 0);
        auto xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_DEFAULT_INCLUDES);
        auto xkb_keymap = xkb_keymap_new_from_buffer(xkb_ctx, keymap_shm, size - 1,
                            XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
        const char* namep = xkb_keymap_layout_get_name(xkb_keymap, 0);
        if (namep) {
            // Try to convert XKB name to an android identifier.
            // This is not very good, for example "English (UK)" becomes "english"
            // but android understand only "english_uk" or "english_us"
            std::string layout_name(namep);
            std::string layout_id = layout_name.substr(0, layout_name.find(' '));
            std::transform(layout_id.begin(), layout_id.end(), layout_id.begin(), ::tolower);
            property_set("openfde.keyboard_layout", layout_id.c_str());
        }

        xkb_keymap_unref(xkb_keymap);
        xkb_context_unref(xkb_ctx);
        munmap(keymap_shm, size - 1);
    }
    close(fd);
}

static void
keyboard_handle_enter(void *data, struct wl_keyboard *,
                      uint32_t, struct wl_surface *surface,
                      struct wl_array *)
{
    struct display *display = (struct display *)data;
    ALOGD("keyboard_handle_enter");

    std::scoped_lock lock(display->windowsMutex);
    if (display->windows.find(surface) == display->windows.end())
        return;

    struct window *window = display->windows[surface];

    if (window->display->task != nullptr) {
        if (window->taskID != "none" && window->taskID != "0") {
            window->display->task->setFocusedTask(stoi(window->taskID));
        }
    }
}

static void
keyboard_handle_leave(void *data, struct wl_keyboard *,
                      uint32_t, struct wl_surface *)
{
    struct display *display = (struct display *)data;
    for (size_t i = 0; i < display->keysDown.size(); i++) {
        if (display->keysDown[i] == SIM_KEY_PRESSED) {
            sim_send_key_event(display, i, SIM_KEY_RELEASED);
        }
    }
    ALOGD("keyboard_handle_leave");
    display->ctrl_key_pressed = 0;
}

static void
keyboard_handle_key(void *data, struct wl_keyboard *,
                    uint32_t, uint32_t, uint32_t key,
                    uint32_t state)
{
    if (key == KEY_POWER)
        return;
    struct display* display = (struct display*)data;
    if (key == KEY_LEFTCTRL || key == KEY_RIGHTCTRL){
        display->ctrl_key_pressed = state;
    }
    sim_send_key_event(display, key, (uint32_t)state);
}

static void
keyboard_handle_modifiers(void *, struct wl_keyboard *, uint32_t, uint32_t,
                          uint32_t, uint32_t, uint32_t)
{
}

static void
keyboard_handle_repeat_info(void *, struct wl_keyboard *,
                            int32_t, int32_t)
{
}

static const struct wl_keyboard_listener keyboard_listener = {
    keyboard_handle_keymap,
    keyboard_handle_enter,
    keyboard_handle_leave,
    keyboard_handle_key,
    keyboard_handle_modifiers,
    keyboard_handle_repeat_info,
};

// sim_pointer_button_to_touch_down / _up are now provided by
// ../common/scroll_touch_sim.{h,cpp} as sim_pointer_button_to_touch_{down,up}.

static void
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

static void
pointer_handle_motion(void *data, struct wl_pointer *,
                      uint32_t, wl_fixed_t sx, wl_fixed_t sy)
{
    struct display* display = (struct display*)data;
    if(display->axis_simulation_two_finger_started){
        return;
    }
    int x, y;

    if (sim_ensure_pipe(display, INPUT_POINTER))
        return;

    if (!display->pointer_surface)
        return;
    // ==== Global coordinate reconstruction (aligned with x11 backend px/py)====
    // The wayland protocol has no global coordinates equivalent to X11's
    // root_x/root_y: wl_pointer.motion only gives surface-local sx/sy. During
    // normal movement the surface is the window on the current screen, so sx is
    // that screen's local coordinate; but while dragging (implicit grab) events
    // are always sent in the coordinate system of the window where the press
    // started, so sx can exceed the window bounds and become a "global value
    // from the origin screen". Injecting that directly would send ABS into the
    // wrong screen's coordinate system — the cursor is clamped at the screen
    // edge and the window following the raw coordinates drifts increasingly.
    // Reconstruct the global coordinate in xdg_output logical desktop space,
    // find the physical output the pointer is actually on, then convert its
    // local logical coordinate into that output's Android AOSP coordinate
    // space. Each output has its own AOSP/logical ratio (like x11's per-display
    // x11_to_aosp_scale_x/y): the primary uses wl_to_aosp_scale_*, while the
    // external uses external_aosp_width / output->logical_width. Using the
    // primary's scale for both would misalign the external after a host mode
    // change, because Android's external config stays fixed at creation time.
    struct window *hover_win = nullptr;
    {
        std::scoped_lock lock(display->windowsMutex);
        auto it = display->windows.find(display->pointer_surface);
        if (it != display->windows.end())
            hover_win = it->second;
    }
    struct output *org = hover_win ? hover_win->output : nullptr;
    if (!org)
        org = display->primary;
    int lx = wl_fixed_to_int(sx);
    int ly = wl_fixed_to_int(sy);
    int glx = lx + (org ? org->logical_x : 0);
    int gly = ly + (org ? org->logical_y : 0);
    // Look up the physical output the pointer is currently on (logical space)
    struct output *cur = nullptr;
    for (int i = 0; i < display->num_outputs; i++) {
        struct output *out = &display->outputs[i];
        if (!out->done || out->removed || !out->logical_width)
            continue;
        if (glx >= out->logical_x &&
            glx < out->logical_x + out->logical_width &&
            gly >= out->logical_y &&
            gly < out->logical_y + out->logical_height) {
            cur = out;
            break;
        }
    }
    if (!cur)
        cur = org;
    double to_aosp_x = display->wl_to_aosp_scale_x;
    double to_aosp_y = display->wl_to_aosp_scale_y;
    if (cur && cur != display->primary && cur->logical_width > 0 &&
        cur->logical_height > 0 && display->external_aosp_width > 0 &&
        display->external_aosp_height > 0) {
        to_aosp_x = (double)display->external_aosp_width / cur->logical_width;
        to_aosp_y = (double)display->external_aosp_height / cur->logical_height;
    }
    x = int((glx - (cur ? cur->logical_x : 0)) * to_aosp_x);
    y = int((gly - (cur ? cur->logical_y : 0)) * to_aosp_y);
    x += display->layers[display->pointer_surface].x;
    y += display->layers[display->pointer_surface].y;

    // Relative topology of the external display vs primary, published by the
    // debounced topology publisher from the same logical geometry the Android
    // framework used to rearrange its DisplayTopology. Horizontal layouts push
    // REL_X; vertical (top/bottom) layouts push REL_Y, with the sign derived
    // from external_positive (right/bottom == positive).
    char pos_prop[PROPERTY_VALUE_MAX] = {0};
    property_get("openfde.external_position", pos_prop, "right");
    const bool vertical = (strcmp(pos_prop, "top") == 0 ||
                           strcmp(pos_prop, "bottom") == 0);
    const bool external_positive = (strcmp(pos_prop, "right") == 0 ||
                                    strcmp(pos_prop, "bottom") == 0);

    // REL: within the same screen use the local delta (same unit as ABS); on a
    // cross-screen frame the local delta is a fake displacement, so synthesize
    // the amount just past the previous screen's edge (same as the x11 backend)
    // to guarantee unconsumedDelta triggers Android's own topology switch along
    // the correct axis. Motions between leave/enter in free-movement mode are
    // not injected, but ptrOutput/ptrPrv are kept continuous, so the first
    // motion after crossing also goes through here.
    int relx = 0, rely = 0;
    const bool crossed = (display->ptrOutput != cur);
    if (crossed && display->ptrOutput) {
        // Mirror x11's g_cross_boost_frames: allow a bounded number of strong
        // pushes only when not dragging; large REL during a drag makes the
        // PointerController jitter and leaves the dragged window on the old
        // display.
        display->cross_boost_frames =
                (display->isMouseLeftDown || display->isTouchDown) ? 0 : 12;
        ALOGI("wayland physical cross: -> %s pos=%s drag=%d boost=%d",
              (cur == display->primary) ? "primary" : "external", pos_prop,
              (display->isMouseLeftDown || display->isTouchDown) ? 1 : 0,
              display->cross_boost_frames);
    }
    if (!crossed && display->ptrOutput) {
        relx = x - display->ptrPrvX;
        rely = y - display->ptrPrvY;
    } else if (display->ptrOutput && cur) {
        // Edge distance must be in the previous output's AOSP coordinate space
        // along the crossing axis, matching ptrPrvX/ptrPrvY (produced with that
        // output's scale). At least 8 (same as x11's cross first frame) so the
        // unconsumedDelta always crosses the edge threshold.
        const int prev_aosp_w = (display->ptrOutput == display->primary)
                                        ? display->width
                                        : display->external_aosp_width;
        const int prev_aosp_h = (display->ptrOutput == display->primary)
                                        ? display->height
                                        : display->external_aosp_height;
        const int prev_aosp = vertical
                ? (prev_aosp_h > 0 ? prev_aosp_h
                                   : display->ptrOutput->logical_height * display->scale)
                : (prev_aosp_w > 0 ? prev_aosp_w
                                   : display->ptrOutput->logical_width * display->scale);
        const int prev_prv = vertical ? display->ptrPrvY : display->ptrPrvX;
        // entering_external: the physical pointer is moving onto the external
        // display. move_positive is the sign of that cross in Android's
        // topology coordinates (same rule as x11's on_motion_notify).
        const bool entering_external = (cur != display->primary);
        const bool move_positive = external_positive ? entering_external
                                                     : !entering_external;
        const int delta = move_positive ? std::max(8, (prev_aosp - prev_prv) + 2)
                                        : -std::max(8, prev_prv + 2);
        if (vertical) {
            rely = delta;
            relx = 0;
        } else {
            relx = delta;
            rely = 0;
        }
        ALOGI("wayland cross first frame: entering %s pos=%s axis=%s delta=%d",
              entering_external ? "external" : "primary", pos_prop,
              vertical ? "Y" : "X", delta);
    }
    // Divergence fallback: when the physical screen and Android's focused
    // screen disagree (the switch did not happen on the crossing frame), push
    // hard along the topology axis in the same direction as the x11 backend;
    // ABS is always the true local coordinate and lands the cursor after the
    // switch via same/next batch ABS. Bounded by cross_boost_frames and
    // disabled while dragging so a stale fde.last_display_id cannot push
    // indefinitely or yank the dragged window back to the previous display.
    const bool android_on_primary = (property_get_int32("fde.last_display_id", 0) == 0);
    const bool phys_on_primary = (cur == display->primary);
    const bool dragging = (display->isMouseLeftDown || display->isTouchDown);
    if (display->ptrOutput && display->cross_boost_frames > 0 && !dragging &&
        (phys_on_primary != android_on_primary)) {
        const bool push_to_external = !phys_on_primary;
        const bool push_positive = external_positive ? push_to_external
                                                     : !push_to_external;
        const int boost = push_positive ? 4500 : -4500;
        if (vertical) rely += boost;
        else relx += boost;
        display->cross_boost_frames--;
        ALOGI("wayland boost cross: phys=%s android=%s pos=%s axis=%s delta=%d frames=%d",
              phys_on_primary ? "primary" : "external",
              android_on_primary ? "primary" : "external",
              pos_prop, vertical ? "Y" : "X", vertical ? rely : relx,
              display->cross_boost_frames);
    }
    // During a left-button drag, cap per-frame relative motion so the dragged
    // window follows the cursor without jumping to the target screen edge on
    // the crossing frame (vertical layouts need the same cap on REL_Y).
    if (dragging) {
        int limit = property_get_int32("persist.openfde.drag_rel_limit", 128);
        if (limit <= 0) limit = 128;
        relx = std::max(-limit, std::min(limit, relx));
        if (vertical) rely = std::max(-limit, std::min(limit, rely));
    }
    display->ptrOutput = cur;
    // Simulated-touch routing follows the physical output under the pointer:
    // click_as_touch down/move/up and wheel-to-touch all read this flag through
    // touch_pipe_index to write to that screen's touch device (EventHub binds
    // the two devices to display 0 and the external display respectively).
    const bool on_external = (cur != display->primary);
    if (on_external != display->touch_on_external) {
        ALOGI("pointer route -> %s: orglx=%d orglw=%d curlx=%d curw=%d glx=%d gly=%d local=(%d,%d) scale=(%.3f,%.3f)",
              on_external ? "external" : "primary",
              org ? org->logical_x : -1, org ? org->logical_width : -1,
              cur ? cur->logical_x : -1, cur ? cur->logical_width : -1,
              glx, gly, x, y, to_aosp_x, to_aosp_y);
    }
    display->touch_on_external = on_external;

    if (display->isTouchDown) {
        display->ptrPrvX = x;
        display->ptrPrvY = y;
        sim_pointer_button_to_touch_down(display);
    } else if (sim_pointer_cancel_axis_to_touch(display, false, false)) {
        struct input_event event[5];
        struct timespec rt;
        unsigned int res, n = 0;

        if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
            ALOGE("%s:%d error in touch clock_gettime: %s",
                __FILE__, __LINE__, strerror(errno));
        }

        SIM_ADD_EVENT(EV_ABS, ABS_X, x);
        SIM_ADD_EVENT(EV_ABS, ABS_Y, y);
        SIM_ADD_EVENT(EV_REL, REL_X, relx);
        SIM_ADD_EVENT(EV_REL, REL_Y, rely);
        SIM_ADD_EVENT(EV_SYN, SYN_REPORT, 0);
        display->ptrPrvX = x;
        display->ptrPrvY = y;

        res = write(display->input_fd[INPUT_POINTER], &event, sizeof(event));
        if (res < sizeof(event))
            ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
    }
}

static const struct zwp_relative_pointer_v1_listener relative_pointer_listener = {
	.relative_motion = handle_relative_motion,
};

void
handle_relative_motion(void *data, struct zwp_relative_pointer_v1*,
        uint32_t, uint32_t, wl_fixed_t dx, wl_fixed_t dy, wl_fixed_t, wl_fixed_t)
{
    struct display *display = (struct display *)data;
    if(display->axis_simulation_two_finger_started){
        return;
    }
    // Normally wl_pointer.motion (pointer_handle_motion, ABS+REL) already
    // covers all movement, and the protocol sends relative_motion in parallel;
    // injecting another REL here would double Android's relative motion stream:
    // the cursor is pinned by ABS each frame so it is invisible, but windows
    // dragged by REL delta would run at 2x speed. The x11 backend has only a
    // single injection path, so align with it: inject raw REL from
    // relative_motion only in pointer lock (capture) mode, when
    // wl_pointer.motion stops and this raw delta is the only one available.
    if(!display->pointer_locked){
        return;
    }

    static double acc_x = 0;
    static double acc_y = 0;

    if (sim_ensure_pipe(display, INPUT_POINTER))
        return;

    acc_x += wl_fixed_to_double(dx);
    acc_y += wl_fixed_to_double(dy);

    if (abs(acc_x) < 1 && abs(acc_y) < 1)
        return;

    if(!display->isTouchDown && sim_pointer_cancel_axis_to_touch(display, false, false)){
        struct input_event event[3];
        struct timespec rt;
        unsigned int res, n = 0;
        if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
            ALOGE("%s:%d error in touch clock_gettime: %s",
                  __FILE__, __LINE__, strerror(errno));
        }
        SIM_ADD_EVENT(EV_REL, REL_X, (int)acc_x);
        SIM_ADD_EVENT(EV_REL, REL_Y, (int)acc_y);
        SIM_ADD_EVENT(EV_SYN, SYN_REPORT, 0);

        acc_x -= (int)acc_x;
        acc_y -= (int)acc_y;

        res = write(display->input_fd[INPUT_POINTER], &event, sizeof(event));
        if (res < sizeof(event))
            ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
    }
}

static void
pointer_handle_button(void *data, struct wl_pointer *,
                      uint32_t, uint32_t, uint32_t button,
                      uint32_t state)
{
    struct display* display = (struct display*)data;
    sim_pointer_cancel_axis_to_touch(display, false, true);
    if(display->axis_simulation_two_finger_started){
        sim_pointer_cancel_axis_to_two_finger_touch(display);
    }

    if(button == BTN_LEFT && state == WL_POINTER_BUTTON_STATE_PRESSED){
        property_set("fde.axis_converting_touch", "false");
    }

    // Left button convert to touch event, right button reserved mouse event
    const bool click_as_touch = property_get_bool("fde.click_as_touch", false);
    const bool use_touch = ((button == BTN_LEFT && click_as_touch) || display->isTouchDown)
                           && !display->isMouseLeftDown;
    if (button == BTN_LEFT && state == WL_POINTER_BUTTON_STATE_PRESSED) {
        char pos_prop[PROPERTY_VALUE_MAX] = {0};
        property_get("openfde.external_position", pos_prop, "right");
        ALOGI("wayland button: route=%s click_as_touch=%d touch_on_external=%d "
              "last_display_id=%d pos=%s",
              use_touch ? "touch" : "pointer", click_as_touch ? 1 : 0,
              display->touch_on_external ? 1 : 0,
              property_get_int32("fde.last_display_id", 0), pos_prop);
    }
    if (use_touch) {
        // convert pointer event to touch event
        if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
            sim_pointer_button_to_touch_down(display);
        } else {
            sim_pointer_button_to_touch_up(display);
        }
    }else{
        struct input_event event[2];
        struct timespec rt;
        unsigned int res, n = 0;

        if (sim_ensure_pipe(display, INPUT_POINTER))
            return;

        if (!display->pointer_surface)
            return;

        if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
            ALOGE("%s:%d error in touch clock_gettime: %s",
                   __FILE__, __LINE__, strerror(errno));
        }
        if(button == BTN_LEFT){
            if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
                display->isMouseLeftDown = true;
            } else {
                display->isMouseLeftDown = false;
            }
        }
        SIM_ADD_EVENT(EV_KEY, button, state);
        SIM_ADD_EVENT(EV_SYN, SYN_REPORT, 0);
        res = write(display->input_fd[INPUT_POINTER], &event, sizeof(event));
    }
}

static void
pointer_handle_axis(void *data, struct wl_pointer *,
                    uint32_t, uint32_t axis, wl_fixed_t value)
{
    struct display* display = (struct display*)data;
    int touchMove = display->reverseScroll ? wl_fixed_to_int(value) : -wl_fixed_to_int(value);
    if (display->wheelEvtIsDiscrete) {
        touchMove *= 6;
    }

    struct input_event event[2];
    struct timespec rt;
    unsigned int res, move, n = 0;
    double fVal = wl_fixed_to_double(value) / 10.0f;
    double step = 1.0f;

    if (sim_ensure_pipe(display, INPUT_POINTER))
        return;

    if (!display->pointer_surface)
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
        sim_reset_timer();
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
            handle_pinch_update(data, NULL,0,0,0,display->gesture_scale,0);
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

        res = write(display->input_fd[INPUT_POINTER], &event, sizeof(event));
        if (res < sizeof(event))
            ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
    }
}

static void
pointer_handle_axis_source(void *data, struct wl_pointer *, uint32_t source)
{
    struct display* display = (struct display*)data;
    display->wheelEvtIsDiscrete = (source == WL_POINTER_AXIS_SOURCE_WHEEL);
}

static void
pointer_handle_axis_stop(void *data, struct wl_pointer *, uint32_t, uint32_t)
{
    struct display* display = (struct display*)data;
    if(display->axis_simulation_two_finger_started){
        sim_pointer_cancel_axis_to_two_finger_touch(display);
    }
    sim_pointer_cancel_axis_to_touch(display, true, true);
}

static void
pointer_handle_axis_discrete(void *data, struct wl_pointer *, uint32_t, int32_t)
{
    struct display* display = (struct display*)data;
    display->wheelEvtIsDiscrete = true;
}

static void
pointer_handle_frame(void *, struct wl_pointer *)
{
}

static const struct wl_pointer_listener pointer_listener = {
    pointer_handle_enter,
    pointer_handle_leave,
    pointer_handle_motion,
    pointer_handle_button,
    pointer_handle_axis,
    pointer_handle_frame,
    pointer_handle_axis_source,
    pointer_handle_axis_stop,
    pointer_handle_axis_discrete,
};

// send_multi_touch_frame / get_touch_id / flush_touch_id all live in
// ../common/scroll_touch_sim.{h,cpp}.

static void
touch_handle_down(void *data, struct wl_touch *,
          uint32_t, uint32_t, struct wl_surface *surface,
          int32_t id, wl_fixed_t x_w, wl_fixed_t y_w)
{
    struct display* display = (struct display*)data;
    struct input_event event[6];
    struct timespec rt;
    int x, y;
    unsigned int res, n = 0;

    if (sim_ensure_pipe(display, INPUT_TOUCH))
        return;

    display->touch_surfaces[id] = surface;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
       ALOGE("%s:%d error in touch clock_gettime: %s",
            __FILE__, __LINE__, strerror(errno));
    }
    x = wl_fixed_to_int(x_w);
    y = wl_fixed_to_int(y_w);
    x = int(x * display->wl_to_aosp_scale_x);
    y = int(y * display->wl_to_aosp_scale_y);
    x += display->layers[surface].x;
    y += display->layers[surface].y;

    int slot = sim_get_touch_id(display, id);
    if (slot < 0) return;
    display->touch_x[slot] = x;
    display->touch_y[slot] = y;
    display->touch_changed[slot] = true;
    ALOGI("touch_handle_down slot=%d id=%d x=%d y=%d", slot, id, x, y);
    sim_send_multi_touch_frame(display);
}

static void
touch_handle_up(void *data, struct wl_touch *,
        uint32_t, uint32_t, int32_t id)
{

    struct display* display = (struct display*)data;
    display->touch_surfaces[id] = NULL;
    int slot = sim_release_touch_id(display, id);
    if (slot < 0) return;

    ALOGI("touch_handle_up slot=%d id=%d", slot, id);
}

static void
touch_handle_motion(void *data, struct wl_touch *,
            uint32_t, int32_t id, wl_fixed_t x_w, wl_fixed_t y_w)
{
    struct display* display = (struct display*)data;
    struct input_event event[6];
    struct timespec rt;
    int x, y;
    unsigned int res, n = 0;

    if (sim_ensure_pipe(display, INPUT_TOUCH))
        return;
    int slot = sim_get_touch_id(display, id);
    if (slot < 0) return;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
       ALOGE("%s:%d error in touch clock_gettime: %s",
            __FILE__, __LINE__, strerror(errno));
    }
    x = wl_fixed_to_int(x_w);
    y = wl_fixed_to_int(y_w);
    x = int(x * display->wl_to_aosp_scale_x);
    y = int(y * display->wl_to_aosp_scale_y);
    x += display->layers[display->touch_surfaces[id]].x;
    y += display->layers[display->touch_surfaces[id]].y;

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
touch_handle_frame(void *, struct wl_touch *)
{
}

static void
touch_handle_cancel(void *data, struct wl_touch *)
{
    struct display* display = (struct display*)data;
    struct input_event event[6];
    struct timespec rt;
    unsigned int res, n;
    int i, id;

    if (sim_ensure_pipe(display, INPUT_TOUCH))
        return;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
       ALOGE("%s:%d error in touch clock_gettime: %s",
            __FILE__, __LINE__, strerror(errno));
    }

    // Cancel all touch points.
    for (i = 0; i < MAX_TOUCHPOINTS; i++) {
        if (display->touch_id[i] != -1) {
            id = display->touch_id[i];
            display->touch_id[i] = -1;
            display->touch_surfaces[id] = NULL;

            n = 0;
            // Turn finger into palm.
            SIM_ADD_EVENT(EV_ABS, ABS_MT_SLOT, i);
            SIM_ADD_EVENT(EV_ABS, ABS_MT_TOOL_TYPE, MT_TOOL_PALM);
            SIM_ADD_EVENT(EV_SYN, SYN_REPORT, 0);
            // Lift off.
            SIM_ADD_EVENT(EV_ABS, ABS_MT_TOOL_TYPE, MT_TOOL_FINGER);
            SIM_ADD_EVENT(EV_ABS, ABS_MT_TRACKING_ID, -1);
            SIM_ADD_EVENT(EV_SYN, SYN_REPORT, 0);

            res = write(display->input_fd[INPUT_TOUCH], &event, sizeof(event));
            if (res < sizeof(event))
                ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
        }
    }
}

static void
touch_handle_shape(void *data, struct wl_touch *, int32_t id, wl_fixed_t major, wl_fixed_t minor)
{
    struct display* display = (struct display*)data;
    struct input_event event[5];
    struct timespec rt;
    unsigned int res, n = 0;

    if (sim_ensure_pipe(display, INPUT_TOUCH))
        return;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
       ALOGE("%s:%d error in touch clock_gettime: %s",
            __FILE__, __LINE__, strerror(errno));
    }
    SIM_ADD_EVENT(EV_ABS, ABS_MT_SLOT, sim_get_touch_id(display, id));
    SIM_ADD_EVENT(EV_ABS, ABS_MT_TRACKING_ID, sim_get_touch_id(display, id));
    SIM_ADD_EVENT(EV_ABS, ABS_MT_TOUCH_MAJOR, wl_fixed_to_int(major));
    SIM_ADD_EVENT(EV_ABS, ABS_MT_TOUCH_MINOR, wl_fixed_to_int(minor));
    SIM_ADD_EVENT(EV_SYN, SYN_REPORT, 0);

    res = write(display->input_fd[INPUT_TOUCH], &event, sizeof(event));
    if (res < sizeof(event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
}

static void
touch_handle_orientation(void *, struct wl_touch *, int32_t, wl_fixed_t)
{
}

static const struct wl_touch_listener touch_listener = {
    touch_handle_down,
    touch_handle_up,
    touch_handle_motion,
    touch_handle_frame,
    touch_handle_cancel,
    touch_handle_shape,
    touch_handle_orientation,
};

static void
xdg_wm_base_ping(void *, struct xdg_wm_base *wm_base, uint32_t serial)
{
    xdg_wm_base_pong(wm_base, serial);
}

static const struct xdg_wm_base_listener xdg_wm_base_listener = {
    xdg_wm_base_ping,
};

static void handle_swipe_begin(void *data, struct zwp_pointer_gesture_swipe_v1 *gesture, uint32_t serial, uint32_t time, struct wl_surface *surface, uint32_t fingers)
{
    (void) gesture;
    (void) serial;
    (void) time;
    (void) surface;
    ALOGI("handle_swipe_begin");
    struct display* display = (struct display*)data;
    if (fingers == 4) {
        display->four_finger_gesture_active = true;
        display->four_finger_app_launcher_triggered = false;
        ALOGI("four finger gesture start: %d fingers", fingers);
    }
}

static void handle_swipe_update(void *data, struct zwp_pointer_gesture_swipe_v1 *gesture, uint32_t time, wl_fixed_t dx, wl_fixed_t dy)
{
    (void) gesture;
    (void) time;
    ALOGI("handle_swipe_update");
    struct display* display = (struct display*)data;
    if (display->four_finger_gesture_active && !display->four_finger_app_launcher_triggered) {
        double delta_x = wl_fixed_to_double(dx);
        double delta_y = wl_fixed_to_double(dy);
        double distance = sqrt(delta_x * delta_x + delta_y * delta_y);
        if (distance > 5.0) {
            display->four_finger_app_launcher_triggered = true;
            ALOGD("four-finger gesture moves a distance of %f, triggering the application list.", distance);
            sim_send_key_event(display, KEY_LEFTMETA, SIM_KEY_PRESSED);
            sim_send_key_event(display, KEY_LEFTMETA, SIM_KEY_RELEASED);
        }
    }
}

static void handle_swipe_end(void *data, struct zwp_pointer_gesture_swipe_v1 *gesture, uint32_t serial, uint32_t time, int cancelled)
{
    (void) gesture;
    (void) serial;
    (void) time;
    (void) cancelled;
    ALOGI("handle_swipe_end");
    struct display* display = (struct display*)data;
    if (display->four_finger_gesture_active) {
        ALOGI("the four-finger gesture ends");
        display->four_finger_gesture_active = false;
        display->four_finger_app_launcher_triggered = false;
    }
}

static void handle_pinch_begin(void *data, struct zwp_pointer_gesture_pinch_v1 *gesture, uint32_t serial, uint32_t time, struct wl_surface *surface, uint32_t fingers)
{
    (void) data;
    (void) gesture;
    (void) serial;
    (void) time;
    (void) surface;
    (void) fingers;
    ALOGI("handle_pinch_begin");
}

static void handle_pinch_update(void *data, struct zwp_pointer_gesture_pinch_v1 *gesture, uint32_t time, wl_fixed_t dx, wl_fixed_t dy, wl_fixed_t scale, wl_fixed_t rotation)
{
    (void) data;
    (void) gesture;
    (void) time;
    (void) dx;
    (void) dy;
    (void) scale;
    (void) rotation;
    struct display* display = (struct display*)data;
    struct input_event event[12];
    struct timespec rt;
    int x, y;
    unsigned int res, n = 0;

    if (sim_ensure_pipe(display, INPUT_TOUCH))
        return;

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

    res = write(display->input_fd[INPUT_TOUCH], &event, sizeof(event));

    if (res < sizeof(event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));

}

static void handle_pinch_end(void *data, struct zwp_pointer_gesture_pinch_v1 *gesture, uint32_t serial, uint32_t time, int cancelled)
{
    (void) data;
    (void) gesture;
    (void) serial;
    (void) time;
    (void) cancelled;
    struct display* display = (struct display*)data;
    struct input_event event[6];
    struct timespec rt;
    unsigned int res, n = 0;

    if (sim_ensure_pipe(display, INPUT_TOUCH))
        return;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
       ALOGE("%s:%d error in touch clock_gettime: %s",
            __FILE__, __LINE__, strerror(errno));
    }

    SIM_ADD_EVENT(EV_ABS, ABS_MT_SLOT, 0);
    SIM_ADD_EVENT(EV_ABS, ABS_MT_TRACKING_ID, -1);
    SIM_ADD_EVENT(EV_SYN, SYN_REPORT, 0);
    SIM_ADD_EVENT(EV_ABS, ABS_MT_SLOT, 1);
    SIM_ADD_EVENT(EV_ABS, ABS_MT_TRACKING_ID, -1);
    SIM_ADD_EVENT(EV_SYN, SYN_REPORT, 0);
    res = write(display->input_fd[INPUT_TOUCH], &event, sizeof(event));
    if (res < sizeof(event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
}

static const struct zwp_pointer_gesture_swipe_v1_listener swipe_listener = {
    handle_swipe_begin,
    handle_swipe_update,
    handle_swipe_end
};

static const struct zwp_pointer_gesture_pinch_v1_listener pinch_listener = {
    handle_pinch_begin,
    handle_pinch_update,
    handle_pinch_end
};

static void wl_pointer_gesture_add_listener(struct display *display) {
    if(!display->pointer_gestures)return;
    display->pointer_gestures_swipe = zwp_pointer_gestures_v1_get_swipe_gesture(display->pointer_gestures, display->pointer);
    display->pointer_gestures_pinch = zwp_pointer_gestures_v1_get_pinch_gesture(display->pointer_gestures, display->pointer);
    zwp_pointer_gesture_swipe_v1_add_listener(display->pointer_gestures_swipe, &swipe_listener, display);
    zwp_pointer_gesture_pinch_v1_add_listener(display->pointer_gestures_pinch, &pinch_listener, display);
}

static void
release_pointer_gestures_device(struct display *display)
{
    if (display->pointer_gestures_swipe) {
        zwp_pointer_gesture_swipe_v1_destroy(display->pointer_gestures_swipe);
        display->pointer_gestures_swipe = NULL;
    }

    if (display->pointer_gestures_pinch) {
        zwp_pointer_gesture_pinch_v1_destroy(display->pointer_gestures_pinch);
        display->pointer_gestures_pinch = NULL;
    }

    if (display->pointer_gestures){
        zwp_pointer_gestures_v1_destroy(display->pointer_gestures);
        display->pointer_gestures = NULL;
    }
}


static void
seat_handle_capabilities(void *data, struct wl_seat *seat, uint32_t wl_caps)
{
    struct display *d = (struct display*)data;
    enum wl_seat_capability caps = (enum wl_seat_capability) wl_caps;

    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !d->pointer) {
        d->pointer = wl_seat_get_pointer(seat);
        d->input_fd[INPUT_POINTER] = -1;
        d->ptrPrvX = 0;
        d->ptrPrvY = 0;
        d->isTouchDown = false;
        d->reverseScroll = property_get_bool("persist.openfde.reverse_scrolling", false);
        mkfifo(INPUT_PIPE_NAME[INPUT_POINTER], S_IRWXO | S_IRWXG | S_IRWXU);
        chown(INPUT_PIPE_NAME[INPUT_POINTER], 1000, 1000);
        wl_pointer_add_listener(d->pointer, &pointer_listener, d);
        wl_pointer_gesture_add_listener(d);
        d->relative_pointer = zwp_relative_pointer_manager_v1_get_relative_pointer(
				d->relative_pointer_manager, d->pointer);
        zwp_relative_pointer_v1_add_listener(d->relative_pointer, &relative_pointer_listener,d);
        // for emulate touch input event
        d->input_fd[INPUT_TOUCH] = -1;
        mkfifo(INPUT_PIPE_NAME[INPUT_TOUCH], S_IRWXO | S_IRWXG | S_IRWXU);
        chown(INPUT_PIPE_NAME[INPUT_TOUCH], 1000, 1000);
        // Simulated-touch device for the external display: EventHub binds
        // wl_touch_external_events to the external display viewport (the x11
        // version has one display per screen so it naturally has two devices;
        // wayland uses a single display and must create both). Routing is
        // updated dynamically by pointer_handle_motion according to the
        // physical output under the pointer (touch_on_external).
        d->input_fd[INPUT_TOUCH_EXTERNAL] = -1;
        mkfifo(INPUT_PIPE_NAME[INPUT_TOUCH_EXTERNAL], S_IRWXO | S_IRWXG | S_IRWXU);
        chown(INPUT_PIPE_NAME[INPUT_TOUCH_EXTERNAL], 1000, 1000);
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && d->pointer) {
        remove(INPUT_PIPE_NAME[INPUT_POINTER]);
        wl_pointer_destroy(d->pointer);
        d->pointer = NULL;
    }

    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !d->keyboard) {
        d->keyboard = wl_seat_get_keyboard(seat);
        d->input_fd[INPUT_KEYBOARD] = -1;
        mkfifo(INPUT_PIPE_NAME[INPUT_KEYBOARD], S_IRWXO | S_IRWXG | S_IRWXU);
        chown(INPUT_PIPE_NAME[INPUT_KEYBOARD], 1000, 1000);
        wl_keyboard_add_listener(d->keyboard, &keyboard_listener, d);
    } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && d->keyboard) {
        remove(INPUT_PIPE_NAME[INPUT_KEYBOARD]);
        wl_keyboard_destroy(d->keyboard);
        d->keyboard = NULL;
    }

    if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !d->touch) {
        d->touch = wl_seat_get_touch(seat);
        d->input_fd[INPUT_TOUCH] = -1;
        mkfifo(INPUT_PIPE_NAME[INPUT_TOUCH], S_IRWXO | S_IRWXG | S_IRWXU);
        chown(INPUT_PIPE_NAME[INPUT_TOUCH], 1000, 1000);
        for (int i = 0; i < MAX_TOUCHPOINTS; i++)
            d->touch_id[i] = -1;
        wl_touch_set_user_data(d->touch, d);
        wl_touch_add_listener(d->touch, &touch_listener, d);
    } else if (!(caps & WL_SEAT_CAPABILITY_TOUCH) && d->touch) {
        //remove(INPUT_PIPE_NAME[INPUT_TOUCH]);
        //wl_touch_destroy(d->touch);
        //d->touch = NULL;
    }
}

static void
seat_handle_name(void *, struct wl_seat *, const char *)
{
}

static const struct wl_seat_listener seat_listener = {
    seat_handle_capabilities,
    seat_handle_name,
};

#define __gbm_fourcc_code(a,b,c,d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | \
			      ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define GBM_FORMAT_R8		__gbm_fourcc_code('R', '8', ' ', ' ') /* [7:0] R */
#define GBM_FORMAT_GR88		__gbm_fourcc_code('G', 'R', '8', '8') /* [15:0] G:R 8:8 little endian */
#define GBM_FORMAT_RGB565	__gbm_fourcc_code('R', 'G', '1', '6') /* [15:0] R:G:B 5:6:5 little endian */
#define GBM_FORMAT_RGB888	__gbm_fourcc_code('R', 'G', '2', '4') /* [23:0] R:G:B little endian */
#define GBM_FORMAT_BGR888	__gbm_fourcc_code('B', 'G', '2', '4') /* [23:0] B:G:R little endian */
#define GBM_FORMAT_XRGB8888	__gbm_fourcc_code('X', 'R', '2', '4') /* [31:0] x:R:G:B 8:8:8:8 little endian */
#define GBM_FORMAT_XBGR8888	__gbm_fourcc_code('X', 'B', '2', '4') /* [31:0] x:B:G:R 8:8:8:8 little endian */
#define GBM_FORMAT_RGBX8888	__gbm_fourcc_code('R', 'X', '2', '4') /* [31:0] R:G:B:x 8:8:8:8 little endian */
#define GBM_FORMAT_BGRX8888	__gbm_fourcc_code('B', 'X', '2', '4') /* [31:0] B:G:R:x 8:8:8:8 little endian */
#define GBM_FORMAT_ARGB8888	__gbm_fourcc_code('A', 'R', '2', '4') /* [31:0] A:R:G:B 8:8:8:8 little endian */
#define GBM_FORMAT_ABGR8888	__gbm_fourcc_code('A', 'B', '2', '4') /* [31:0] A:B:G:R 8:8:8:8 little endian */
#define GBM_FORMAT_RGBA8888	__gbm_fourcc_code('R', 'A', '2', '4') /* [31:0] R:G:B:A 8:8:8:8 little endian */
#define GBM_FORMAT_BGRA8888	__gbm_fourcc_code('B', 'A', '2', '4') /* [31:0] B:G:R:A 8:8:8:8 little endian */
#define GBM_FORMAT_ABGR16161616F __gbm_fourcc_code('A', 'B', '4', 'H') /* [63:0] A:B:G:R 16:16:16:16 little endian */
#define GBM_FORMAT_ABGR2101010	__gbm_fourcc_code('A', 'B', '3', '0') /* [31:0] A:B:G:R 2:10:10:10 little endian */

static int check_modifiers_by_format(uint32_t format)
{
    char property[PROPERTY_VALUE_MAX];
    if (property_get("ro.hardware.gpu.model", property, "default") > 0) {
        if (strcmp(property, "nvidia") == 0) {
            switch (format) {
                case GBM_FORMAT_ARGB8888 :
                case GBM_FORMAT_BGRA8888 :
                case GBM_FORMAT_RGBA8888 :
                case GBM_FORMAT_ABGR8888 :
                case GBM_FORMAT_XBGR8888 :
                case GBM_FORMAT_XRGB8888 :
                case GBM_FORMAT_RGBX8888 :
                case GBM_FORMAT_BGRX8888 :
                case GBM_FORMAT_RGB888 :
                case GBM_FORMAT_BGR888 :
                case GBM_FORMAT_RGB565 :
                case GBM_FORMAT_GR88 :
                case GBM_FORMAT_R8 :
                case GBM_FORMAT_ABGR16161616F :
                case GBM_FORMAT_ABGR2101010 :
                    return 1;
            }
        }
    }
    return 0;
}

static void dmabuf_format(void *, struct zwp_linux_dmabuf_v1 *, uint32_t);
static void
dmabuf_modifiers(void *data, struct zwp_linux_dmabuf_v1 * dmabuf,
         uint32_t format, uint32_t modifier_hi, uint32_t modifier_lo)
{
    dmabuf_format(data, dmabuf, format);

    if (check_modifiers_by_format(format)) {
        struct display *d = (struct display*)data;
        uint64_t modifier = ((uint64_t)modifier_hi << 32) | modifier_lo;
        if (modifier == DRM_FORMAT_MOD_INVALID)
            return;

        std::stringstream prop_name_stream;
        std::stringstream prop_value_stream;
        prop_name_stream << "openfde.modifiers." << std::hex << format << "." << std::dec << d->modifiers[format].size();
        prop_value_stream << std::hex << modifier;
        std::string prop_name = prop_name_stream.str();
        std::string prop_value = prop_value_stream.str();
        property_set(prop_name.c_str(), prop_value.c_str());

        d->modifiers[format].push_back(modifier);
    }
}

static void
dmabuf_format(void *data, struct zwp_linux_dmabuf_v1 *, uint32_t format)
{
    struct display *d = (struct display*)data;

    ++d->formats_count;
    d->formats = (uint32_t*)realloc(d->formats,
                    d->formats_count * sizeof(*d->formats));
    d->formats[d->formats_count - 1] = format;
}

static const struct zwp_linux_dmabuf_v1_listener dmabuf_listener = {
    dmabuf_format,
    dmabuf_modifiers
};

static void
output_handle_mode(void *data, struct wl_output *,
                   uint32_t flags, int32_t width, int32_t height,
                   int32_t refresh)
{
    ALOGW("output_handle_mode width: %d, height: %d, refresh: %d", width, height, refresh);
    struct output *out = (struct output *)data;
    if (flags & WL_OUTPUT_MODE_CURRENT) {
        out->pixel_width  = width;
        out->pixel_height = height;
        out->refresh = refresh;
    }

    /*struct display *d = (struct display *)data;
    d->refresh = std::max(d->refresh, refresh);

    // Fallback size
    // We can't do anything meaningful if there's more than one display, just pick one at random
    // Hopefully these won't need to be used
    d->full_width = width;
    d->full_height = height;*/
}

static void
output_handle_geometry(void *data, struct wl_output *,
                int32_t x,
                int32_t y,
                int32_t physical_width,
                int32_t physical_height,
                int32_t subpixel,
                const char *make,
                const char *model,
                int32_t transform)
{
    ALOGW("Physical output: %s %s at %d,%d (phys: %dx%d mm)\n",
           make, model, x, y, physical_width, physical_height);
    struct output *out = (struct output *)data;
    out->phys_width_mm  = physical_width;
    out->phys_height_mm = physical_height;
    if (make) {
        free(out->make);
        out->make = strdup(make);
    }
    if (model) {
        free(out->model);
        out->model = strdup(model);
    }
}

static void
output_handle_done(void *data, struct wl_output *)
{
    ALOGW("output_handle_done");

    struct output *out = (struct output *)data;
    out->done = 1;
    output_geometry_changed(out);
    // Same as xdg_output_done: re-select primary (in environments without
    // xdg_output_manager this is the only trigger) + give the support state a
    // chance to flip once the output configuration completes.
    if (out->display) {
        if (!out->display->primary)
            find_primary(out->display);
        if (out->display->on_external_display_changed)
            out->display->on_external_display_changed(
                    out->display->external_display_changed_userdata);
    }
}

static void
output_handle_scale(void *data, struct wl_output *,
            int32_t scale)
{
    ALOGW("output_handle_scale scale: %d", scale);
    struct output *out = (struct output *)data;
    out->scale = scale;
    /*struct display *d = (struct display*)data;
    d->scale = std::max((int)d->scale, scale);*/
}

static const struct wl_output_listener output_listener = {
    output_handle_geometry,
    output_handle_mode,
    output_handle_done,
    output_handle_scale,
};

static void
presentation_clock_id(void *, struct wp_presentation *,
              uint32_t clk_id)
{
    ALOGE("*** %s: clk_id %d CLOCK_MONOTONIC %d", __func__, clk_id, CLOCK_MONOTONIC);
}

static const struct wp_presentation_listener presentation_listener = {
    presentation_clock_id
};

static void tablet_seat_handle_add_tablet(void *, struct zwp_tablet_seat_v2 *,
                                          struct zwp_tablet_v2 *)
{
}

static void tablet_seat_handle_add_pad(void*, struct zwp_tablet_seat_v2 *,
                                       struct zwp_tablet_pad_v2 *)
{
}

static void
tablet_tool_receive_type(void *data, struct zwp_tablet_tool_v2 *tool,
                         uint32_t type)
{
    struct display* display = (struct display*)data;
    uint16_t evt_code;
    switch(type) {
        case ZWP_TABLET_TOOL_V2_TYPE_PEN:
            evt_code = BTN_TOOL_PEN;
            break;
        case ZWP_TABLET_TOOL_V2_TYPE_ERASER:
            evt_code = BTN_TOOL_RUBBER;
            break;
        case ZWP_TABLET_TOOL_V2_TYPE_BRUSH:
            evt_code = BTN_TOOL_BRUSH;
            break;
        case ZWP_TABLET_TOOL_V2_TYPE_PENCIL:
            evt_code = BTN_TOOL_PENCIL;
            break;
        case ZWP_TABLET_TOOL_V2_TYPE_AIRBRUSH:
            evt_code = BTN_TOOL_AIRBRUSH;
            break;
        case ZWP_TABLET_TOOL_V2_TYPE_FINGER:
            evt_code = BTN_TOOL_FINGER;
            break;
        case ZWP_TABLET_TOOL_V2_TYPE_MOUSE:
            evt_code = BTN_TOOL_MOUSE;
            break;
        case ZWP_TABLET_TOOL_V2_TYPE_LENS:
            evt_code = BTN_TOOL_LENS;
            break;
        default:
            evt_code = BTN_DIGI;
    }
    display->tablet_tools_evt[tool] = evt_code;
}

static void
tablet_tool_receive_hardware_serial(void *, struct zwp_tablet_tool_v2 *,
                                    uint32_t, uint32_t)
{
}

static void
tablet_tool_receive_hardware_id_wacom(void *, struct zwp_tablet_tool_v2 *,
                                      uint32_t, uint32_t)
{
}

static void
tablet_tool_receive_capability(void *, struct zwp_tablet_tool_v2 *, uint32_t)
{
}

static void
tablet_tool_receive_done(void *, struct zwp_tablet_tool_v2 *)
{
}

static void
tablet_tool_receive_removed(void *, struct zwp_tablet_tool_v2 *)
{
}

static void
tablet_tool_proximity_in(void *data, struct zwp_tablet_tool_v2 *tool,
                         uint32_t, struct zwp_tablet_v2 *,
                         struct wl_surface *surface)
{
    struct display* display = (struct display*)data;
    struct input_event event[2];
    struct timespec rt;
    unsigned int res, n = 0;

    if (sim_ensure_pipe(display, INPUT_TABLET))
        return;

    display->tablet_surface = surface;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
        ALOGE("%s:%d error in touch clock_gettime: %s",
              __FILE__, __LINE__, strerror(errno));
    }

    SIM_ADD_EVENT(EV_KEY, display->tablet_tools_evt[tool], 1);
    SIM_ADD_EVENT(EV_SYN, SYN_REPORT, 0);

    res = write(display->input_fd[INPUT_TABLET], &event, sizeof(event));
    if (res < sizeof(event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
}

static void
tablet_tool_proximity_out(void *data, struct zwp_tablet_tool_v2 *tool)
{
    struct display* display = (struct display*)data;
    struct input_event event[2];
    struct timespec rt;
    unsigned int res, n = 0;

    if (sim_ensure_pipe(display, INPUT_TABLET))
        return;

    display->tablet_surface = NULL;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
        ALOGE("%s:%d error in touch clock_gettime: %s",
              __FILE__, __LINE__, strerror(errno));
    }

    SIM_ADD_EVENT(EV_KEY, display->tablet_tools_evt[tool], 0);
    SIM_ADD_EVENT(EV_SYN, SYN_REPORT, 0);

    res = write(display->input_fd[INPUT_TABLET], &event, sizeof(event));
    if (res < sizeof(event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
}

static void
tablet_tool_down(void *data, struct zwp_tablet_tool_v2 *, uint32_t)
{
    struct display* display = (struct display*)data;
    struct input_event event[2];
    struct timespec rt;
    unsigned int res, n = 0;

    if (sim_ensure_pipe(display, INPUT_TABLET))
        return;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
        ALOGE("%s:%d error in touch clock_gettime: %s",
              __FILE__, __LINE__, strerror(errno));
    }

    SIM_ADD_EVENT(EV_KEY, BTN_TOUCH, 1);
    SIM_ADD_EVENT(EV_SYN, SYN_REPORT, 0);

    res = write(display->input_fd[INPUT_TABLET], &event, sizeof(event));
    if (res < sizeof(event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
}

static void
tablet_tool_up(void *data, struct zwp_tablet_tool_v2 *)
{
    struct display* display = (struct display*)data;
    struct input_event event[2];
    struct timespec rt;
    unsigned int res, n = 0;

    if (sim_ensure_pipe(display, INPUT_TABLET))
        return;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
        ALOGE("%s:%d error in touch clock_gettime: %s",
              __FILE__, __LINE__, strerror(errno));
    }

    SIM_ADD_EVENT(EV_KEY, BTN_TOUCH, 0);
    SIM_ADD_EVENT(EV_SYN, SYN_REPORT, 0);

    res = write(display->input_fd[INPUT_TABLET], &event, sizeof(event));
    if (res < sizeof(event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
}

static void
tablet_tool_motion(void *data, struct zwp_tablet_tool_v2 *,
                   wl_fixed_t x_w, wl_fixed_t y_w)
{
    struct display* display = (struct display*)data;
    struct input_event event[3];
    struct timespec rt;
    int x, y;
    unsigned int res, n = 0;

    if (sim_ensure_pipe(display, INPUT_TABLET))
        return;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
       ALOGE("%s:%d error in touch clock_gettime: %s",
            __FILE__, __LINE__, strerror(errno));
    }
    x = wl_fixed_to_int(x_w);
    y = wl_fixed_to_int(y_w);
    x = int(x * display->wl_to_aosp_scale_x);
    y = int(y * display->wl_to_aosp_scale_y);
    x += display->layers[display->tablet_surface].x;
    y += display->layers[display->tablet_surface].y;

    SIM_ADD_EVENT(EV_ABS, ABS_X, x);
    SIM_ADD_EVENT(EV_ABS, ABS_Y, y);
    SIM_ADD_EVENT(EV_SYN, SYN_REPORT, 0);

    res = write(display->input_fd[INPUT_TABLET], &event, sizeof(event));
    if (res < sizeof(event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
}

static void
tablet_tool_pressure(void *data, struct zwp_tablet_tool_v2 *,
                     uint32_t pressure)
{
    struct display* display = (struct display*)data;
    struct input_event event[2];
    struct timespec rt;
    unsigned int res, n = 0;

    if (sim_ensure_pipe(display, INPUT_TABLET))
        return;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
        ALOGE("%s:%d error in touch clock_gettime: %s",
              __FILE__, __LINE__, strerror(errno));
    }

    // wayland value is 16 bits. android expects 8 bits max.
    pressure >>= 8;

    SIM_ADD_EVENT(EV_ABS, ABS_PRESSURE, pressure);
    SIM_ADD_EVENT(EV_SYN, SYN_REPORT, 0);

    res = write(display->input_fd[INPUT_TABLET], &event, sizeof(event));
    if (res < sizeof(event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
}

static void
tablet_tool_distance(void *data, struct zwp_tablet_tool_v2 *,
                     uint32_t distance_raw)
{
    struct display* display = (struct display*)data;
    struct input_event event[2];
    struct timespec rt;
    unsigned int res, n = 0;

    if (sim_ensure_pipe(display, INPUT_TABLET))
        return;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
        ALOGE("%s:%d error in touch clock_gettime: %s",
              __FILE__, __LINE__, strerror(errno));
    }

    SIM_ADD_EVENT(EV_ABS, ABS_DISTANCE, distance_raw);
    SIM_ADD_EVENT(EV_SYN, SYN_REPORT, 0);

    res = write(display->input_fd[INPUT_TABLET], &event, sizeof(event));
    if (res < sizeof(event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
}

static void
tablet_tool_tilt(void *data, struct zwp_tablet_tool_v2 *,
                 wl_fixed_t tilt_x, wl_fixed_t tilt_y)
{
    struct display* display = (struct display*)data;
    struct input_event event[3];
    struct timespec rt;
    unsigned int res, n = 0;

    if (sim_ensure_pipe(display, INPUT_TABLET))
        return;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
       ALOGE("%s:%d error in touch clock_gettime: %s",
            __FILE__, __LINE__, strerror(errno));
    }

    SIM_ADD_EVENT(EV_ABS, ABS_TILT_X, wl_fixed_to_int(tilt_x));
    SIM_ADD_EVENT(EV_ABS, ABS_TILT_Y, wl_fixed_to_int(tilt_y));
    SIM_ADD_EVENT(EV_SYN, SYN_REPORT, 0);

    res = write(display->input_fd[INPUT_TABLET], &event, sizeof(event));
    if (res < sizeof(event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
}

static void
tablet_tool_rotation(void *, struct zwp_tablet_tool_v2 *, wl_fixed_t)
{
}

static void
tablet_tool_slider(void *, struct zwp_tablet_tool_v2 *, int32_t)
{
}

static void
tablet_tool_wheel(void *, struct zwp_tablet_tool_v2 *, wl_fixed_t, int32_t)
{
}

static void
tablet_tool_button_state(void *data, struct zwp_tablet_tool_v2 *,
                         uint32_t, uint32_t button, uint32_t state)
{
    struct display* display = (struct display*)data;
    struct input_event event[2];
    struct timespec rt;
    unsigned int res, n = 0;

    if (sim_ensure_pipe(display, INPUT_TABLET))
        return;

    if (clock_gettime(CLOCK_MONOTONIC, &rt) == -1) {
        ALOGE("%s:%d error in touch clock_gettime: %s",
              __FILE__, __LINE__, strerror(errno));
    }

    SIM_ADD_EVENT(EV_KEY, button, state);
    SIM_ADD_EVENT(EV_SYN, SYN_REPORT, 0);

    res = write(display->input_fd[INPUT_TABLET], &event, sizeof(event));
    if (res < sizeof(event))
        ALOGE("Failed to write event for InputFlinger: %s", strerror(errno));
}

static void
tablet_tool_frame(void *, struct zwp_tablet_tool_v2 *, uint32_t)
{
}

static const struct zwp_tablet_tool_v2_listener tablet_tool_listener = {
    .type = tablet_tool_receive_type,
    .hardware_serial = tablet_tool_receive_hardware_serial,
    .hardware_id_wacom = tablet_tool_receive_hardware_id_wacom,
    .capability = tablet_tool_receive_capability,
    .done = tablet_tool_receive_done,
    .removed = tablet_tool_receive_removed,
    .proximity_in = tablet_tool_proximity_in,
    .proximity_out = tablet_tool_proximity_out,
    .down = tablet_tool_down,
    .up = tablet_tool_up,
    .motion = tablet_tool_motion,
    .pressure = tablet_tool_pressure,
    .distance = tablet_tool_distance,
    .tilt = tablet_tool_tilt,
    .rotation = tablet_tool_rotation,
    .slider = tablet_tool_slider,
    .wheel = tablet_tool_wheel,
    .button = tablet_tool_button_state,
    .frame = tablet_tool_frame
};

static void tablet_seat_handle_add_tool(void *data, struct zwp_tablet_seat_v2 *,
                            struct zwp_tablet_tool_v2 *tool)
{
    struct display *d = (struct display*)data;
    d->tablet_tools.push_back(tool);
    zwp_tablet_tool_v2_add_listener(tool, &tablet_tool_listener, d);
    ALOGI("Added tablet tool");
}

static const struct zwp_tablet_seat_v2_listener tablet_seat_listener = {
    tablet_seat_handle_add_tablet,
    tablet_seat_handle_add_tool,
    tablet_seat_handle_add_pad
};

static void add_tablet_seat(struct display *d) {
    d->input_fd[INPUT_TABLET] = -1;
    mkfifo(INPUT_PIPE_NAME[INPUT_TABLET], S_IRWXO | S_IRWXG | S_IRWXU);
    chown(INPUT_PIPE_NAME[INPUT_TABLET], 1000, 1000);

    d->tablet_seat = zwp_tablet_manager_v2_get_tablet_seat(d->tablet_manager, d->seat);
    zwp_tablet_seat_v2_add_listener(d->tablet_seat, &tablet_seat_listener, d);
}

static void
registry_handle_global(void *data, struct wl_registry *registry,
               uint32_t id, const char *interface, uint32_t version)
{
    struct display *d = (struct display*)data;

    if (strcmp(interface, "wl_compositor") == 0) {
        d->compositor =
            (struct wl_compositor*)wl_registry_bind(registry,
                id, &wl_compositor_interface, std::min(version, 5U));
    } else if (strcmp(interface, "wl_subcompositor") == 0) {
        d->subcompositor =
        (struct wl_subcompositor*)wl_registry_bind(registry,
                id, &wl_subcompositor_interface, 1);
    } else if (strcmp(interface, "xdg_wm_base") == 0) {
        d->wm_base = (struct xdg_wm_base*)wl_registry_bind(registry,
                id, &xdg_wm_base_interface, 1);
        xdg_wm_base_add_listener(d->wm_base, &xdg_wm_base_listener, d);
    } else if(strcmp(interface, "wl_shell") == 0) {
        d->shell = (struct wl_shell *)wl_registry_bind(
                registry, id, &wl_shell_interface, 1);
    } else if (strcmp(interface, "wl_seat") == 0) {
        d->seat = (struct wl_seat*)wl_registry_bind(registry, id,
                &wl_seat_interface, std::min(version, (uint32_t)WL_POINTER_AXIS_SOURCE_SINCE_VERSION));
        wl_seat_add_listener(d->seat, &seat_listener, d);
        if (d->tablet_manager && !d->tablet_seat)
            add_tablet_seat(d);
    } else if (strcmp(interface, "wl_shm") == 0) {
		d->shm = (struct wl_shm *)wl_registry_bind(registry, id,
                &wl_shm_interface, 1);
    } else if (strcmp(interface, "wl_output") == 0) {
        ALOGE("wl_output version: %d",version);
        // Fixed-slot scheme: prefer reusing slots dirtied by hotplug removal
        // (stable pointers come at the cost of explicit reuse); only append if
        // there is no dirty slot and the array is not full.
        struct output *out = NULL;
        for (int i = 0; i < d->num_outputs; i++) {
            if (d->outputs[i].removed) {
                out = &d->outputs[i];
                break;
            }
        }
        if (!out && d->num_outputs < MAX_OUTPUTS) {
            out = &d->outputs[d->num_outputs++];
        }
        if (!out) {
            ALOGE("too many wl_output globals, ignore id=%u", id);
        } else {
            out->removed = false;
            out->done = 0;
            out->display = d;
            out->registry_id = id;
            out->wl_output = (struct wl_output*)wl_registry_bind(registry, id, &wl_output_interface, std::min(version, 3U));
            wl_output_add_listener(out->wl_output, &output_listener, out);

            if (d->xdg_output_manager) {
                out->xdg_output = zxdg_output_manager_v1_get_xdg_output(d->xdg_output_manager, out->wl_output);
                zxdg_output_v1_add_listener(out->xdg_output, &xdg_output_listener, out);
            }
            if (d->on_external_display_changed)
                d->on_external_display_changed(d->external_display_changed_userdata);
        }
    } else if (strcmp(interface, "zxdg_output_manager_v1") == 0) {
        ALOGE("zxdg_output_manager_v1 version: %d", version);
        d->xdg_output_manager = (struct zxdg_output_manager_v1 *)wl_registry_bind(registry, id, &zxdg_output_manager_v1_interface, std::min(version, 3U));

        for (int i = 0; i < d->num_outputs; i++) {
            struct output *out = &d->outputs[i];
            if (out->wl_output && !out->xdg_output && !out->removed) {
                out->xdg_output = zxdg_output_manager_v1_get_xdg_output(d->xdg_output_manager, out->wl_output);
                zxdg_output_v1_add_listener(out->xdg_output, &xdg_output_listener, out);
            }
        }
    }else if (strcmp(interface, "wp_presentation") == 0) {
        bool no_presentation = property_get_bool("persist.openfde.no_presentation", false);
        if (!no_presentation) {
            d->presentation = (struct wp_presentation*)wl_registry_bind(registry, id,
                    &wp_presentation_interface, 1);
            wp_presentation_add_listener(d->presentation,
                    &presentation_listener, d);
        }
    } else if (strcmp(interface, "wp_viewporter") == 0) {
        d->viewporter = (struct wp_viewporter*)wl_registry_bind(registry, id,
                &wp_viewporter_interface, 1);
    } else if ((d->gtype == GRALLOC_ANDROID) &&
               (strcmp(interface, "android_wlegl") == 0)) {
        d->android_wlegl = (struct android_wlegl*)wl_registry_bind(registry, id,
                &android_wlegl_interface, 1);
    } else if ((d->gtype == GRALLOC_GBM || d->gtype == GRALLOC_CROS || d->gtype == GRALLOC_X100 ||
               d->gtype == GRALLOC_FTG340) && (strcmp(interface, "zwp_linux_dmabuf_v1") == 0)) {
        if (version < 3)
            return;
        d->dmabuf = (struct zwp_linux_dmabuf_v1*)wl_registry_bind(registry, id,
                &zwp_linux_dmabuf_v1_interface, 3);
        zwp_linux_dmabuf_v1_add_listener(d->dmabuf, &dmabuf_listener, d);
    } else if (strcmp(interface, "zwp_tablet_manager_v2") == 0) {
        d->tablet_manager = (struct zwp_tablet_manager_v2 *)wl_registry_bind(registry, id,
                &zwp_tablet_manager_v2_interface, 1);
        if (d->tablet_manager && d->seat)
            add_tablet_seat(d);
    } else if (strcmp(interface, "zwp_pointer_constraints_v1") == 0) {
        d->pointer_constraints = (struct zwp_pointer_constraints_v1 *)wl_registry_bind(
                registry, id, &zwp_pointer_constraints_v1_interface, 1);
    } else if (strcmp(interface, "zwp_relative_pointer_manager_v1") == 0) {
        d->relative_pointer_manager = (struct zwp_relative_pointer_manager_v1 *)wl_registry_bind(
                registry, id, &zwp_relative_pointer_manager_v1_interface, 1);
    } else if (strcmp(interface, "zwp_idle_inhibit_manager_v1") == 0) {
        d->idle_manager = (struct zwp_idle_inhibit_manager_v1 *)wl_registry_bind(
                registry, id, &zwp_idle_inhibit_manager_v1_interface, 1);
    } else if (strcmp(interface, wp_fractional_scale_manager_v1_interface.name) == 0) {
        d->fractional_scale_manager = (struct wp_fractional_scale_manager_v1*)wl_registry_bind(registry, id,
                &wp_fractional_scale_manager_v1_interface, 1);
    }else if (strcmp(interface, "zwp_pointer_gestures_v1") == 0) {
        d->pointer_gestures = (struct zwp_pointer_gestures_v1 *)wl_registry_bind(
                registry, id, &zwp_pointer_gestures_v1_interface, 1);
     }
}

static void
registry_handle_global_remove(void *data, struct wl_registry *, uint32_t id)
{
    ALOGW("registry_handle_global_remove");
    struct display *d = (struct display *)data;

    for (int i = 0; i < d->num_outputs; i++) {
        struct output *out = &d->outputs[i];

        if (out->registry_id == id) {
            ALOGW("Output removed: id=%u  (logical %dx%d)", id,
                  out->logical_width, out->logical_height);

            /*if (out->xdg_output) {
                zxdg_output_v1_destroy(out->xdg_output);
                out->xdg_output = NULL;
            }

            if (out->wl_output) {
                wl_output_release(out->wl_output);
                out->wl_output = NULL;
            }*/

            // Mark dirty instead of shifting: slots stay fixed so all pointers
            // into outputs[] (d->primary, mSecondaryOutput, window->output)
            // remain valid. The old shifting scheme left those pointers aiming
            // at slots whose contents had been overwritten; the primary pointer
            // comparison would then miss when the removed output preceded
            // primary, making isExternalDisplaySupported misclassify the sole
            // monitor as external and preventing auto-close. With dirty marking,
            // iterators skip via removed/done and a new output reuses the slot.
            out->removed = true;
            out->done = 0;
            // Invalidate the cached pointer-output: this slot will be reused by
            // a new output, and keeping the old pointer would make synthesized
            // cross-screen REL use overwritten geometry.
            if (d->ptrOutput == out)
                d->ptrOutput = NULL;
            d->cross_boost_frames = 0;

            // Only re-select when primary itself is removed; other pointers
            // (e.g. mSecondaryOutput) still point to their own valid slots.
            if (d->primary == out) {
                d->primary = NULL;
                find_primary(d);
            }

            if (d->on_external_display_changed)
                d->on_external_display_changed(d->external_display_changed_userdata);

            return;
        }
    }

    ALOGW("Unknown global removed: id=%u", id);
}

static const struct wl_registry_listener registry_listener = {
    registry_handle_global,
    registry_handle_global_remove
};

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
    } else if (str_starts_with(gralloc, "minigbm_") == 0) {
        return GRALLOC_CROS;
    } else if (strcmp(gralloc, "ft2004") == 0) {
        return GRALLOC_X100;
    } else if (strcmp(gralloc, "FTG340") == 0) {
        return GRALLOC_FTG340;
    }else {
        return GRALLOC_ANDROID;
    }
}

static void
wayland_log_handler (const char *format, va_list args)
{
    LOG_PRI_VA (ANDROID_LOG_ERROR, "wayland-hwc", format, args);
}

// ---------------------------------------------------------------------------
// HWC 1.4 screen configurations
// ---------------------------------------------------------------------------

struct display *
create_display(const char *gralloc, int target)
{
    struct display *display = new struct display();
    if (display == NULL) {
        ALOGE("out of memory");
        return NULL;
    }
    wl_log_set_handler_client(wayland_log_handler);
    display->gtype = get_gralloc_type(gralloc);
    display->refresh = 0;
    display->isMaximized = true;
    display->display_type = target;
    display->display = wl_display_connect(NULL);
    display->multi_windows = property_get_bool("persist.openfde.multi_windows", false);
    ALOGI("WAYLAND_DISPLAY: %s", getenv("WAYLAND_DISPLAY"));
    ALOGI("XDG_RUNTIME_DIR: %s", getenv("XDG_RUNTIME_DIR"));
    if (!display->display) {
        ALOGE("Couldn't open Wayland display.");
        return NULL;
    }
    sem_init(&display->egl_go, 0, 0);
    sem_init(&display->egl_done, 0, 0);

    umask(0);
    mkdir("/dev/input", S_IRWXO | S_IRWXG | S_IRWXU);
    chown("/dev/input", 1000, 1000);
    display->registry = wl_display_get_registry(display->display);
    wl_registry_add_listener(display->registry,
                 &registry_listener, display);
    wl_display_roundtrip(display->display);
    wl_display_roundtrip(display->display);
    // Third roundtrip: guarantee every initial wl_output / zxdg_output event
    // (logical position/size, name, description, done) has been dispatched
    // before choosing and pinning the boot primary.
    wl_display_roundtrip(display->display);
    display->output_ready = true;

    find_primary(display);
    if(display->scale == 0){
        display->scale = 1.0;
    }

    if (display->primary) {
        ALOGW("Detected primary screen (top-left monitor, bound by name):\n");
        ALOGW("  Current pixel resolution (physical pixels): %d × %d\n", display->primary->pixel_width, display->primary->pixel_height);
        display->full_width = display->primary->pixel_width;
        display->full_height = display->primary->pixel_height;
        ALOGW("  Logical resolution (scaled): %d × %d\n", display->primary->logical_width, display->primary->logical_height);
	    double scale = ((double)display->primary->pixel_width) / display->primary->logical_width;
        scale = round(scale * 100.0) / 100.0;
        display->scale = scale;
        display->locally_calculated_scale = scale;
        ALOGW("  scaling factor: %d\n", display->primary->scale);
        ALOGW("  Floating-point scaling factor: %f\n", scale);
        if(display->scale == 1 && display->primary->scale > 1){
            display->scale = display->primary->scale;
        }
        ALOGW("  display->scale: %f", display->scale);
        ALOGW("  Physical dimensions (mm): %d mm × %d mm\n", display->primary->phys_width_mm, display->primary->phys_height_mm);
        if (display->primary->phys_width_mm > 0 && display->primary->pixel_width > 0) {
            double dpi_x = (double)display->primary->pixel_width / (display->primary->phys_width_mm / 25.4);
            ALOGW("  Estimate horizontal DPI (based on physical pixels): %.1f\n", dpi_x);
        }
        if (display->primary->name)        ALOGW("  name: %s", display->primary->name);
        if (display->primary->description) ALOGW("  description: %s", display->primary->description);
    } else {
        ALOGE("No live output found to bind as primary");
        // With fixed slots, outputs[0] may be a slot dirtied by hotplug removal;
        // pick the first live slot instead.
        struct output *fallback = NULL;
        for (int i = 0; i < display->num_outputs; i++) {
            if (!display->outputs[i].removed && display->outputs[i].done) {
                fallback = &display->outputs[i];
                break;
            }
        }
        if (fallback) {
            ALOGW("Use the first output as the fallback:");
            ALOGW("  Current pixel resolution: %d × %d", fallback->pixel_width, fallback->pixel_height);
            ALOGW("  Logical resolution: %d × %d", fallback->logical_width, fallback->logical_height);
            ALOGW("  scaling factor: %d", fallback->scale);
            display->full_width = fallback->pixel_width;
            display->full_height = fallback->pixel_height;
        }
    }

    if(display->full_width == 0){
        display->full_width = 1920;
    }
    if(display->full_height == 0){
        display->full_height = 1080;
    }

    ALOGW("display->full_width: %d, display->full_height: %d", display->full_width, display->full_height);
    display->width = display->full_width;
    display->height = display->full_height;
    wl_update_scale(display);

    // HWC 1.4: build the screen configuration table and remember which slot
    // matches the real resolution. The table is process-global, so only the
    // primary display may build it (an external display has a single fixed
    // config and would otherwise clobber the primary's table).
    if (target == HWC_DISPLAY_PRIMARY) {
        screen_configs_init(display->full_width, display->full_height);
        display->active_config =
            screen_config_set_and_get_index(display->full_width, display->full_height);
    }

    display->task = IOpenfdeTask::getService();
    display->isTouchDown = false;
    display->lastAxisEventNanoSeconds = 0;
    display->gesture_scale = 160;
    sim_init_timer();
    sim_set_display(display);
    return display;
}

void
destroy_display(struct display *display)
{
    if (display->wm_base)
        xdg_wm_base_destroy(display->wm_base);

    if (display->shell)
        wl_shell_destroy(display->shell);

    if (display->compositor)
        wl_compositor_destroy(display->compositor);

    if (display->tablet_manager) {
        for (struct zwp_tablet_tool_v2 *t : display->tablet_tools) {
            zwp_tablet_tool_v2_destroy(t);
        }
        zwp_tablet_seat_v2_destroy(display->tablet_seat);
        zwp_tablet_manager_v2_destroy(display->tablet_manager);
    }

    if (display->relative_pointer_manager)
        zwp_relative_pointer_manager_v1_destroy(display->relative_pointer_manager);

    if (display->pointer_constraints)
        zwp_pointer_constraints_v1_destroy(display->pointer_constraints);

    release_pointer_gestures_device(display);

    screen_configs_destroy();

    wl_registry_destroy(display->registry);
    wl_display_flush(display->display);
    wl_display_disconnect(display->display);
    delete display;
}
