/*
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

#include "extension.h"

namespace vendor {
namespace openfde {
namespace display {
namespace V1_2 {
namespace implementation {

using ::openfde::Hwc2Device;
using ::openfde::Hwc2Display;
using ::openfde::Hwc2Layer;

OpenfdeDisplay::OpenfdeDisplay(Hwc2Device *device)
    : mDevice(device)
{
    // Forward external display events to the registered HIDL callback so the
    // AIDL service (and ultimately SystemUI) can be notified.
    mDevice->setExternalDisplayEventListener(
        [this](int32_t event) {
            sp<IOpenfdeDisplayCallbackV1_3> cb;
            {
                std::lock_guard<std::mutex> l(mCallbackMutex);
                if (mCallbackV15 != nullptr) {
                    cb = mCallbackV15;
                } else if (mCallbackV14 != nullptr) {
                    cb = mCallbackV14;
                } else {
                    cb = mCallback;
                }
            }
            if (cb != nullptr) {
                ALOGI("callbck onExternalDisplayEvent called");
                cb->onExternalDisplayEvent(event);
            }else{
                ALOGE("onExternalDisplayEvent callbck is null");
            }
        });
    mDevice->setDisplayModeRequestListener(
        [this](int32_t width, int32_t height, float refreshRate) {
            sp<IOpenfdeDisplayCallbackV1_4> cb;
            {
                std::lock_guard<std::mutex> l(mCallbackMutex);
                cb = mCallbackV15 != nullptr ? sp<IOpenfdeDisplayCallbackV1_4>(mCallbackV15)
                                             : mCallbackV14;
            }
            if (cb != nullptr) {
                cb->onDisplayModeRequest(width, height, refreshRate);
            } else {
                ALOGW("onDisplayModeRequest: no 1.4+ callback registered");
            }
        });
    mDevice->setDisplayTopologyListener(
        [this](int32_t position) {
            sp<IOpenfdeDisplayCallback> cb;
            {
                std::lock_guard<std::mutex> l(mCallbackMutex);
                cb = mCallbackV15;
            }
            if (cb != nullptr) {
                cb->onDisplayTopologyChanged(position);
            } else {
                ALOGW("onDisplayTopologyChanged: no 1.5 callback registered");
            }
        });
}

// Methods from ::vendor::openfde::display::V1_0::IOpenfdeDisplay follow.
Return<Error> OpenfdeDisplay::setLayerName(uint64_t display, uint64_t layer,
                                           const hidl_string &name) {
    std::lock_guard<std::recursive_mutex> lock(mDevice->stateMutex());
    Hwc2Display *hwcDisplay = mDevice->getDisplay(display);
    if (!hwcDisplay) {
        return Error::BAD_DISPLAY;
    }
    Hwc2Layer *hwcLayer = hwcDisplay->getLayer(layer);
    if (!hwcLayer) {
        return Error::BAD_LAYER;
    }
    hwcLayer->setName(std::string(name));
    return Error::NONE;
}

Return<Error> OpenfdeDisplay::setLayerHandleInfo(uint64_t display, uint64_t layer,
                                                 uint32_t format, uint32_t stride) {
    std::lock_guard<std::recursive_mutex> lock(mDevice->stateMutex());
    Hwc2Display *hwcDisplay = mDevice->getDisplay(display);
    if (!hwcDisplay) {
        return Error::BAD_DISPLAY;
    }
    Hwc2Layer *hwcLayer = hwcDisplay->getLayer(layer);
    if (!hwcLayer) {
        return Error::BAD_LAYER;
    }
    auto ext = hwcLayer->getHandleExt();
    ext.format = format;
    ext.stride = stride;
    hwcLayer->setHandleExt(ext);
    return Error::NONE;
}

Return<Error> OpenfdeDisplay::setTargetLayerHandleInfo(uint64_t display, uint32_t format,
                                                       uint32_t stride) {
    std::lock_guard<std::recursive_mutex> lock(mDevice->stateMutex());
    Hwc2Display *hwcDisplay = mDevice->getDisplay(display);
    if (!hwcDisplay) {
        return Error::BAD_DISPLAY;
    }
    auto ext = hwcDisplay->clientTargetExt();
    ext.format = format;
    ext.stride = stride;
    hwcDisplay->setClientTargetExt(ext);
    return Error::NONE;
}

// Methods from ::vendor::openfde::display::V1_1::IOpenfdeDisplay follow.
Return<Error> OpenfdeDisplay::setLayerSize(uint64_t display, uint64_t layer,
                                           uint32_t width, uint32_t height) {
    std::lock_guard<std::recursive_mutex> lock(mDevice->stateMutex());
    Hwc2Display *hwcDisplay = mDevice->getDisplay(display);
    if (!hwcDisplay) {
        return Error::BAD_DISPLAY;
    }
    Hwc2Layer *hwcLayer = hwcDisplay->getLayer(layer);
    if (!hwcLayer) {
        return Error::BAD_LAYER;
    }
    auto ext = hwcLayer->getHandleExt();
    ext.width = width;
    ext.height = height;
    hwcLayer->setHandleExt(ext);
    return Error::NONE;
}

Return<Error> OpenfdeDisplay::setTargetLayerSize(uint64_t display, uint32_t width,
                                                 uint32_t height) {
    std::lock_guard<std::recursive_mutex> lock(mDevice->stateMutex());
    Hwc2Display *hwcDisplay = mDevice->getDisplay(display);
    if (!hwcDisplay) {
        return Error::BAD_DISPLAY;
    }
    auto ext = hwcDisplay->clientTargetExt();
    ext.width = width;
    ext.height = height;
    hwcDisplay->setClientTargetExt(ext);
    return Error::NONE;
}

// Methods from ::vendor::openfde::display::V1_2::IOpenfdeDisplay follow.
Return<Error> OpenfdeDisplay::openExternalDisplay() {
    // mDevice returns HWC2::Error; the HAL uses the composer V2_1 Error enum.
    // Numerically identical, so a static_cast is safe and lossless.
    return static_cast<Error>(mDevice->openExternalDisplay());
}

Return<Error> OpenfdeDisplay::closeExternalDisplay() {
    return static_cast<Error>(mDevice->closeExternalDisplay());
}

Return<bool> OpenfdeDisplay::getExternalDisplayState() {
    return mDevice->isExternalDisplayOpen();
}

Return<bool> OpenfdeDisplay::isExternalDisplaySupported() {
    return mDevice->isExternalDisplaySupported();
}

// Methods from ::vendor::openfde::display::V1_3::IOpenfdeDisplay follow.
Return<void> OpenfdeDisplay::registerCallback(const sp<IOpenfdeDisplayCallbackV1_3> &cb) {
    std::lock_guard<std::mutex> l(mCallbackMutex);
    mCallback = cb;
    return ::android::hardware::Void();
}

// Methods from ::vendor::openfde::display::V1_4::IOpenfdeDisplay follow.
Return<void> OpenfdeDisplay::registerCallback_1_4(
        const sp<IOpenfdeDisplayCallbackV1_4> &cb) {
    std::lock_guard<std::mutex> l(mCallbackMutex);
    mCallbackV14 = cb;
    return ::android::hardware::Void();
}

// Methods from ::vendor::openfde::display::V1_5::IOpenfdeDisplay follow.
Return<void> OpenfdeDisplay::registerCallback_1_5(
        const sp<IOpenfdeDisplayCallback> &cb) {
    {
        std::lock_guard<std::mutex> l(mCallbackMutex);
        mCallbackV15 = cb;
    }
    // Replay the last settled topology so a client registering late (e.g. after
    // an early RandR publish before this callback existed) immediately learns
    // the current layout, without DMS polling any property.
    const int32_t last = mDevice ? mDevice->getLastTopologyPosition() : 0;
    if (last != 0 && cb != nullptr) {
        cb->onDisplayTopologyChanged(last);
    }
    return ::android::hardware::Void();
}

}  // namespace implementation
}  // namespace V1_2
}  // namespace display
}  // namespace openfde
}  // namespace vendor
