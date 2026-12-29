/* SPDX-License-Identifier: Apache-2.0 */
#define LOG_TAG "C2Openfde"

#include "C2OpenfdeVideoDecodeComponent.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <mutex>

#include <cutils/native_handle.h>
#include <cutils/properties.h>
#include <system/graphics.h>

#include <C2AllocatorGralloc.h>
#include <C2BlockInternal.h>
#include <C2Buffer.h>
#include <C2PlatformSupport.h>
#include <log/log.h>

#define DEBUG_FRAMES 0

namespace android {

namespace {

// FTG340 private_handle_t layout (see gralloc.FTG340.so).  Handle import in
// gralloc_vivante_register_buffer() re-imports prime_fd into the GPU driver
// when pid does not match the current process.
struct FdeGrallocHandle {
    native_handle_t base;
    int prime_fd;
    int fd_runknown;
    int fd_reunknown[8];
    int magic;
    int flags;
    int size;
    int offset;
    uint64_t base_addr;
    uint64_t phys_addr;
    int width;
    int height;
    int format;
    int stride;
    int bpp;
    int usage;
    int pid;
    uint32_t id;
    uint32_t num_planes;
    uint32_t padded_height;
    uint32_t plane_strides[4];
    uint32_t plane_offsets[4];
    uint32_t plane_sizes[4];
    uint64_t format_modifier;
    uint64_t reserved_region_size;
    uint64_t total_size;
    char name[64];
    uint64_t modifier;
    uint64_t f_unknown[3];
    uint64_t s_unknown;
    uint64_t d_unknown;
    uint64_t r_unknown[3];
};

static_assert(offsetof(FdeGrallocHandle, prime_fd) == 12, "bad prime_fd offset");
static_assert(offsetof(FdeGrallocHandle, magic) == 52, "bad magic offset");
static_assert(offsetof(FdeGrallocHandle, size) == 60, "bad size offset");
static_assert(offsetof(FdeGrallocHandle, width) == 88, "bad width offset");
static_assert(offsetof(FdeGrallocHandle, height) == 92, "bad height offset");
static_assert(offsetof(FdeGrallocHandle, format) == 96, "bad format offset");
static_assert(offsetof(FdeGrallocHandle, stride) == 100, "bad stride offset");
static_assert(offsetof(FdeGrallocHandle, usage) == 108, "bad usage offset");
static_assert(offsetof(FdeGrallocHandle, pid) == 112, "bad pid offset");
static_assert(offsetof(FdeGrallocHandle, num_planes) == 120, "bad num_planes offset");
static_assert(offsetof(FdeGrallocHandle, plane_strides) == 128, "bad strides offset");
static_assert(offsetof(FdeGrallocHandle, plane_offsets) == 144, "bad offsets offset");
static_assert(offsetof(FdeGrallocHandle, plane_sizes) == 160, "bad sizes offset");
static_assert(offsetof(FdeGrallocHandle, format_modifier) == 176, "bad modifier offset");
static_assert(offsetof(FdeGrallocHandle, d_unknown) == 304, "bad bo offset");
static_assert(sizeof(FdeGrallocHandle) == 336, "bad handle size");

constexpr int kFtg340Magic = 0x03141592;
constexpr uint64_t kFdeGrallocUsage =
        GRALLOC_USAGE_SW_READ_OFTEN | GRALLOC_USAGE_SW_WRITE_OFTEN |
        GRALLOC_USAGE_HW_TEXTURE | GRALLOC_USAGE_HW_COMPOSER;
// FTG340 mapper stores gralloc4 standard metadata in a reserved region mapped
// from the fd at handle offset 16.  getReservedRegionArea() requires the first
// metadata area to be at least 0x440 bytes; use one page.
constexpr uint64_t kGrallocReservedRegionSize = 4096;

int createMetadataRegion() {
    int fd = memfd_create("fde-gralloc-meta", MFD_CLOEXEC);
    if (fd < 0) {
        ALOGW("importDmabufBlock: memfd_create failed: %s", strerror(errno));
        return -1;
    }
    if (ftruncate(fd, (off_t)kGrallocReservedRegionSize) != 0) {
        ALOGW("importDmabufBlock: ftruncate metadata region failed: %s", strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

std::shared_ptr<C2Allocator> getGrallocAllocator() {
    static std::mutex mutex;
    static std::shared_ptr<C2Allocator> allocator;
    std::lock_guard<std::mutex> lock(mutex);
    if (!allocator) {
        std::shared_ptr<C2AllocatorStore> store = GetCodec2PlatformAllocatorStore();
        if (!store) {
            ALOGE("failed to get Codec2 platform allocator store");
            return nullptr;
        }
        c2_status_t err = store->fetchAllocator(
                C2PlatformAllocatorStore::GRALLOC, &allocator);
        if (err != C2_OK || !allocator) {
            ALOGE("failed to fetch gralloc allocator: %d", err);
            allocator.reset();
        }
    }
    return allocator;
}

std::shared_ptr<C2GraphicBlock> importDmabufBlock(const OpenfdeFrame& frame) {
    if (frame.format != FDE_PIXEL_NV12 || frame.fd < 0) {
        return nullptr;
    }
    const uint32_t handleWidth = frame.buffer_width;
    const uint32_t handleHeight = frame.buffer_height;
    const uint32_t stride = frame.stride[0];
    const uint32_t format = HAL_PIXEL_FORMAT_YCBCR_420_888;
    const uint64_t usage = kFdeGrallocUsage;

    if (handleWidth < frame.width || handleHeight < frame.height ||
        stride == 0 || stride != handleWidth) {
        ALOGE("importDmabufBlock: bad geometry %ux%u buf=%ux%u stride=%u",
              frame.width, frame.height, handleWidth, handleHeight, stride);
        return nullptr;
    }
    const uint32_t alignedWidth = (handleWidth + 15u) & ~15u;
    const uint32_t alignedHeight = (handleHeight + 3u) & ~3u;
    const uint64_t lumaSize = (uint64_t)stride * alignedHeight;
    const uint64_t planeSize = (uint64_t)alignedWidth * alignedHeight * 3 / 2;
    if (frame.offset[0] != 0 || (uint64_t)frame.offset[1] !=
            (uint64_t)stride * alignedHeight || frame.size < planeSize) {
        ALOGE("importDmabufBlock: bad NV12 layout off=%u/%u stride=%u size=%" PRIu64,
              frame.offset[0], frame.offset[1], stride, frame.size);
        return nullptr;
    }

    int metaFd = createMetadataRegion();
    const int numFds = metaFd >= 0 ? 2 : 1;
    // Keep the 336-byte handle layout: data[] has 81 ints; fd slots are part
    // of data[], so reduce numInts by the extra fd.
    native_handle_t* raw = native_handle_create(numFds, 81 - numFds);
    if (!raw) {
        ALOGE("importDmabufBlock: native_handle_create failed");
        if (metaFd >= 0) close(metaFd);
        return nullptr;
    }
    memset(raw->data, 0, (raw->numFds + raw->numInts) * sizeof(int));
    auto* h = reinterpret_cast<FdeGrallocHandle*>(raw);
    h->prime_fd = -1;
    // Offset 16 is the reserved-region fd slot in FTG340 private_handle_t.
    // gralloc_manager::release() closes it whenever it is >= 0, so it must
    // be -1 when this handle has no reserved region (otherwise fd 0 gets
    // closed and later dup'ed prime fds can be killed).
    h->fd_runknown = -1;
    int fd = fcntl(frame.fd, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) {
        ALOGE("importDmabufBlock: dup fd failed: %s", strerror(errno));
        if (metaFd >= 0) close(metaFd);
        native_handle_delete(raw);
        return nullptr;
    }
    h->prime_fd = fd;
    if (metaFd >= 0) {
        h->fd_runknown = metaFd;
    }
    h->magic = kFtg340Magic;
    h->size = (int)std::min<uint64_t>(planeSize + 0x40, INT32_MAX);
    h->width = (int)handleWidth;
    h->height = (int)handleHeight;
    h->format = (int)format;
    h->stride = (int)stride;
    h->bpp = 1;
    h->usage = (int)usage;
    h->pid = 0;
    h->num_planes = 2;
    h->padded_height = alignedHeight;
    h->plane_strides[0] = stride;
    h->plane_offsets[0] = frame.offset[0];
    h->plane_sizes[0] = (uint32_t)lumaSize;
    h->plane_strides[1] = stride;
    h->plane_offsets[1] = frame.offset[1];
    h->plane_sizes[1] = (uint32_t)(lumaSize / 2);
    h->reserved_region_size = metaFd >= 0 ? kGrallocReservedRegionSize : 0;
    h->total_size = (uint64_t)h->size + h->reserved_region_size;

    C2Handle* c2h = WrapNativeCodec2GrallocHandle(
            raw, handleWidth, handleHeight, format, usage, stride, 0, 0, 0);
    native_handle_close(raw);
    native_handle_delete(raw);
    if (!c2h) {
        ALOGE("importDmabufBlock: WrapNativeCodec2GrallocHandle failed");
        return nullptr;
    }

    std::shared_ptr<C2Allocator> allocator = getGrallocAllocator();
    if (!allocator) {
        native_handle_close(c2h);
        native_handle_delete(c2h);
        return nullptr;
    }
    std::shared_ptr<C2GraphicAllocation> allocation;
    c2_status_t status = allocator->priorGraphicAllocation(c2h, &allocation);
    if (status != C2_OK || !allocation) {
        ALOGE("importDmabufBlock: priorGraphicAllocation failed: %d", status);
        native_handle_close(c2h);
        native_handle_delete(c2h);
        return nullptr;
    }
    std::shared_ptr<C2GraphicBlock> block =
            _C2BlockFactory::CreateGraphicBlock(allocation);
    if (!block) {
        ALOGE("importDmabufBlock: CreateGraphicBlock failed");
        return nullptr;
    }
    return block;
}

bool copyRowsToPlane(
        C2GraphicView& view, int c2Plane, const uint8_t* src, uint32_t srcStride,
        uint32_t rows, uint32_t cols) {
    const C2PlanarLayout layout = view.layout();
    if (c2Plane < 0 || c2Plane >= layout.numPlanes) {
        return false;
    }
    uint8_t* dst = view.data()[c2Plane];
    if (!dst) {
        return false;
    }
    const int32_t rowInc = layout.planes[c2Plane].rowInc;
    const int32_t colInc = layout.planes[c2Plane].colInc;
    if (rowInc <= 0 || colInc <= 0) {
        return false;
    }
    for (uint32_t y = 0; y < rows; ++y) {
        const uint8_t* srow = src + (size_t)y * srcStride;
        uint8_t* drow = dst + (size_t)y * rowInc;
        if (colInc == 1) {
            memcpy(drow, srow, cols);
        } else {
            for (uint32_t x = 0; x < cols; ++x) {
                drow[(size_t)x * colInc] = srow[x];
            }
        }
    }
    return true;
}

bool copyInterleavedUVToPlanes(
        C2GraphicView& view, const uint8_t* src, uint32_t srcStride,
        uint32_t rows, uint32_t cols) {
    const C2PlanarLayout layout = view.layout();
    if (layout.numPlanes <= C2PlanarLayout::PLANE_V) {
        return false;
    }
    uint8_t* u = view.data()[C2PlanarLayout::PLANE_U];
    uint8_t* v = view.data()[C2PlanarLayout::PLANE_V];
    const int32_t uRowInc = layout.planes[C2PlanarLayout::PLANE_U].rowInc;
    const int32_t uColInc = layout.planes[C2PlanarLayout::PLANE_U].colInc;
    const int32_t vRowInc = layout.planes[C2PlanarLayout::PLANE_V].rowInc;
    const int32_t vColInc = layout.planes[C2PlanarLayout::PLANE_V].colInc;
    if (!u || !v || uRowInc <= 0 || uColInc <= 0 || vRowInc <= 0 || vColInc <= 0) {
        return false;
    }
    for (uint32_t y = 0; y < rows; ++y) {
        const uint8_t* srow = src + (size_t)y * srcStride;
        uint8_t* urow = u + (size_t)y * uRowInc;
        uint8_t* vrow = v + (size_t)y * vRowInc;
        for (uint32_t x = 0; x < cols; ++x) {
            urow[(size_t)x * uColInc] = srow[2 * x];
            vrow[(size_t)x * vColInc] = srow[2 * x + 1];
        }
    }
    return true;
}

bool copyNV12IntoGraphicView(C2GraphicView& view, const OpenfdeFrame& frame) {
    const uint32_t width = frame.width;
    const uint32_t height = frame.height;
    const uint32_t yStride = frame.stride[0];
    const uint32_t uvStride = frame.stride[1] ? frame.stride[1] : yStride;
    const uint32_t cw = (width + 1) / 2;
    const uint32_t ch = (height + 1) / 2;
    if (width == 0 || height == 0 || yStride < width || uvStride < width ||
        frame.offset[0] != 0) {
        return false;
    }
    const uint64_t yEnd = (uint64_t)frame.offset[0] + (uint64_t)yStride * height;
    const uint64_t uvEnd = (uint64_t)frame.offset[1] + (uint64_t)uvStride * ch;
    if (yEnd > frame.size || uvEnd > frame.size) {
        return false;
    }
    const uint8_t* uv = nullptr;
    void* mapped = mmap(nullptr, frame.size, PROT_READ, MAP_SHARED, frame.fd, 0);
    if (mapped == MAP_FAILED) {
        ALOGE("copyNV12IntoGraphicView: mmap frame failed: %s", strerror(errno));
        return false;
    }
    const uint8_t* base = static_cast<const uint8_t*>(mapped);
    bool ok = copyRowsToPlane(view, C2PlanarLayout::PLANE_Y, base + frame.offset[0],
                              yStride, height, width);
    uv = base + frame.offset[1];
    ok &= copyInterleavedUVToPlanes(view, uv, uvStride, ch, cw);
    munmap(mapped, frame.size);
    return ok;
}

}  // namespace

static void fillEmptyWork(const std::unique_ptr<C2Work>& work) {
    work->worklets.front()->output.flags =
            (C2FrameData::flags_t)(work->input.flags & C2FrameData::FLAG_END_OF_STREAM);
    work->worklets.front()->output.buffers.clear();
    work->worklets.front()->output.ordinal = work->input.ordinal;
    work->workletsProcessed = 1u;
    work->result = C2_OK;
}

C2OpenfdeVideoDecodeComponent::C2OpenfdeVideoDecodeComponent(
        const C2OpenfdeComponentInfo* componentInfo,
        const std::shared_ptr<C2OpenfdeVideoDecodeInterface>& intf)
    : SimpleC2Component(
              std::make_shared<SimpleInterface<C2OpenfdeVideoDecodeInterface>>(
                      componentInfo->name, 0, intf)),
      mInfo(componentInfo),
      mIntf(intf),
      mCodec(componentInfo->codec),
      mCodecAlreadyOpened(false),
      mExtradataReady(false),
      mEOSSignalled(false),
      mLoggedUsage(false),
      mFetchTimeoutMs(1500),
      mStallErrorMs(0),
      mDroppedFrames(0) {
    char value[PROPERTY_VALUE_MAX] = {0};
    property_get("vendor.codec2.fetch_timeout_ms", value, "1500");
    mFetchTimeoutMs = atoll(value);
    property_get("vendor.codec2.stall_error_ms", value, "0");
    mStallErrorMs = atoll(value);
    ALOGI("component created: %s (%s) fetchTimeoutMs=%lld stallErrorMs=%lld",
          componentInfo->name, componentInfo->mediaType,
          (long long)mFetchTimeoutMs, (long long)mStallErrorMs);
}

C2OpenfdeVideoDecodeComponent::~C2OpenfdeVideoDecodeComponent() {
    onRelease();
}

c2_status_t C2OpenfdeVideoDecodeComponent::openDecoder() {
    if (mCodecAlreadyOpened) {
        return C2_OK;
    }

    C2StreamPictureSizeInfo::output size(0u, 320, 240);
    c2_status_t err = mIntf->query({&size}, {}, C2_DONT_BLOCK, nullptr);
    if (err != C2_OK) {
        ALOGW("query picture size failed: %d", err);
    }

    if (!mBridge.Connect()) {
        ALOGE("openDecoder: failed to connect to fde-media-service");
        return C2_NO_INIT;
    }
    if (!mBridge.Configure(mCodec, size.width, size.height, mExtradata)) {
        ALOGE("openDecoder: failed to configure decoder %s", mInfo->name);
        mBridge.Close();
        return C2_NO_INIT;
    }

    mExtradataReady = true;
    mCodecAlreadyOpened = true;
    ALOGI("decoder opened: %s %ux%u extradata=%zu", mInfo->name, size.width, size.height,
          mExtradata.size());
    return C2_OK;
}

void C2OpenfdeVideoDecodeComponent::closeDecoder() {
    mBridge.Close();
    mCodecAlreadyOpened = false;
    mExtradataReady = false;
    mEOSSignalled = false;
    mExtradata.clear();
    mPendingWorkQueue.clear();
}

c2_status_t C2OpenfdeVideoDecodeComponent::processCodecConfig(C2ReadView* inBuffer) {
    uint32_t addSize = inBuffer->capacity();
    if (!mExtradataReady) {
        if (mExtradata.size() + addSize > FDE_MEDIA_MAX_EXTRADATA) {
            ALOGE("processCodecConfig: extradata too large (%zu + %u)",
                  mExtradata.size(), addSize);
            return C2_CORRUPTED;
        }
        mExtradata.insert(mExtradata.end(), inBuffer->data(), inBuffer->data() + addSize);
    } else {
        ALOGW("processCodecConfig: decoder already opened, ignoring %u bytes", addSize);
    }
    return C2_OK;
}

c2_status_t C2OpenfdeVideoDecodeComponent::fetchPoolBlockTimed(
        const std::shared_ptr<C2BlockPool>& pool,
        uint32_t width,
        uint32_t height,
        std::shared_ptr<C2GraphicBlock>* block) {
    if (!pool) {
        return C2_BAD_VALUE;
    }
    const C2MemoryUsage usage = {C2MemoryUsage::CPU_READ, C2MemoryUsage::CPU_WRITE};
    if (pool->getAllocatorId() != C2PlatformAllocatorStore::BUFFERQUEUE) {
        return pool->fetchGraphicBlock(width, height, HAL_PIXEL_FORMAT_YCBCR_420_888,
                                       usage, block);
    }
    // SimpleC2Component wraps the output pool into a BlockingBlockPool whose
    // fetchGraphicBlock() loops forever on C2_BLOCKING, deadlocking the decode
    // worker when the app-side consumer stops releasing BufferQueue slots.
    // Fetch from the raw pool directly (GetCodec2BlockPool returns the same
    // connected instance the wrapper holds) so we can apply our own deadline.
    if (!mRawBqPool || mRawBqPool->getLocalId() != pool->getLocalId()) {
        std::shared_ptr<C2BlockPool> raw;
        c2_status_t err = GetCodec2BlockPool(pool->getLocalId(), shared_from_this(), &raw);
        if (err != C2_OK || !raw) {
            // Could not unwrap; fall back to the legacy blocking fetch.
            ALOGW("fetchPoolBlockTimed: raw pool resolve failed err=%d id=%llu",
                  err, (unsigned long long)pool->getLocalId());
            return pool->fetchGraphicBlock(width, height, HAL_PIXEL_FORMAT_YCBCR_420_888,
                                           usage, block);
        }
        mRawBqPool = raw;
    }
    if (mFetchTimeoutMs <= 0) {
        return mRawBqPool->fetchGraphicBlock(width, height, HAL_PIXEL_FORMAT_YCBCR_420_888,
                                             usage, block);
    }
    const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(mFetchTimeoutMs);
    for (;;) {
        c2_status_t err = mRawBqPool->fetchGraphicBlock(
                width, height, HAL_PIXEL_FORMAT_YCBCR_420_888, usage, block);
        if (err != C2_BLOCKING) {
            if (err == C2_OK) {
                mDroppedFrames = 0;
            }
            return err;
        }
        // The raw pool already sleeps ~10ms per C2_BLOCKING iteration, so this
        // loop does not spin the CPU.
        if (std::chrono::steady_clock::now() >= deadline) {
            return C2_TIMED_OUT;
        }
    }
}

c2_status_t C2OpenfdeVideoDecodeComponent::dropFrame(
        const std::unique_ptr<C2Work>& work,
        const OpenfdeFrame& frame) {
    if (mDroppedFrames == 0) {
        mStallStart = std::chrono::steady_clock::now();
    }
    ++mDroppedFrames;
    if (mDroppedFrames == 1 || (mDroppedFrames % 30) == 0) {
        ALOGW("outputFrame: output queue stalled, dropped frame pts=%" PRIu64
              " (%u frames dropped so far)", frame.pts, mDroppedFrames);
    }
    if (mStallErrorMs > 0) {
        const int64_t stallMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - mStallStart).count();
        if (stallMs >= mStallErrorMs) {
            ALOGE("outputFrame: output queue stalled for %lldms, failing work",
                  (long long)stallMs);
            return C2_NO_MEMORY;
        }
    }
    // Complete the matching work with empty output so the pipeline keeps
    // moving instead of deadlocking the decode worker.
    if (work && frame.pts == work->input.ordinal.frameIndex.peeku()) {
        prunePendingWorksUntil(work);
        fillEmptyWork(work);
    } else {
        finish(frame.pts, fillEmptyWork);
    }
    return C2_OK;
}

c2_status_t C2OpenfdeVideoDecodeComponent::outputFrame(
        const std::unique_ptr<C2Work>& work,
        const std::shared_ptr<C2BlockPool>& pool,
        const OpenfdeFrame& frame) {
    c2_status_t err;
    std::vector<std::unique_ptr<C2Param>> configUpdate;
    uint32_t width = frame.width;
    uint32_t height = frame.height;
    if (width == 0 || height == 0) {
        return C2_CORRUPTED;
    }
    const uint64_t consumerUsage = mIntf->getConsumerUsage();
    // Always target the app's BufferQueue pool for surface output.  Consumers
    // such as TTMPlayer's NDK AImageReader are created with usage 0, so
    // consumerUsage cannot distinguish them from a TextureView; BufferQueue
    // slots are reused by the consumer and avoid retaining a fresh external
    // dmabuf/GraphicBuffer (and its fds) for every decoded frame.
    const bool usePoolCopy = pool &&
            pool->getAllocatorId() == C2PlatformAllocatorStore::BUFFERQUEUE;
    if (!mLoggedUsage) {
        mLoggedUsage = true;
        ALOGI("output config: size=%ux%u consumerUsage=0x%" PRIx64
              " poolAlloc=0x%x format=%u poolCopy=%d", width, height,
              consumerUsage, pool ? pool->getAllocatorId() : 0u,
              frame.format, usePoolCopy ? 1 : 0);
    }

#if DEBUG_FRAMES
    ALOGD("outputFrame: pts=%" PRIu64 " %ux%u", frame.pts, width, height);
#endif

    if (width != mIntf->getWidth() || height != mIntf->getHeight()) {
        ALOGI("outputFrame: video params changed - %ux%u", width, height);
        C2StreamPictureSizeInfo::output size(0u, width, height);
        std::vector<std::unique_ptr<C2SettingResult>> failures;
        err = mIntf->config({&size}, C2_MAY_BLOCK, &failures);
        if (err == C2_OK) {
            configUpdate.push_back(C2Param::Copy(size));
        } else {
            ALOGE("outputFrame: config size update failed err=%d", err);
            return C2_CORRUPTED;
        }
    }

    std::shared_ptr<C2Buffer> buffer;
    if (frame.format == FDE_PIXEL_NV12 && usePoolCopy) {
        if (frame.fd < 0 || frame.size == 0) {
            ALOGE("outputFrame: invalid NV12 frame fd=%d size=%" PRIu64,
                  frame.fd, frame.size);
            return C2_CORRUPTED;
        }
        std::shared_ptr<C2GraphicBlock> block;
        err = fetchPoolBlockTimed(pool, width, height, &block);
        if (err == C2_TIMED_OUT) {
            return dropFrame(work, frame);
        }
        if (err != C2_OK) {
            ALOGE("outputFrame: fetchGraphicBlock %ux%u failed err=%d", width, height, err);
            return C2_CORRUPTED;
        }
        C2GraphicView wView = block->map().get();
        err = wView.error();
        if (err != C2_OK) {
            ALOGE("outputFrame: graphic view map failed err=%d", err);
            return C2_CORRUPTED;
        }
        if (!copyNV12IntoGraphicView(wView, frame)) {
            ALOGE("outputFrame: failed to copy NV12 frame into pool block");
            return C2_CORRUPTED;
        }
        buffer = createGraphicBuffer(std::move(block), C2Rect(width, height));
    } else if (frame.format == FDE_PIXEL_NV12) {
        std::shared_ptr<C2GraphicBlock> block = importDmabufBlock(frame);
        if (!block) {
            ALOGE("outputFrame: failed to import NV12 dma-buf %ux%u", width, height);
            return C2_CORRUPTED;
        }
        buffer = createGraphicBuffer(std::move(block), C2Rect(width, height));
    } else if (frame.format == FDE_PIXEL_YUV420P) {
        if (frame.fd < 0 || frame.size == 0) {
            ALOGE("outputFrame: invalid frame fd=%d size=%" PRIu64, frame.fd, frame.size);
            return C2_CORRUPTED;
        }
        std::shared_ptr<C2GraphicBlock> block;
        err = fetchPoolBlockTimed(pool, width, height, &block);
        if (err == C2_TIMED_OUT) {
            return dropFrame(work, frame);
        }
        if (err != C2_OK) {
            ALOGE("outputFrame: fetchGraphicBlock %ux%u failed err=%d", width, height, err);
            return C2_CORRUPTED;
        }
        C2GraphicView wView = block->map().get();
        err = wView.error();
        if (err != C2_OK) {
            ALOGE("outputFrame: graphic view map failed err=%d", err);
            return C2_CORRUPTED;
        }
        void* src = mmap(nullptr, frame.size, PROT_READ, MAP_SHARED, frame.fd, 0);
        if (src == MAP_FAILED) {
            ALOGE("outputFrame: mmap frame failed");
            return C2_CORRUPTED;
        }
        uint32_t cw = (width + 1) / 2;
        uint32_t ch = (height + 1) / 2;
        const uint8_t* base = (const uint8_t*)src;
        bool copied = true;
        copied &= copyRowsToPlane(wView, C2PlanarLayout::PLANE_Y,
                                  base + frame.offset[0], frame.stride[0], height, width);
        copied &= copyRowsToPlane(wView, C2PlanarLayout::PLANE_U,
                                  base + frame.offset[1], frame.stride[1], ch, cw);
        copied &= copyRowsToPlane(wView, C2PlanarLayout::PLANE_V,
                                  base + frame.offset[2], frame.stride[2], ch, cw);
        munmap(src, frame.size);
        if (!copied) {
            ALOGE("outputFrame: failed to copy planes into C2GraphicView");
            return C2_CORRUPTED;
        }
        buffer = createGraphicBuffer(std::move(block), C2Rect(width, height));
    } else {
        ALOGE("outputFrame: unsupported frame format %u", frame.format);
        return C2_CORRUPTED;
    }
    if (!buffer) {
        ALOGE("outputFrame: createGraphicBuffer failed");
        return C2_CORRUPTED;
    }
    buffer->setInfo(mIntf->getPixelFormatInfo());

    if (work && frame.pts == work->input.ordinal.frameIndex.peeku()) {
        prunePendingWorksUntil(work);
        work->worklets.front()->output.configUpdate = std::move(configUpdate);
        work->worklets.front()->output.buffers.clear();
        work->worklets.front()->output.buffers.push_back(buffer);
        work->worklets.front()->output.ordinal = work->input.ordinal;
        work->workletsProcessed = 1u;
        work->result = C2_OK;
    } else {
        auto fillWork = [buffer, &configUpdate, this](const std::unique_ptr<C2Work>& work) {
            popPendingWork(work);
            work->worklets.front()->output.configUpdate = std::move(configUpdate);
            work->worklets.front()->output.flags = (C2FrameData::flags_t)0;
            work->worklets.front()->output.buffers.clear();
            work->worklets.front()->output.buffers.push_back(buffer);
            work->worklets.front()->output.ordinal = work->input.ordinal;
            work->workletsProcessed = 1u;
            work->result = C2_OK;
        };
        finish(frame.pts, fillWork);
    }
    return C2_OK;
}

static bool comparePendingWork(const PendingWork& w1, const PendingWork& w2) {
    return w1.second < w2.second;
}

void C2OpenfdeVideoDecodeComponent::pushPendingWork(const std::unique_ptr<C2Work>& work) {
    uint32_t outputDelay = mIntf->getOutputDelay();
    if (mPendingWorkQueue.size() >= outputDelay) {
        uint32_t newOutputDelay = outputDelay;
        std::vector<std::unique_ptr<C2Param>> configUpdate;
        switch (mCodec) {
            case FDE_CODEC_HEVC:
            case FDE_CODEC_H264:
                if (outputDelay >= 18u) {
                    newOutputDelay = 34u;
                } else if (outputDelay >= 8u) {
                    newOutputDelay = 18u;
                } else {
                    newOutputDelay = 8u;
                }
                break;
            default:
                break;
        }
        if (newOutputDelay != outputDelay) {
            C2PortActualDelayTuning::output delay(newOutputDelay);
            std::vector<std::unique_ptr<C2SettingResult>> failures;
            int err = mIntf->config({&delay}, C2_MAY_BLOCK, &failures);
            if (err == C2_OK) {
                ALOGD("WorkQueue: queue full, output delay set to %u", newOutputDelay);
                configUpdate.push_back(C2Param::Copy(delay));
            } else {
                ALOGE("WorkQueue: output delay update to %u failed err=%d", newOutputDelay, err);
            }
        }
        auto fillEmptyWorkWithConfigUpdate = [&configUpdate](const std::unique_ptr<C2Work>& work) {
            fillEmptyWork(work);
            work->worklets.front()->output.configUpdate = std::move(configUpdate);
        };
        finish(mPendingWorkQueue.front().first, fillEmptyWorkWithConfigUpdate);
        mPendingWorkQueue.pop_front();
    }
    mPendingWorkQueue.push_back(PendingWork(work->input.ordinal.frameIndex.peeku(),
                                            work->input.ordinal.timestamp.peeku()));
    std::sort(mPendingWorkQueue.begin(), mPendingWorkQueue.end(), comparePendingWork);
}

void C2OpenfdeVideoDecodeComponent::popPendingWork(const std::unique_ptr<C2Work>& work) {
    uint64_t index = work->input.ordinal.frameIndex.peeku();
    auto it = std::find_if(mPendingWorkQueue.begin(), mPendingWorkQueue.end(),
                           [index](const PendingWork& pWork) { return index == pWork.first; });
    if (it != mPendingWorkQueue.end()) {
        mPendingWorkQueue.erase(it);
    }
    prunePendingWorksUntil(work);
}

void C2OpenfdeVideoDecodeComponent::prunePendingWorksUntil(
        const std::unique_ptr<C2Work>& work) {
    while (mPendingWorkQueue.size() > 0 &&
           mPendingWorkQueue.front().second < work->input.ordinal.timestamp.peeku()) {
        finish(mPendingWorkQueue.front().first, fillEmptyWork);
        mPendingWorkQueue.pop_front();
    }
}

c2_status_t C2OpenfdeVideoDecodeComponent::onInit() {
    ALOGD("onInit");
    return C2_OK;
}

c2_status_t C2OpenfdeVideoDecodeComponent::onStop() {
    ALOGD("onStop");
    return C2_OK;
}

void C2OpenfdeVideoDecodeComponent::onReset() {
    ALOGD("onReset");
    closeDecoder();
}

void C2OpenfdeVideoDecodeComponent::onRelease() {
    ALOGD("onRelease");
    closeDecoder();
}

c2_status_t C2OpenfdeVideoDecodeComponent::onFlush_sm() {
    ALOGD("onFlush_sm");
    if (mCodecAlreadyOpened) {
        mBridge.Flush();
        mEOSSignalled = false;
    }
    return C2_OK;
}

void C2OpenfdeVideoDecodeComponent::process(
        const std::unique_ptr<C2Work>& work,
        const std::shared_ptr<C2BlockPool>& pool) {
    size_t inSize = 0u;
    bool eos = (work->input.flags & C2FrameData::FLAG_END_OF_STREAM);
    C2ReadView rView = mDummyReadView;
    bool hasInputBuffer = false;

    if (!work->input.buffers.empty()) {
        rView = work->input.buffers[0]->data().linearBlocks().front().map().get();
        inSize = rView.capacity();
        hasInputBuffer = true;
    }

#if DEBUG_FRAMES
    ALOGD("process: flags=%08x ts=%" PRIu64 " idx=%" PRIu64 " inSize=%zu",
          work->input.flags, work->input.ordinal.timestamp.peeku(),
          work->input.ordinal.frameIndex.peeku(), inSize);
#endif

    if (mEOSSignalled) {
        ALOGE("process: ignoring work while EOS reached");
        work->workletsProcessed = 0u;
        work->result = C2_BAD_VALUE;
        return;
    }

    if (hasInputBuffer && rView.error()) {
        ALOGE("process: read view map failed err=%d", rView.error());
        work->workletsProcessed = 0u;
        work->result = rView.error();
        return;
    }

    work->result = C2_OK;
    work->worklets.front()->output.flags = (C2FrameData::flags_t)0;
    work->workletsProcessed = 0u;

    if (inSize || (eos && mCodecAlreadyOpened)) {
        c2_status_t err = C2_OK;

        if (work->input.flags & C2FrameData::FLAG_CODEC_CONFIG) {
            work->workletsProcessed = 1u;
            work->result = processCodecConfig(&rView);
            return;
        }

        if (!mCodecAlreadyOpened) {
            err = openDecoder();
            if (err != C2_OK) {
                work->workletsProcessed = 1u;
                work->result = err;
                return;
            }
        }

        std::vector<std::unique_ptr<OpenfdeFrame>> frames;
        bool ok = true;
        if (inSize > 0) {
            ok = mBridge.SendPacket(rView.data(), inSize,
                                    (uint64_t)work->input.ordinal.frameIndex.peekll(), 0,
                                    &frames);
        } else if (eos) {
            ok = mBridge.Drain(&frames);
        }
        if (!ok) {
            ALOGE("process: bridge decode failed (inSize=%zu eos=%d)", inSize, eos);
            work->workletsProcessed = 1u;
            work->result = C2_CORRUPTED;
            return;
        }
        for (const auto& frame : frames) {
            err = outputFrame(work, pool, *frame);
            if (err != C2_OK) {
                work->workletsProcessed = 1u;
                work->result = err;
                return;
            }
        }
    }

    if (eos) {
        mEOSSignalled = true;
        work->worklets.front()->output.flags = C2FrameData::FLAG_END_OF_STREAM;
        work->workletsProcessed = 1u;
    }

    if (work->workletsProcessed == 0u) {
        pushPendingWork(work);
    }
}

c2_status_t C2OpenfdeVideoDecodeComponent::drain(
        uint32_t drainMode,
        const std::shared_ptr<C2BlockPool>& pool) {
    ALOGD("drain: mode=%u", drainMode);
    if (drainMode == NO_DRAIN) {
        return C2_OK;
    }
    if (drainMode == DRAIN_CHAIN) {
        return C2_OMITTED;
    }
    if (!mCodecAlreadyOpened) {
        return C2_OK;
    }
    std::vector<std::unique_ptr<OpenfdeFrame>> frames;
    if (!mBridge.Drain(&frames)) {
        ALOGE("drain: bridge drain failed");
        return C2_CORRUPTED;
    }
    for (const auto& frame : frames) {
        outputFrame(nullptr, pool, *frame);
    }
    return C2_OK;
}

}  // namespace android
