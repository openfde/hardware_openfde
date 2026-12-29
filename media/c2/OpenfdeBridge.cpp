/* SPDX-License-Identifier: Apache-2.0 */
#define LOG_TAG "C2OpenfdeBr"

#include "OpenfdeBridge.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <log/log.h>

namespace android {

namespace {

constexpr const char* kSocketPaths[] = {
    "/sockets/fde-media.sock",
    "/var/lib/fde/sockets/fde-media.sock",
};

int connect_socket() {
    int fd = -1;
    for (const char* path : kSocketPaths) {
        if (access(path, F_OK) != 0) {
            continue;
        }
        fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) {
            return -1;
        }
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
        if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0) {
            ALOGI("connected to %s", path);
            return fd;
        }
        ALOGW("connect(%s) failed: %s", path, strerror(errno));
        close(fd);
        fd = -1;
    }
    return -1;
}

bool send_all(int fd, const void* data, size_t len) {
    const uint8_t* p = (const uint8_t*)data;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        p += n;
        len -= (size_t)n;
    }
    return true;
}

bool read_exact(int fd, void* dst, size_t len) {
    uint8_t* p = (uint8_t*)dst;
    while (len > 0) {
        ssize_t n = recv(fd, p, len, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        p += n;
        len -= (size_t)n;
    }
    return true;
}

bool read_hello(int fd, uint32_t* caps, std::string* info) {
    uint8_t buf[sizeof(FdeMsgHeader) + sizeof(FdeHello)];
    if (!read_exact(fd, buf, sizeof(buf))) {
        return false;
    }
    FdeMsgHeader hdr;
    memcpy(&hdr, buf, sizeof(hdr));
    if (hdr.magic != FDE_MEDIA_PROTO_MAGIC || hdr.type != FDE_MSG_HELLO ||
        hdr.payload_size != sizeof(FdeHello)) {
        ALOGE("invalid HELLO magic=0x%x type=%u size=%u", hdr.magic, hdr.type, hdr.payload_size);
        return false;
    }
    FdeHello hello;
    memcpy(&hello, buf + sizeof(hdr), sizeof(hello));
    hello.info[sizeof(hello.info) - 1] = '\0';
    if (hello.version < FDE_MEDIA_PROTO_VERSION) {
        ALOGE("fde-media-service protocol version %u is too old (need %u)",
              hello.version, FDE_MEDIA_PROTO_VERSION);
        return false;
    }
    if (caps) *caps = hello.caps;
    if (info) *info = hello.info;
    return true;
}

}  // namespace

OpenfdeFrame::~OpenfdeFrame() {
    if (fd >= 0) {
        close(fd);
        fd = -1;
    }
}

OpenfdeBridge::~OpenfdeBridge() {
    Close();
}

uint32_t OpenfdeBridge::ProbeCaps(std::string* info) {
    int fd = connect_socket();
    if (fd < 0) {
        return 0;
    }
    struct timeval tv;
    tv.tv_sec = 2;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    uint32_t caps = 0;
    bool ok = read_hello(fd, &caps, info);
    close(fd);
    if (!ok) {
        ALOGW("failed to read HELLO from fde-media-service");
        return 0;
    }
    return caps;
}

bool OpenfdeBridge::Connect() {
    Close();
    int fd = connect_socket();
    if (fd < 0) {
        ALOGE("fde-media-service is not reachable");
        return false;
    }
    struct timeval tv;
    tv.tv_sec = 5;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    uint32_t caps = 0;
    std::string info;
    if (!read_hello(fd, &caps, &info)) {
        ALOGE("failed to read HELLO from fde-media-service");
        close(fd);
        return false;
    }
    mFd = fd;
    mCaps = caps;
    ALOGI("bridge connected: caps=0x%x info=%s", mCaps, info.c_str());
    return true;
}

void OpenfdeBridge::Close() {
    if (mFd >= 0) {
        close(mFd);
        mFd = -1;
    }
    mCaps = 0;
}

