/* SPDX-License-Identifier: Apache-2.0 */
#ifndef C2_OPENFDE_VIDEO_DECODE_COMPONENT_H
#define C2_OPENFDE_VIDEO_DECODE_COMPONENT_H

#include <chrono>
#include <deque>
#include <memory>
#include <utility>
#include <vector>

#include <SimpleC2Component.h>

#include "C2OpenfdeCommon.h"
#include "C2OpenfdeVideoDecodeInterface.h"
#include "OpenfdeBridge.h"

namespace android {

typedef std::pair<uint64_t, uint64_t> PendingWork;

class C2OpenfdeVideoDecodeComponent : public SimpleC2Component {
public:
    explicit C2OpenfdeVideoDecodeComponent(
            const C2OpenfdeComponentInfo* componentInfo,
            const std::shared_ptr<C2OpenfdeVideoDecodeInterface>& intf);
    virtual ~C2OpenfdeVideoDecodeComponent();

protected:
    c2_status_t onInit() override;
    c2_status_t onStop() override;
    void onReset() override;
    void onRelease() override;
    c2_status_t onFlush_sm() override;
    void process(
            const std::unique_ptr<C2Work>& work,
            const std::shared_ptr<C2BlockPool>& pool) override;
    c2_status_t drain(
            uint32_t drainMode,
            const std::shared_ptr<C2BlockPool>& pool) override;

private:
    c2_status_t openDecoder();
    void closeDecoder();
    c2_status_t processCodecConfig(C2ReadView* inBuffer);
    c2_status_t outputFrame(
            const std::unique_ptr<C2Work>& work,
            const std::shared_ptr<C2BlockPool>& pool,
            const OpenfdeFrame& frame);
    // Fetches an output graphic block with a bounded wait so a stalled
    // app-side BufferQueue consumer cannot deadlock the decode worker.
    c2_status_t fetchPoolBlockTimed(
            const std::shared_ptr<C2BlockPool>& pool,
            uint32_t width,
            uint32_t height,
            std::shared_ptr<C2GraphicBlock>* block);
    // Drops one output frame by completing its work with empty output.
    c2_status_t dropFrame(
            const std::unique_ptr<C2Work>& work,
            const OpenfdeFrame& frame);

    void pushPendingWork(const std::unique_ptr<C2Work>& work);
    void popPendingWork(const std::unique_ptr<C2Work>& work);
    void prunePendingWorksUntil(const std::unique_ptr<C2Work>& work);

private:
    const C2OpenfdeComponentInfo* mInfo;
    std::shared_ptr<C2OpenfdeVideoDecodeInterface> mIntf;
    uint32_t mCodec;
    OpenfdeBridge mBridge;
    bool mCodecAlreadyOpened;
    bool mExtradataReady;
    bool mEOSSignalled;
    bool mLoggedUsage;
    std::vector<uint8_t> mExtradata;
    std::deque<PendingWork> mPendingWorkQueue;
    // Raw (unwrapped) BufferQueue output pool; SimpleC2Component hands the
    // wrapped BlockingBlockPool to process()/drain().
    std::shared_ptr<C2BlockPool> mRawBqPool;
    // Per-fetch deadline in ms (0 keeps the legacy blocking behavior) and the
    // continuous-stall bound in ms after which the work fails (0 = never).
    int64_t mFetchTimeoutMs;
    int64_t mStallErrorMs;
    std::chrono::steady_clock::time_point mStallStart;
    uint32_t mDroppedFrames;
};

}  // namespace android

#endif  // C2_OPENFDE_VIDEO_DECODE_COMPONENT_H
