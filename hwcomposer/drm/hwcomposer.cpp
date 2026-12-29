/*
 * Copyright (C) 2026 The Openfde Project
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

// Minimal direct-DRM HWC2 backend for bring-up on the arm64 OpenFDE target.
//
// The ftd330 display controller exposes one primary plane, two overlay planes
// and one cursor plane per display. Hardware (DEVICE) composition is opt-in
// via property vendor.sys.drm_hw_composition (or the /vendor/etc/hwc_hwcomp.conf
// test knob) because the overlay planes are hidden unless the ACPI _DSD
// overlay_enable property is enabled. When it is off, or no suitable overlay
// plane was found, every layer is forced to Client composition and only
// SurfaceFlinger's client target is scanned out on the primary plane.
// Resolution switching is intentionally left at a single native mode per
// output.
//
// Display topology supported here:
//   * display 0: the internal connector (eDP-1 preferred, or the connector
//     selected by property vendor.sys.drm_connector);
//   * display 1: one external connector (DP/HDMI) attached and detached by a
//     connector hotplug monitor thread. This matches the 2-display legacy
//     multi-display mode of the composer@2.1 HAL used by OpenFDE.

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <drm_fourcc.h>
#include <drm_mode.h>
#include <hardware/hwcomposer.h>
#include <hidl/HidlTransportSupport.h>
#include <log/log.h>
#include <cutils/properties.h>
#include <sync/sync.h>
#include <system/graphics.h>
#include <system/thread_defs.h>
#include <ui/GraphicBufferMapper.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../common/hwc2_device.h"
#include "../common/gralloc_handle_types.h"
#include "../common/screen_config.h"
#include "drm-hwc.h"

using namespace HWC2;

namespace {

using ::openfde::Hwc2Backend;
using ::openfde::Hwc2Device;
using ::openfde::Hwc2Display;
using ::openfde::Hwc2DumpState;
using ::openfde::Hwc2Layer;
using ::openfde::handle_ext;

// Same guard as Hwc2Device::openExternalDisplay(): after hotplug(false),
// SurfaceFlinger tears down the display on a later commit. Reusing the same
// hwc display id before that window closes can permanently desynchronize the
// SF and HWC views of the display.
constexpr int64_t kExternalReopenDelayMs = 300;
constexpr int64_t kHotplugPollMs = 250;
constexpr uint64_t kFtgSuperTiledFc = 0x0600000000000005ULL;

// How long the external connector must stay disconnected before the display is
// really torn down. Glasses rewrite their EDID on 2D<->3D SBS switches with a
// short HPD blip; tearing the display down for those re-allocates the Android
// display id and crashes apps that cached the Display object. The blip is
// absorbed here instead and the new mode is applied in place by
// check_external_mode_change(). Default 1000ms; 0 restores the legacy
// immediate-detach behavior.
static int64_t hotplug_debounce_ms() {
    char value[PROPERTY_VALUE_MAX] = {0};
    property_get("vendor.sys.drm_hotplug_debounce_ms", value, "1000");
    return atoll(value);
}

struct DrmFb {
    uint32_t fb_id = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t hal_format = 0;
    uint64_t modifier = 0;
    int fd = -1;
};

struct DrmCursorBuffer {
    uint32_t handle = 0;
    uint32_t fb_id = 0;
    uint32_t size = 0;
    uint32_t pitch = 0;
    uint64_t bytes = 0;
    void* map = nullptr;
};

struct DrmFormatModifier {
    uint32_t format = 0;
    uint64_t modifier = 0;
};

struct DrmPlane {
    uint32_t plane_id = 0;
    uint32_t zpos = 0;
    std::vector<DrmFormatModifier> formats;
    uint32_t p_fb = 0;
    uint32_t p_crtc_id = 0;
    uint32_t p_crtc_x = 0;
    uint32_t p_crtc_y = 0;
    uint32_t p_crtc_w = 0;
    uint32_t p_crtc_h = 0;
    uint32_t p_src_x = 0;
    uint32_t p_src_y = 0;
    uint32_t p_src_w = 0;
    uint32_t p_src_h = 0;
    uint32_t p_alpha = 0;
    uint32_t p_blend_mode = 0;
    bool active = false;
};

struct DrmDevice;

struct DrmOutput {
    DrmDevice* dev = nullptr;

    uint32_t conn_id = 0;
    uint32_t crtc_id = 0;
    int crtc_index = -1;
    uint32_t plane_id = 0;
    uint32_t connector_type = 0;
    uint32_t connector_type_id = 0;
    std::string name;

    drmModeModeInfo mode{};
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t refresh = 0;
    uint32_t blob_id = 0;

    bool is_primary = false;
    hwc2_display_t hwc_display_id = 0;

    uint32_t p_fb = 0;
    uint32_t p_crtc_id = 0;
    uint32_t p_crtc_x = 0;
    uint32_t p_crtc_y = 0;
    uint32_t p_crtc_w = 0;
    uint32_t p_crtc_h = 0;
    uint32_t p_src_x = 0;
    uint32_t p_src_y = 0;
    uint32_t p_src_w = 0;
    uint32_t p_src_h = 0;
    uint32_t p_in_fence = 0;
    uint32_t p_zpos = 0;
    uint32_t p_alpha = 0;
    uint32_t p_blend_mode = 0;
    uint32_t primary_zpos = 0;
    std::vector<DrmFormatModifier> primary_formats;
    std::vector<DrmPlane> overlays;
    DrmPlane cursor;
    DrmCursorBuffer cursor_buffers[2];
    uint32_t cursor_buffer_index = 0;
    std::mutex cursor_mutex;
    hwc2_layer_t cursor_layer_id = 0;
    int64_t last_cursor_move_log_ms = 0;

    uint32_t c_active = 0;
    uint32_t c_mode_id = 0;
    uint32_t c_out_fence = 0;

    uint32_t conn_crtc_id = 0;
    uint32_t conn_dpms = 0;

    bool modeset_done = false;
    bool powered_on = true;
    bool logged_target = false;
    bool logged_commit_fail = false;
    bool logged_fb_fail = false;
    bool logged_master_retry = false;
    bool logged_no_target = false;
    bool logged_flip_timeout = false;

    // Framebuffers are cached per output and released when the output is torn
    // down, so buffers from a disconnected external display cannot alias a
    // later buffer handle.
    std::mutex fb_mutex;
    std::map<buffer_handle_t, DrmFb> fbs;
    int64_t last_addfb_log_ms = 0;
    uint32_t current_fb_id = 0;

    std::mutex flip_mutex;
    std::condition_variable flip_cv;
    bool flip_pending = false;
    int present_fence_fd = -1;
    int release_fence_fd = -1;
    std::vector<hwc2_layer_t> presented_device_layers;
    std::string last_hw_summary;
    std::string last_validate_summary;
    bool device_failed = false;
    std::map<hwc2_layer_t, std::string> layer_diag;
};

struct DrmDevice {
    int fd = -1;
    std::string path;
    int64_t next_master_probe_ms = 0;

    std::atomic<bool> exit{false};
    std::atomic<bool> hotplug_exit{false};

    pthread_t event_thread = 0;
    bool event_thread_started = false;
    pthread_t hotplug_thread = 0;
    bool hotplug_thread_started = false;

    Hwc2Device* hwc_device = nullptr;

    std::mutex master_mutex;

    std::mutex outputs_mutex;
    std::map<uint32_t, std::shared_ptr<DrmOutput>> crtc_outputs;
    std::map<uint32_t, std::shared_ptr<DrmOutput>> conn_outputs;
    std::map<DrmOutput*, std::shared_ptr<DrmOutput>> output_refs;
    std::shared_ptr<DrmOutput> primary;
    std::shared_ptr<DrmOutput> external;
    std::atomic<int64_t> last_external_close_ms{0};
};

static int64_t steady_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
}

static const char* connector_type_name(uint32_t type) {
    switch (type) {
        case DRM_MODE_CONNECTOR_eDP: return "eDP";
        case DRM_MODE_CONNECTOR_DisplayPort: return "DP";
        case DRM_MODE_CONNECTOR_HDMIA: return "HDMI-A";
        case DRM_MODE_CONNECTOR_HDMIB: return "HDMI-B";
        case DRM_MODE_CONNECTOR_LVDS: return "LVDS";
        case DRM_MODE_CONNECTOR_DSI: return "DSI";
        case DRM_MODE_CONNECTOR_DVII: return "DVI-I";
        case DRM_MODE_CONNECTOR_DVID: return "DVI-D";
        case DRM_MODE_CONNECTOR_DVIA: return "DVI-A";
        case DRM_MODE_CONNECTOR_VGA: return "VGA";
        default: return "?";
    }
}

static std::string connector_name(const drmModeConnector* c) {
    char name[64] = {0};
    snprintf(name, sizeof(name), "%s-%d", connector_type_name(c->connector_type),
             c->connector_type_id);
    return std::string(name);
}

static bool connector_is_internal(uint32_t type) {
    return type == DRM_MODE_CONNECTOR_eDP || type == DRM_MODE_CONNECTOR_LVDS ||
           type == DRM_MODE_CONNECTOR_DSI;
}

static uint32_t find_prop(int fd, uint32_t obj, uint32_t type, const char* name) {
    drmModeObjectPropertiesPtr ps = drmModeObjectGetProperties(fd, obj, type);
    if (!ps) {
        return 0;
    }
    uint32_t id = 0;
    for (uint32_t i = 0; i < ps->count_props; i++) {
        drmModePropertyPtr p = drmModeGetProperty(fd, ps->props[i]);
        if (p && strcmp(p->name, name) == 0) {
            id = p->prop_id;
        }
        if (p) {
            drmModeFreeProperty(p);
        }
        if (id) {
            break;
        }
    }
    drmModeFreeObjectProperties(ps);
    return id;
}

static uint32_t get_object_type_prop(int fd, uint32_t plane_id) {
    uint32_t type = 0;
    drmModeObjectPropertiesPtr ps =
            drmModeObjectGetProperties(fd, plane_id, DRM_MODE_OBJECT_PLANE);
    if (!ps) {
        return 0;
    }
    for (uint32_t i = 0; i < ps->count_props; i++) {
        drmModePropertyPtr p = drmModeGetProperty(fd, ps->props[i]);
        if (p && strcmp(p->name, "type") == 0) {
            type = ps->prop_values[i];
        }
        if (p) {
            drmModeFreeProperty(p);
        }
        if (type) {
            break;
        }
    }
    drmModeFreeObjectProperties(ps);
    return type;
}

static bool get_prop_value(int fd, uint32_t obj, uint32_t type, const char* name,
                           uint64_t* out_value) {
    drmModeObjectPropertiesPtr ps = drmModeObjectGetProperties(fd, obj, type);
    if (!ps) {
        return false;
    }
    bool found = false;
    for (uint32_t i = 0; i < ps->count_props; i++) {
        drmModePropertyPtr p = drmModeGetProperty(fd, ps->props[i]);
        if (p && strcmp(p->name, name) == 0) {
            *out_value = ps->prop_values[i];
            found = true;
        }
        if (p) {
            drmModeFreeProperty(p);
        }
        if (found) {
            break;
        }
    }
    drmModeFreeObjectProperties(ps);
    return found;
}

static bool valid_modifier(uint64_t mod) {
    return mod != DRM_FORMAT_MOD_INVALID && mod != DRM_FORMAT_MOD_LINEAR;
}

static std::vector<DrmFormatModifier> read_plane_formats(int fd, const drmModePlane* plane) {
    std::vector<DrmFormatModifier> result;
    if (!plane) {
        return result;
    }

    uint64_t blob_id = 0;
    if (get_prop_value(fd, plane->plane_id, DRM_MODE_OBJECT_PLANE, "IN_FORMATS", &blob_id) &&
        blob_id != 0) {
        drmModePropertyBlobPtr blob = drmModeGetPropertyBlob(fd, (uint32_t)blob_id);
        if (blob && blob->data && blob->length >= sizeof(drm_format_modifier_blob)) {
            const auto* header = static_cast<const drm_format_modifier_blob*>(blob->data);
            const size_t length = blob->length;
            const bool formats_valid =
                    header->formats_offset <= length &&
                    header->count_formats <=
                            (length - header->formats_offset) / sizeof(uint32_t);
            const bool modifiers_valid =
                    header->modifiers_offset <= length &&
                    header->count_modifiers <=
                            (length - header->modifiers_offset) / sizeof(drm_format_modifier);
            if (header->version == FORMAT_BLOB_CURRENT && formats_valid && modifiers_valid) {
                const auto* formats = reinterpret_cast<const uint32_t*>(
                        static_cast<const uint8_t*>(blob->data) + header->formats_offset);
                const auto* modifiers = reinterpret_cast<const drm_format_modifier*>(
                        static_cast<const uint8_t*>(blob->data) + header->modifiers_offset);
                for (uint32_t i = 0; i < header->count_modifiers; ++i) {
                    const drm_format_modifier& mod = modifiers[i];
                    for (uint32_t bit = 0; bit < 64; ++bit) {
                        const uint64_t format_index = (uint64_t)mod.offset + bit;
                        if (format_index >= header->count_formats) {
                            break;
                        }
                        if ((mod.formats & (1ULL << bit)) != 0) {
                            result.push_back({formats[format_index], mod.modifier});
                        }
                    }
                }
            } else {
                ALOGW("plane %u has an invalid IN_FORMATS blob", plane->plane_id);
            }
        }
        if (blob) {
            drmModeFreePropertyBlob(blob);
        }
    }

    if (result.empty()) {
        // Older kernels without IN_FORMATS can only be assumed to accept linear
        // buffers. Never infer tiled/FC support from the legacy format array.
        for (uint32_t i = 0; i < plane->count_formats; ++i) {
            result.push_back({plane->formats[i], DRM_FORMAT_MOD_LINEAR});
        }
    }
    return result;
}

static bool format_list_contains(const std::vector<DrmFormatModifier>& formats,
                                 uint32_t format, uint64_t modifier) {
    return std::find_if(formats.begin(), formats.end(), [&](const DrmFormatModifier& item) {
               return item.format == format && item.modifier == modifier;
           }) != formats.end();
}

static bool plane_supports_format(const DrmOutput* out, size_t plane_index,
                                  uint32_t format, uint64_t modifier) {
    if (!out) {
        return false;
    }
    if (plane_index == 0) {
        return format_list_contains(out->primary_formats, format, modifier);
    }
    if (plane_index > out->overlays.size()) {
        return false;
    }
    return format_list_contains(out->overlays[plane_index - 1].formats, format, modifier);
}

static bool hal_to_drm_format(uint32_t hal_format, uint32_t* drm_format, uint32_t* bpp) {
    switch (hal_format) {
        case HAL_PIXEL_FORMAT_RGBA_8888:
            *drm_format = DRM_FORMAT_ABGR8888;
            *bpp = 32;
            return true;
        case HAL_PIXEL_FORMAT_RGBX_8888:
            *drm_format = DRM_FORMAT_XBGR8888;
            *bpp = 32;
            return true;
        case HAL_PIXEL_FORMAT_BGRA_8888:
            *drm_format = DRM_FORMAT_ARGB8888;
            *bpp = 32;
            return true;
        case HAL_PIXEL_FORMAT_RGB_888:
            *drm_format = DRM_FORMAT_BGR888;
            *bpp = 24;
            return true;
        case HAL_PIXEL_FORMAT_RGB_565:
            *drm_format = DRM_FORMAT_RGB565;
            *bpp = 16;
            return true;
        case HAL_PIXEL_FORMAT_YV12:
            *drm_format = DRM_FORMAT_YVU420;
            *bpp = 12;
            return true;
        default:
            return false;
    }
}

static bool is_ftg340_gralloc() {
    static const bool ftg340 = [] {
        char gralloc[PROPERTY_VALUE_MAX] = {0};
        property_get("ro.hardware.gralloc", gralloc, "");
        return strcasecmp(gralloc, "FTG340") == 0;
    }();
    return ftg340;
}

struct LayerBufferInfo {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t hal_format = 0;
    uint32_t stride = 0;
    uint64_t modifier = DRM_FORMAT_MOD_LINEAR;
    int fd = -1;
};

static bool get_layer_buffer_info(buffer_handle_t handle, const handle_ext& ext,
                                  LayerBufferInfo* out) {
    const native_handle_t* nh = reinterpret_cast<const native_handle_t*>(handle);
    const int num_fds = nh ? nh->numFds : 0;
    if (is_ftg340_gralloc()) {
        const gc_private_handle_t* gh = reinterpret_cast<const gc_private_handle_t*>(handle);
        out->width = gh->width ? (uint32_t)gh->width : ext.width;
        out->height = gh->height ? (uint32_t)gh->height : ext.height;
        out->hal_format = gh->format ? (uint32_t)gh->format : ext.format;
        out->stride = (uint32_t)gh->stride;
        out->modifier = valid_modifier(gh->format_modifier)
                                ? gh->format_modifier
                                : (valid_modifier(gh->modifier) ? gh->modifier
                                                                : DRM_FORMAT_MOD_LINEAR);
        out->fd = gh->prime_fd;
        if (out->fd < 0 && num_fds > 0) {
            out->fd = nh->data[0];
        }
    } else {
        out->width = ext.width;
        out->height = ext.height;
        out->hal_format = ext.format;
        out->stride = ext.stride ? ext.stride * 4 : out->width * 4;
        out->fd = (num_fds > 0) ? nh->data[0] : -1;
    }
    return out->width > 0 && out->height > 0 && out->fd >= 0;
}

static bool hw_composition_enabled() {
    char prop[PROPERTY_VALUE_MAX] = {0};
    if (property_get("vendor.sys.drm_hw_composition", prop, "") > 0 && prop[0]) {
        return atoi(prop) != 0;
    }
    FILE* f = fopen("/vendor/etc/hwc_hwcomp.conf", "re");
    if (!f) {
        return false;
    }
    char buf[16] = {0};
    const size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    return n > 0 && (buf[0] == '1' || buf[0] == 'y' || buf[0] == 'Y');
}

static bool hw_primary_flex_enabled() {
    char prop[PROPERTY_VALUE_MAX] = {0};
    return property_get("vendor.sys.drm_hwc_primary_flex", prop, "0") > 0 &&
           atoi(prop) != 0;
}

static bool hw_probe_linear_fb_enabled() {
    char prop[PROPERTY_VALUE_MAX] = {0};
    return property_get("vendor.sys.drm_hwc_probe_linear", prop, "0") > 0 &&
           atoi(prop) != 0;
}

static size_t hw_max_device_layers(size_t plane_count) {
    char prop[PROPERTY_VALUE_MAX] = {0};
    // Start with one DEVICE layer plus the client target. Set this property to
    // 0 only for the explicit multi-plane bandwidth experiments.
    const int val = property_get("vendor.sys.drm_hwc_max_devices", prop, "1") > 0
                            ? atoi(prop)
                            : 1;
    if (val <= 0 || (size_t)val > plane_count) {
        return plane_count;
    }
    return (size_t)val;
}

static bool layer_name_allowed(const Hwc2Layer* layer, const char* filter) {
    return !filter || filter[0] == '\0' ||
           (layer && layer->getName().find(filter) != std::string::npos);
}

// Returns true when the layer can be scanned out on the given plane (0 =
// primary, >0 = overlay). The ftd330 primary plane supports the source ROI
// register and scaling, while overlay planes have no ROI and are restricted
// here to full-buffer 1:1 layers.
static bool layer_can_device_plane(const DrmOutput* out, const Hwc2Layer* layer,
                                   size_t plane_index) {
    if (!out || !layer) {
        return false;
    }
    buffer_handle_t buf = layer->buffer();
    if (!buf) {
        return false;
    }
    if (layer->transform() != Transform::None) {
        return false;
    }
    LayerBufferInfo bi;
    if (!get_layer_buffer_info(buf, layer->getHandleExt(), &bi)) {
        return false;
    }
    uint32_t drm_format = 0;
    uint32_t bpp = 0;
    if (!hal_to_drm_format(bi.hal_format, &drm_format, &bpp) ||
        !plane_supports_format(out, plane_index, drm_format, bi.modifier)) {
        return false;
    }
    if (bi.width == 0 || bi.height == 0 || bi.width > 4096 || bi.height > 4096) {
        return false;
    }
    // ftd330_fb_alloc() rejects framebuffers whose pitch is not 128-byte aligned.
    if (bi.stride == 0 || (bi.stride % 128) != 0) {
        return false;
    }
    const hwc_frect_t crop = layer->sourceCrop();
    if (crop.left < -0.5f || crop.top < -0.5f || crop.right > (float)bi.width + 0.5f ||
        crop.bottom > (float)bi.height + 0.5f) {
        return false;
    }
    const float crop_w = crop.right - crop.left;
    const float crop_h = crop.bottom - crop.top;
    if (crop_w <= 0.5f || crop_h <= 0.5f) {
        return false;
    }
    const hwc_rect_t frame = layer->displayFrame();
    const int frame_w = frame.right - frame.left;
    const int frame_h = frame.bottom - frame.top;
    if (frame_w <= 0 || frame_h <= 0) {
        return false;
    }
    if (frame.left < 0 || frame.top < 0 || (uint32_t)frame.right > out->width ||
        (uint32_t)frame.bottom > out->height) {
        return false;
    }
    const BlendMode blend_mode = layer->blendMode();
    if (blend_mode != BlendMode::None && blend_mode != BlendMode::Premultiplied &&
        blend_mode != BlendMode::Coverage) {
        return false;
    }
    const float alpha = layer->planeAlpha();
    if (!(alpha >= 0.0f && alpha <= 1.0f)) {
        return false;
    }
    if (plane_index == 0 && hw_primary_flex_enabled()) {
        // The ROI origin/size registers are integer pixels.
        if (fabsf(crop.left - roundf(crop.left)) > 0.01f ||
            fabsf(crop.top - roundf(crop.top)) > 0.01f ||
            fabsf(crop.right - roundf(crop.right)) > 0.01f ||
            fabsf(crop.bottom - roundf(crop.bottom)) > 0.01f) {
            return false;
        }
        const float scale_x = (float)frame_w / crop_w;
        const float scale_y = (float)frame_h / crop_h;
        const float min_scale = 1.0f / 32.0f;
        const float max_scale = 2.0f;
        if (scale_x < min_scale || scale_x > max_scale || scale_y < min_scale ||
            scale_y > max_scale) {
            return false;
        }
        return true;
    }
    if ((uint32_t)frame_w != bi.width || (uint32_t)frame_h != bi.height) {
        return false;
    }
    if (crop_w < (float)bi.width - 0.5f || crop_h < (float)bi.height - 0.5f) {
        return false;
    }
    return true;
}

static uint32_t cursor_buffer_size(uint32_t width, uint32_t height) {
    const uint32_t extent = std::max(width, height);
    if (extent == 0 || extent > 128) {
        return 0;
    }
    if (extent <= 32) {
        return 32;
    }
    if (extent <= 64) {
        return 64;
    }
    return 128;
}

static bool layer_can_device_cursor(const DrmOutput* out, const Hwc2Layer* layer) {
    if (!out || !out->cursor.plane_id || !layer || !layer->buffer() ||
        layer->transform() != Transform::None) {
        return false;
    }
    LayerBufferInfo bi;
    if (!get_layer_buffer_info(layer->buffer(), layer->getHandleExt(), &bi)) {
        return false;
    }
    uint32_t drm_format = 0;
    uint32_t bpp = 0;
    if (!hal_to_drm_format(bi.hal_format, &drm_format, &bpp) ||
        drm_format != DRM_FORMAT_ARGB8888 || bi.modifier != DRM_FORMAT_MOD_LINEAR ||
        !format_list_contains(out->cursor.formats, drm_format, bi.modifier) ||
        cursor_buffer_size(bi.width, bi.height) == 0 || bi.stride < bi.width * 4) {
        return false;
    }
    const hwc_frect_t crop = layer->sourceCrop();
    const hwc_rect_t frame = layer->displayFrame();
    return crop.left >= -0.5f && crop.top >= -0.5f && crop.left <= 0.5f &&
           crop.top <= 0.5f && crop.right >= (float)bi.width - 0.5f &&
           crop.right <= (float)bi.width + 0.5f &&
           crop.bottom >= (float)bi.height - 0.5f &&
           crop.bottom <= (float)bi.height + 0.5f &&
           frame.right - frame.left == (int)bi.width &&
           frame.bottom - frame.top == (int)bi.height;
}

static uint64_t layer_blend_mode_drm(BlendMode mode) {
    switch (mode) {
        case BlendMode::Premultiplied:
            return 0;  // DRM_MODE_BLEND_PREMULTI
        case BlendMode::Coverage:
            return 1;  // DRM_MODE_BLEND_COVERAGE
        case BlendMode::None:
        default:
            return 2;  // DRM_MODE_BLEND_PIXEL_NONE
    }
}

static const char* composition_name(Composition type) {
    switch (type) {
        case Composition::Client:
            return "C";
        case Composition::Device:
            return "D";
        case Composition::SolidColor:
            return "S";
        case Composition::Cursor:
            return "X";
        case Composition::Sideband:
            return "B";
        case Composition::Invalid:
        default:
            return "?";
    }
}

static int add_fb(DrmOutput* out, const DrmFb* fb, const uint32_t bo[4],
                                const uint32_t pitches[4], const uint32_t offsets[4],
                                int planes, uint32_t drm_format, uint32_t bpp,
                                uint64_t fmt_modifier, uint64_t raw_modifier,
                                uint32_t* out_fb_id, uint64_t* out_modifier) {
    const int fd = out->dev->fd;
    // ftd330_fb_create() does drm_gem_object_lookup() on the handles passed to
    // AddFB2, so the dma-buf fds must first be imported into the ftd330 DRM
    // file as GEM handles (wlroots/GBM does the same via drmPrimeFDToHandle).
    uint32_t gem[4] = {0, 0, 0, 0};
    int imported = 0;
    for (int i = 0; i < planes; i++) {
        if (drmPrimeFDToHandle(fd, (int)bo[i], &gem[i]) != 0) {
            ALOGW("drmPrimeFDToHandle(fd=%d) failed: %s", (int)bo[i], strerror(errno));
            break;
        }
        imported++;
    }
    if (imported != planes) {
        for (int i = 0; i < imported; i++) {
            drmCloseBufferHandle(fd, gem[i]);
        }
        return -1;
    }

    int result = -1;
    int addfb_error = 0;
    off_t dmabuf_size = -1;
    int64_t now_ms = 0;
    const uint64_t selected_modifier = valid_modifier(fmt_modifier)
                                               ? fmt_modifier
                                               : (valid_modifier(raw_modifier)
                                                          ? raw_modifier
                                                          : DRM_FORMAT_MOD_LINEAR);
    // DRM core rejects a non-zero modifier in every slot beyond the format's
    // plane count. Only used color planes inherit the modifier; unused slots
    // must remain DRM_FORMAT_MOD_LINEAR (zero).
    uint64_t mods[4] = {0, 0, 0, 0};
    for (int i = 0; i < planes; ++i) {
        mods[i] = selected_modifier;
    }
    uint32_t id = 0;
    int ret = drmModeAddFB2WithModifiers(fd, fb->width, fb->height, drm_format, gem,
                                         pitches, offsets, mods, &id,
                                         DRM_MODE_FB_MODIFIERS);
    if (ret == 0) {
        *out_fb_id = id;
        *out_modifier = selected_modifier;
        result = 0;
        goto out;
    }
    addfb_error = errno;
    dmabuf_size = lseek((int)bo[0], 0, SEEK_END);
    if (dmabuf_size >= 0) {
        (void)lseek((int)bo[0], 0, SEEK_SET);
    }
    now_ms = steady_now_ms();
    if (out->last_addfb_log_ms == 0 || now_ms - out->last_addfb_log_ms >= 1000) {
        out->last_addfb_log_ms = now_ms;
        ALOGW("AddFB2WithModifiers failed on %s (mod=0x%llx fmt=0x%x %ux%u pitch=%u/%u "
              "planes=%d dmabuf_size=%lld): %s",
              out->name.c_str(), (unsigned long long)selected_modifier, drm_format, fb->width,
              fb->height, pitches[0], pitches[1], planes, (long long)dmabuf_size,
              strerror(addfb_error));
    }

    if (selected_modifier != DRM_FORMAT_MOD_LINEAR && !out->logged_fb_fail &&
        hw_probe_linear_fb_enabled()) {
        uint64_t linear_mods[4] = {DRM_FORMAT_MOD_LINEAR, DRM_FORMAT_MOD_LINEAR,
                                   DRM_FORMAT_MOD_LINEAR, DRM_FORMAT_MOD_LINEAR};
        uint32_t probe_id = 0;
        const int probe_ret =
                drmModeAddFB2WithModifiers(fd, fb->width, fb->height, drm_format, gem,
                                           pitches, offsets, linear_mods, &probe_id,
                                           DRM_MODE_FB_MODIFIERS);
        if (probe_ret == 0) {
            ALOGW("diagnostic LINEAR AddFB2 succeeded on %s (fb=%u); removing it without "
                  "scanout",
                  out->name.c_str(), probe_id);
            if (drmModeRmFB(fd, probe_id) != 0) {
                ALOGW("could not remove diagnostic LINEAR FB %u on %s: %s", probe_id,
                      out->name.c_str(), strerror(errno));
            }
        } else {
            ALOGW("diagnostic LINEAR AddFB2 also failed on %s: %s", out->name.c_str(),
                  strerror(errno));
        }
    }

    // A modifier describes the actual storage layout; changing it does not
    // convert pixels. Legacy AddFB is therefore valid only for buffers that
    // were already linear, never as a fallback for tiled/compressed storage.
    if (selected_modifier == DRM_FORMAT_MOD_LINEAR && planes == 1 &&
        (bpp == 32 || bpp == 24 || bpp == 16)) {
        id = 0;
        int depth = (bpp == 32) ? 24 : bpp;
        ret = drmModeAddFB(fd, fb->width, fb->height, depth, bpp, pitches[0], gem[0],
                           &id);
        if (ret == 0) {
            *out_fb_id = id;
            *out_modifier = DRM_FORMAT_MOD_LINEAR;
            result = 0;
            goto out;
        }
        ALOGW("legacy AddFB failed on %s: %s", out->name.c_str(), strerror(errno));
    }
out:
    for (int i = 0; i < imported; i++) {
        drmCloseBufferHandle(fd, gem[i]);
    }
    return result;
}

static int get_or_create_fb(DrmOutput* out, buffer_handle_t handle, const handle_ext& ext,
                            uint32_t* out_fb_id, uint32_t* out_width = nullptr,
                            uint32_t* out_height = nullptr) {
    std::lock_guard<std::mutex> lock(out->fb_mutex);
    auto it = out->fbs.find(handle);
    if (it != out->fbs.end()) {
        *out_fb_id = it->second.fb_id;
        if (out_width) {
            *out_width = it->second.width;
        }
        if (out_height) {
            *out_height = it->second.height;
        }
        return 0;
    }

    const native_handle_t* nh = reinterpret_cast<const native_handle_t*>(handle);
    const int num_fds = nh ? nh->numFds : 0;

    char gralloc[PROPERTY_VALUE_MAX] = {0};
    property_get("ro.hardware.gralloc", gralloc, "");
    const bool is_ftg340 = (strcasecmp(gralloc, "FTG340") == 0);

    DrmFb fb;
    uint32_t bo[4] = {0, 0, 0, 0};
    uint32_t pitches[4] = {0, 0, 0, 0};
    uint32_t offsets[4] = {0, 0, 0, 0};
    int planes = 1;
    uint32_t hal_format = 0;
    uint64_t fmt_modifier = 0;
    uint64_t raw_modifier = 0;
    uint32_t gh_num_planes = 0;
    uint32_t gh_stride = 0;

    if (is_ftg340) {
        const gc_private_handle_t* gh = reinterpret_cast<const gc_private_handle_t*>(handle);
        fb.width = gh->width ? (uint32_t)gh->width : ext.width;
        fb.height = gh->height ? (uint32_t)gh->height : ext.height;
        hal_format = gh->format ? (uint32_t)gh->format : ext.format;
        gh_stride = (uint32_t)gh->stride;
        gh_num_planes = gh->num_planes;
        fb.fd = gh->prime_fd;
        fmt_modifier = gh->format_modifier;
        raw_modifier = gh->modifier;
        // The wayland backend only trusts prime_fd/width/height/format/stride
        // for FTG340 handles; strides[]/offsets[]/num_planes layout in this
        // blob does not match the struct (strides[0] reads 1600). Import one
        // color dma-buf. ftd330 obtains FC tile-status from the dma-buf
        // metadata during plane update; it is not a second color-plane handle.
        // Multi-plane YUV import is intentionally not implemented here yet.
        planes = 1;
        if (fb.fd < 0 && num_fds > 0) {
            fb.fd = nh->data[0];
        }
        bo[0] = (uint32_t)fb.fd;
        pitches[0] = gh_stride;
        offsets[0] = 0;
    } else {
        // Best-effort generic path for non-FTG340 gralloc: use extension
        // metadata and the first dma-buf fd from the native handle.
        fb.width = ext.width;
        fb.height = ext.height;
        hal_format = ext.format;
        gh_stride = (uint32_t)fb.width * 4;
        fb.fd = (num_fds > 0) ? nh->data[0] : -1;
        if (fb.fd < 0) {
            ALOGE("target handle has no dma-buf fd (gralloc=%s numFds=%d)", gralloc, num_fds);
            return -1;
        }
        bo[0] = (uint32_t)fb.fd;
        pitches[0] = gh_stride;
    }

    if (is_ftg340) {
        const gc_private_handle_t* gh = reinterpret_cast<const gc_private_handle_t*>(handle);
        ALOGD("FB handle=%p gc: prime_fd=%d fd1=%d size=%d off=%d w=%d h=%d fmt=0x%x "
              "stride=%d bpp=%d np=%u fmt_mod=0x%llx mod=0x%llx",
              handle, gh->prime_fd, gh->fd_runknown, gh->size, gh->offset, gh->width,
              gh->height, gh->format, gh->stride, gh->bpp, gh->num_planes,
              (unsigned long long)gh->format_modifier, (unsigned long long)gh->modifier);
    }
    if (!out->logged_target) {
        out->logged_target = true;
        ALOGI("output %s target handle=%p gralloc=%s numFds=%d ext(fmt=0x%x stride=%u %ux%u) "
              "gc(w=%d h=%d fmt=0x%x stride=%d bpp=%d num_planes=%u) "
              "prime_fd=%d strides=[%u,%u,%u,%u] offsets=[%u,%u,%u,%u] "
              "format_modifier=0x%llx modifier=0x%llx",
              out->name.c_str(), handle, gralloc, num_fds, ext.format, ext.stride, ext.width,
              ext.height,
              is_ftg340 ? reinterpret_cast<const gc_private_handle_t*>(handle)->width : 0,
              is_ftg340 ? reinterpret_cast<const gc_private_handle_t*>(handle)->height : 0,
              is_ftg340 ? reinterpret_cast<const gc_private_handle_t*>(handle)->format : 0,
              is_ftg340 ? reinterpret_cast<const gc_private_handle_t*>(handle)->stride : 0,
              is_ftg340 ? reinterpret_cast<const gc_private_handle_t*>(handle)->bpp : 0,
              gh_num_planes, fb.fd, pitches[0], pitches[1], pitches[2], pitches[3],
              offsets[0], offsets[1], offsets[2], offsets[3],
              (unsigned long long)fmt_modifier, (unsigned long long)raw_modifier);
        if (is_ftg340) {
            const gc_private_handle_t* gh =
                    reinterpret_cast<const gc_private_handle_t*>(handle);
            ALOGI("gc raw: fd[0..3]=%d,%d,%d,%d size=%d offset=%d base=0x%llx "
                  "id=%u num_planes=%u strides=[%u,%u,%u,%u] offsets=[%u,%u,%u,%u]",
                  gh->prime_fd, gh->fd_runknown, gh->fd_reunknown[0], gh->fd_reunknown[1],
                  gh->size, gh->offset, (unsigned long long)gh->base, gh->id,
                  gh->num_planes, gh->strides[0], gh->strides[1], gh->strides[2],
                  gh->strides[3], gh->offsets[0], gh->offsets[1], gh->offsets[2],
                  gh->offsets[3]);
        }
    }

    if (fb.width == 0 || fb.height == 0 || fb.fd < 0) {
        ALOGE("invalid target buffer on %s: %ux%u fd=%d", out->name.c_str(), fb.width,
              fb.height, fb.fd);
        return -1;
    }

    uint32_t drm_format = 0;
    uint32_t bpp = 0;
    if (!hal_to_drm_format(hal_format, &drm_format, &bpp)) {
        ALOGE("unsupported target hal format 0x%x on %s", hal_format, out->name.c_str());
        return -1;
    }
    const uint64_t requested_modifier = valid_modifier(fmt_modifier)
                                                ? fmt_modifier
                                                : (valid_modifier(raw_modifier)
                                                           ? raw_modifier
                                                           : DRM_FORMAT_MOD_LINEAR);
    if (bo[0] == 0) {
        bo[0] = (uint32_t)fb.fd;
    }
    if (pitches[0] == 0) {
        pitches[0] = fb.width * (bpp / 8);
    }
    fb.hal_format = hal_format;

    uint32_t fb_id = 0;
    uint64_t chosen_mod = 0;
    if (add_fb(out, &fb, bo, pitches, offsets, planes, drm_format, bpp,
                             fmt_modifier, raw_modifier, &fb_id, &chosen_mod) != 0) {
        if (!out->logged_fb_fail) {
            out->logged_fb_fail = true;
            ALOGE("could not create DRM framebuffer for %s target %ux%u fmt=0x%x pitch=%u "
                  "modifier=0x%llx",
                  out->name.c_str(), fb.width, fb.height, hal_format, pitches[0],
                  (unsigned long long)requested_modifier);
        }
        return -1;
    }
    out->logged_fb_fail = false;
    fb.fb_id = fb_id;
    fb.modifier = chosen_mod;
    ALOGD("created DRM FB %u on %s: %ux%u hal_fmt=0x%x drm_fmt=0x%x pitch=%u offset=%u "
          "planes=%d fd=%d modifier=0x%llx (fbs=%zu)",
          fb_id, out->name.c_str(), fb.width, fb.height, hal_format, drm_format, pitches[0],
          offsets[0], planes, fb.fd, (unsigned long long)chosen_mod, out->fbs.size() + 1);
    out->fbs.emplace(handle, fb);
    *out_fb_id = fb_id;
    if (out_width) {
        *out_width = fb.width;
    }
    if (out_height) {
        *out_height = fb.height;
    }
    return 0;
}

static bool preflight_layer_fb(DrmOutput* out, const Hwc2Layer* layer) {
    if (!out || !layer || !layer->buffer()) {
        return false;
    }
    uint32_t fb_id = 0;
    return get_or_create_fb(out, layer->buffer(), layer->getHandleExt(), &fb_id) == 0;
}

static void destroy_one_cursor_buffer(DrmOutput* out, uint32_t index) {
    DrmCursorBuffer& buffer = out->cursor_buffers[index];
    if (buffer.map) {
        munmap(buffer.map, buffer.bytes);
    }
    if (buffer.fb_id) {
        drmModeRmFB(out->dev->fd, buffer.fb_id);
    }
    if (buffer.handle) {
        drmModeDestroyDumbBuffer(out->dev->fd, buffer.handle);
    }
    buffer = DrmCursorBuffer{};
}

static void destroy_cursor_buffer(DrmOutput* out) {
    if (!out || !out->dev) {
        return;
    }
    destroy_one_cursor_buffer(out, 0);
    destroy_one_cursor_buffer(out, 1);
    out->cursor_buffer_index = 0;
}

static int prepare_cursor_buffer(DrmOutput* out, Hwc2Layer* layer, uint32_t* out_fb_id,
                                 uint32_t* out_size, uint32_t* out_index) {
    if (!layer_can_device_cursor(out, layer)) {
        return -1;
    }
    LayerBufferInfo bi;
    if (!get_layer_buffer_info(layer->buffer(), layer->getHandleExt(), &bi)) {
        return -1;
    }
    const uint32_t size = cursor_buffer_size(bi.width, bi.height);
    const uint32_t index = out->cursor_buffer_index ^ 1;
    DrmCursorBuffer& buffer = out->cursor_buffers[index];
    if (buffer.fb_id && buffer.size != size) {
        destroy_one_cursor_buffer(out, index);
    }
    if (!buffer.fb_id) {
        DrmCursorBuffer created;
        created.size = size;
        if (drmModeCreateDumbBuffer(out->dev->fd, size, size, 32, 0, &created.handle,
                                    &created.pitch, &created.bytes) != 0 ||
            created.pitch != size * 4) {
            if (created.handle) {
                drmModeDestroyDumbBuffer(out->dev->fd, created.handle);
            }
            return -1;
        }
        const uint32_t offsets[4] = {0, 0, 0, 0};
        const uint32_t handles[4] = {created.handle, 0, 0, 0};
        const uint32_t pitches[4] = {created.pitch, 0, 0, 0};
        if (drmModeAddFB2(out->dev->fd, size, size, DRM_FORMAT_ARGB8888, handles, pitches,
                          offsets, &created.fb_id, 0) != 0) {
            drmModeDestroyDumbBuffer(out->dev->fd, created.handle);
            return -1;
        }
        uint64_t map_offset = 0;
        if (drmModeMapDumbBuffer(out->dev->fd, created.handle, &map_offset) != 0) {
            drmModeRmFB(out->dev->fd, created.fb_id);
            drmModeDestroyDumbBuffer(out->dev->fd, created.handle);
            return -1;
        }
        created.map = mmap(nullptr, created.bytes, PROT_READ | PROT_WRITE, MAP_SHARED,
                           out->dev->fd, map_offset);
        if (created.map == MAP_FAILED) {
            drmModeRmFB(out->dev->fd, created.fb_id);
            drmModeDestroyDumbBuffer(out->dev->fd, created.handle);
            return -1;
        }
        out->cursor_buffers[index] = created;
    }

    void* source = nullptr;
    android::Rect bounds(bi.width, bi.height);
    if (android::GraphicBufferMapper::get().lock(layer->buffer(), GRALLOC_USAGE_SW_READ_OFTEN,
                                                 bounds, &source) != 0 ||
        !source) {
        return -1;
    }
    memset(buffer.map, 0, buffer.bytes);
    for (uint32_t y = 0; y < bi.height; ++y) {
        memcpy(static_cast<uint8_t*>(buffer.map) + (size_t)y * buffer.pitch,
               static_cast<const uint8_t*>(source) + (size_t)y * bi.stride, bi.width * 4);
    }
    android::GraphicBufferMapper::get().unlock(layer->buffer());
    *out_fb_id = buffer.fb_id;
    *out_size = size;
    *out_index = index;
    return 0;
}

static void drm_page_flip_handler2(int /*fd*/, unsigned int /*sequence*/,
                                   unsigned int tv_sec, unsigned int tv_usec,
                                   unsigned int crtc_id, void* user_data) {
    DrmDevice* dev = static_cast<DrmDevice*>(user_data);
    if (!dev) {
        return;
    }
    std::shared_ptr<DrmOutput> out;
    {
        std::lock_guard<std::mutex> lock(dev->outputs_mutex);
        auto it = dev->crtc_outputs.find(crtc_id);
        if (it != dev->crtc_outputs.end()) {
            out = it->second;
        }
    }
    if (!out) {
        return;
    }

    const int64_t ts = (int64_t)tv_sec * 1000000000LL + (int64_t)tv_usec * 1000LL;
    if (dev->hwc_device) {
        dev->hwc_device->setVsyncTimestamp(out->hwc_display_id, ts);
    }
    {
        std::lock_guard<std::mutex> lock(out->flip_mutex);
        out->flip_pending = false;
    }
    out->flip_cv.notify_all();
}