bool OpenfdeBridge::SendMessage(uint32_t type, const void* payload, uint32_t size) {
    if (mFd < 0) return false;
    FdeMsgHeader hdr;
    hdr.magic = FDE_MEDIA_PROTO_MAGIC;
    hdr.type = type;
    hdr.payload_size = size;
    hdr.flags = 0;
    if (!send_all(mFd, &hdr, sizeof(hdr))) {
        ALOGE("send header type=%u failed: %s", type, strerror(errno));
        return false;
    }
    if (size && payload) {
        if (!send_all(mFd, payload, size)) {
            ALOGE("send payload type=%u size=%u failed: %s", type, size, strerror(errno));
            return false;
        }
    }
    return true;
}

bool OpenfdeBridge::RecvMessage(FdeMsgHeader* hdr, std::vector<uint8_t>* payload, int* outFd) {
    *outFd = -1;
    if (mFd < 0) return false;
    uint8_t buf[4096];
    struct iovec iov;
    iov.iov_base = buf;
    iov.iov_len = sizeof(buf);
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    char cbuf[CMSG_SPACE(sizeof(int) * 4)];
    memset(cbuf, 0, sizeof(cbuf));
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);

    ssize_t n;
    do {
        n = recvmsg(mFd, &msg, 0);
    } while (n < 0 && errno == EINTR);
    if (n <= 0) {
        ALOGE("recvmsg failed: %s", n < 0 ? strerror(errno) : "EOF");
        return false;
    }
    for (struct cmsghdr* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
            size_t cnt = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            int fds[4];
            if (cnt > 4) cnt = 4;
            memcpy(fds, CMSG_DATA(c), cnt * sizeof(int));
            for (size_t i = 0; i < cnt; ++i) {
                int f = fds[i];
                fcntl(f, F_SETFD, FD_CLOEXEC);
                if (i == 0 && *outFd < 0) *outFd = f;
                else close(f);
            }
        }
    }

    size_t got = (size_t)n;
    if (got < sizeof(FdeMsgHeader)) {
        if (!read_exact(mFd, buf + got, sizeof(FdeMsgHeader) - got)) return false;
        got = sizeof(FdeMsgHeader);
    }
    memcpy(hdr, buf, sizeof(*hdr));
    if (hdr->magic != FDE_MEDIA_PROTO_MAGIC) {
        ALOGE("bad magic 0x%08x", hdr->magic);
        if (*outFd >= 0) {
            close(*outFd);
            *outFd = -1;
        }
        return false;
    }
    if (hdr->payload_size > 64u * 1024u * 1024u) {
        ALOGE("payload too large: %u", hdr->payload_size);
        if (*outFd >= 0) {
            close(*outFd);
            *outFd = -1;
        }
        return false;
    }
    payload->resize(hdr->payload_size);
    size_t have = got - sizeof(FdeMsgHeader);
    if (have > payload->size()) have = payload->size();
    if (have) memcpy(payload->data(), buf + sizeof(FdeMsgHeader), have);
    if (payload->size() > have) {
        if (!read_exact(mFd, payload->data() + have, payload->size() - have)) {
            if (*outFd >= 0) {
                close(*outFd);
                *outFd = -1;
            }
            return false;
        }
    }
    return true;
}

bool OpenfdeBridge::Configure(uint32_t codec, uint32_t width, uint32_t height,
                              const std::vector<uint8_t>& extradata) {
    if (extradata.size() > FDE_MEDIA_MAX_EXTRADATA) {
        ALOGE("extradata too large: %zu", extradata.size());
        return false;
    }
    std::vector<uint8_t> buf(sizeof(FdeConfig) + extradata.size());
    FdeConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.codec = codec;
    cfg.width = width;
    cfg.height = height;
    cfg.extradata_size = (uint32_t)extradata.size();
    memcpy(buf.data(), &cfg, sizeof(cfg));
    if (!extradata.empty()) {
        memcpy(buf.data() + sizeof(cfg), extradata.data(), extradata.size());
    }
    if (!SendMessage(FDE_MSG_CONFIG, buf.data(), (uint32_t)buf.size())) {
        return false;
    }
    FdeMsgHeader hdr;
    std::vector<uint8_t> payload;
    int fd = -1;
    if (!RecvMessage(&hdr, &payload, &fd)) {
        return false;
    }
    if (fd >= 0) close(fd);
    if (hdr.type != FDE_MSG_CONFIG_OK) {
        ALOGE("CONFIG failed: type=%u", hdr.type);
        return false;
    }
    return true;
}

