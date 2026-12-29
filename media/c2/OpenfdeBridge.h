/* SPDX-License-Identifier: Apache-2.0 */
#ifndef OPENFDE_MEDIA_BRIDGE_H
#define OPENFDE_MEDIA_BRIDGE_H

#include <stdint.h>
#include <sys/types.h>

#include <memory>
#include <string>
#include <vector>

#include "protocol.h"

namespace android {

struct OpenfdeFrame {
    uint64_t pts = 0;
    uint32_t format = 0;          // FDE_PIXEL_YUV420P or FDE_PIXEL_NV12
    uint32_t width = 0;           // visible width
    uint32_t height = 0;          // visible height
    uint32_t buffer_width = 0;    // allocated width (NV12: Y/UV pitch)
    uint32_t buffer_height = 0;   // allocated height (aligned)
    uint32_t stride[3] = {0, 0, 0};
    uint32_t offset[3] = {0, 0, 0};
    uint64_t size = 0;
    int fd = -1;

    OpenfdeFrame() = default;
    OpenfdeFrame(const OpenfdeFrame&) = delete;
    OpenfdeFrame& operator=(const OpenfdeFrame&) = delete;
    ~OpenfdeFrame();
};

/*
 * Client side of the FDE media bridge (Android -> Linux fde-media-service).
 *
 * The socket lives in the FDE shared sockets directory, mounted at /sockets
 * inside the Waydroid container.
 */
class OpenfdeBridge {
public:
    OpenfdeBridge() = default;
    ~OpenfdeBridge();

    // Probe the host service capabilities without keeping a session open.
    static uint32_t ProbeCaps(std::string* info = nullptr);

    bool Connect();
    void Close();
    bool IsConnected() const { return mFd >= 0; }
    uint32_t caps() const { return mCaps; }

    bool Configure(uint32_t codec, uint32_t width, uint32_t height,
                   const std::vector<uint8_t>& extradata);
    bool SendPacket(const uint8_t* data, size_t size, uint64_t pts, uint32_t flags,
                    std::vector<std::unique_ptr<OpenfdeFrame>>* frames);
    bool Drain(std::vector<std::unique_ptr<OpenfdeFrame>>* frames);
    bool Flush();

private:
    bool SendMessage(uint32_t type, const void* payload, uint32_t size);
    bool RecvMessage(FdeMsgHeader* hdr, std::vector<uint8_t>* payload, int* fd);
    bool ReadFramesUntilDone(std::vector<std::unique_ptr<OpenfdeFrame>>* frames);

    int mFd = -1;
    uint32_t mCaps = 0;
};

}  // namespace android

#endif  // OPENFDE_MEDIA_BRIDGE_H