static void* drm_event_thread(void* data) {
    DrmDevice* dev = static_cast<DrmDevice*>(data);
    drmEventContext evctx;
    memset(&evctx, 0, sizeof(evctx));
    evctx.version = 3;
    evctx.page_flip_handler2 = drm_page_flip_handler2;

    while (!dev->exit.load()) {
        struct pollfd pfd;
        pfd.fd = dev->fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, 200);
        if (pr > 0 && (pfd.revents & POLLIN)) {
            int ret = drmHandleEvent(dev->fd, &evctx);
            if (ret != 0 && errno != EAGAIN && errno != EINTR) {
                ALOGW("drmHandleEvent: %s", strerror(errno));
            }
        } else if (pr < 0 && errno != EINTR) {
            ALOGW("poll drm fd: %s", strerror(errno));
            usleep(10000);
        }
    }
    return nullptr;
}

static int try_open_drm_device(DrmDevice* dev) {
    char prop[PROPERTY_VALUE_MAX] = {0};
    std::vector<std::string> paths;
    if (property_get("vendor.sys.drm_device", prop, "") > 0 && prop[0]) {
        paths.push_back(prop);
    }
    paths.push_back("/dev/dri/card1");
    paths.push_back("/dev/dri/card0");
    paths.push_back("/dev/dri/card2");

    for (const std::string& path : paths) {
        int fd = open(path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        if (drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1) < 0 ||
            drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) < 0) {
            ALOGW("%s: not a KMS device (%s)", path.c_str(), strerror(errno));
            close(fd);
            continue;
        }
        drmModeRes* res = drmModeGetResources(fd);
        if (!res || res->count_connectors <= 0 || res->count_crtcs <= 0) {
            if (res) {
                drmModeFreeResources(res);
            }
            close(fd);
            continue;
        }
        bool has_connected = false;
        for (int i = 0; i < res->count_connectors; i++) {
            drmModeConnector* c = drmModeGetConnector(fd, res->connectors[i]);
            if (c && c->connection == DRM_MODE_CONNECTED && c->count_modes > 0) {
                has_connected = true;
            }
            if (c) {
                drmModeFreeConnector(c);
            }
            if (has_connected) {
                break;
            }
        }
        drmModeFreeResources(res);
        if (!has_connected) {
            ALOGW("%s: no connected display with modes", path.c_str());
            close(fd);
            continue;
        }
        dev->fd = fd;
        dev->path = path;
        ALOGI("using DRM device %s (isMaster=%d)", path.c_str(), drmIsMaster(fd));
        return 0;
    }
    ALOGE("no usable KMS DRM device found");
    return -1;
}