bool OpenfdeBridge::ReadFramesUntilDone(std::vector<std::unique_ptr<OpenfdeFrame>>* frames) {
    while (true) {
        FdeMsgHeader hdr;
        std::vector<uint8_t> payload;
        int fd = -1;
        if (!RecvMessage(&hdr, &payload, &fd)) {
            return false;
        }
        if (hdr.type == FDE_MSG_FRAME) {
            if (payload.size() < sizeof(FdeFrame) || fd < 0) {
                ALOGE("bad FRAME message: size=%zu fd=%d", payload.size(), fd);
                if (fd >= 0) close(fd);
                return false;
            }
            FdeFrame fr;
            memcpy(&fr, payload.data(), sizeof(fr));
            if (fr.format != FDE_PIXEL_YUV420P && fr.format != FDE_PIXEL_NV12) {
                ALOGE("unsupported pixel format %u", fr.format);
                close(fd);
                return false;
            }
            if (fr.width == 0 || fr.height == 0 ||
                fr.buffer_width < fr.width || fr.buffer_height < fr.height ||
                fr.stride[0] == 0 || fr.size == 0) {
                ALOGE("invalid FRAME geometry %ux%u buf %ux%u stride=%u size=%llu",
                      fr.width, fr.height, fr.buffer_width, fr.buffer_height,
                      fr.stride[0], (unsigned long long)fr.size);
                close(fd);
                return false;
            }
            auto frame = std::make_unique<OpenfdeFrame>();
            frame->pts = fr.pts;
            frame->format = fr.format;
            frame->width = fr.width;
            frame->height = fr.height;
            frame->buffer_width = fr.buffer_width;
            frame->buffer_height = fr.buffer_height;
            for (int i = 0; i < 3; ++i) {
                frame->stride[i] = fr.stride[i];
                frame->offset[i] = fr.offset[i];
            }
            frame->size = fr.size;
            frame->fd = fd;
            frames->push_back(std::move(frame));
        } else if (hdr.type == FDE_MSG_DONE || hdr.type == FDE_MSG_FLUSH_OK) {
            if (payload.size() >= sizeof(FdeDone)) {
                FdeDone done;
                memcpy(&done, payload.data(), sizeof(done));
                if (done.status != 0) {
                    ALOGE("service returned status=%d", done.status);
                    return false;
                }
            }
            return true;
        } else if (hdr.type == FDE_MSG_ERROR) {
            ALOGE("service error (payload size=%zu)", payload.size());
            return false;
        } else {
            ALOGE("unexpected message type=%u", hdr.type);
            return false;
        }
    }
}

bool OpenfdeBridge::SendPacket(const uint8_t* data, size_t size, uint64_t pts, uint32_t flags,
                               std::vector<std::unique_ptr<OpenfdeFrame>>* frames) {
    if (size > FDE_MEDIA_MAX_PACKET) {
        ALOGE("packet too large: %zu", size);
        return false;
    }
    std::vector<uint8_t> buf(sizeof(FdePacket) + size);
    FdePacket pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.pts = pts;
    pkt.flags = flags;
    pkt.data_size = (uint32_t)size;
    memcpy(buf.data(), &pkt, sizeof(pkt));
    if (size) memcpy(buf.data() + sizeof(pkt), data, size);
    if (!SendMessage(FDE_MSG_PACKET, buf.data(), (uint32_t)buf.size())) {
        return false;
    }
    return ReadFramesUntilDone(frames);
}

bool OpenfdeBridge::Drain(std::vector<std::unique_ptr<OpenfdeFrame>>* frames) {
    if (!SendMessage(FDE_MSG_DRAIN, nullptr, 0)) {
        return false;
    }
    return ReadFramesUntilDone(frames);
}

bool OpenfdeBridge::Flush() {
    if (!SendMessage(FDE_MSG_FLUSH, nullptr, 0)) {
        return false;
    }
    while (true) {
        FdeMsgHeader hdr;
        std::vector<uint8_t> payload;
        int fd = -1;
        if (!RecvMessage(&hdr, &payload, &fd)) {
            return false;
        }
        if (fd >= 0) close(fd);
        if (hdr.type == FDE_MSG_FLUSH_OK || hdr.type == FDE_MSG_DONE) {
            return true;
        }
        ALOGE("unexpected flush response type=%u", hdr.type);
        return false;
    }
}

}  // namespace android
