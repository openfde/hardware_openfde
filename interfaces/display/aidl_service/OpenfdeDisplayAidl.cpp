#include "OpenfdeDisplayAidl.h"

#include <android/binder_manager.h>
#include <log/log.h>

#include <algorithm>
#include <mutex>
#include <vector>

#include <vendor/openfde/display/1.5/IOpenfdeDisplayCallback.h>

// Error 类型来自 composer 2.1
using ::android::hardware::graphics::composer::V2_1::Error;

namespace aidl {
namespace vendor {
namespace openfde {
namespace display {

namespace {

// HIDL 回调：hwcomposer 进程通过它把事件转发出来，这里再扇出给所有已注册的
// AIDL 回调（SystemUI、system_server 等，跨进程 oneway，不会阻塞）。
// hwcomposer 只保留一个 HIDL 回调，所以这里只向它注册一次。
class HidlFanoutCallback
    : public ::vendor::openfde::display::V1_5::IOpenfdeDisplayCallback {
public:
    using AidlCb = std::shared_ptr<::aidl::vendor::openfde::display::IOpenfdeDisplayCallback>;

    void add(const AidlCb& cb) {
        std::lock_guard<std::mutex> l(mMutex);
        mCallbacks.push_back(cb);
    }

    ::android::hardware::Return<void> onExternalDisplayEvent(int32_t event) override {
        forEach([&](const AidlCb& cb) { return cb->onExternalDisplayEvent(event); });
        return ::android::hardware::Void();
    }

    ::android::hardware::Return<void> onDisplayModeRequest(
            int32_t width, int32_t height, float refreshRate) override {
        forEach([&](const AidlCb& cb) {
            return cb->onDisplayModeRequest(width, height, refreshRate);
        });
        return ::android::hardware::Void();
    }

    ::android::hardware::Return<void> onDisplayTopologyChanged(int32_t position) override {
        forEach([&](const AidlCb& cb) { return cb->onDisplayTopologyChanged(position); });
        return ::android::hardware::Void();
    }

private:
    // Drops callbacks whose process is gone.
    template <typename F>
    void forEach(F f) {
        std::vector<AidlCb> snapshot;
        {
            std::lock_guard<std::mutex> l(mMutex);
            snapshot = mCallbacks;
        }
        for (const auto& cb : snapshot) {
            if (!f(cb).isOk()) {
                std::lock_guard<std::mutex> l(mMutex);
                mCallbacks.erase(std::remove(mCallbacks.begin(), mCallbacks.end(), cb),
                                 mCallbacks.end());
            }
        }
    }

    std::mutex mMutex;
    std::vector<AidlCb> mCallbacks;
};

}  // namespace

OpenfdeDisplayAidl::OpenfdeDisplayAidl() {
    // 注意：不能用 IOpenfdeDisplay::getService()，
    // 因为名字和 AIDL 的 IOpenfdeDisplay 冲突了，且这里要的是 HIDL 的。
    mHidlDisplay = ::vendor::openfde::display::V1_2::IOpenfdeDisplay::getService();
    if (mHidlDisplay == nullptr) {
        ALOGE("Failed to get HIDL IOpenfdeDisplay@1.2 service");
    }
    mHidlDisplayV3 = ::vendor::openfde::display::V1_3::IOpenfdeDisplay::getService();
    if (mHidlDisplayV3 == nullptr) {
        ALOGE("Failed to get HIDL IOpenfdeDisplay@1.3 service");
    }
    mHidlDisplayV4 = ::vendor::openfde::display::V1_4::IOpenfdeDisplay::getService();
    if (mHidlDisplayV4 == nullptr) {
        ALOGE("Failed to get HIDL IOpenfdeDisplay@1.4 service");
    }
    mHidlDisplayV5 = ::vendor::openfde::display::V1_5::IOpenfdeDisplay::getService();
    if (mHidlDisplayV5 == nullptr) {
        ALOGE("Failed to get HIDL IOpenfdeDisplay@1.5 service");
    }
}

ndk::ScopedAStatus OpenfdeDisplayAidl::openExternalDisplay(bool* _aidl_return) {
    ALOGE("OpenfdeDisplayAidl::openExternalDisplay called");
    if (mHidlDisplay == nullptr) {
        ALOGE("HIDL IOpenfdeDisplay is null");
        *_aidl_return = false;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }

    // Guard: only open when the backend reports an external display can be
    // hosted (e.g. x11 requires >=2 monitors in extended, non-mirror mode).
    // If not supported, do not attempt to open and return false early.
    auto sup = mHidlDisplay->isExternalDisplaySupported();
    if (!sup.isOk() || !sup.withDefault(false)) {
        ALOGI("openExternalDisplay skipped: external display not supported");
        *_aidl_return = false;
        return ndk::ScopedAStatus::ok();
    }

    auto ret = mHidlDisplay->openExternalDisplay();
    if (!ret.isOk()) {
        ALOGE("HIDL openExternalDisplay transaction failed");
        *_aidl_return = false;
        return ndk::ScopedAStatus::fromExceptionCode(EX_TRANSACTION_FAILED);
    }

    Error err = ret.withDefault(Error::BAD_PARAMETER);
    *_aidl_return = (err == Error::NONE);

    if (*_aidl_return) {
        ALOGI("HIDL openExternalDisplay success");
    } else {
        ALOGE("HIDL openExternalDisplay error=%d", static_cast<int>(err));
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus OpenfdeDisplayAidl::closeExternalDisplay(bool* _aidl_return) {
    ALOGE("OpenfdeDisplayAidl::closeExternalDisplay called");
    if (mHidlDisplay == nullptr) {
        ALOGE("HIDL IOpenfdeDisplay is null");
        *_aidl_return = false;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }

    auto ret = mHidlDisplay->closeExternalDisplay();
    if (!ret.isOk()) {
        ALOGE("HIDL closeExternalDisplay transaction failed");
        *_aidl_return = false;
        return ndk::ScopedAStatus::fromExceptionCode(EX_TRANSACTION_FAILED);
    }

    Error err = ret.withDefault(Error::BAD_PARAMETER);
    *_aidl_return = (err == Error::NONE);

    if (*_aidl_return) {
        ALOGI("HIDL closeExternalDisplay success");
    } else {
        ALOGE("HIDL closeExternalDisplay error=%d", static_cast<int>(err));
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus OpenfdeDisplayAidl::getExternalDisplayState(bool* _aidl_return) {
    ALOGE("OpenfdeDisplayAidl::getExternalDisplayState called");
    if (mHidlDisplay == nullptr) {
        ALOGE("HIDL IOpenfdeDisplay is null");
        *_aidl_return = false;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }

    auto ret = mHidlDisplay->getExternalDisplayState();
    if (!ret.isOk()) {
        ALOGE("HIDL getExternalDisplayState transaction failed");
        *_aidl_return = false;
        return ndk::ScopedAStatus::fromExceptionCode(EX_TRANSACTION_FAILED);
    }

    bool state = ret.withDefault(false);

    ALOGI("HIDL getExternalDisplayState returned: %s", state ? "true" : "false");
    *_aidl_return = state;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus OpenfdeDisplayAidl::isExternalDisplaySupported(bool* _aidl_return) {
    ALOGI("OpenfdeDisplayAidl::isExternalDisplaySupported called");
    if (mHidlDisplay == nullptr) {
        ALOGE("HIDL IOpenfdeDisplay is null");
        *_aidl_return = false;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }

    auto ret = mHidlDisplay->isExternalDisplaySupported();
    if (!ret.isOk()) {
        ALOGE("HIDL isExternalDisplaySupported transaction failed");
        *_aidl_return = false;
        return ndk::ScopedAStatus::fromExceptionCode(EX_TRANSACTION_FAILED);
    }

    bool supported = ret.withDefault(false);
    ALOGI("HIDL isExternalDisplaySupported returned: %s", supported ? "true" : "false");
    *_aidl_return = supported;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus OpenfdeDisplayAidl::registerCallback(
        const std::shared_ptr<IOpenfdeDisplayCallback>& cb) {
    ALOGI("OpenfdeDisplayAidl::registerCallback called");
    if (mHidlDisplayV5 == nullptr && mHidlDisplayV4 == nullptr) {
        ALOGE("HIDL IOpenfdeDisplay@1.5 and @1.4 are null, cannot register event callback");
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }

    std::lock_guard<std::mutex> l(mCallbackMutex);
    if (mFanout == nullptr) {
        ::android::sp<HidlFanoutCallback> hidlCb = new HidlFanoutCallback();
        if (mHidlDisplayV5 != nullptr) {
            auto ret = mHidlDisplayV5->registerCallback_1_5(hidlCb);
            if (!ret.isOk()) {
                ALOGE("HIDL registerCallback_1_5 transaction failed");
                return ndk::ScopedAStatus::fromExceptionCode(EX_TRANSACTION_FAILED);
            }
            ALOGI("registered HIDL callback via @1.5 (topology events enabled)");
        } else {
            // Fallback for an older vendor that only registers @1.4. HidlFanoutCallback
            // derives from V1_5::IOpenfdeDisplayCallback which extends V1_4, so the
            // same object works here; topology events simply won't be delivered.
            auto ret = mHidlDisplayV4->registerCallback_1_4(hidlCb);
            if (!ret.isOk()) {
                ALOGE("HIDL registerCallback_1_4 transaction failed");
                return ndk::ScopedAStatus::fromExceptionCode(EX_TRANSACTION_FAILED);
            }
            ALOGW("registered HIDL callback via @1.4 fallback (no topology events)");
        }
        mFanout = hidlCb;
    }
    static_cast<HidlFanoutCallback*>(mFanout.get())->add(cb);

    ALOGI("OpenfdeDisplayAidl registered external display event callback");
    return ndk::ScopedAStatus::ok();
}

}  // namespace display
}  // namespace openfde
}  // namespace vendor
}  // namespace aidl