static bool find_crtc_for_connector(int fd, drmModeRes* res, drmModeConnector* conn,
                                    const std::vector<uint32_t>& used_crtcs,
                                    uint32_t* out_crtc_id, int* out_crtc_index) {
    std::vector<uint32_t> encoders;
    if (conn->encoder_id) {
        encoders.push_back(conn->encoder_id);
    }
    for (int i = 0; i < conn->count_encoders; i++) {
        if (std::find(encoders.begin(), encoders.end(), conn->encoders[i]) == encoders.end()) {
            encoders.push_back(conn->encoders[i]);
        }
    }

    for (uint32_t enc_id : encoders) {
        drmModeEncoder* enc = drmModeGetEncoder(fd, enc_id);
        if (!enc) {
            continue;
        }
        if (enc->crtc_id != 0) {
            for (int i = 0; i < res->count_crtcs; i++) {
                if (res->crtcs[i] == enc->crtc_id &&
                    std::find(used_crtcs.begin(), used_crtcs.end(), res->crtcs[i]) ==
                            used_crtcs.end()) {
                    *out_crtc_id = res->crtcs[i];
                    *out_crtc_index = i;
                    drmModeFreeEncoder(enc);
                    return true;
                }
            }
        }
        for (int i = 0; i < res->count_crtcs; i++) {
            if (!(enc->possible_crtcs & (1u << i))) {
                continue;
            }
            const uint32_t crtc_id = res->crtcs[i];
            if (std::find(used_crtcs.begin(), used_crtcs.end(), crtc_id) !=
                used_crtcs.end()) {
                continue;
            }
            *out_crtc_id = crtc_id;
            *out_crtc_index = i;
            drmModeFreeEncoder(enc);
            return true;
        }
        drmModeFreeEncoder(enc);
    }
    return false;
}

