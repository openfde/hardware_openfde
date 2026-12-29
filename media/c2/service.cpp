/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Android Codec2 HAL service bridging to the Linux fde-media-service.
 */
#define LOG_TAG "android.hardware.media.c2@1.2-service-openfde"

#include <signal.h>

#include <android-base/logging.h>
#include <android-base/properties.h>
#include <binder/ProcessState.h>
#include <codec2/hidl/1.2/ComponentStore.h>
#include <hidl/HidlTransportSupport.h>

#include <media/stagefright/foundation/MediaDefs.h>
#include <util/C2InterfaceHelper.h>
#include <C2Component.h>
#include <C2Config.h>

#include "C2OpenfdeCommon.h"
#include "C2OpenfdeVideoDecodeComponent.h"
#include "C2OpenfdeVideoDecodeInterface.h"
#include "OpenfdeBridge.h"

namespace android {

static const C2OpenfdeComponentInfo kOpenfdeVideoComponents[] = {
    {"c2.openfde.avc.decoder",   MEDIA_MIMETYPE_VIDEO_AVC,   FDE_CODEC_H264},
    {"c2.openfde.hevc.decoder",  MEDIA_MIMETYPE_VIDEO_HEVC,  FDE_CODEC_HEVC},
    {"c2.openfde.vp9.decoder",   MEDIA_MIMETYPE_VIDEO_VP9,   FDE_CODEC_VP9},
    {"c2.openfde.mpeg2.decoder", MEDIA_MIMETYPE_VIDEO_MPEG2, FDE_CODEC_MPEG2},
};

static const size_t kNumVideoComponents =
        sizeof(kOpenfdeVideoComponents) / sizeof(kOpenfdeVideoComponents[0]);

static bool capabilityForCodec(uint32_t codec, uint32_t caps) {
    switch (codec) {
        case FDE_CODEC_H264:  return (caps & FDE_CAP_H264) != 0;
        case FDE_CODEC_HEVC:  return (caps & FDE_CAP_HEVC) != 0;
        case FDE_CODEC_VP9:   return (caps & FDE_CAP_VP9) != 0;
        case FDE_CODEC_MPEG2: return (caps & FDE_CAP_MPEG2) != 0;
        default: return false;
    }
}

class StoreImpl : public C2ComponentStore {
public:
    StoreImpl()
        : mReflectorHelper(std::make_shared<C2ReflectorHelper>()),
          mInterface(mReflectorHelper) {}

    virtual ~StoreImpl() override = default;

    virtual C2String getName() const override {
        return "openfde";
    }

    virtual c2_status_t createComponent(
            C2String name,
            std::shared_ptr<C2Component>* const component) override {
        LOG(DEBUG) << "createComponent: " << name;
        for (size_t i = 0; i < kNumVideoComponents; ++i) {
            const auto* info = &kOpenfdeVideoComponents[i];
            if (name == info->name) {
                component->reset();
                *component = std::shared_ptr<C2Component>(
                        new C2OpenfdeVideoDecodeComponent(
                                info,
                                std::make_shared<C2OpenfdeVideoDecodeInterface>(
                                        info, mReflectorHelper)));
                return C2_OK;
            }
        }
        return C2_NOT_FOUND;
    }

    virtual c2_status_t createInterface(
            C2String name,
            std::shared_ptr<C2ComponentInterface>* const interface) override {
        LOG(DEBUG) << "createInterface: " << name;
        for (size_t i = 0; i < kNumVideoComponents; ++i) {
            const auto* info = &kOpenfdeVideoComponents[i];
            if (name == info->name) {
                interface->reset();
                *interface = std::shared_ptr<C2ComponentInterface>(
                        new SimpleInterface<C2OpenfdeVideoDecodeInterface>(
                                info->name, 0,
                                std::make_shared<C2OpenfdeVideoDecodeInterface>(
                                        info, mReflectorHelper)));
                return C2_OK;
            }
        }
        ALOGE("createInterface: unknown component = %s", name.c_str());
        return C2_NOT_FOUND;
    }

    virtual std::vector<std::shared_ptr<const C2Component::Traits>> listComponents() override {
        std::vector<std::shared_ptr<const C2Component::Traits>> ret;
        uint32_t caps = OpenfdeBridge::ProbeCaps();
        uint32_t defaultRank = ::android::base::GetUintProperty(
                "persist.vendor.codec2.rank", 0x100u);
        LOG(INFO) << "listComponents: host caps=0x" << std::hex << caps << std::dec
                  << " rank=0x" << std::hex << defaultRank;
        if (caps == 0 || defaultRank == 0xFFFFFFFFu) {
            return ret;
        }
        for (size_t i = 0; i < kNumVideoComponents; ++i) {
            const auto* info = &kOpenfdeVideoComponents[i];
            if (!capabilityForCodec(info->codec, caps)) {
                continue;
            }
            auto traits = std::make_shared<C2Component::Traits>();
            traits->name = info->name;
            traits->domain = C2Component::DOMAIN_VIDEO;
            traits->kind = C2Component::KIND_DECODER;
            traits->mediaType = info->mediaType;
            traits->rank = defaultRank;
            traits->owner = "openfde";
            ret.push_back(traits);
        }
        return ret;
    }

