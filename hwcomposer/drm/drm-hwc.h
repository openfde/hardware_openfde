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

#pragma once

struct hw_module_t;
struct hw_device_t;

// Opens the HWC2 device backed directly by DRM/KMS (no Wayland/X11 client).
int openfde_drm_hwc_open(const struct hw_module_t* module,
                         struct hw_device_t** device);