static bool find_plane_for_crtc(int fd, int crtc_index,
                                const std::vector<uint32_t>& used_planes,
                                uint32_t* out_plane_id) {
    drmModePlaneRes* pr = drmModeGetPlaneResources(fd);
    if (!pr) {
        return false;
    }
    for (uint32_t i = 0; i < pr->count_planes; i++) {
        drmModePlane* p = drmModeGetPlane(fd, pr->planes[i]);
        if (!p) {
            continue;
        }
        uint32_t type = get_object_type_prop(fd, p->plane_id);
        const bool usable =
                type == DRM_PLANE_TYPE_PRIMARY &&
                (p->possible_crtcs & (1u << crtc_index)) &&
                std::find(used_planes.begin(), used_planes.end(), p->plane_id) ==
                        used_planes.end();
        if (usable) {
            *out_plane_id = p->plane_id;
            drmModeFreePlane(p);
            drmModeFreePlaneResources(pr);
            return true;
        }
        drmModeFreePlane(p);
    }
    drmModeFreePlaneResources(pr);
    return false;
}

static void find_cursor_plane(int fd, int crtc_index,
                              const std::vector<uint32_t>& used_planes, DrmPlane* out_plane) {
    *out_plane = DrmPlane{};
    drmModePlaneRes* pr = drmModeGetPlaneResources(fd);
    if (!pr) {
        return;
    }
    for (uint32_t i = 0; i < pr->count_planes; ++i) {
        const uint32_t pid = pr->planes[i];
        if (std::find(used_planes.begin(), used_planes.end(), pid) != used_planes.end()) {
            continue;
        }
        drmModePlane* p = drmModeGetPlane(fd, pid);
        if (!p) {
            continue;
        }
        DrmPlane pl;
        pl.plane_id = pid;
        pl.formats = read_plane_formats(fd, p);
        const bool compatible = (p->possible_crtcs & (1u << crtc_index)) != 0;
        drmModeFreePlane(p);
        if (!compatible || get_object_type_prop(fd, pid) != DRM_PLANE_TYPE_CURSOR) {
            continue;
        }
        pl.p_fb = find_prop(fd, pid, DRM_MODE_OBJECT_PLANE, "FB_ID");
        pl.p_crtc_id = find_prop(fd, pid, DRM_MODE_OBJECT_PLANE, "CRTC_ID");
        pl.p_crtc_x = find_prop(fd, pid, DRM_MODE_OBJECT_PLANE, "CRTC_X");
        pl.p_crtc_y = find_prop(fd, pid, DRM_MODE_OBJECT_PLANE, "CRTC_Y");
        pl.p_crtc_w = find_prop(fd, pid, DRM_MODE_OBJECT_PLANE, "CRTC_W");
        pl.p_crtc_h = find_prop(fd, pid, DRM_MODE_OBJECT_PLANE, "CRTC_H");
        pl.p_src_x = find_prop(fd, pid, DRM_MODE_OBJECT_PLANE, "SRC_X");
        pl.p_src_y = find_prop(fd, pid, DRM_MODE_OBJECT_PLANE, "SRC_Y");
        pl.p_src_w = find_prop(fd, pid, DRM_MODE_OBJECT_PLANE, "SRC_W");
        pl.p_src_h = find_prop(fd, pid, DRM_MODE_OBJECT_PLANE, "SRC_H");
        uint64_t zpos = 0;
        if (get_prop_value(fd, pid, DRM_MODE_OBJECT_PLANE, "zpos", &zpos)) {
            pl.zpos = (uint32_t)zpos;
        }
        if (!pl.p_fb || !pl.p_crtc_id || !pl.p_crtc_x || !pl.p_crtc_y || !pl.p_crtc_w ||
            !pl.p_crtc_h || !pl.p_src_x || !pl.p_src_y || !pl.p_src_w || !pl.p_src_h ||
            !format_list_contains(pl.formats, DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR)) {
            continue;
        }
        *out_plane = std::move(pl);
        break;
    }
    drmModeFreePlaneResources(pr);
}

static void find_overlay_planes(int fd, int crtc_index, uint32_t primary_plane_id,
                                uint32_t primary_zpos, const std::vector<uint32_t>& used_planes,
                                std::vector<DrmPlane>* out_planes) {
    out_planes->clear();
    drmModePlaneRes* pr = drmModeGetPlaneResources(fd);
    if (!pr) {
        return;
    }
    std::vector<DrmPlane> candidates;
    for (uint32_t i = 0; i < pr->count_planes; i++) {
        const uint32_t pid = pr->planes[i];
        if (pid == primary_plane_id) {
            continue;
        }
        if (std::find(used_planes.begin(), used_planes.end(), pid) != used_planes.end()) {
            continue;
        }
        drmModePlane* p = drmModeGetPlane(fd, pid);
        if (!p) {
            continue;
        }
        DrmPlane pl;
        pl.plane_id = pid;
        pl.formats = read_plane_formats(fd, p);
        const bool compatible = (p->possible_crtcs & (1u << crtc_index)) != 0;
        drmModeFreePlane(p);
        if (!compatible) {
            continue;
        }
        if (get_object_type_prop(fd, pid) != DRM_PLANE_TYPE_OVERLAY) {
            continue;
        }
        uint64_t zpos_val = 0;
        if (get_prop_value(fd, pid, DRM_MODE_OBJECT_PLANE, "zpos", &zpos_val)) {
            pl.zpos = (uint32_t)zpos_val;
        }
        pl.p_fb = find_prop(fd, pid, DRM_MODE_OBJECT_PLANE, "FB_ID");
        pl.p_crtc_id = find_prop(fd, pid, DRM_MODE_OBJECT_PLANE, "CRTC_ID");
        pl.p_crtc_x = find_prop(fd, pid, DRM_MODE_OBJECT_PLANE, "CRTC_X");
        pl.p_crtc_y = find_prop(fd, pid, DRM_MODE_OBJECT_PLANE, "CRTC_Y");
        pl.p_crtc_w = find_prop(fd, pid, DRM_MODE_OBJECT_PLANE, "CRTC_W");
        pl.p_crtc_h = find_prop(fd, pid, DRM_MODE_OBJECT_PLANE, "CRTC_H");
        pl.p_src_x = find_prop(fd, pid, DRM_MODE_OBJECT_PLANE, "SRC_X");
        pl.p_src_y = find_prop(fd, pid, DRM_MODE_OBJECT_PLANE, "SRC_Y");
        pl.p_src_w = find_prop(fd, pid, DRM_MODE_OBJECT_PLANE, "SRC_W");
        pl.p_src_h = find_prop(fd, pid, DRM_MODE_OBJECT_PLANE, "SRC_H");
        pl.p_alpha = find_prop(fd, pid, DRM_MODE_OBJECT_PLANE, "alpha");
        pl.p_blend_mode = find_prop(fd, pid, DRM_MODE_OBJECT_PLANE, "pixel blend mode");
        if (!pl.p_fb || !pl.p_crtc_id || !pl.p_crtc_x || !pl.p_crtc_y || !pl.p_crtc_w ||
            !pl.p_crtc_h || !pl.p_src_x || !pl.p_src_y || !pl.p_src_w || !pl.p_src_h) {
            continue;
        }
        candidates.push_back(pl);
    }
    drmModeFreePlaneResources(pr);
    std::sort(candidates.begin(), candidates.end(),
              [](const DrmPlane& a, const DrmPlane& b) { return a.plane_id < b.plane_id; });
    if (candidates.empty()) {
        return;
    }

    // The driver maps all four display-1/2 overlays to both CRTCs. Prefer the
    // planes whose zpos follows this display's primary plane; if the zpos
    // readback is inconclusive, fall back to the driver's creation order
    // (each display owns two adjacent overlay planes).
    std::vector<DrmPlane> by_zpos;
    for (const DrmPlane& pl : candidates) {
        if (pl.zpos > primary_zpos && pl.zpos <= primary_zpos + 2) {
            by_zpos.push_back(pl);
        }
    }
    if (by_zpos.size() == 2) {
        *out_planes = by_zpos;
    } else if (candidates.size() <= 2) {
        *out_planes = candidates;
    } else if (crtc_index >= 2) {
        out_planes->assign(candidates.end() - 2, candidates.end());
    } else {
        out_planes->assign(candidates.begin(), candidates.begin() + 2);
    }
    std::sort(out_planes->begin(), out_planes->end(),
              [](const DrmPlane& a, const DrmPlane& b) { return a.plane_id < b.plane_id; });
}