    virtual c2_status_t copyBuffer(
            std::shared_ptr<C2GraphicBuffer> /* src */,
            std::shared_ptr<C2GraphicBuffer> /* dst */) override {
        return C2_OMITTED;
    }

    virtual c2_status_t query_sm(
            const std::vector<C2Param*>& stackParams,
            const std::vector<C2Param::Index>& heapParamIndices,
            std::vector<std::unique_ptr<C2Param>>* const heapParams) const override {
        return mInterface.query(stackParams, heapParamIndices, C2_MAY_BLOCK, heapParams);
    }

    virtual c2_status_t config_sm(
            const std::vector<C2Param*>& params,
            std::vector<std::unique_ptr<C2SettingResult>>* const failures) override {
        return mInterface.config(params, C2_MAY_BLOCK, failures);
    }

    virtual std::shared_ptr<C2ParamReflector> getParamReflector() const override {
        return mReflectorHelper;
    }

    virtual c2_status_t querySupportedParams_nb(
            std::vector<std::shared_ptr<C2ParamDescriptor>>* const params) const override {
        return mInterface.querySupportedParams(params);
    }

    virtual c2_status_t querySupportedValues_sm(
            std::vector<C2FieldSupportedValuesQuery>& fields) const override {
        return mInterface.querySupportedValues(fields, C2_MAY_BLOCK);
    }

private:
    class Interface : public C2InterfaceHelper {
    public:
        Interface(const std::shared_ptr<C2ReflectorHelper>& helper)
            : C2InterfaceHelper(helper) {
            setDerivedInstance(this);

            addParameter(
                    DefineParam(mIonUsageInfo, "ion-usage")
                            .withDefault(new C2StoreIonUsageInfo())
                            .withFields({
                                    C2F(mIonUsageInfo, usage).flags(
                                            {C2MemoryUsage::CPU_READ | C2MemoryUsage::CPU_WRITE}),
                                    C2F(mIonUsageInfo, capacity).inRange(0, UINT32_MAX, 1024),
                                    C2F(mIonUsageInfo, heapMask).any(),
                                    C2F(mIonUsageInfo, allocFlags).flags({}),
                                    C2F(mIonUsageInfo, minAlignment).equalTo(0)
                            })
                            .withSetter(SetIonUsage)
                            .build());

            addParameter(
                    DefineParam(mDmaBufUsageInfo, "dmabuf-usage")
                            .withDefault(C2StoreDmaBufUsageInfo::AllocUnique(0))
                            .withFields({
                                    C2F(mDmaBufUsageInfo, m.usage).flags(
                                            {C2MemoryUsage::CPU_READ | C2MemoryUsage::CPU_WRITE}),
                                    C2F(mDmaBufUsageInfo, m.capacity).inRange(0, UINT32_MAX, 1024),
                                    C2F(mDmaBufUsageInfo, m.heapName).any(),
                                    C2F(mDmaBufUsageInfo, m.allocFlags).flags({}),
                            })
                            .withSetter(SetDmaBufUsage)
                            .build());
        }

        virtual ~Interface() = default;

    private:
        static C2R SetIonUsage(bool /* mayBlock */, C2P<C2StoreIonUsageInfo>& me) {
            me.set().heapMask = ~0;
            me.set().allocFlags = 0;
            me.set().minAlignment = 0;
            return C2R::Ok();
        }

        static C2R SetDmaBufUsage(bool /* mayBlock */, C2P<C2StoreDmaBufUsageInfo>& me) {
            strncpy(me.set().m.heapName, "system", me.v.flexCount());
            me.set().m.allocFlags = 0;
            return C2R::Ok();
        }

        std::shared_ptr<C2StoreIonUsageInfo> mIonUsageInfo;
        std::shared_ptr<C2StoreDmaBufUsageInfo> mDmaBufUsageInfo;
    };

    std::shared_ptr<C2ReflectorHelper> mReflectorHelper;
    Interface mInterface;
};

}  // namespace android

int main(int /* argc */, char** /* argv */) {
    using namespace ::android;
    LOG(DEBUG) << "android.hardware.media.c2@1.2-service-openfde starting...";

    signal(SIGPIPE, SIG_IGN);
    ProcessState::self()->startThreadPool();
    hardware::configureRpcThreadpool(8, true /* callerWillJoin */);

    {
        using namespace ::android::hardware::media::c2::V1_2;
        sp<IComponentStore> store = new utils::ComponentStore(
                std::make_shared<StoreImpl>());
        if (store == nullptr) {
            LOG(ERROR) << "Cannot create Codec2's IComponentStore service.";
        } else {
            std::string serviceName = ::android::base::GetProperty(
                    "persist.vendor.codec2.instance", "openfde");
            if (store->registerAsService(serviceName.c_str()) != OK) {
                LOG(ERROR) << "Cannot register Codec2's IComponentStore service with "
                              "instance name \"" << serviceName << "\".";
                return 1;
            }
            LOG(INFO) << "Codec2's IComponentStore service registered. Instance name: \""
                      << serviceName << "\".";
        }
    }

    hardware::joinRpcThreadpool();
    return 0;
}
