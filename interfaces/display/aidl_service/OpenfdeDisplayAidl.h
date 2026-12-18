#pragma once

#include <aidl/vendor/openfde/display/BnOpenfdeDisplay.h>
#include <aidl/vendor/openfde/display/IOpenfdeDisplayCallback.h>
#include <mutex>
#include <vendor/openfde/display/1.2/IOpenfdeDisplay.h>
#include <vendor/openfde/display/1.3/IOpenfdeDisplay.h>
#include <vendor/openfde/display/1.4/IOpenfdeDisplay.h>
#include <vendor/openfde/display/1.5/IOpenfdeDisplay.h>
#include <vendor/openfde/display/1.5/IOpenfdeDisplayCallback.h>

namespace aidl {
namespace vendor {
namespace openfde {
namespace display {

class OpenfdeDisplayAidl : public BnOpenfdeDisplay {
public:
    OpenfdeDisplayAidl();

    ndk::ScopedAStatus openExternalDisplay(bool* _aidl_return) override;
    ndk::ScopedAStatus closeExternalDisplay(bool* _aidl_return) override;
    ndk::ScopedAStatus getExternalDisplayState(bool* _aidl_return) override;
    ndk::ScopedAStatus isExternalDisplaySupported(bool* _aidl_return) override;
    ndk::ScopedAStatus registerCallback(
        const std::shared_ptr<IOpenfdeDisplayCallback>& cb) override;

private:
    // 1.2 版本继承自 1.1，持有 1.2 即可调用所有方法
    android::sp<::vendor::openfde::display::V1_2::IOpenfdeDisplay> mHidlDisplay;
    // 1.3 提供 registerCallback（事件订阅）
    android::sp<::vendor::openfde::display::V1_3::IOpenfdeDisplay> mHidlDisplayV3;
    // 1.4 提供 registerCallback_1_4（带 onDisplayModeRequest），保留以兼容旧 vendor
    android::sp<::vendor::openfde::display::V1_4::IOpenfdeDisplay> mHidlDisplayV4;
    // 1.5 提供带 onDisplayTopologyChanged 的回调
    android::sp<::vendor::openfde::display::V1_5::IOpenfdeDisplay> mHidlDisplayV5;
    std::mutex mCallbackMutex;
    // Single HIDL callback registered with hwcomposer; fans out to AIDL clients.
    android::sp<::vendor::openfde::display::V1_5::IOpenfdeDisplayCallback> mFanout;
};

}  // namespace display
}  // namespace openfde
}  // namespace vendor
}  // namespace aidl