static int drm_output_init(DrmDevice* dev, uint32_t conn_id, bool is_primary,
                           std::shared_ptr<DrmOutput>* out_output) {
    drmModeConnector* conn = drmModeGetConnector(dev->fd, conn_id);
    if (!conn) {
        ALOGE("connector %u: drmModeGetConnector failed: %s", conn_id, strerror(errno));
        return -1;
    }
    if (conn->connection != DRM_MODE_CONNECTED || conn->count_modes <= 0) {
        ALOGW("connector %u not connected or has no modes", conn_id);
        drmModeFreeConnector(conn);
        return -1;
    }

    auto out = std::make_shared<DrmOutput>();
    out->dev = dev;
    out->conn_id = conn_id;
    out->connector_type = conn->connector_type;
    out->connector_type_id = conn->connector_type_id;
    out->name = connector_name(conn);
    out->is_primary = is_primary;
    out->hwc_display_id = is_primary ? 0 : 1;

    out->mode = conn->modes[0];
    for (int i = 0; i < conn->count_modes; i++) {
        if (conn->modes[i].type & DRM_MODE_TYPE_PREFERRED) {
            out->mode = conn->modes[i];
            break;
        }
    }
    out->width = out->mode.hdisplay;
    out->height = out->mode.vdisplay;
    out->refresh = out->mode.vrefresh;
    if (out->width == 0 || out->height == 0) {
        ALOGE("connector %u: invalid mode %ux%u", conn_id, out->width, out->height);
        drmModeFreeConnector(conn);
        return -1;
    }

    drmModeRes* res = drmModeGetResources(dev->fd);
    if (!res) {
        ALOGE("drmModeGetResources: %s", strerror(errno));
        drmModeFreeConnector(conn);
        return -1;
    }

    std::vector<uint32_t> used_crtcs;
    std::vector<uint32_t> used_planes;
    {
        std::lock_guard<std::mutex> lock(dev->outputs_mutex);
        for (const auto& pair : dev->output_refs) {
            used_crtcs.push_back(pair.second->crtc_id);
            used_planes.push_back(pair.second->plane_id);
            for (const DrmPlane& plane : pair.second->overlays) {
                used_planes.push_back(plane.plane_id);
            }
            if (pair.second->cursor.plane_id) {
                used_planes.push_back(pair.second->cursor.plane_id);
            }
        }
    }

    if (!find_crtc_for_connector(dev->fd, res, conn, used_crtcs, &out->crtc_id,
                                 &out->crtc_index)) {
        ALOGE("connector %u (%s): no free suitable CRTC", conn_id, out->name.c_str());
        drmModeFreeConnector(conn);
        drmModeFreeResources(res);
        return -1;
    }
    if (!find_plane_for_crtc(dev->fd, out->crtc_index, used_planes, &out->plane_id)) {
        ALOGE("connector %u (%s): no primary plane for crtc %u", conn_id, out->name.c_str(),
              out->crtc_id);
        drmModeFreeConnector(conn);
        drmModeFreeResources(res);
        return -1;
    }

    drmModePlane* primary_plane = drmModeGetPlane(dev->fd, out->plane_id);
    if (primary_plane) {
        out->primary_formats = read_plane_formats(dev->fd, primary_plane);
        drmModeFreePlane(primary_plane);
    } else {
        ALOGW("could not read formats for primary plane %u", out->plane_id);
    }

    out->p_fb = find_prop(dev->fd, out->plane_id, DRM_MODE_OBJECT_PLANE, "FB_ID");
    out->p_crtc_id = find_prop(dev->fd, out->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_ID");
    out->p_crtc_x = find_prop(dev->fd, out->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_X");
    out->p_crtc_y = find_prop(dev->fd, out->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_Y");
    out->p_crtc_w = find_prop(dev->fd, out->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_W");
    out->p_crtc_h = find_prop(dev->fd, out->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_H");
    out->p_src_x = find_prop(dev->fd, out->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_X");
    out->p_src_y = find_prop(dev->fd, out->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_Y");
    out->p_src_w = find_prop(dev->fd, out->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_W");
    out->p_src_h = find_prop(dev->fd, out->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_H");
    out->p_in_fence = find_prop(dev->fd, out->plane_id, DRM_MODE_OBJECT_PLANE, "IN_FENCE_FD");
    out->p_zpos = find_prop(dev->fd, out->plane_id, DRM_MODE_OBJECT_PLANE, "zpos");
    out->p_alpha = find_prop(dev->fd, out->plane_id, DRM_MODE_OBJECT_PLANE, "alpha");
    out->p_blend_mode =
            find_prop(dev->fd, out->plane_id, DRM_MODE_OBJECT_PLANE, "pixel blend mode");
    uint64_t primary_zpos = 0;
    if (out->p_zpos &&
        get_prop_value(dev->fd, out->plane_id, DRM_MODE_OBJECT_PLANE, "zpos", &primary_zpos)) {
        out->primary_zpos = (uint32_t)primary_zpos;
    }
    out->c_active = find_prop(dev->fd, out->crtc_id, DRM_MODE_OBJECT_CRTC, "ACTIVE");
    out->c_mode_id = find_prop(dev->fd, out->crtc_id, DRM_MODE_OBJECT_CRTC, "MODE_ID");
    out->c_out_fence = find_prop(dev->fd, out->crtc_id, DRM_MODE_OBJECT_CRTC, "OUT_FENCE_PTR");
    out->conn_crtc_id = find_prop(dev->fd, out->conn_id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID");
    out->conn_dpms = find_prop(dev->fd, out->conn_id, DRM_MODE_OBJECT_CONNECTOR, "DPMS");

    if (!out->p_fb || !out->p_crtc_id || !out->p_crtc_x || !out->p_crtc_y ||
        !out->p_crtc_w || !out->p_crtc_h || !out->p_src_x || !out->p_src_y ||
        !out->p_src_w || !out->p_src_h || !out->c_active || !out->c_mode_id ||
        !out->conn_crtc_id) {
        ALOGE("connector %u (%s): missing required KMS properties (fb=%u crtc_id=%u "
              "pos=%u,%u,%u,%u src=%u,%u,%u,%u active=%u mode=%u conn_crtc=%u)",
              conn_id, out->name.c_str(), out->p_fb, out->p_crtc_id, out->p_crtc_x,
              out->p_crtc_y, out->p_crtc_w, out->p_crtc_h, out->p_src_x, out->p_src_y,
              out->p_src_w, out->p_src_h, out->c_active, out->c_mode_id, out->conn_crtc_id);
        drmModeFreeConnector(conn);
        drmModeFreeResources(res);
        return -1;
    }

    if (drmModeCreatePropertyBlob(dev->fd, &out->mode, sizeof(out->mode),
                                  &out->blob_id) < 0) {
        ALOGE("connector %u (%s): drmModeCreatePropertyBlob failed: %s", conn_id,
              out->name.c_str(), strerror(errno));
        drmModeFreeConnector(conn);
        drmModeFreeResources(res);
        return -1;
    }

    find_overlay_planes(dev->fd, out->crtc_index, out->plane_id, out->primary_zpos,
                        used_planes, &out->overlays);
    find_cursor_plane(dev->fd, out->crtc_index, used_planes, &out->cursor);
    std::string overlay_desc;
    for (const DrmPlane& pl : out->overlays) {
        if (!overlay_desc.empty()) {
            overlay_desc += ",";
        }
        const bool fc = std::any_of(pl.formats.begin(), pl.formats.end(),
                                    [](const DrmFormatModifier& item) {
                                        return item.modifier == kFtgSuperTiledFc;
                                    });
        overlay_desc += std::to_string(pl.plane_id);
        overlay_desc += "(z" + std::to_string(pl.zpos) + ",formats=" +
                        std::to_string(pl.formats.size()) + ",fc=" + (fc ? "1" : "0") + ")";
    }

    ALOGI("DRM output %s: conn=%u crtc=%u(idx=%d) plane=%u(z%u) mode=%dx%d@%d blob=%u "
          "in_fence=%u out_fence=%u primary=%d primary_formats=%zu overlays=[%s] "
          "cursor=%u(z%u)",
          out->name.c_str(), out->conn_id, out->crtc_id, out->crtc_index, out->plane_id,
          out->primary_zpos, out->width, out->height, out->refresh, out->blob_id,
          out->p_in_fence, out->c_out_fence, out->is_primary ? 1 : 0,
          out->primary_formats.size(), overlay_desc.c_str(), out->cursor.plane_id,
          out->cursor.zpos);

    drmModeFreeConnector(conn);
    drmModeFreeResources(res);
    *out_output = out;
    return 0;
}

static bool mode_equals(const drmModeModeInfo& a, const drmModeModeInfo& b) {
    // Refresh rates are rounded by the EDID parser (59.94 -> 60 vs 59.9), so
    // compare with a 1Hz tolerance.
    const int refresh_diff = (int)a.vrefresh - (int)b.vrefresh;
    return a.hdisplay == b.hdisplay && a.vdisplay == b.vdisplay && refresh_diff >= -1 &&
            refresh_diff <= 1;
}

static drmModeModeInfo pick_preferred_mode(const drmModeConnector* conn) {
    drmModeModeInfo mode = conn->modes[0];
    for (int i = 0; i < conn->count_modes; i++) {
        if (conn->modes[i].type & DRM_MODE_TYPE_PREFERRED) {
            mode = conn->modes[i];
            break;
        }
    }
    return mode;
}

// Re-programs an existing output with a new mode in place, keeping the same
// DrmOutput, CRTC/plane assignment and HWC display id. The caller re-announces
// the display to SF with a duplicate hotplug(true), which re-reads the new
// attributes through the reconnect path, so the Android display id stays
// stable across e.g. glasses 2D<->3D SBS switches. The atomic modeset itself
// is performed by the next present() (modeset_done=false), the same mechanism
// used after a DRM master re-acquire.
static int drm_output_refresh_mode(DrmDevice* dev, const std::shared_ptr<DrmOutput>& out,
                                   const drmModeModeInfo& new_mode) {
    // Same lock order as present(): cursor_mutex, then flip_mutex.
    std::unique_lock<std::mutex> cursor_lock(out->cursor_mutex);
    std::unique_lock<std::mutex> lock(out->flip_mutex);
    if (out->flip_pending) {
        const bool done = out->flip_cv.wait_for(
                lock, std::chrono::milliseconds(100), [&] { return !out->flip_pending; });
        if (!done) {
            ALOGW("output %s: page flip still pending, skipping mode refresh", out->name.c_str());
            return -1;
        }
    }

    uint32_t new_blob = 0;
    if (drmModeCreatePropertyBlob(dev->fd, &new_mode, sizeof(new_mode), &new_blob) < 0) {
        ALOGE("output %s: drmModeCreatePropertyBlob for mode refresh failed: %s",
              out->name.c_str(), strerror(errno));
        return -1;
    }
    if (out->blob_id) {
        drmModeDestroyPropertyBlob(dev->fd, out->blob_id);
    }
    out->blob_id = new_blob;
    out->mode = new_mode;
    out->width = new_mode.hdisplay;
    out->height = new_mode.vdisplay;
    out->refresh = new_mode.vrefresh;
    // Applied by the next present() together with SF's new-size client target.
    out->modeset_done = false;
    return 0;
}

static void register_output(DrmDevice* dev, const std::shared_ptr<DrmOutput>& out) {
    std::lock_guard<std::mutex> lock(dev->outputs_mutex);
    dev->crtc_outputs[out->crtc_id] = out;
    dev->conn_outputs[out->conn_id] = out;
    dev->output_refs[out.get()] = out;
    if (out->is_primary) {
        dev->primary = out;
    } else {
        dev->external = out;
    }
}

static void unregister_output(DrmDevice* dev, const std::shared_ptr<DrmOutput>& out) {
    std::lock_guard<std::mutex> lock(dev->outputs_mutex);
    auto cit = dev->crtc_outputs.find(out->crtc_id);
    if (cit != dev->crtc_outputs.end() && cit->second.get() == out.get()) {
        dev->crtc_outputs.erase(cit);
    }
    auto nit = dev->conn_outputs.find(out->conn_id);
    if (nit != dev->conn_outputs.end() && nit->second.get() == out.get()) {
        dev->conn_outputs.erase(nit);
    }
    dev->output_refs.erase(out.get());
    if (dev->primary.get() == out.get()) {
        dev->primary.reset();
    }
    if (dev->external.get() == out.get()) {
        dev->external.reset();
    }
}

static void destroy_output(DrmDevice* dev, const std::shared_ptr<DrmOutput>& out) {
    if (!dev || !out) {
        return;
    }
    ALOGI("destroying DRM output %s (display %llu, crtc %u, conn %u)", out->name.c_str(),
          (unsigned long long)out->hwc_display_id, out->crtc_id, out->conn_id);

    // Wait for any in-flight page flip. The event thread may already be stopped
    // during shutdown, so this must not block forever.
    {
        std::unique_lock<std::mutex> lock(out->flip_mutex);
        if (out->flip_pending) {
            const bool done = out->flip_cv.wait_for(
                    lock, std::chrono::milliseconds(100),
                    [&] { return !out->flip_pending; });
            if (!done) {
                ALOGW("output %s: page flip still pending during teardown", out->name.c_str());
            }
            out->flip_pending = false;
        }
    }

    // Stop dispatching page-flip events for this CRTC before disabling it.
    unregister_output(dev, out);

    // Synchronously disable plane/CRTC/connector. No PAGE_FLIP_EVENT flag, so
    // this commit does not enqueue a callback for the removed output.
    drmModeAtomicReq* req = drmModeAtomicAlloc();
    if (req) {
        for (DrmPlane& plane : out->overlays) {
            if (plane.p_crtc_id) {
                drmModeAtomicAddProperty(req, plane.plane_id, plane.p_crtc_id, 0);
            }
            if (plane.p_fb) {
                drmModeAtomicAddProperty(req, plane.plane_id, plane.p_fb, 0);
            }
        }
        if (out->cursor.plane_id) {
            drmModeAtomicAddProperty(req, out->cursor.plane_id, out->cursor.p_crtc_id, 0);
            drmModeAtomicAddProperty(req, out->cursor.plane_id, out->cursor.p_fb, 0);
        }
        if (out->p_crtc_id) {
            drmModeAtomicAddProperty(req, out->plane_id, out->p_crtc_id, 0);
        }
        if (out->p_fb) {
            drmModeAtomicAddProperty(req, out->plane_id, out->p_fb, 0);
        }
        if (out->c_active) {
            drmModeAtomicAddProperty(req, out->crtc_id, out->c_active, 0);
        }
        if (out->conn_crtc_id) {
            drmModeAtomicAddProperty(req, out->conn_id, out->conn_crtc_id, 0);
        }
        int ret = drmModeAtomicCommit(dev->fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr);
        if (ret != 0) {
            ALOGW("output %s: disable commit failed: %s", out->name.c_str(), strerror(errno));
        } else {
            for (DrmPlane& plane : out->overlays) {
                plane.active = false;
            }
            out->cursor.active = false;
            out->cursor_layer_id = 0;
        }
        drmModeAtomicFree(req);
    }

    {
        std::lock_guard<std::mutex> lock(out->fb_mutex);
        for (auto& pair : out->fbs) {
            if (pair.second.fb_id) {
                drmModeRmFB(dev->fd, pair.second.fb_id);
            }
        }
        out->fbs.clear();
    }
    {
        std::lock_guard<std::mutex> lock(out->cursor_mutex);
        destroy_cursor_buffer(out.get());
        out->cursor_layer_id = 0;
    }
    if (out->blob_id) {
        drmModeDestroyPropertyBlob(dev->fd, out->blob_id);
        out->blob_id = 0;
    }
    {
        std::lock_guard<std::mutex> lock(out->flip_mutex);
        if (out->present_fence_fd >= 0) {
            close(out->present_fence_fd);
            out->present_fence_fd = -1;
        }
        if (out->release_fence_fd >= 0) {
            close(out->release_fence_fd);
            out->release_fence_fd = -1;
        }
        out->presented_device_layers.clear();
    }
}

static int drm_device_init(DrmDevice* dev) {
    if (try_open_drm_device(dev) != 0) {
        return -1;
    }
    if (!drmIsMaster(dev->fd)) {
        std::lock_guard<std::mutex> lock(dev->master_mutex);
        int ret = drmSetMaster(dev->fd);
        ALOGI("drmSetMaster -> %d (%s), isMaster=%d", ret, ret ? strerror(errno) : "ok",
              drmIsMaster(dev->fd));
        if (ret != 0) {
            ALOGE("warning: not DRM master; atomic commits will fail until the current "
                  "master (sway/X) releases the display");
        }
    }

    drmModeRes* res = drmModeGetResources(dev->fd);
    if (!res) {
        ALOGE("drmModeGetResources: %s", strerror(errno));
        return -1;
    }

    char want_conn[PROPERTY_VALUE_MAX] = {0};
    property_get("vendor.sys.drm_connector", want_conn, "");

    uint32_t chosen = 0;
    uint32_t fallback = 0;
    for (int i = 0; i < res->count_connectors; i++) {
        drmModeConnector* c = drmModeGetConnector(dev->fd, res->connectors[i]);
        if (!c) {
            continue;
        }
        if (c->connection != DRM_MODE_CONNECTED || c->count_modes <= 0) {
            drmModeFreeConnector(c);
            continue;
        }
        const std::string name = connector_name(c);
        if (want_conn[0] && name == want_conn) {
            chosen = c->connector_id;
            drmModeFreeConnector(c);
            break;
        }
        if (!fallback) {
            fallback = c->connector_id;
        }
        if (!chosen && connector_is_internal(c->connector_type)) {
            chosen = c->connector_id;
        }
        drmModeFreeConnector(c);
    }
    drmModeFreeResources(res);
    if (!chosen) {
        chosen = fallback;
    }
    if (!chosen) {
        ALOGE("no connected connector with modes found");
        return -1;
    }

    std::shared_ptr<DrmOutput> primary;
    if (drm_output_init(dev, chosen, true, &primary) != 0) {
        return -1;
    }
    primary->hwc_display_id = 0;
    register_output(dev, primary);
    property_set("vendor.sys.display_width", std::to_string(primary->width).c_str());
    property_set("vendor.sys.display_height", std::to_string(primary->height).c_str());
    ALOGI("primary output %s: mode %dx%d@%d", primary->name.c_str(), primary->width,
          primary->height, primary->refresh);
    return 0;
}

// A non-master DRM fd cannot call drmSetMaster() without CAP_SYS_ADMIN, and
// the Waydroid container does not have that capability. However, on this
// driver a fresh open() of the primary node becomes master automatically as
// soon as no other client holds DRM master (e.g. after fde-welcome drops it).
// Probe with a fresh fd and adopt it, rebuilding all per-file DRM state.
static bool try_reopen_for_master(DrmDevice* dev) {
    if (!dev || dev->fd < 0 || dev->path.empty()) {
        return false;
    }
    const int64_t now = steady_now_ms();
    if (now < dev->next_master_probe_ms) {
        return false;
    }
    dev->next_master_probe_ms = now + 50;

    int nfd = open(dev->path.c_str(), O_RDWR | O_CLOEXEC);
    if (nfd < 0) {
        return false;
    }
    if (drmSetClientCap(nfd, DRM_CLIENT_CAP_ATOMIC, 1) < 0 ||
        drmSetClientCap(nfd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) < 0 ||
        !drmIsMaster(nfd)) {
        close(nfd);
        return false;
    }

    const int old_fd = dev->fd;
    {
        std::lock_guard<std::mutex> lock(dev->outputs_mutex);
        for (auto& pair : dev->output_refs) {
            DrmOutput* out = pair.second.get();
            {
                std::lock_guard<std::mutex> fl(out->flip_mutex);
                if (out->present_fence_fd >= 0) {
                    close(out->present_fence_fd);
                    out->present_fence_fd = -1;
                }
                if (out->release_fence_fd >= 0) {
                    close(out->release_fence_fd);
                    out->release_fence_fd = -1;
                }
                out->presented_device_layers.clear();
                out->flip_pending = false;
            }
            {
                std::lock_guard<std::mutex> fl(out->fb_mutex);
                for (auto& fb : out->fbs) {
                    if (fb.second.fb_id) {
                        drmModeRmFB(old_fd, fb.second.fb_id);
                    }
                }
                out->fbs.clear();
                out->current_fb_id = 0;
            }
            // present() holds cursor_mutex while reopening the DRM fd.
            destroy_cursor_buffer(out);
            out->cursor.active = false;
            out->cursor_layer_id = 0;
            if (out->blob_id) {
                drmModeDestroyPropertyBlob(old_fd, out->blob_id);
                out->blob_id = 0;
            }
            if (drmModeCreatePropertyBlob(nfd, &out->mode, sizeof(out->mode),
                                          &out->blob_id) != 0) {
                ALOGW("reopen master: %s recreate mode blob failed: %s",
                      out->name.c_str(), strerror(errno));
                out->blob_id = 0;
            }
            out->modeset_done = false;
            out->logged_commit_fail = false;
            out->logged_flip_timeout = false;
            out->logged_master_retry = false;
        }
    }
    dev->fd = nfd;
    close(old_fd);
    ALOGW("adopted fresh DRM master fd %d on %s", nfd, dev->path.c_str());
    return true;
}

class DrmBackend : public Hwc2Backend {
  public:
    explicit DrmBackend(DrmDevice* device) : mDev(device) {}
    ~DrmBackend() override { cleanup(); }

    void shutdown() override {
        if (!mDev) {
            return;
        }
        mDev->hotplug_exit.store(true);
        mDev->exit.store(true);
        if (mDev->hotplug_thread_started) {
            pthread_join(mDev->hotplug_thread, nullptr);
            mDev->hotplug_thread_started = false;
        }
        if (mDev->event_thread_started) {
            pthread_join(mDev->event_thread, nullptr);
            mDev->event_thread_started = false;
        }
    }

    void startHotplug() {
        if (!mDev || mDev->hotplug_thread_started || mDev->fd < 0) {
            return;
        }
        if (pthread_create(&mDev->hotplug_thread, nullptr, hotplugThreadEntry, this) == 0) {
            mDev->hotplug_thread_started = true;
            ALOGI("DRM hotplug monitor started");
        } else {
            ALOGE("failed to start DRM hotplug thread: %s", strerror(errno));
        }
    }

    void createExternalDisplays(Hwc2Device& device) override {
        if (!mDev) {
            return;
        }
        mDev->hwc_device = &device;
        try_attach_external();
    }

    void destroyExternalDisplay(void* backendData) override {
        if (!mDev || !backendData) {
            return;
        }
        auto* raw = static_cast<DrmOutput*>(backendData);
        std::shared_ptr<DrmOutput> out;
        {
            std::lock_guard<std::mutex> lock(mDev->outputs_mutex);
            auto it = mDev->output_refs.find(raw);
            if (it != mDev->output_refs.end()) {
                out = it->second;
            }
        }
        if (!out) {
            return;
        }
        record_external_close();
        destroy_output(mDev, out);
    }

    std::vector<hwc2_config_t> getConfigs(Hwc2Display& display) override {
        if (!output_for(display)) {
            return {};
        }
        return {0};
    }

    Error getActiveConfig(Hwc2Display& display, hwc2_config_t* outConfig) override {
        if (!output_for(display)) {
            return Error::BadDisplay;
        }
        if (!outConfig) {
            return Error::BadParameter;
        }
        *outConfig = 0;
        return Error::None;
    }

    Error setActiveConfig(Hwc2Display& display, hwc2_config_t config) override {
        if (!output_for(display)) {
            return Error::BadDisplay;
        }
        if (config != 0) {
            ALOGW("setActiveConfig(%u) ignored: single native mode only", (unsigned)config);
            return Error::BadConfig;
        }
        return Error::None;
    }

    Error getAttribute(Hwc2Display& display, hwc2_config_t config, Attribute attribute,
                       int32_t* outValue) override {
        DrmOutput* out = output_for(display);
        if (!out) {
            return Error::BadDisplay;
        }
        if (config != 0 || !outValue) {
            return Error::BadConfig;
        }
        switch (attribute) {
            case Attribute::Width:
                *outValue = (int32_t)out->width;
                if (out->is_primary) {
                    property_set("vendor.sys.display_width", std::to_string(*outValue).c_str());
                }
                return Error::None;
            case Attribute::Height:
                *outValue = (int32_t)out->height;
                if (out->is_primary) {
                    property_set("vendor.sys.display_height", std::to_string(*outValue).c_str());
                }
                return Error::None;
            case Attribute::VsyncPeriod:
                *outValue = out->refresh > 0
                                    ? (int32_t)(1000000000LL / out->refresh)
                                    : (int32_t)16666667;
                return Error::None;
            case Attribute::DpiX:
            case Attribute::DpiY: {
                // Follow the OpenFDE width -> density policy (1920 -> 160dpi,
                // 2560 -> 256dpi), matching the x11 backend. The build-time
                // ro.sf.lcd_density is only a fallback when the policy is disabled.
                int density = screen_config_density_for_width((int)out->width);
                if (!screen_config_density_by_width_enabled()) {
                    density = property_get_int32("ro.sf.lcd_density", 256);
                }
                *outValue = density * 1000;
                return Error::None;
            }
            case Attribute::ConfigGroup:
                // A single native mode per output; all modes share group 0.
                *outValue = 0;
                return Error::None;
            default:
                ALOGW("unsupported display attribute %d on %s", (int32_t)attribute,
                      out->name.c_str());
                return Error::BadParameter;
        }
    }

    Error validate(Hwc2Display& display) override {
        DrmOutput* out = output_for(display);
        if (!out) {
            return Error::BadDisplay;
        }
        auto layers = display.getLayersByZ();
        const bool hw_enabled = hw_composition_enabled();
        if (!hw_enabled) {
            out->device_failed = false;
        }
        const bool hw_ok = hw_enabled && !out->device_failed && !out->overlays.empty() &&
                           !display.colorTransformForced();
        char only_name[PROPERTY_VALUE_MAX] = {0};
        if (hw_ok) {
            property_get("vendor.sys.drm_hwc_only_name", only_name, "");
        }
        const size_t plane_count = 1 + out->overlays.size();
        Hwc2Layer* hwc_cursor = nullptr;
        if (hw_ok) {
            for (auto* layer : layers) {
                if (layer->compositionType() == Composition::Cursor && layer->hasVisibleRegion() &&
                    layer_can_device_cursor(out, layer) &&
                    (!hwc_cursor || layer->z() > hwc_cursor->z())) {
                    hwc_cursor = layer;
                }
            }
        }
        if (hwc_cursor) {
            for (auto* layer : layers) {
                if (layer->hasVisibleRegion() && layer->z() > hwc_cursor->z()) {
                    hwc_cursor = nullptr;
                    break;
                }
            }
        }

        std::vector<Hwc2Layer*> visible;
        for (auto* layer : layers) {
            const bool vis = layer->hasVisibleRegion();
            const bool eligible0 = layer_can_device_plane(out, layer, 0);
            const bool eligible1 = layer_can_device_plane(out, layer, 1);
            if (vis && layer != hwc_cursor) {
                visible.push_back(layer);
            }
            const hwc_rect_t frame = layer->displayFrame();
            const hwc_frect_t crop = layer->sourceCrop();
            const auto& vr = layer->visibleRegion();
            int vx1 = 0, vy1 = 0, vx2 = 0, vy2 = 0;
            if (!vr.empty()) {
                vx1 = vx2 = vr[0].left;
                vy1 = vy2 = vr[0].top;
                for (const hwc_rect_t& r : vr) {
                    vx1 = std::min(vx1, r.left);
                    vy1 = std::min(vy1, r.top);
                    vx2 = std::max(vx2, r.right);
                    vy2 = std::max(vy2, r.bottom);
                }
            }
            char buf[384];
            LayerBufferInfo bi;
            const bool has_buf = layer->buffer() != nullptr &&
                                 get_layer_buffer_info(layer->buffer(), layer->getHandleExt(), &bi);
            snprintf(buf, sizeof(buf),
                     "z=%u t=%s vr=%zu:%d,%d,%d,%d fs=%dx%d c=%.1f,%.1f,%.1f,%.1f "
                     "buf=%s(%ux%u s%u f%u) e0=%d e1=%d id=%llu",
                     layer->z(), composition_name(layer->compositionType()), vr.size(), vx1, vy1,
                     vx2, vy2, frame.right - frame.left, frame.bottom - frame.top, crop.left,
                     crop.top, crop.right, crop.bottom, has_buf ? "y" : "n",
                     has_buf ? bi.width : 0, has_buf ? bi.height : 0,
                     has_buf ? bi.stride : 0, has_buf ? bi.hal_format : 0,
                     eligible0 ? 1 : 0, eligible1 ? 1 : 0,
                     (unsigned long long)layer->getId());
            auto it = out->layer_diag.find(layer->getId());
            if (it == out->layer_diag.end() || it->second != buf) {
                out->layer_diag[layer->getId()] = buf;
                ALOGW("%s layer %s", out->name.c_str(), buf);
            }
        }

        // Pick the best valid plane assignment. Visible layers are split into
        // an optional DEVICE prefix, one contiguous CLIENT block (rendered
        // into the client target), and an optional DEVICE suffix. The client
        // target occupies one plane, so at most plane_count-1 visible layers
        // can be DEVICE when any client layer exists.
        std::map<Hwc2Layer*, bool> preflight_results;
        auto preflight_layer = [&](Hwc2Layer* layer) {
            auto it = preflight_results.find(layer);
            if (it != preflight_results.end()) {
                return it->second;
            }
            const bool ok = preflight_layer_fb(out, layer);
            preflight_results.emplace(layer, ok);
            return ok;
        };

        std::vector<Hwc2Layer*> device_layers;
        if (hw_ok && !visible.empty()) {
            const size_t n = visible.size();
            const bool has_hidden = layers.size() > visible.size() + (hwc_cursor ? 1 : 0);
            const size_t max_devices = hw_max_device_layers(plane_count);
            bool best_found = false;
            uint64_t best_score = 0;
            size_t best_count = 0;
            std::vector<Hwc2Layer*> best_device;
            // Client block [ci..cj); ci == n is the all-visible-DEVICE case.
            for (size_t ci = 0; ci <= n; ++ci) {
                for (size_t cj = ci; cj <= n; ++cj) {
                    const bool empty_block = (ci == n);
                    if (empty_block && cj != n) {
                        continue;
                    }
                    const bool need_client = (cj > ci) || has_hidden;
                    const size_t elem_count =
                            (empty_block ? n : (ci + (n - cj))) + (need_client ? 1 : 0);
                    if (elem_count > plane_count) {
                        continue;
                    }
                    std::vector<Hwc2Layer*> cand;
                    bool ok = true;
                    for (size_t k = 0; k < n; ++k) {
                        if (!empty_block && k >= ci && k < cj) {
                            continue;
                        }
                        size_t plane_index;
                        if (k < ci || empty_block) {
                            plane_index = k;
                        } else {
                            plane_index = ci + (need_client ? 1 : 0) + (k - cj);
                        }
                        if (plane_index >= plane_count ||
                            !layer_name_allowed(visible[k], only_name) ||
                            !layer_can_device_plane(out, visible[k], plane_index) ||
                            !preflight_layer(visible[k])) {
                            ok = false;
                            break;
                        }
                        cand.push_back(visible[k]);
                    }
                    if (!ok || cand.size() > plane_count || cand.size() > max_devices) {
                        continue;
                    }
                    uint64_t area = 0;
                    for (auto* layer : cand) {
                        const hwc_rect_t f = layer->displayFrame();
                        const int64_t w = (int64_t)f.right - f.left;
                        const int64_t h = (int64_t)f.bottom - f.top;
                        if (w > 0 && h > 0) {
                            area += (uint64_t)(w * h);
                        }
                    }
                    const bool better = !best_found || area > best_score ||
                                        (area == best_score && cand.size() > best_count);
                    if (better) {
                        best_found = true;
                        best_score = area;
                        best_count = cand.size();
                        best_device = std::move(cand);
                    }
                }
            }
            if (best_found) {
                device_layers = std::move(best_device);
            }
        }

        std::string summary = "device[";
        for (auto* layer : device_layers) {
            summary += "#" + std::to_string(layer->getId()) + "@" + std::to_string(layer->z());
            summary += ";";
        }
        summary += "]";
        if (hwc_cursor) {
            summary += ";cursor=#" + std::to_string(hwc_cursor->getId()) + "@" +
                       std::to_string(hwc_cursor->z());
        }
        for (auto* layer : layers) {
            if (layer == hwc_cursor) {
                display.requestCompositionChange(*layer, Composition::Cursor);
                continue;
            }
            const bool use_device =
                    std::find(device_layers.begin(), device_layers.end(), layer) !=
                    device_layers.end();
            display.requestCompositionChange(*layer,
                                             use_device ? Composition::Device : Composition::Client);
        }
        if (summary != out->last_validate_summary) {
            out->last_validate_summary = summary;
            ALOGW("%s validate: %s", out->name.c_str(), summary.c_str());
        }
        return Error::None;
    }

    Error present(Hwc2Display& display) override {
        DrmOutput* out = output_for(display);
        if (!out || !mDev) {
            return Error::BadDisplay;
        }
        DrmDevice* dev = mDev;
        std::unique_lock<std::mutex> cursor_lock(out->cursor_mutex);

        auto layers = display.getLayersByZ();
        std::vector<Hwc2Layer*> device_layers;
        Hwc2Layer* cursor_layer = nullptr;
        bool has_client = false;
        uint32_t client_z = 0;
        bool client_z_set = false;
        for (auto* layer : layers) {
            if (layer->compositionType() == Composition::Cursor) {
                if (layer->buffer() && layer->hasVisibleRegion() &&
                    (!cursor_layer || layer->z() > cursor_layer->z())) {
                    cursor_layer = layer;
                }
                continue;
            }
            if (layer->compositionType() == Composition::Device && layer->buffer() != nullptr) {
                device_layers.push_back(layer);
            } else {
                has_client = true;
                if (layer->hasVisibleRegion()) {
                    if (!client_z_set || layer->z() < client_z) {
                        client_z = layer->z();
                        client_z_set = true;
                    }
                }
            }
        }

        buffer_handle_t target = display.clientTarget();
        int target_fence = display.takeClientTargetAcquireFence();
        if (has_client && !target) {
            if (target_fence >= 0) {
                close(target_fence);
            }
            for (auto* layer : device_layers) {
                int fence = layer->takeAcquireFence();
                if (fence >= 0) {
                    close(fence);
                }
            }
            if (!out->logged_no_target) {
                out->logged_no_target = true;
                ALOGW("present without client target on %s", out->name.c_str());
            }
            return Error::None;
        }
        if (!has_client && target_fence >= 0) {
            close(target_fence);
            target_fence = -1;
        }

        struct Element {
            uint32_t z;
            bool is_target;
            Hwc2Layer* layer;
        };
        std::vector<Element> elements;
        elements.reserve(device_layers.size() + (has_client ? 1 : 0));
        for (auto* layer : device_layers) {
            elements.push_back({layer->z(), false, layer});
        }
        if (has_client) {
            elements.push_back({client_z_set ? client_z : UINT32_MAX, true, nullptr});
        }
        std::sort(elements.begin(), elements.end(), [](const Element& a, const Element& b) {
            if (a.z != b.z) {
                return a.z < b.z;
            }
            return a.is_target && !b.is_target;
        });
        const size_t plane_count = 1 + out->overlays.size();
        if (elements.empty() && !cursor_layer && !out->cursor.active) {
            if (target_fence >= 0) {
                close(target_fence);
            }
            return Error::None;
        }
        if (elements.size() > plane_count) {
            ALOGE("%s: %zu plane elements for %zu planes, dropping frame", out->name.c_str(),
                  elements.size(), plane_count);
            if (target_fence >= 0) {
                close(target_fence);
            }
            for (auto* layer : device_layers) {
                int fence = layer->takeAcquireFence();
                if (fence >= 0) {
                    close(fence);
                }
            }
            return Error::NoResources;
        }

        std::vector<Hwc2Layer*> device_presented;
        std::vector<int> layer_fences;
        layer_fences.reserve(device_layers.size());
        for (auto* layer : device_layers) {
            device_presented.push_back(layer);
            layer_fences.push_back(layer->takeAcquireFence());
        }
        if (cursor_layer) {
            device_presented.push_back(cursor_layer);
            layer_fences.push_back(cursor_layer->takeAcquireFence());
        }
        auto drop_fences = [&]() {
            if (target_fence >= 0) {
                close(target_fence);
                target_fence = -1;
            }
            for (int& fence : layer_fences) {
                if (fence >= 0) {
                    close(fence);
                    fence = -1;
                }
            }
        };

        if (!out->powered_on) {
            drop_fences();
            return Error::None;
        }
        {
            std::lock_guard<std::mutex> lock(dev->master_mutex);
            if (!drmIsMaster(dev->fd)) {
                int mr = drmSetMaster(dev->fd);
                if (mr != 0) {
                    if (!try_reopen_for_master(dev)) {
                        if (!out->logged_master_retry) {
                            out->logged_master_retry = true;
                            ALOGW("output %s: not DRM master yet (%s), retrying on next frame",
                                  out->name.c_str(), strerror(errno));
                        }
                        drop_fences();
                        return Error::NoResources;
                    }
                } else {
                    ALOGI("acquired DRM master on retry");
                    std::lock_guard<std::mutex> olock(dev->outputs_mutex);
                    for (const auto& pair : dev->output_refs) {
                        pair.second->modeset_done = false;
                    }
                }
            }
        }
        if (target_fence >= 0) {
            int err = sync_wait(target_fence, 1000);
            if (err < 0) {
                ALOGW("client target acquire fence wait on %s: %s", out->name.c_str(),
                      strerror(errno));
            }
            close(target_fence);
            target_fence = -1;
        }
        for (int& fence : layer_fences) {
            if (fence >= 0) {
                int err = sync_wait(fence, 1000);
                if (err < 0) {
                    ALOGW("layer acquire fence wait on %s: %s", out->name.c_str(),
                          strerror(errno));
                }
                close(fence);
                fence = -1;
            }
        }

        {
            std::unique_lock<std::mutex> lock(out->flip_mutex);
            if (out->flip_pending) {
                const bool done = out->flip_cv.wait_for(
                        lock, std::chrono::milliseconds(500),
                        [&] { return !out->flip_pending || dev->exit.load(); });
                if (!done) {
                    if (!out->logged_flip_timeout) {
                        out->logged_flip_timeout = true;
                        ALOGW("output %s: previous page flip still pending after 500ms",
                              out->name.c_str());
                    }
                    return Error::NoResources;
                }
            }
        }

        uint32_t cursor_fb_id = 0;
        uint32_t cursor_size = 0;
        uint32_t cursor_index = 0;
        if (cursor_layer && prepare_cursor_buffer(out, cursor_layer, &cursor_fb_id,
                                                 &cursor_size, &cursor_index) != 0) {
            out->device_failed = true;
            ALOGE("could not prepare hardware cursor on %s; falling back to CLIENT", out->name.c_str());
            return Error::NoResources;
        }

        std::vector<uint32_t> element_fbs;
        element_fbs.reserve(elements.size());
        // Real dimensions of the client-target buffer; normally equal to the
        // output size, but during the transition frames after an in-place mode
        // refresh SF still presents the old-size target.
        uint32_t target_fb_w = 0;
        uint32_t target_fb_h = 0;
        for (const Element& el : elements) {
            uint32_t fb_id = 0;
            if (el.is_target) {
                if (get_or_create_fb(out, target, display.clientTargetExt(), &fb_id, &target_fb_w,
                                     &target_fb_h) != 0) {
                    return Error::NoResources;
                }
            } else if (get_or_create_fb(out, el.layer->buffer(), el.layer->getHandleExt(),
                                        &fb_id) != 0) {
                return Error::NoResources;
            }
            element_fbs.push_back(fb_id);
        }

        struct PlaneProps {
            uint32_t plane_id;
            uint32_t p_fb;
            uint32_t p_crtc_id;
            uint32_t p_crtc_x;
            uint32_t p_crtc_y;
            uint32_t p_crtc_w;
            uint32_t p_crtc_h;
            uint32_t p_src_x;
            uint32_t p_src_y;
            uint32_t p_src_w;
            uint32_t p_src_h;
            uint32_t p_alpha;
            uint32_t p_blend_mode;
        };
        std::vector<PlaneProps> planes;
        planes.push_back({out->plane_id, out->p_fb, out->p_crtc_id, out->p_crtc_x,
                          out->p_crtc_y, out->p_crtc_w, out->p_crtc_h, out->p_src_x,
                          out->p_src_y, out->p_src_w, out->p_src_h, out->p_alpha,
                          out->p_blend_mode});
        for (const DrmPlane& pl : out->overlays) {
            planes.push_back({pl.plane_id, pl.p_fb, pl.p_crtc_id, pl.p_crtc_x, pl.p_crtc_y,
                              pl.p_crtc_w, pl.p_crtc_h, pl.p_src_x, pl.p_src_y, pl.p_src_w,
                              pl.p_src_h, pl.p_alpha, pl.p_blend_mode});
        }
        std::vector<bool> next_active;
        next_active.reserve(out->overlays.size());
        for (const DrmPlane& plane : out->overlays) {
            next_active.push_back(plane.active);
        }

        drmModeAtomicReq* req = drmModeAtomicAlloc();
        if (!req) {
            return Error::NoResources;
        }
        if (!out->modeset_done) {
            drmModeAtomicAddProperty(req, out->conn_id, out->conn_crtc_id, out->crtc_id);
            drmModeAtomicAddProperty(req, out->crtc_id, out->c_active, 1);
            drmModeAtomicAddProperty(req, out->crtc_id, out->c_mode_id, out->blob_id);
        }
        for (size_t i = 0; i < planes.size(); ++i) {
            const PlaneProps& pp = planes[i];
            if (i < elements.size()) {
                const Element& el = elements[i];
                uint64_t px = 0;
                uint64_t py = 0;
                uint64_t pw = 0;
                uint64_t ph = 0;
                uint64_t sx = 0;
                uint64_t sy = 0;
                uint64_t sw = 0;
                uint64_t sh = 0;
                uint64_t alpha_value = 0;
                uint64_t blend_value = 0;
                if (el.is_target) {
                    pw = out->width;
                    ph = out->height;
                    // SRC must match the actual client-target buffer. It equals
                    // the display size in steady state; during the transition
                    // frames after an in-place mode refresh SF still presents
                    // the old-size target, which is scaled to the new mode
                    // instead of failing the atomic commit.
                    const uint64_t src_w = target_fb_w ? target_fb_w : out->width;
                    const uint64_t src_h = target_fb_h ? target_fb_h : out->height;
                    sw = src_w << 16;
                    sh = src_h << 16;
                    // Client target is premultiplied RGBA; blend it so it can
                    // sit above DEVICE layers.
                    alpha_value = 0xFFFF;
                    blend_value = 0;  // DRM_MODE_BLEND_PREMULTI
                } else {
                    const hwc_rect_t frame = el.layer->displayFrame();
                    const hwc_frect_t crop = el.layer->sourceCrop();
                    px = (uint64_t)frame.left;
                    py = (uint64_t)frame.top;
                    pw = (uint64_t)(frame.right - frame.left);
                    ph = (uint64_t)(frame.bottom - frame.top);
                    const double cl = crop.left < 0.0f ? 0.0 : (double)crop.left;
                    const double ct = crop.top < 0.0f ? 0.0 : (double)crop.top;
                    const double cr = (double)crop.right;
                    const double cb = (double)crop.bottom;
                    sx = (uint64_t)llround(cl * 65536.0);
                    sy = (uint64_t)llround(ct * 65536.0);
                    sw = (uint64_t)llround((cr - cl) * 65536.0);
                    sh = (uint64_t)llround((cb - ct) * 65536.0);
                    float alpha = el.layer->planeAlpha();
                    if (alpha < 0.0f) {
                        alpha = 0.0f;
                    }
                    if (alpha > 1.0f) {
                        alpha = 1.0f;
                    }
                    // ftd330 currently forwards the low 8 bits of DRM alpha to
                    // the hardware blend register. Keep the driver's 8-bit
                    // convention until its update_std_blend() converts the
                    // standard 16-bit property with (alpha >> 8) instead.
                    alpha_value = (uint64_t)(alpha * 255.0f + 0.5f);
                    blend_value = layer_blend_mode_drm(el.layer->blendMode());
                }
                drmModeAtomicAddProperty(req, pp.plane_id, pp.p_crtc_id, out->crtc_id);
                drmModeAtomicAddProperty(req, pp.plane_id, pp.p_crtc_x, px);
                drmModeAtomicAddProperty(req, pp.plane_id, pp.p_crtc_y, py);
                drmModeAtomicAddProperty(req, pp.plane_id, pp.p_crtc_w, pw);
                drmModeAtomicAddProperty(req, pp.plane_id, pp.p_crtc_h, ph);
                drmModeAtomicAddProperty(req, pp.plane_id, pp.p_src_x, sx);
                drmModeAtomicAddProperty(req, pp.plane_id, pp.p_src_y, sy);
                drmModeAtomicAddProperty(req, pp.plane_id, pp.p_src_w, sw);
                drmModeAtomicAddProperty(req, pp.plane_id, pp.p_src_h, sh);
                drmModeAtomicAddProperty(req, pp.plane_id, pp.p_fb, element_fbs[i]);
                if (pp.p_alpha) {
                    drmModeAtomicAddProperty(req, pp.plane_id, pp.p_alpha, alpha_value);
                }
                if (pp.p_blend_mode) {
                    drmModeAtomicAddProperty(req, pp.plane_id, pp.p_blend_mode, blend_value);
                }
                if (i > 0) {
                    next_active[i - 1] = true;
                }
            } else if (i > 0 && out->overlays[i - 1].active) {
                drmModeAtomicAddProperty(req, pp.plane_id, pp.p_crtc_id, 0);
                drmModeAtomicAddProperty(req, pp.plane_id, pp.p_fb, 0);
                next_active[i - 1] = false;
            }
        }

        bool next_cursor_active = false;
        if (cursor_layer) {
            const hwc_rect_t frame = cursor_layer->displayFrame();
            const int32_t x = cursor_layer->hasCursorPosition() ? cursor_layer->cursorX() : frame.left;
            const int32_t y = cursor_layer->hasCursorPosition() ? cursor_layer->cursorY() : frame.top;
            drmModeAtomicAddProperty(req, out->cursor.plane_id, out->cursor.p_crtc_id,
                                     out->crtc_id);
            drmModeAtomicAddProperty(req, out->cursor.plane_id, out->cursor.p_crtc_x,
                                     (uint64_t)(int64_t)x);
            drmModeAtomicAddProperty(req, out->cursor.plane_id, out->cursor.p_crtc_y,
                                     (uint64_t)(int64_t)y);
            drmModeAtomicAddProperty(req, out->cursor.plane_id, out->cursor.p_crtc_w,
                                     cursor_size);
            drmModeAtomicAddProperty(req, out->cursor.plane_id, out->cursor.p_crtc_h,
                                     cursor_size);
            drmModeAtomicAddProperty(req, out->cursor.plane_id, out->cursor.p_src_x, 0);
            drmModeAtomicAddProperty(req, out->cursor.plane_id, out->cursor.p_src_y, 0);
            drmModeAtomicAddProperty(req, out->cursor.plane_id, out->cursor.p_src_w,
                                     (uint64_t)cursor_size << 16);
            drmModeAtomicAddProperty(req, out->cursor.plane_id, out->cursor.p_src_h,
                                     (uint64_t)cursor_size << 16);
            drmModeAtomicAddProperty(req, out->cursor.plane_id, out->cursor.p_fb, cursor_fb_id);
            next_cursor_active = true;
        } else if (out->cursor.active) {
            drmModeAtomicAddProperty(req, out->cursor.plane_id, out->cursor.p_crtc_id, 0);
            drmModeAtomicAddProperty(req, out->cursor.plane_id, out->cursor.p_fb, 0);
        }

        if (!device_presented.empty()) {
            uint32_t test_flags = DRM_MODE_ATOMIC_TEST_ONLY;
            if (!out->modeset_done) {
                test_flags |= DRM_MODE_ATOMIC_ALLOW_MODESET;
            }
            const int test_ret = drmModeAtomicCommit(dev->fd, req, test_flags, nullptr);
            if (test_ret != 0) {
                const int err = errno;
                out->device_failed = true;
                ALOGE("atomic TEST_ONLY failed on %s: %s (elements=%zu, layers=%s); "
                      "DEVICE composition is latched off until the test is reset",
                      out->name.c_str(), strerror(err), elements.size(),
                      out->last_validate_summary.c_str());
                drmModeAtomicFree(req);
                return Error::NoResources;
            }
        }

        uint64_t out_fence = UINT64_MAX;
        if (out->c_out_fence) {
            drmModeAtomicAddProperty(req, out->crtc_id, out->c_out_fence,
                                     (uint64_t)(uintptr_t)&out_fence);
        }

        uint32_t flags = DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT;
        if (!out->modeset_done) {
            flags |= DRM_MODE_ATOMIC_ALLOW_MODESET;
        }
        {
            std::lock_guard<std::mutex> lock(out->flip_mutex);
            out->flip_pending = true;
            out->present_fence_fd = -1;
        }
        int ret = drmModeAtomicCommit(dev->fd, req, flags, dev);
        drmModeAtomicFree(req);
        if (ret != 0) {
            int err = errno;
            if (!out->logged_commit_fail) {
                out->logged_commit_fail = true;
                ALOGE("atomic commit failed on %s: %s (isMaster=%d, elements=%zu)",
                      out->name.c_str(), strerror(err), drmIsMaster(dev->fd), elements.size());
            }
            {
                std::lock_guard<std::mutex> lock(out->flip_mutex);
                out->flip_pending = false;
            }
            out->flip_cv.notify_all();
            if (out_fence != UINT64_MAX && (int)out_fence >= 0) {
                close((int)out_fence);
            }
            if (!device_presented.empty()) {
                out->device_failed = true;
                ALOGE("DEVICE composition on %s is latched off after the real commit failure; "
                      "toggle vendor.sys.drm_hw_composition off/on to retry",
                      out->name.c_str());
            }
            return Error::NoResources;
        }
        for (size_t i = 0; i < out->overlays.size(); ++i) {
            out->overlays[i].active = next_active[i];
        }
        out->cursor.active = next_cursor_active;
        if (next_cursor_active) {
            out->cursor_buffer_index = cursor_index;
        }
        out->cursor_layer_id = next_cursor_active ? cursor_layer->getId() : 0;
        out->logged_flip_timeout = false;
        out->logged_commit_fail = false;
        if (!out->modeset_done && !element_fbs.empty()) {
            out->modeset_done = true;
            ALOGI("initial modeset committed on %s (display %llu): fb=%u %dx%d@%d",
                  out->name.c_str(), (unsigned long long)out->hwc_display_id, element_fbs[0],
                  out->width, out->height, out->refresh);
        }
        std::string hw_summary;
        for (size_t i = 0; i < elements.size(); ++i) {
            if (!hw_summary.empty()) {
                hw_summary += ", ";
            }
            hw_summary += (i == 0) ? "primary=" : ((i == 1) ? "overlay0=" : "overlay1=");
            if (elements[i].is_target) {
                hw_summary += "<clientTarget>";
            } else {
                hw_summary += elements[i].layer->getName();
                hw_summary += "(#" + std::to_string(elements[i].layer->getId()) + ")";
            }
        }
        if (cursor_layer) {
            if (!hw_summary.empty()) {
                hw_summary += ", ";
            }
            hw_summary += "cursor=" + cursor_layer->getName() + "(#" +
                          std::to_string(cursor_layer->getId()) + ",size=" +
                          std::to_string(cursor_size) + ")";
        }
        {
            std::lock_guard<std::mutex> lock(out->flip_mutex);
            if (!element_fbs.empty()) {
                out->current_fb_id = element_fbs[0];
            }
            if (out_fence != UINT64_MAX && (int)out_fence >= 0) {
                out->present_fence_fd = (int)out_fence;
                if (out->release_fence_fd >= 0) {
                    close(out->release_fence_fd);
                }
                out->release_fence_fd = dup((int)out_fence);
            }
            out->presented_device_layers.clear();
            for (auto* layer : device_presented) {
                out->presented_device_layers.push_back(layer->getId());
            }
        }
        if (hw_summary != out->last_hw_summary) {
            out->last_hw_summary = hw_summary;
            ALOGW("%s hw planes: %s", out->name.c_str(), hw_summary.c_str());
        }
        return Error::None;
    }

    void setCursorPosition(Hwc2Display& display, Hwc2Layer& layer,
                           int32_t x, int32_t y) override {
        DrmOutput* out = output_for(display);
        if (!out || !mDev) {
            return;
        }
        std::lock_guard<std::mutex> cursor_lock(out->cursor_mutex);
        std::lock_guard<std::mutex> master_lock(mDev->master_mutex);
        if (!out->powered_on || !out->cursor.active || out->cursor_layer_id != layer.getId() ||
            !drmIsMaster(mDev->fd)) {
            return;
        }
        {
            std::unique_lock<std::mutex> flip_lock(out->flip_mutex);
            const bool done = out->flip_cv.wait_for(
                    flip_lock, std::chrono::milliseconds(500),
                    [&] { return !out->flip_pending || mDev->exit.load(); });
            if (!done || mDev->exit.load()) {
                const int64_t now = steady_now_ms();
                if (now - out->last_cursor_move_log_ms > 1000) {
                    out->last_cursor_move_log_ms = now;
                    ALOGW("async cursor move on %s timed out waiting for the previous flip",
                          out->name.c_str());
                }
                return;
            }
        }
        drmModeAtomicReq* req = drmModeAtomicAlloc();
        if (!req) {
            return;
        }
        drmModeAtomicAddProperty(req, out->cursor.plane_id, out->cursor.p_crtc_x,
                                 (uint64_t)(int64_t)x);
        drmModeAtomicAddProperty(req, out->cursor.plane_id, out->cursor.p_crtc_y,
                                 (uint64_t)(int64_t)y);
        const int ret = drmModeAtomicCommit(mDev->fd, req, 0, nullptr);
        drmModeAtomicFree(req);
        const int64_t now = steady_now_ms();
        if (ret != 0 && now - out->last_cursor_move_log_ms > 1000) {
            out->last_cursor_move_log_ms = now;
            ALOGW("async cursor move on %s failed: %s", out->name.c_str(), strerror(errno));
        }
    }

    int takePresentFence(Hwc2Display& display) override {
        DrmOutput* out = output_for(display);
        if (!out) {
            return -1;
        }
        std::lock_guard<std::mutex> lock(out->flip_mutex);
        int fd = out->present_fence_fd;
        out->present_fence_fd = -1;
        return fd;
    }

    int takeReleaseFence(Hwc2Display& display, hwc2_layer_t layerId) override {
        DrmOutput* out = output_for(display);
        if (!out) {
            return -1;
        }
        std::lock_guard<std::mutex> lock(out->flip_mutex);
        if (out->release_fence_fd < 0) {
            return -1;
        }
        if (std::find(out->presented_device_layers.begin(),
                      out->presented_device_layers.end(),
                      layerId) == out->presented_device_layers.end()) {
            return -1;
        }
        return dup(out->release_fence_fd);
    }

    Error setPowerMode(Hwc2Display& display, PowerMode mode) override {
        DrmOutput* out = output_for(display);
        if (!out || !mDev) {
            return Error::BadDisplay;
        }
        bool want_on = (mode == PowerMode::On);
        if (want_on == out->powered_on) {
            return Error::None;
        }
        if (!want_on) {
            {
                std::unique_lock<std::mutex> lock(out->flip_mutex);
                if (out->flip_pending) {
                    out->flip_cv.wait_for(lock, std::chrono::milliseconds(50),
                                          [&] { return !out->flip_pending; });
                }
            }
            drmModeAtomicReq* req = drmModeAtomicAlloc();
            if (req) {
                drmModeAtomicAddProperty(req, out->crtc_id, out->c_active, 0);
                int ret = drmModeAtomicCommit(mDev->fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET,
                                              nullptr);
                ALOGI("power off commit on %s -> %d (%s)", out->name.c_str(), ret,
                      ret ? strerror(errno) : "ok");
                drmModeAtomicFree(req);
            }
            out->powered_on = false;
            out->modeset_done = false;
        } else {
            out->powered_on = true;
            out->modeset_done = false;
        }
        return Error::None;
    }

    bool isExternalDisplaySupported() override {
        // Physical external display presence is driven by connector hotplug in
        // this backend, not by the vendor.openfde.display manual open/close API.
        return false;
    }

  private:
    static DrmOutput* output_for(Hwc2Display& display) {
        return static_cast<DrmOutput*>(display.backendData());
    }

    static void* hotplugThreadEntry(void* data) {
        static_cast<DrmBackend*>(data)->hotplugThread();
        return nullptr;
    }

    void check_external_mode_change(const std::shared_ptr<DrmOutput>& out, bool after_blip) {
        // Cheap cached probe first; the kernel refreshes the connector cache
        // from its own HPD handling when the glasses rewrite their EDID.
        drmModeConnector* cur = drmModeGetConnectorCurrent(mDev->fd, out->conn_id);
        if (!cur || cur->connection != DRM_MODE_CONNECTED || cur->count_modes <= 0) {
            if (cur) {
                drmModeFreeConnector(cur);
            }
            return;
        }
        const drmModeModeInfo preferred = pick_preferred_mode(cur);
        drmModeFreeConnector(cur);

        if (!after_blip && mode_equals(out->mode, preferred)) {
            return;
        }
        // Confirm with a forced probe: the cached mode list can be stale, and
        // a mode refresh is rare enough to afford the definitive read.
        drmModeConnector* full = drmModeGetConnector(mDev->fd, out->conn_id);
        if (!full || full->connection != DRM_MODE_CONNECTED || full->count_modes <= 0) {
            if (full) {
                drmModeFreeConnector(full);
            }
            return;
        }
        const drmModeModeInfo confirmed = pick_preferred_mode(full);
        drmModeFreeConnector(full);
        if (mode_equals(out->mode, confirmed)) {
            return;
        }

        ALOGI("DRM external %s: mode change %ux%u@%u -> %ux%u@%u, refreshing in place",
              out->name.c_str(), out->width, out->height, out->refresh, confirmed.hdisplay,
              confirmed.vdisplay, confirmed.vrefresh);
        if (drm_output_refresh_mode(mDev, out, confirmed) != 0) {
            return;
        }
        Hwc2Device* hwc = mDev->hwc_device;
        if (!hwc) {
            return;
        }
        const int32_t vsyncPeriod = out->refresh > 0
                                            ? (int32_t)(1000000000LL / out->refresh)
                                            : (int32_t)(1000000000LL / 60);
        hwc->setVsyncPeriod(out->hwc_display_id, vsyncPeriod);
        // Duplicate hotplug(true): SF re-reads the new attributes through the
        // reconnect path and keeps the Android display id stable, so apps
        // caching the Display object (e.g. iQiyi VR) survive the switch.
        hwc->refreshExternalDisplay(out->hwc_display_id);
    }

    void hotplugThread() {
        setpriority(PRIO_PROCESS, 0, HAL_PRIORITY_URGENT_DISPLAY);
        int64_t disconnect_since_ms = 0;
        while (!mDev->hotplug_exit.load()) {
            std::shared_ptr<DrmOutput> active;
            {
                std::lock_guard<std::mutex> lock(mDev->outputs_mutex);
                active = mDev->external;
            }
            if (active) {
                const int64_t now_ms = steady_now_ms();
                drmModeConnector* cur =
                        drmModeGetConnectorCurrent(mDev->fd, active->conn_id);
                const bool gone = !cur || cur->connection != DRM_MODE_CONNECTED;
                if (cur) {
                    drmModeFreeConnector(cur);
                }
                if (gone) {
                    // Debounce short HPD blips (glasses EDID rewrites on
                    // 2D<->3D SBS switches). Tearing the display down for a
                    // blip re-allocates the Android display id and crashes
                    // apps holding the old Display; the display is kept alive
                    // and check_external_mode_change() applies the new mode
                    // in place once the connector returns.
                    if (disconnect_since_ms == 0) {
                        disconnect_since_ms = now_ms;
                        ALOGI("DRM external connector %u (%s) disconnected (debouncing)",
                              active->conn_id, active->name.c_str());
                    }
                    const int64_t debounce_ms = hotplug_debounce_ms();
                    if (debounce_ms <= 0 || now_ms - disconnect_since_ms >= debounce_ms) {
                        ALOGI("DRM external connector %u (%s) disconnected", active->conn_id,
                              active->name.c_str());
                        detach_external(active);
                        disconnect_since_ms = 0;
                    }
                } else {
                    const bool after_blip = disconnect_since_ms != 0;
                    disconnect_since_ms = 0;
                    check_external_mode_change(active, after_blip);
                }
            } else {
                try_attach_external();
            }
            const int64_t pollChunks = kHotplugPollMs / 25;
            for (int64_t i = 0; i < pollChunks && !mDev->hotplug_exit.load(); i++) {
                usleep(25 * 1000);
            }
        }
    }

    void record_external_close() {
        if (mDev) {
            mDev->last_external_close_ms.store(steady_now_ms());
        }
    }

    void try_attach_external() {
        if (!mDev || mDev->exit.load() || mDev->hotplug_exit.load()) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mDev->outputs_mutex);
            if (mDev->external) {
                return;
            }
        }
        Hwc2Device* hwc = mDev->hwc_device;
        if (!hwc) {
            return;
        }

        char want_ext[PROPERTY_VALUE_MAX] = {0};
        property_get("vendor.sys.drm_external_connector", want_ext, "");
        uint32_t primary_conn = 0;
        {
            std::lock_guard<std::mutex> lock(mDev->outputs_mutex);
            if (mDev->primary) {
                primary_conn = mDev->primary->conn_id;
            }
        }

        drmModeRes* res = drmModeGetResources(mDev->fd);
        if (!res) {
            return;
        }
        uint32_t selected = 0;
        std::string selected_name;
        for (int i = 0; i < res->count_connectors; i++) {
            const uint32_t cid = res->connectors[i];
            if (cid == primary_conn) {
                continue;
            }
            drmModeConnector* cur = drmModeGetConnectorCurrent(mDev->fd, cid);
            if (!cur) {
                continue;
            }
            const bool connected = cur->connection == DRM_MODE_CONNECTED;
            const std::string name = connector_name(cur);
            drmModeFreeConnector(cur);
            if (!connected) {
                continue;
            }
            if (want_ext[0] && name != want_ext) {
                continue;
            }
            drmModeConnector* full = drmModeGetConnector(mDev->fd, cid);
            if (!full) {
                continue;
            }
            const bool usable =
                    full->connection == DRM_MODE_CONNECTED && full->count_modes > 0;
            drmModeFreeConnector(full);
            if (!usable) {
                continue;
            }
            selected = cid;
            selected_name = name;
            break;
        }
        drmModeFreeResources(res);
        if (!selected) {
            return;
        }
        ALOGI("DRM hotplug: external connector %u (%s) connected", selected,
              selected_name.c_str());

        const int64_t last_close = mDev->last_external_close_ms.load();
        if (last_close > 0) {
            const int64_t now = steady_now_ms();
            if (now - last_close < kExternalReopenDelayMs) {
                const int64_t remaining = kExternalReopenDelayMs - (now - last_close);
                ALOGI("DRM external: delaying attach %lld ms for SF teardown",
                      (long long)remaining);
                for (int64_t waited = 0; waited < remaining && !mDev->hotplug_exit.load();
                     waited += 25) {
                    usleep(25 * 1000);
                }
                if (mDev->hotplug_exit.load() || mDev->exit.load()) {
                    return;
                }
            }
        }

        std::shared_ptr<DrmOutput> out;
        if (drm_output_init(mDev, selected, false, &out) != 0) {
            ALOGW("DRM external: failed to initialize output for connector %u (%s)",
                  selected, selected_name.c_str());
            return;
        }
        // Only primary display 0 exists when the external display is created,
        // so createExternalDisplay() allocates id 1. Set it before the hotplug
        // event can race an early page flip vsync update.
        out->hwc_display_id = 1;
        const int32_t vsyncPeriod = out->refresh > 0
                                            ? (int32_t)(1000000000LL / out->refresh)
                                            : (int32_t)(1000000000LL / 60);
        hwc->setVsyncPeriod(out->hwc_display_id, vsyncPeriod);
        register_output(mDev, out);

        Hwc2Display* display = hwc->createExternalDisplay(out.get());
        if (!display) {
            ALOGE("DRM external: createExternalDisplay failed for %s", out->name.c_str());
            destroy_output(mDev, out);
            return;
        }
        if (display->getId() != out->hwc_display_id) {
            ALOGW("DRM external: expected display id %llu, got %llu",
                  (unsigned long long)out->hwc_display_id,
                  (unsigned long long)display->getId());
            out->hwc_display_id = display->getId();
            hwc->setVsyncPeriod(out->hwc_display_id, vsyncPeriod);
        }
        ALOGI("DRM external attached: display id %llu (%s) %dx%d@%d",
              (unsigned long long)out->hwc_display_id, out->name.c_str(), out->width,
              out->height, out->refresh);
    }

    void detach_external(const std::shared_ptr<DrmOutput>& out) {
        if (!mDev || !out) {
            return;
        }
        Hwc2Device* hwc = mDev->hwc_device;
        bool destroyed_via_backend = false;
        if (hwc) {
            HWC2::Error err = hwc->destroyExternalDisplay(out->hwc_display_id);
            if (err == HWC2::Error::None) {
                destroyed_via_backend = true;
            } else {
                ALOGW("DRM external: destroyExternalDisplay(%llu) -> %d",
                      (unsigned long long)out->hwc_display_id, (int)err);
            }
        }
        if (!destroyed_via_backend) {
            record_external_close();
            destroy_output(mDev, out);
        }
    }

    void cleanup() {
        if (!mDev) {
            return;
        }
        shutdown();
        std::vector<std::shared_ptr<DrmOutput>> outputs;
        {
            std::lock_guard<std::mutex> lock(mDev->outputs_mutex);
            for (const auto& pair : mDev->output_refs) {
                outputs.push_back(pair.second);
            }
        }
        for (auto& out : outputs) {
            destroy_output(mDev, out);
        }
        if (mDev->fd >= 0) {
            if (drmIsMaster(mDev->fd)) {
                drmDropMaster(mDev->fd);
            }
            close(mDev->fd);
            mDev->fd = -1;
        }
        delete mDev;
        mDev = nullptr;
    }

    Hwc2DumpState getDumpState(Hwc2Display& display) override {
        Hwc2DumpState state;
        DrmOutput* out = output_for(display);
        if (!out) {
            return state;
        }
        state.activeConfig = 0;
        state.width = (int32_t)out->width;
        state.height = (int32_t)out->height;
        state.fullWidth = (int32_t)out->width;
        state.fullHeight = (int32_t)out->height;
        state.scale = 1.0f;
        state.refresh = (int32_t)out->refresh;
        {
            std::lock_guard<std::mutex> lock(out->fb_mutex);
            state.bufferCount = out->fbs.size();
        }
        return state;
    }

    DrmDevice* mDev = nullptr;
};

}  // namespace

int openfde_drm_hwc_open(const struct hw_module_t* module, struct hw_device_t** device) {
    if (!device) {
        return -EINVAL;
    }
    DrmDevice* state = new DrmDevice();
    if (drm_device_init(state) != 0) {
        if (state->fd >= 0) {
            close(state->fd);
        }
        delete state;
        return -ENODEV;
    }

    std::shared_ptr<DrmOutput> primary = state->primary;
    auto backend = std::make_unique<DrmBackend>(state);
    DrmBackend* backendPtr = backend.get();
    auto* dev = new Hwc2Device(std::move(backend), primary.get());
    dev->common.module = const_cast<hw_module_t*>(module);
    state->hwc_device = dev;

    if (primary->refresh > 0) {
        dev->setVsyncPeriod(primary->hwc_display_id,
                            (int32_t)(1000000000LL / primary->refresh));
    }
    // Register an already-connected external display before the client sees
    // the display list. The DRM event thread must be running before the first
    // present, so start it before any display can be presented.
    backendPtr->createExternalDisplays(*dev);

    if (pthread_create(&state->event_thread, nullptr, drm_event_thread, state) == 0) {
        state->event_thread_started = true;
    } else {
        ALOGE("failed to start DRM event thread: %s", strerror(errno));
    }
    backendPtr->startHotplug();

    ::android::hardware::configureRpcThreadpool(4, false);
    dev->startServices();
    *device = &dev->common;
    ALOGI("OpenFDE DRM hwcomposer ready: primary %s %dx%d@%d",
          primary->name.c_str(), primary->width, primary->height, primary->refresh);
    return 0;
}
