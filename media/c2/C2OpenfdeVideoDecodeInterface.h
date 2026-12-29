/* SPDX-License-Identifier: Apache-2.0 */
#ifndef C2_OPENFDE_VIDEO_DECODE_INTERFACE_H
#define C2_OPENFDE_VIDEO_DECODE_INTERFACE_H

#include <SimpleC2Interface.h>

#include <C2ParamDef.h>

#include "C2OpenfdeCommon.h"

namespace android {

class C2OpenfdeVideoDecodeInterface : public SimpleInterface<void>::BaseParams {
public:
    explicit C2OpenfdeVideoDecodeInterface(
            const C2OpenfdeComponentInfo* componentInfo,
            const std::shared_ptr<C2ReflectorHelper>& helper);

    uint32_t getWidth() const { return mSize->width; }
    uint32_t getHeight() const { return mSize->height; }
    uint64_t getConsumerUsage() const { return mConsumerUsage->value; }
    const std::shared_ptr<C2StreamPixelFormatInfo::output>& getPixelFormatInfo() const {
        return mPixelFormat;
    }
    uint32_t getOutputDelay() const { return mActualOutputDelay->value; }

private:
    static C2R SizeSetter(
            bool mayBlock,
            const C2P<C2StreamPictureSizeInfo::output>& oldMe,
            C2P<C2StreamPictureSizeInfo::output>& me);
    static C2R ProfileLevelSetter(
            bool mayBlock,
            C2P<C2StreamProfileLevelInfo::input>& me,
            const C2P<C2StreamPictureSizeInfo::output>& size);

private:
    std::shared_ptr<C2StreamPictureSizeInfo::output> mSize;
    std::shared_ptr<C2StreamProfileLevelInfo::input> mProfileLevel;
    std::shared_ptr<C2StreamColorInfo::output> mColorInfo;
    std::shared_ptr<C2StreamPixelFormatInfo::output> mPixelFormat;
    std::shared_ptr<C2StreamUsageTuning::output> mConsumerUsage;
    std::shared_ptr<C2PortActualDelayTuning::output> mActualOutputDelay;
    std::shared_ptr<C2ComponentAttributesSetting> mAttrib;
};

}  // namespace android

#endif  // C2_OPENFDE_VIDEO_DECODE_INTERFACE_H
