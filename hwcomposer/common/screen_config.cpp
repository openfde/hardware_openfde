/*
 * Copyright (C) 2026 Openfde Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 */

#include "screen_config.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <string>

#include <cutils/properties.h>
#include <log/log.h>

// Preset resolutions offered in addition to the real one.
static const ScreenConfig presetScreenConfigs[] = {
    {1280,720,160},
    {1920,1080,160}, // Full HD
    {2560,1440,256}, // 2K
    {2560,1600,256},
    {3840,2160,349}  // 4K
};
static const int presetScreenConfigCount =
    sizeof(presetScreenConfigs) / sizeof(presetScreenConfigs[0]);

ScreenConfig *screenConfigs = nullptr;
int gScreenConfigCount = 0;

int screen_config_density_for_width(int width) {
    // HWC is the single source of the width -> density policy. The framework
    // consumes the DpiX/DpiY reported by getAttribute() as its logical density
    // input, so native resolution and presets share the same rule.
    if (width <= 1920) {
        return 160;
    } else if (width <= 2560) {
        return 256;
    }
    return width / 11;
}

bool screen_config_density_by_width_enabled() {
    return property_get_bool("persist.openfde.density_by_width", 1);
}

void screen_configs_init(int realWidth, int realHeight) {
    screen_configs_destroy();

    // Slot 0 is always the native resolution selected by HWC at boot. Presets
    // are still advertised so Settings can switch resolution temporarily;
    // DisplayManagerService does not persist or restore that choice.
    int count = 1; // slot 0 is always the real resolution
    for (int i = 0; i < presetScreenConfigCount; i++) {
        if (presetScreenConfigs[i].Width <= realWidth &&
            presetScreenConfigs[i].Height <= realHeight &&
            (presetScreenConfigs[i].Width != realWidth ||
             presetScreenConfigs[i].Height != realHeight)) {
            count++;
        }
    }

    screenConfigs = new (std::nothrow) ScreenConfig[count];
    if (!screenConfigs) {
        ALOGE("failed to allocate screen configs");
        return;
    }

    screenConfigs[defaultConfigIndex] = {realWidth, realHeight,
                                         screen_config_density_for_width(realWidth)};

    int slot = 1;
    for (int i = 0; i < presetScreenConfigCount; i++) {
        if (presetScreenConfigs[i].Width == realWidth &&
            presetScreenConfigs[i].Height == realHeight) {
            ALOGI("skip preset %dx%d: same as real resolution",
                  presetScreenConfigs[i].Width, presetScreenConfigs[i].Height);
            continue;
        }
        if (presetScreenConfigs[i].Width > realWidth ||
            presetScreenConfigs[i].Height > realHeight) {
            ALOGI("skip preset %dx%d: exceeds real resolution %dx%d",
                  presetScreenConfigs[i].Width, presetScreenConfigs[i].Height,
                  realWidth, realHeight);
            continue;
        }
        screenConfigs[slot++] = presetScreenConfigs[i];
    }
    gScreenConfigCount = count;
    ALOGI("screen configs initialized: count=%d real=%dx%d",
          gScreenConfigCount, realWidth, realHeight);
}

void screen_configs_destroy() {
    if (screenConfigs) {
        delete[] screenConfigs;
        screenConfigs = nullptr;
    }
    gScreenConfigCount = 0;
}

int screen_config_get_index(int width, int height){
    int index = -1;
    for(int i = 0; i < gScreenConfigCount; i++){
        if(screenConfigs[i].Width == width && screenConfigs[i].Height == height){
            index = i;
            break;
        }
    }
    return index;
}

int screen_config_set_and_get_index(int width, int height) {
    int index = screen_config_get_index(width, height);
    if(index >= 0){
        return index;
    }else{
        if (gScreenConfigCount <= 0) {
            ALOGE("screen configs not initialized");
            return -1;
        }
        screenConfigs[defaultConfigIndex].Width = width;
        screenConfigs[defaultConfigIndex].Height = height;
        screenConfigs[defaultConfigIndex].Density = screen_config_density_for_width(width);
        return defaultConfigIndex;
    }
}

bool screen_config_is_active(bool isPrimary, int active_config, int config) {
    if (!isPrimary) {
        // External displays only have the single fixed config
        return config == defaultConfigIndex;
    }
    int active = active_config;
    if (active < 0 || active >= gScreenConfigCount) {
        // Table not ready yet: config 0 (the real resolution) is active
        active = defaultConfigIndex;
    }
    return config == active;
}

bool screen_config_get_size(int config, int *width, int *height) {
    if (config < 0 || config >= gScreenConfigCount || !screenConfigs) {
        return false;
    }
    // config 0 is the real resolution, the others are deduplicated presets
    if (screenConfigs[config].Width == 0 || screenConfigs[config].Height == 0) {
        return false;
    }
    *width = screenConfigs[config].Width;
    *height = screenConfigs[config].Height;
    return true;
}

void screen_config_publish_active_size(int width, int height) {
    // getAttribute() only updates these properties when the active config's
    // attributes are queried, which is not guaranteed on a config switch.
    char property[PROPERTY_VALUE_MAX];
    if (property_get("persist.openfde.width_padding", property, nullptr) > 0)
        width -= atoi(property);
    if (property_get("persist.openfde.height_padding", property, nullptr) > 0)
        height -= atoi(property);
    property_set("openfde.display_width", std::to_string(width).c_str());
    property_set("openfde.display_height", std::to_string(height).c_str());
}

bool screen_config_pick_nearest(int width, int height, int *outWidth, int *outHeight) {
    if (width <= 0 || height <= 0 || !screenConfigs || gScreenConfigCount <= 0) {
        return false;
    }
    double best = 0;
    int bestIndex = -1;
    for (int i = 0; i < gScreenConfigCount; i++) {
        double rw = (double)screenConfigs[i].Width / width;
        double rh = (double)screenConfigs[i].Height / height;
        // Distance of the scale ratio from 1, symmetric for up/down scaling.
        double d = std::fabs(std::log(rw)) + std::fabs(std::log(rh));
        if (bestIndex < 0 || d < best) {
            best = d;
            bestIndex = i;
        }
    }
    *outWidth = screenConfigs[bestIndex].Width;
    *outHeight = screenConfigs[bestIndex].Height;
    return true;
}

void screen_config_publish_target(int width, int height, double refreshHz) {
    static int seq = 0;
    char value[32];
    property_set("openfde.target_w", std::to_string(width).c_str());
    property_set("openfde.target_h", std::to_string(height).c_str());
    snprintf(value, sizeof(value), "%.6f", refreshHz > 0 ? refreshHz : 60.0);
    property_set("openfde.target_fps", value);
    // Written last: init.rc triggers on this one and reads the three above.
    property_set("openfde.target_seq", std::to_string(++seq).c_str());
}
