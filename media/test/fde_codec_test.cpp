// SPDX-License-Identifier: Apache-2.0
// Minimal NDK MediaCodec + ImageReader surface decode test for OpenFDE HAL.
#include <android/log.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaExtractor.h>
#include <media/NdkMediaFormat.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#define TAG "fde_codec_test"
#define LOGI(...) fprintf(stdout, "I/%s: ", TAG), fprintf(stdout, __VA_ARGS__), fprintf(stdout, "\n")
#define LOGE(...) fprintf(stderr, "E/%s: ", TAG), fprintf(stderr, __VA_ARGS__), fprintf(stderr, "\n")

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <video-file> [max-frames]\n", argv[0]);
        return 2;
    }
    const char* path = argv[1];
    int maxFrames = argc > 2 ? atoi(argv[2]) : 0;

    AMediaExtractor* extractor = AMediaExtractor_new();
    if (!extractor) return 1;
    int vfd = open(path, O_RDONLY);
    struct stat stbuf;
    if (vfd < 0 || fstat(vfd, &stbuf) != 0 ||
        AMediaExtractor_setDataSourceFd(extractor, vfd, 0, stbuf.st_size) != AMEDIA_OK) {
        LOGE("setDataSourceFd(%s) failed", path);
        return 1;
    }
    size_t numTracks = AMediaExtractor_getTrackCount(extractor);
    size_t videoTrack = numTracks;
    std::string mime;
    int32_t width = 0, height = 0;
    AMediaFormat* format = nullptr;
    for (size_t i = 0; i < numTracks; ++i) {
        AMediaFormat* f = AMediaExtractor_getTrackFormat(extractor, i);
        if (!f) continue;
        const char* m = nullptr;
        if (AMediaFormat_getString(f, AMEDIAFORMAT_KEY_MIME, &m) && m && strncmp(m, "video/", 6) == 0) {
            AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_WIDTH, &width);
            AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_HEIGHT, &height);
            mime = m;
            format = f;
            videoTrack = i;
            break;
        }
        AMediaFormat_delete(f);
    }
    if (videoTrack == numTracks || !format) {
        LOGE("no video track");
        return 1;
    }
    LOGI("track=%zu mime=%s %dx%d", videoTrack, mime.c_str(), width, height);
    if (AMediaExtractor_selectTrack(extractor, videoTrack) != AMEDIA_OK) {
        LOGE("selectTrack failed");
        return 1;
    }

    AImageReader* reader = nullptr;
    media_status_t st = AImageReader_new(width, height, AIMAGE_FORMAT_YUV_420_888, 6, &reader);
    if (st != AMEDIA_OK || !reader) {
        LOGE("AImageReader_new failed: %d", (int)st);
        return 1;
    }
    ANativeWindow* window = nullptr;
    st = AImageReader_getWindow(reader, &window);
    if (st != AMEDIA_OK || !window) {
        LOGE("AImageReader_getWindow failed: %d", (int)st);
        return 1;
    }

    AMediaCodec* codec = AMediaCodec_createDecoderByType(mime.c_str());
    if (!codec) {
        LOGE("AMediaCodec_createDecoderByType(%s) failed", mime.c_str());
        return 1;
    }
    char* codecName = nullptr;
    AMediaCodec_getName(codec, &codecName);
    LOGI("codec=%s", codecName ? codecName : "?");
    if (codecName) AMediaCodec_releaseName(codec, codecName);

    st = AMediaCodec_configure(codec, format, window, nullptr, 0);
    if (st != AMEDIA_OK) {
        LOGE("AMediaCodec_configure failed: %d", (int)st);
        return 1;
    }
    st = AMediaCodec_start(codec);
    if (st != AMEDIA_OK) {
        LOGE("AMediaCodec_start failed: %d", (int)st);
        return 1;
    }

    int outputs = 0;
    int images = 0;
    int imageWidth = 0, imageHeight = 0;
    bool inputDone = false;
    bool outputDone = false;
    std::vector<uint8_t> sampleBuf;

    auto drainImages = [&]() {
        AImage* image = nullptr;
        while (AImageReader_acquireNextImage(reader, &image) == AMEDIA_OK && image) {
            int32_t w = 0, h = 0;
            AImage_getWidth(image, &w);
            AImage_getHeight(image, &h);
            if (images == 0) {
                imageWidth = w;
                imageHeight = h;
                uint8_t* y = nullptr;
                int32_t len = 0;
                if (AImage_getPlaneData(image, 0, &y, &len) == AMEDIA_OK && y && len > 0) {
                    long sum = 0;
                    int step = len > 4096 ? len / 1024 : 1;
                    for (int32_t i = 0; i < len; i += step) sum += y[i];
                    LOGI("first image Y plane len=%d sample_sum=%ld", len, sum);
                }
                uint8_t* u = nullptr;
                uint8_t* v = nullptr;
                int32_t ulen = 0, vlen = 0, ustride = 0, vstride = 0;
                int32_t upix = 0, vpix = 0;
                if (AImage_getPlaneData(image, 1, &u, &ulen) == AMEDIA_OK &&
                    AImage_getPlaneData(image, 2, &v, &vlen) == AMEDIA_OK &&
                    AImage_getPlanePixelStride(image, 1, &upix) == AMEDIA_OK &&
                    AImage_getPlanePixelStride(image, 2, &vpix) == AMEDIA_OK &&
                    AImage_getPlaneRowStride(image, 1, &ustride) == AMEDIA_OK &&
                    AImage_getPlaneRowStride(image, 2, &vstride) == AMEDIA_OK &&
                    u && v && upix > 0 && vpix > 0 && ustride > 0 && vstride > 0 && w > 0 && h > 0) {
                    long usum = 0, vsum = 0;
                    int cw = w / 2, ch = h / 2;
                    for (int i = 0; i < 1024; ++i) {
                        int col = (i * cw) / 1024;
                        int row = (i * ch) / 1024;
                        int32_t uoff = row * ustride + col * upix;
                        int32_t voff = row * vstride + col * vpix;
                        if (uoff < ulen && voff < vlen) {
                            usum += u[uoff];
                            vsum += v[voff];
                        }
                    }
                    LOGI("first image UV planes u_len=%d v_len=%d u_pix=%d v_pix=%d "
                         "u_row=%d v_row=%d sample_sum=%ld/%ld",
                         ulen, vlen, upix, vpix, ustride, vstride, usum, vsum);
                }
            }
            images++;
            AImage_delete(image);
            image = nullptr;
        }
    };

    auto acquireImages = [&]() { drainImages(); };

    while (!outputDone) {
        if (!inputDone) {
            ssize_t inIdx = AMediaCodec_dequeueInputBuffer(codec, 0);
            if (inIdx >= 0) {
                size_t inSize = 0;
                uint8_t* inBuf = AMediaCodec_getInputBuffer(codec, (size_t)inIdx, &inSize);
                ssize_t sampleSize = AMediaExtractor_readSampleData(extractor, inBuf, inSize);
                if (sampleSize < 0) {
                    AMediaCodec_queueInputBuffer(codec, (size_t)inIdx, 0, 0, 0,
                                                 AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
                    inputDone = true;
                } else {
                    int64_t pts = AMediaExtractor_getSampleTime(extractor);
                    AMediaCodec_queueInputBuffer(codec, (size_t)inIdx, 0, (size_t)sampleSize,
                                                 pts, 0);
                    AMediaExtractor_advance(extractor);
                }
            }
        }

        AMediaCodecBufferInfo info;
        memset(&info, 0, sizeof(info));
        ssize_t outIdx = AMediaCodec_dequeueOutputBuffer(codec, &info, 10000);
        if (outIdx >= 0) {
            bool eos = (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
            outputs++;
            if (outputs <= 3) {
                LOGI("output #%d size=%d flags=0x%x pts=%lld", outputs, info.size, info.flags,
                     (long long)info.presentationTimeUs);
            }
            AMediaCodec_releaseOutputBuffer(codec, (size_t)outIdx, true /* render */);
            acquireImages();
            if (maxFrames > 0 && outputs >= maxFrames) {
                break;
            }
            if (eos) {
                outputDone = true;
            }
        } else if (outIdx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            AMediaFormat* outFmt = AMediaCodec_getOutputFormat(codec);
            const char* str = outFmt ? AMediaFormat_toString(outFmt) : nullptr;
            if (str) LOGI("output format: %s", str);
            if (outFmt) AMediaFormat_delete(outFmt);
        } else if (outIdx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
            // ignore
        } else if (outIdx != AMEDIA_ERROR_UNKNOWN && outIdx != -EAGAIN) {
            // -10000 (AMEDIACODEC_INFO_TRY_AGAIN_LATER) etc.
            if (outIdx != -10000) {
                LOGI("dequeueOutputBuffer returned %zd", outIdx);
            }
        }
    }

    // Drain remaining images.
    for (int i = 0; i < 100 && images < outputs; ++i) {
        acquireImages();
        if (images >= outputs) break;
        usleep(5000);
    }

    LOGI("GETFRAMES outputs=%d images=%d image_size=%dx%d", outputs, images, imageWidth, imageHeight);

    AMediaCodec_stop(codec);
    AMediaCodec_delete(codec);
    AMediaFormat_delete(format);
    AMediaExtractor_delete(extractor);
    AImageReader_delete(reader);
    return (outputs > 0 && images > 0) ? 0 : 1;
}
