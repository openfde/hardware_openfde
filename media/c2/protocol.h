/* SPDX-License-Identifier: Apache-2.0 */
/*
 * FDE media bridge protocol (host fde-media-service <-> Android Codec2 HAL).
 *
 * The socket is an SOCK_STREAM Unix domain socket.  Control messages are
 * exchanged as a FdeMsgHeader followed by a type specific payload.  Decoded
 * frames are transferred through SCM_RIGHTS.  The frame payload describes
 * either a zero-copy NV12 dma-buf (FDE_PIXEL_NV12) exported by the VA-API
 * driver, or a CPU fallback planar YUV420P memfd (FDE_PIXEL_YUV420P).
 */
#ifndef FDE_MEDIA_PROTOCOL_H
#define FDE_MEDIA_PROTOCOL_H

#include <stdint.h>

#define FDE_MEDIA_PROTO_MAGIC   0x4644454Du /* 'FDEM' */
#define FDE_MEDIA_PROTO_VERSION 2u

#define FDE_MEDIA_DEFAULT_SOCKET "/var/lib/fde/sockets/fde-media.sock"

/* Upper bounds used to reject corrupted messages. */
#define FDE_MEDIA_MAX_EXTRADATA (1024u * 1024u)
#define FDE_MEDIA_MAX_PACKET    (32u * 1024u * 1024u)

enum FdeMsgType : uint32_t {
    FDE_MSG_HELLO     = 1,  /* server -> client: FdeHello */
    FDE_MSG_CONFIG    = 2,  /* client -> server: FdeConfig + extradata */
    FDE_MSG_CONFIG_OK = 3,  /* server -> client: FdeConfigOk */
    FDE_MSG_PACKET    = 4,  /* client -> server: FdePacket + bitstream */
    FDE_MSG_DRAIN     = 5,  /* client -> server: drain decoder (no payload) */
    FDE_MSG_FRAME     = 6,  /* server -> client: FdeFrame + one memfd */
    FDE_MSG_DONE      = 7,  /* server -> client: FdeDone (end of packet/drain) */
    FDE_MSG_FLUSH     = 8,  /* client -> server: flush decoder (no payload) */
    FDE_MSG_FLUSH_OK  = 9,  /* server -> client: FdeDone */
    FDE_MSG_ERROR     = 10, /* server -> client: FdeDone + optional text */
};

enum FdeCodecId : uint32_t {
    FDE_CODEC_H264  = 1,
    FDE_CODEC_HEVC  = 2,
    FDE_CODEC_VP9   = 3,
    FDE_CODEC_MPEG2 = 4,
    FDE_CODEC_AV1   = 5,
    FDE_CODEC_JPEG  = 6,
};

#define FDE_CAP_H264  (1u << 0)
#define FDE_CAP_HEVC  (1u << 1)
#define FDE_CAP_VP9   (1u << 2)
#define FDE_CAP_MPEG2 (1u << 3)
#define FDE_CAP_AV1   (1u << 4)
#define FDE_CAP_JPEG  (1u << 5)

#define FDE_PIXEL_YUV420P 1u  /* memfd: planar Y, U, V (CPU fallback) */
#define FDE_PIXEL_NV12    2u  /* dma-buf: single NV12 object (zero-copy) */

#define FDE_PKT_FLAG_KEYFRAME 1u

struct FdeMsgHeader {
    uint32_t magic;
    uint32_t type;
    uint32_t payload_size;
    uint32_t flags;
};

struct FdeHello {
    uint32_t version;
    uint32_t caps;
    char info[128];
};

struct FdeConfig {
    uint32_t codec;
    uint32_t width;
    uint32_t height;
    uint32_t extradata_size;
};

struct FdeConfigOk {
    uint32_t width;
    uint32_t height;
    uint32_t reserved[2];
};

struct FdePacket {
    uint64_t pts;
    uint32_t flags;
    uint32_t data_size;
};

struct FdeFrame {
    uint64_t pts;
    uint32_t format;
    uint32_t width;          /* visible picture width */
    uint32_t height;         /* visible picture height */
    uint32_t buffer_width;   /* allocated width (NV12: Y/UV pitch in pixels) */
    uint32_t buffer_height;  /* allocated height (aligned) */
    uint32_t stride[3];
    uint32_t offset[3];
    uint64_t size;
};

struct FdeDone {
    int32_t status;
    uint32_t flags;
    uint64_t pts;
};

#endif /* FDE_MEDIA_PROTOCOL_H */
