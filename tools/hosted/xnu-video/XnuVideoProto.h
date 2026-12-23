// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared wire protocol between guest kext (kexts/XnuVideo) and Linux host daemon (tools/hosted/xnu-video/xnu-videod)
// over FKI byte channel 3 (/dev/xnu-chan3).
#pragma once
#include <stdint.h>

#define XNUVID_MAGIC            0x56444956u // "VIDV"
#define XNUVID_PROTO_VERSION    1u
#define XNUVID_CHAN_INDEX       3u
#define XNUVID_MAX_SURFACES     5u
#define XNUVID_MAX_RANGES       16384u
#define XNUVID_MAX_VTPV_BYTES   (16u << 20)
#define XNUVID_MAX_FRAME_BYTES  (XNUVID_MAX_VTPV_BYTES + (2u << 20))

enum XnuVidOp : uint32_t {
    // Guest -> Host
    XNUVID_OP_CLIENT_OPEN     = 1,
    XNUVID_OP_CLIENT_CLOSE    = 2,
    XNUVID_OP_GUEST_MSG       = 3,

    // Host -> Guest
    XNUVID_OP_HELLO           = 100,
    XNUVID_OP_MSG_ACK         = 101,
    XNUVID_OP_HOST_MSG        = 102,
    XNUVID_OP_SURFACE_RELEASE = 103,
};

struct XnuVidFrameHdr {
    uint32_t magic;       // XNUVID_MAGIC
    uint32_t op;          // enum XnuVidOp
    uint32_t payload_len; // bytes following this header
    uint32_t reserved;
};

struct XnuVidHello {
    uint32_t version;     // XNUVID_PROTO_VERSION
    uint32_t flags;       // bit 0: decode ready, bit 1: encode ready
};

struct XnuVidClientOpen {
    uint32_t client_id;
    int32_t  pid;
    char     name[32];
};

struct XnuVidClientClose {
    uint32_t client_id;
    uint32_t reserved;
};

struct XnuVidRange {
    uint64_t pa;          // 4 KiB-aligned guest physical address
    uint64_t len;         // 4 KiB-aligned byte length
};

struct XnuVidPlane {
    uint64_t width;
    uint64_t height;
    uint64_t offset;      // relative to IOSurface alloc base
    uint64_t stride;
    uint32_t compression; // 0 = linear
    uint32_t reserved;
};

// Followed immediately by `num_ranges` XnuVidRange entries in XNUVID_OP_GUEST_MSG.
struct XnuVidSurfaceDesc {
    uint32_t surface_id;
    uint32_t handle_id;       // guest kext pin handle (0 if lookup/prepare failed)
    uint32_t pixel_format;    // FourCC ('420v', '420f', 'x420', 'xf20', ...)
    uint32_t plane_count;
    uint64_t alloc_size;      // IOSurface getAllocSize()
    uint64_t map_base_offset; // byte offset of IOSurface alloc base within mapped PA ranges
    uint64_t map_total_bytes; // sum of ranges[i].len (4 KiB aligned)
    uint32_t num_ranges;
    uint32_t lock_options;    // 0 = write, 1 = read-only
    XnuVidPlane plane[2];
};

// Followed by `surface_count` (XnuVidSurfaceDesc + num_ranges * XnuVidRange), then `vtpv_len` bytes.
struct XnuVidGuestMsg {
    uint64_t call_id;
    uint32_t client_id;
    uint32_t surface_count;
    uint32_t vtpv_len;
    uint32_t reserved;
};

struct XnuVidMsgAck {
    uint64_t call_id;
    int32_t  rc;
    uint32_t reserved;
};

// Followed by `vtpv_len` bytes to enqueue into the client's IOSharedDataQueue.
struct XnuVidHostMsg {
    uint32_t client_id;
    uint32_t vtpv_len;
};

struct XnuVidSurfaceRelease {
    uint32_t client_id;
    uint32_t handle_id;
};
