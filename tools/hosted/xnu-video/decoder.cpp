// SPDX-License-Identifier: GPL-2.0-only
// FFmpeg CUDA NVDEC decoder + macOS 27.3 VideoToolbox paravirtualization decoder host.
#include "video_host.h"
#include "foreign_mem.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <thread>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixfmt.h>
}

namespace xnuvideo {

using namespace vtwire;

static constexpr CodecCaps kDecoderCaps[] = {
    {
        cc("avc1"), cc("avcC"), 62u, 8u, 4096u, 4096u,
        3u, {66u, 77u, 100u, 0u}, {"66", "77", "100", ""},
        "avc1", "avcC", "XnuVideo NVDEC AVC", "org.xnulinux.video.decoder.avc", "h264",
    },
    {
        cc("hvc1"), cc("hvcC"), 186u, 10u, 8192u, 8192u,
        3u, {1u, 2u, 3u, 0u}, {"1", "2", "3", ""},
        "hvc1", "hvcC", "XnuVideo NVDEC HEVC", "org.xnulinux.video.decoder.hevc", "hevc",
    },
    {
        cc("vp09"), cc("vpcC"), 60u, 10u, 8192u, 8192u,
        2u, {0u, 2u, 0u, 0u}, {"0", "2", "", ""},
        "vp09", "vpcC", "XnuVideo NVDEC VP9", "org.xnulinux.video.decoder.vp9", "vp9",
    },
    {
        cc("av01"), cc("av1C"), 17u, 10u, 8192u, 8192u,
        1u, {0u, 0u, 0u, 0u}, {"0", "", "", ""},
        "av01", "av1C", "XnuVideo NVDEC AV1", "org.xnulinux.video.decoder.av1", "av1",
    },
};

const CodecCaps *findDecoderCaps(uint32_t fourcc) {
    for (const auto &c : kDecoderCaps)
        if (c.fourcc == fourcc) return &c;
    return nullptr;
}

const CodecCaps *allDecoderCaps(uint32_t &count) {
    count = uint32_t(sizeof(kDecoderCaps) / sizeof(kDecoderCaps[0]));
    return kDecoderCaps;
}

int buildDecoderCapabilitiesPlist(Plist &p, const CodecCaps &c) {
    int profileValues[4] = {}, perKeys[4] = {}, perValues[4] = {};
    const int keys[] = {
        p.string("VTIsHardwareAccelerated"),
        p.string("VTMaxDecodeLevel"),
        p.string("VTMaxPlaybackLevel"),
    };
    const int values[] = {
        p.boolean(true),
        p.integer(c.maxLevel),
        p.integer(c.maxLevel),
    };
    const int support = p.dict(keys, values, 3);
    for (uint8_t i = 0; i < c.profileCount && i < 4; ++i) {
        profileValues[i] = p.integer(c.profiles[i]);
        perKeys[i] = p.string(c.profileStrs[i]);
        perValues[i] = support;
    }
    const int profiles = p.array(profileValues, c.profileCount);
    const int per = p.dict(perKeys, perValues, c.profileCount);
    const int rootKeys[] = {p.string("VTSupportedProfiles"), p.string("VTPerProfileSupport")};
    const int rootValues[] = {profiles, per};
    return p.dict(rootKeys, rootValues, 2);
}

int buildDecoderInventoryEntry(Plist &p, const CodecCaps &c) {
    const int type = p.string(c.fourccStr);
    const int keys[] = {
        p.string("VTCodecType"),
        p.string("CMClassImplementationName"),
        p.string("IsPreferredInternalPlugin"),
        p.string("VTRating"),
        p.string("CMClassImplementationID"),
        p.string("VTDecoderCapabilities"),
    };
    const int values[] = {
        p.array(&type, 1),
        p.string(c.vtName),
        p.boolean(false),
        p.integer(400),
        p.string(c.vtId),
        buildDecoderCapabilitiesPlist(p, c),
    };
    return p.dict(keys, values, 6);
}

namespace {

struct DecFormat {
    uint32_t codec = 0;
    uint32_t width = 0, height = 0;
    uint32_t bitDepth = 8;
    bool fullRange = false;
    std::vector<uint8_t> extradata;   // raw avcC / hvcC / vpcC / av1C
    std::vector<uint8_t> av1ConfigObus;

    uint32_t pixelFormat() const {
        if (bitDepth == 10) return fullRange ? cc("xf20") : cc("x420");
        return fullRange ? cc("420f") : cc("420v");
    }
    bool sameFormat(const DecFormat &o) const {
        return codec == o.codec && width == o.width && height == o.height &&
               bitDepth == o.bitDepth && extradata == o.extradata;
    }
};

bool parseFormatRequest(const uint8_t *m, uint32_t n, DecFormat &out, std::string &why) {
    out = DecFormat{};
    if (!validMessage(m, n)) { why = "message-layout"; return false; }
    Param p;
    if (!param(m, n, cc(",fds"), p) || p.type != cc("=fds")) { why = "missing-fds"; return false; }
    ImageDescription d;
    if (!imageDescription(p.value, p.size, d) || be32(p.value) != p.size) { why = "image-desc"; return false; }
    uint32_t atomBytes = 0;
    if (!imageExtensions(d.extensions, d.extensionsSize, atomBytes)) { why = "ext-layout"; return false; }
    const CodecCaps *caps = findDecoderCaps(d.codec);
    if (!caps) { why = "unsupported-codec"; return false; }
    if (d.width < kMinWidth || d.height < kMinHeight ||
        d.width > caps->maxWidth || d.height > caps->maxHeight || ((d.width | d.height) & 1u)) {
        why = "dimensions";
        return false;
    }
    Atom prot;
    if (find(d.extensions, atomBytes, cc("sinf"), prot)) { why = "protected"; return false; }
    Atom cfg;
    if (!uniqueAtom(d.extensions, atomBytes, caps->configAtom, cfg) || cfg.size == 0) {
        why = "missing-config-atom";
        return false;
    }

    out.codec = d.codec;
    out.width = d.width;
    out.height = d.height;
    out.extradata.assign(cfg.body, cfg.body + cfg.size);

    // Inspect codec-specific config box for profile/bit-depth/chroma admission.
    if (d.codec == cc("avc1")) {
        if (cfg.size < 7 || cfg.body[0] != 1) { why = "bad-avcC"; return false; }
        const uint8_t profile = cfg.body[1];
        // NVDEC H.264 supports 8-bit 4:2:0 profiles (Baseline/Main/Extended/High/CAVLC444-no).
        if (profile != 66 && profile != 77 && profile != 88 && profile != 100 && profile != 44) {
            why = "avc-profile";
            return false;
        }
        out.bitDepth = 8;
    } else if (d.codec == cc("hvc1")) {
        if (cfg.size < 23 || cfg.body[0] != 1) { why = "bad-hvcC"; return false; }
        const uint8_t profile = cfg.body[1] & 0x1fu;
        const uint8_t chroma = cfg.body[16] & 0x03u;
        const uint8_t bdLuma = (cfg.body[17] & 0x07u) + 8u;
        const uint8_t bdChroma = (cfg.body[18] & 0x07u) + 8u;
        if (chroma != 1 || (bdLuma != 8 && bdLuma != 10) || bdChroma != bdLuma) {
            why = "hevc-chroma-or-depth";
            return false;
        }
        if (profile != 1 && profile != 2 && profile != 3 && profile != 0) {
            why = "hevc-profile";
            return false;
        }
        out.bitDepth = bdLuma;
    } else if (d.codec == cc("vp09")) {
        if (cfg.size < 12 || cfg.body[0] != 1) { why = "bad-vpcC"; return false; }
        const uint8_t profile = cfg.body[4];
        const uint8_t bitDepth = cfg.body[6] >> 4;
        const uint8_t chroma = (cfg.body[6] >> 1) & 0x07u;
        out.fullRange = (cfg.body[6] & 1u) != 0;
        if ((profile != 0 && profile != 2) || (bitDepth != 8 && bitDepth != 10) || chroma > 1) {
            why = "vp9-profile-or-depth";
            return false;
        }
        out.bitDepth = bitDepth;
    } else if (d.codec == cc("av01")) {
        if (cfg.size < 4 || cfg.body[0] != 0x81u) { why = "bad-av1C"; return false; }
        const uint8_t profile = (cfg.body[1] >> 5) & 0x07u;
        const bool highBd = (cfg.body[2] & 0x40u) != 0;
        const bool twelveBit = (cfg.body[2] & 0x20u) != 0;
        const bool mono = (cfg.body[2] & 0x10u) != 0;
        const bool subX = (cfg.body[2] & 0x08u) != 0;
        const bool subY = (cfg.body[2] & 0x04u) != 0;
        if (profile != 0 || twelveBit || mono || !subX || !subY) {
            why = "av1-profile-or-depth";
            return false;
        }
        out.bitDepth = highBd ? 10u : 8u;
        if (cfg.size > 4) out.av1ConfigObus.assign(cfg.body + 4, cfg.body + cfg.size);
    }

    // Check optional QuickTime 'colr' ('nclx') box for full-range flag.
    Atom colr;
    if (find(d.extensions, atomBytes, cc("colr"), colr) && colr.size >= 11 && be32(colr.body) == cc("nclx")) {
        if (colr.body[10] & 0x80u) out.fullRange = true;
    }
    why = "accept";
    return true;
}

struct Placement {
    uint32_t x = 0, y = 0, width = 0, height = 0, dx = 0, dy = 0;
};

bool extentOk(uint64_t offset, uint64_t stride, uint64_t rows, uint64_t rowBytes, uint64_t size) {
    return rows && rowBytes && stride >= rowBytes && offset <= size &&
           rowBytes <= size - offset && rows - 1 <= (size - offset - rowBytes) / stride;
}

int buildDpbaPlist(Plist &p, uint32_t w, uint32_t h, uint32_t pixelFormat) {
    const int fmt = p.integer(int64_t(pixelFormat));
    const int keys[] = {
        p.string("Width"),
        p.string("Height"),
        p.string("PixelFormatType"),
        p.string("BytesPerRowAlignment"),
        p.string("PlaneAlignment"),
        p.string("IOSurfaceProperties"),
    };
    const int vals[] = {
        p.integer(w),
        p.integer(h),
        p.array(&fmt, 1),
        p.integer(16),
        p.integer(16),
        p.dict(nullptr, nullptr, 0),
    };
    return p.dict(keys, vals, 6);
}

int buildCanvasAttrsPlist(Plist &p, uint32_t pixelFormat) {
    const int fmt = p.integer(int64_t(pixelFormat));
    const int keys[] = {p.string("PixelFormatType"), p.string("IOSurfaceProperties")};
    const int vals[] = {p.array(&fmt, 1), p.dict(nullptr, nullptr, 0)};
    return p.dict(keys, vals, 2);
}

int buildTileReqPlist(Plist &p, const CodecCaps &c) {
    const int keys[] = {
        p.string("TileWidthPixelAlignment"), p.string("TileHeightPixelAlignment"),
        p.string("TileByteAlignment"), p.string("MinimumTileWidth"), p.string("MinimumTileHeight"),
        p.string("MaximumTileWidth"), p.string("MaximumTileHeight"),
        p.string("MinimumDecodableWidth"), p.string("MinimumDecodableHeight"),
        p.string("DecoderCanClipEdges"), p.string("MaximumCanvasWidth"),
        p.string("MaximumCanvasHeight"), p.string("MaximumCanvasRowBytes"),
    };
    const int vals[] = {
        p.integer(2), p.integer(2), p.integer(1), p.integer(kMinWidth), p.integer(kMinHeight),
        p.integer(c.maxWidth), p.integer(c.maxHeight), p.integer(kMinWidth), p.integer(kMinHeight),
        p.boolean(true), p.integer(kMaxCanvasSide), p.integer(kMaxCanvasSide),
        p.integer(kMaxCanvasSide * 2),
    };
    return p.dict(keys, vals, 13);
}

// Copy decoded CPU AVFrame (NV12, P010LE, YUV420P, or YUV420P10LE) into mapped guest IOSurface.
bool writeFrameToSurface(const AVFrame *f, const ResolvedSurface &surf, const Placement *tile) {
    if (!f || !surf.desc.handle_id || surf.ranges.empty() || surf.desc.plane_count < 2) return false;
    const XnuVidSurfaceDesc &sd = surf.desc;
    if (sd.plane[0].compression || sd.plane[1].compression) return false;
    const bool dst10 = (sd.pixel_format == cc("x420") || sd.pixel_format == cc("xf20"));
    const bool dst8  = (sd.pixel_format == cc("420v") || sd.pixel_format == cc("420f"));
    if (!dst10 && !dst8) return false;

    const uint32_t sx = tile ? tile->x : 0;
    const uint32_t sy = tile ? tile->y : 0;
    const uint32_t cw = tile ? tile->width : uint32_t(f->width);
    const uint32_t ch = tile ? tile->height : uint32_t(f->height);
    const uint32_t dx = tile ? tile->dx : 0;
    const uint32_t dy = tile ? tile->dy : 0;

    if (!cw || !ch || sx + cw > uint32_t(f->width) || sy + ch > uint32_t(f->height)) return false;
    if (dx + cw > sd.plane[0].width || dy + ch > sd.plane[0].height) return false;
    const uint32_t cChromaW = (cw + 1) / 2;
    const uint32_t cChromaH = (ch + 1) / 2;
    if (dx / 2 + cChromaW > sd.plane[1].width || dy / 2 + cChromaH > sd.plane[1].height) return false;

    const uint64_t bpp = dst10 ? 2 : 1;
    const uint64_t yOff = sd.plane[0].offset + uint64_t(dy) * sd.plane[0].stride + uint64_t(dx) * bpp;
    const uint64_t uvOff = sd.plane[1].offset + uint64_t(dy / 2) * sd.plane[1].stride + uint64_t(dx / 2) * 2 * bpp;
    if (!extentOk(yOff, sd.plane[0].stride, ch, uint64_t(cw) * bpp, sd.alloc_size) ||
        !extentOk(uvOff, sd.plane[1].stride, cChromaH, uint64_t(cChromaW) * 2 * bpp, sd.alloc_size)) {
        return false;
    }
    if (sd.map_base_offset > sd.map_total_bytes || sd.alloc_size > sd.map_total_bytes - sd.map_base_offset) {
        return false;
    }

    ForeignMem mem;
    if (!mem.map(surf.ranges.data(), uint32_t(surf.ranges.size()), size_t(sd.map_total_bytes))) {
        return false;
    }
    uint8_t *base = mem.ptr + sd.map_base_offset;
    uint8_t *dstY = base + yOff;
    uint8_t *dstUV = base + uvOff;
    const uint64_t dstYStride = sd.plane[0].stride;
    const uint64_t dstUVStride = sd.plane[1].stride;

    if (f->format == AV_PIX_FMT_NV12 && dst8) {
        for (uint32_t y = 0; y < ch; ++y) {
            memcpy(dstY + y * dstYStride,
                   f->data[0] + size_t(sy + y) * f->linesize[0] + sx,
                   cw);
        }
        for (uint32_t y = 0; y < cChromaH; ++y) {
            memcpy(dstUV + y * dstUVStride,
                   f->data[1] + size_t(sy / 2 + y) * f->linesize[1] + (sx & ~1u),
                   cChromaW * 2);
        }
        return true;
    }
    if (f->format == AV_PIX_FMT_P010LE && dst10) {
        for (uint32_t y = 0; y < ch; ++y) {
            memcpy(dstY + y * dstYStride,
                   f->data[0] + size_t(sy + y) * f->linesize[0] + size_t(sx) * 2,
                   size_t(cw) * 2);
        }
        for (uint32_t y = 0; y < cChromaH; ++y) {
            memcpy(dstUV + y * dstUVStride,
                   f->data[1] + size_t(sy / 2 + y) * f->linesize[1] + size_t(sx & ~1u) * 2,
                   size_t(cChromaW) * 4);
        }
        return true;
    }
    if (f->format == AV_PIX_FMT_P010LE && dst8) {
        // Downconvert P010 -> NV12 (high 8 bits of each uint16_t)
        for (uint32_t y = 0; y < ch; ++y) {
            const uint8_t *s = f->data[0] + size_t(sy + y) * f->linesize[0] + size_t(sx) * 2;
            uint8_t *d = dstY + y * dstYStride;
            for (uint32_t x = 0; x < cw; ++x) d[x] = s[x * 2 + 1];
        }
        for (uint32_t y = 0; y < cChromaH; ++y) {
            const uint8_t *s = f->data[1] + size_t(sy / 2 + y) * f->linesize[1] + size_t(sx & ~1u) * 2;
            uint8_t *d = dstUV + y * dstUVStride;
            for (uint32_t x = 0; x < cChromaW * 2; ++x) d[x] = s[x * 2 + 1];
        }
        return true;
    }
    if (f->format == AV_PIX_FMT_NV12 && dst10) {
        // Upconvert NV12 -> P010
        for (uint32_t y = 0; y < ch; ++y) {
            const uint8_t *s = f->data[0] + size_t(sy + y) * f->linesize[0] + sx;
            uint8_t *d = dstY + y * dstYStride;
            for (uint32_t x = 0; x < cw; ++x) { d[x * 2] = 0; d[x * 2 + 1] = s[x]; }
        }
        for (uint32_t y = 0; y < cChromaH; ++y) {
            const uint8_t *s = f->data[1] + size_t(sy / 2 + y) * f->linesize[1] + (sx & ~1u);
            uint8_t *d = dstUV + y * dstUVStride;
            for (uint32_t x = 0; x < cChromaW * 2; ++x) { d[x * 2] = 0; d[x * 2 + 1] = s[x]; }
        }
        return true;
    }
    if (f->format == AV_PIX_FMT_YUV420P && dst8) {
        for (uint32_t y = 0; y < ch; ++y) {
            memcpy(dstY + y * dstYStride, f->data[0] + size_t(sy + y) * f->linesize[0] + sx, cw);
        }
        for (uint32_t y = 0; y < cChromaH; ++y) {
            const uint8_t *u = f->data[1] + size_t(sy / 2 + y) * f->linesize[1] + sx / 2;
            const uint8_t *v = f->data[2] + size_t(sy / 2 + y) * f->linesize[2] + sx / 2;
            uint8_t *d = dstUV + y * dstUVStride;
            for (uint32_t x = 0; x < cChromaW; ++x) { d[x * 2] = u[x]; d[x * 2 + 1] = v[x]; }
        }
        return true;
    }
    if (f->format == AV_PIX_FMT_YUV420P10LE && dst10) {
        for (uint32_t y = 0; y < ch; ++y) {
            const uint16_t *s = reinterpret_cast<const uint16_t *>(f->data[0] + size_t(sy + y) * f->linesize[0]) + sx;
            uint16_t *d = reinterpret_cast<uint16_t *>(dstY + y * dstYStride);
            for (uint32_t x = 0; x < cw; ++x) d[x] = uint16_t(s[x] << 6);
        }
        for (uint32_t y = 0; y < cChromaH; ++y) {
            const uint16_t *u = reinterpret_cast<const uint16_t *>(f->data[1] + size_t(sy / 2 + y) * f->linesize[1]) + sx / 2;
            const uint16_t *v = reinterpret_cast<const uint16_t *>(f->data[2] + size_t(sy / 2 + y) * f->linesize[2]) + sx / 2;
            uint16_t *d = reinterpret_cast<uint16_t *>(dstUV + y * dstUVStride);
            for (uint32_t x = 0; x < cChromaW; ++x) { d[x * 2] = uint16_t(u[x] << 6); d[x * 2 + 1] = uint16_t(v[x] << 6); }
        }
        return true;
    }
    return false;
}

static enum AVPixelFormat pickCudaFormat(AVCodecContext *, const enum AVPixelFormat *pix_fmts) {
    for (const enum AVPixelFormat *p = pix_fmts; *p != AV_PIX_FMT_NONE; ++p) {
        if (*p == AV_PIX_FMT_CUDA) return *p;
    }
    // Software fallback if CUDA refuses an unusual stream variant
    return pix_fmts[0];
}

struct WorkItem {
    enum Kind { Frame, Finish, Invalidate } kind = Frame;
    int64_t token = 0;
    uint64_t seqId = 0;
    uint64_t reqId = 0;
    uint32_t flags = 0;
    uint32_t msgType = 0;
    bool synchronous = false;
    bool tile = false;
    Placement placement;
    uint8_t tileCanvasUuid[16] = {};
    ResolvedSurface tileSurface;
    std::vector<uint8_t> sample;
};

// Quick uncompressed header check: false only for standalone invisible VP9 frames (show_frame==0).
bool vp9PacketShowsFrame(const uint8_t *p, uint32_t n) {
    if (!p || !n) return true;
    auto checkOne = [](const uint8_t *d, uint32_t sz) -> bool {
        if (!d || !sz) return true;
        uint32_t bp = 0;
        auto bit = [&]() -> int {
            if ((bp >> 3) >= sz) return -1;
            int v = (d[bp >> 3] >> (7u - (bp & 7u))) & 1u;
            ++bp;
            return v;
        };
        if (bit() != 1 || bit() != 0) return true; // frame_marker != 2
        int pLo = bit(), pHi = bit();
        if (pLo < 0 || pHi < 0) return true;
        if ((pLo | (pHi << 1)) == 3) (void)bit();
        int showExisting = bit();
        if (showExisting < 0) return true;
        if (showExisting) return true;
        int ftype = bit(), showFrame = bit();
        if (ftype < 0 || showFrame < 0) return true;
        return showFrame != 0;
    };
    const uint8_t marker = p[n - 1];
    if ((marker & 0xe0u) == 0xc0u) {
        const uint32_t bps = ((marker >> 3) & 3u) + 1u;
        const uint32_t cnt = (marker & 7u) + 1u;
        const uint32_t idxSz = 2u + cnt * bps;
        if (n > idxSz && p[n - idxSz] == marker) {
            const uint8_t *idx = p + (n - idxSz + 1u);
            uint32_t off = 0;
            bool anyShown = false;
            for (uint32_t i = 0; i < cnt; ++i) {
                uint32_t sz = 0;
                for (uint32_t b = 0; b < bps; ++b) sz |= uint32_t(idx[i * bps + b]) << (8u * b);
                if (off + sz > n - idxSz) return true;
                if (checkOne(p + off, sz)) anyShown = true;
                off += sz;
            }
            return anyShown;
        }
    }
    return checkOne(p, n);
}

// Quick OBU walk: false only for AV1 temporal units with frame OBUs that all have show_frame==0.
bool av1PacketShowsFrame(const uint8_t *p, uint32_t n) {
    if (!p || !n) return true;
    uint32_t at = 0;
    bool hasFrame = false, anyShown = false, reducedStill = false;
    while (at < n) {
        const uint8_t hdr = p[at++];
        if (hdr & 0x80u) return true;
        const uint32_t type = (hdr >> 3) & 0x0fu;
        const bool ext = (hdr & 0x04u) != 0;
        const bool hasSize = (hdr & 0x02u) != 0;
        if (ext) { if (at >= n) return true; ++at; }
        uint64_t sz = n - at;
        if (hasSize) {
            sz = 0; unsigned shift = 0; bool done = false;
            for (unsigned i = 0; i < 8 && at < n; ++i) {
                uint8_t b = p[at++];
                sz |= uint64_t(b & 0x7fu) << shift;
                if (!(b & 0x80u)) { done = true; break; }
                shift += 7;
            }
            if (!done || sz > n - at) return true;
        }
        if (type == 1u && sz > 0) reducedStill = (p[at] & 0x08u) != 0;
        else if (type == 3u || type == 6u) {
            hasFrame = true;
            if (reducedStill || (sz > 0 && ((p[at] & 0x80u) || (p[at] & 0x10u)))) anyShown = true;
        }
        at += uint32_t(sz);
    }
    return !hasFrame || anyShown;
}

struct PendingFrameMeta {
    int64_t token = 0;
    uint64_t reqId = 0;
    uint32_t flags = 0;
    bool synchronous = false;
    bool tile = false;
    Placement placement;
    uint8_t tileCanvasUuid[16] = {};
    ResolvedSurface tileSurface;
};

} // namespace

class DecodeSession {
public:
    VideoEngine *engine = nullptr;
    uint32_t client_id = 0;
    int32_t pid = 0;
    uint8_t uuid[16] = {};
    uint32_t selectedCodec = 0;

    std::mutex mu;
    std::condition_variable cv;
    bool started = false;
    bool tiles = false;
    bool cancelling = false;
    bool stopping = false;
    bool workerRunning = false;
    uint64_t invReqId = 0;
    DecFormat format;
    uint32_t negotiatedPixFmt = 0;
    uint32_t negotiatedW = 0, negotiatedH = 0;

    FragmentAssembler frag;

    std::deque<WorkItem> queue;
    uint64_t nextSeqId = 1;
    uint64_t nextHostReq = 100;
    bool firstPacketSent = false;

    // Guest reply mailbox (Dbuf / Demt / TDem)
    uint64_t waitingReqId = 0;
    uint32_t waitingType = 0;
    bool replyArrived = false;
    int32_t replyErr = 0;
    bool replyHasSurface = false;
    uint8_t replyUuid[16] = {};
    ResolvedSurface replySurface;

    AVCodecContext *avctx = nullptr;
    std::thread worker;
    std::map<uint64_t, PendingFrameMeta> inflight;

    uint64_t framesIn = 0, framesOut = 0;

    ~DecodeSession() { stopAndJoin(); }

    void sendRaw(const uint8_t *b, uint32_t n) {
        engine->callbacks().sendToGuest(client_id, b, n);
    }

    void sendStatus(uint32_t type, uint64_t req, int32_t err) {
        uint8_t b[128];
        Writer w(b, sizeof b);
        w.header(type, FlagReply, uuid, req);
        w.s32(cc(",err"), err);
        if (w.ok()) sendRaw(b, w.size());
    }

    void sendDpba(uint32_t w, uint32_t h, uint32_t pixFmt) {
        Plist p;
        const int attrs = buildDpbaPlist(p, w, h, pixFmt);
        uint8_t b[768];
        Writer wr(b, sizeof b);
        wr.header(cc("Dpba"), 0, uuid, 0);
        wr.plist(cc(",pba"), p, attrs);
        if (wr.ok()) sendRaw(b, wr.size());
        negotiatedPixFmt = pixFmt;
        negotiatedW = w;
        negotiatedH = h;
    }

    bool waitGuestReply(uint64_t reqId, uint32_t type, int32_t &outErr,
                        bool &outHasSurf, uint8_t outUuid[16], ResolvedSurface &outSurf,
                        bool allowDuringCancel = false) {
        std::unique_lock<std::mutex> lk(mu);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(allowDuringCancel ? 500 : 2000);
        cv.wait_until(lk, deadline, [&] {
            return stopping || (!allowDuringCancel && cancelling) ||
                   (replyArrived && waitingReqId == reqId && waitingType == type);
        });
        const bool ok = !stopping && (allowDuringCancel || !cancelling) &&
                        replyArrived && waitingReqId == reqId && waitingType == type;
        if (ok) {
            outErr = replyErr;
            outHasSurf = replyHasSurface;
            memcpy(outUuid, replyUuid, 16);
            outSurf = std::move(replySurface);
            replySurface = ResolvedSurface{};
            replyArrived = false;
            waitingReqId = 0;
            waitingType = 0;
        } else {
            if (replySurface.desc.handle_id) {
                engine->callbacks().releaseSurface(client_id, replySurface.desc.handle_id);
                replySurface = ResolvedSurface{};
            }
            waitingReqId = 0;
            waitingType = 0;
            replyArrived = false;
        }
        return ok;
    }

    bool openDecoder(const DecFormat &fmt) {
        const CodecCaps *caps = findDecoderCaps(fmt.codec);
        if (!caps) return false;
        const AVCodec *codec = avcodec_find_decoder_by_name(caps->ffDecoderName);
        if (!codec) codec = avcodec_find_decoder(
            fmt.codec == cc("avc1") ? AV_CODEC_ID_H264 :
            fmt.codec == cc("hvc1") ? AV_CODEC_ID_HEVC :
            fmt.codec == cc("vp09") ? AV_CODEC_ID_VP9 : AV_CODEC_ID_AV1);
        if (!codec) return false;

        avctx = avcodec_alloc_context3(codec);
        if (!avctx) return false;
        avctx->width = int(fmt.width);
        avctx->height = int(fmt.height);
        avctx->thread_count = 1;
        avctx->get_format = pickCudaFormat;
        if (engine->cudaCtx()) {
            avctx->hw_device_ctx = av_buffer_ref(engine->cudaCtx());
        }

        // Supply MP4/QuickTime extradata for H.264 (avcC), HEVC (hvcC), and AV1 (av1C).
        // VP9 carries headers in-band; do not pass vpcC as extradata.
        if (fmt.codec != cc("vp09") && !fmt.extradata.empty()) {
            avctx->extradata = static_cast<uint8_t *>(
                av_mallocz(fmt.extradata.size() + AV_INPUT_BUFFER_PADDING_SIZE));
            if (!avctx->extradata) { avcodec_free_context(&avctx); return false; }
            memcpy(avctx->extradata, fmt.extradata.data(), fmt.extradata.size());
            avctx->extradata_size = int(fmt.extradata.size());
        }

        if (avcodec_open2(avctx, codec, nullptr) < 0) {
            avcodec_free_context(&avctx);
            return false;
        }
        firstPacketSent = false;
        return true;
    }

    bool emitCompletion(const PendingFrameMeta &meta, int32_t err, bool hasImage, const uint8_t *surfUuid,
                        bool duringCancel = false) {
        const uint32_t asyncBit = meta.flags & 1u;
        const uint32_t info = asyncBit | ((hasImage && !err) ? 0u : 2u);
        uint64_t reqId = 0;
        const uint32_t type = meta.tile ? cc("TDem") : cc("Demt");
        {
            std::lock_guard<std::mutex> lk(mu);
            if (stopping) return false;
            reqId = nextHostReq++;
            waitingReqId = reqId;
            waitingType = type;
            replyArrived = false;
        }
        uint8_t b[192];
        Writer w(b, sizeof b);
        w.header(type, FlagHostRequest, uuid, reqId);
        w.s64(meta.tile ? cc(",til") : cc(",frm"), meta.token);
        w.s32(cc(",err"), err);
        w.u32(cc(",inf"), info);
        if (surfUuid && (hasImage || meta.tile)) w.uuid(cc(",uui"), surfUuid);
        if (!w.ok()) return false;
        sendRaw(b, w.size());

        int32_t rErr = 0;
        bool rHasSurf = false;
        uint8_t rUuid[16] = {};
        ResolvedSurface rSurf;
        const bool acked = waitGuestReply(reqId, type, rErr, rHasSurf, rUuid, rSurf, duringCancel);
        if (rSurf.desc.handle_id) engine->callbacks().releaseSurface(client_id, rSurf.desc.handle_id);

        if (meta.synchronous) {
            uint8_t rb[128];
            Writer rw(rb, sizeof rb);
            rw.header(meta.tile ? cc("dtil") : cc("dfrm"), FlagReply, uuid, meta.reqId);
            rw.s32(cc(",err"), (!acked || rErr) ? (rErr ? rErr : kMalfunction) : err);
            rw.u32(cc(",inf"), 0);
            if (rw.ok()) sendRaw(rb, rw.size());
        }
        if (acked && !err && hasImage) ++framesOut;
        return acked && !rErr;
    }

    bool deliverDecodedFrame(AVFrame *hwOrSw, AVFrame *swScratch) {
        const uint64_t seqId = uint64_t(hwOrSw->pts);
        auto it = inflight.find(seqId);
        if (it == inflight.end()) {
            // Fallback: match oldest inflight if decoder didn't preserve pts
            if (inflight.empty()) return true;
            it = inflight.begin();
        }
        PendingFrameMeta meta = std::move(it->second);
        inflight.erase(it);

        auto releaseTileSurf = [&]() {
            if (meta.tileSurface.desc.handle_id) {
                engine->callbacks().releaseSurface(client_id, meta.tileSurface.desc.handle_id);
                meta.tileSurface.desc.handle_id = 0;
            }
        };

        if (meta.flags & 2u) {
            // DoNotOutputFrame
            releaseTileSurf();
            return emitCompletion(meta, 0, false, meta.tile ? meta.tileCanvasUuid : nullptr);
        }

        AVFrame *src = hwOrSw;
        if (hwOrSw->format == AV_PIX_FMT_CUDA) {
            av_frame_unref(swScratch);
            if (av_hwframe_transfer_data(swScratch, hwOrSw, 0) < 0) {
                releaseTileSurf();
                return emitCompletion(meta, kMalfunction, false, meta.tile ? meta.tileCanvasUuid : nullptr);
            }
            swScratch->color_range = hwOrSw->color_range;
            src = swScratch;
        }

        // Update Dpba dynamically if actual decoded format/size/range differs from initial guess.
        if (!meta.tile) {
            const bool is10 = (src->format == AV_PIX_FMT_P010LE || src->format == AV_PIX_FMT_YUV420P10LE);
            const bool full = (src->color_range == AVCOL_RANGE_JPEG) || format.fullRange;
            const uint32_t wantFmt = is10 ? (full ? cc("xf20") : cc("x420"))
                                          : (full ? cc("420f") : cc("420v"));
            if (wantFmt != negotiatedPixFmt || uint32_t(src->width) != negotiatedW ||
                uint32_t(src->height) != negotiatedH) {
                sendDpba(uint32_t(src->width), uint32_t(src->height), wantFmt);
            }
        }

        if (meta.tile) {
            const bool ok = writeFrameToSurface(src, meta.tileSurface, &meta.placement);
            releaseTileSurf();
            return emitCompletion(meta, ok ? 0 : kMalfunction, ok, meta.tileCanvasUuid);
        }

        // Request an output IOSurface from VideoToolbox via Dbuf.
        uint64_t dbufReq = 0;
        {
            std::lock_guard<std::mutex> lk(mu);
            if (stopping) return false;
            dbufReq = nextHostReq++;
            waitingReqId = dbufReq;
            waitingType = cc("Dbuf");
            replyArrived = false;
        }
        uint8_t db[128];
        Writer dw(db, sizeof db);
        dw.header(cc("Dbuf"), FlagHostRequest, uuid, dbufReq);
        dw.s64(cc(",frm"), meta.token);
        if (!dw.ok()) return false;
        sendRaw(db, dw.size());

        int32_t rErr = 0;
        bool hasSurf = false;
        uint8_t surfUuid[16] = {};
        ResolvedSurface surf;
        if (!waitGuestReply(dbufReq, cc("Dbuf"), rErr, hasSurf, surfUuid, surf)) {
            if (surf.desc.handle_id) {
                engine->callbacks().releaseSurface(client_id, surf.desc.handle_id);
                surf.desc.handle_id = 0;
            }
            emitCompletion(meta, 0, false, nullptr, true);
            return false;
        }

        bool copied = false;
        if (!rErr && hasSurf && surf.desc.handle_id) {
            copied = writeFrameToSurface(src, surf, nullptr);
        }
        if (surf.desc.handle_id) {
            engine->callbacks().releaseSurface(client_id, surf.desc.handle_id);
            surf.desc.handle_id = 0;
        }
        return emitCompletion(meta, copied ? 0 : (rErr ? rErr : kMalfunction), copied,
                              hasSurf ? surfUuid : nullptr);
    }

    void drainDecoder(AVFrame *hwFrame, AVFrame *swFrame) {
        for (;;) {
            int r = avcodec_receive_frame(avctx, hwFrame);
            if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) break;
            if (r < 0) break;
            deliverDecodedFrame(hwFrame, swFrame);
            av_frame_unref(hwFrame);
        }
    }

    void retireAllPendingOnCancel() {
        // Retire every in-flight & queued admitted frame with FrameDropped (inf = async | 2)
        // BEFORE replying to dinv so VTDecompressionSessionInvalidate's internal
        // VTDecompressionSessionWaitForAsynchronousFrames never deadlocks.
        while (!inflight.empty()) {
            auto it = inflight.begin();
            PendingFrameMeta meta = std::move(it->second);
            inflight.erase(it);
            if (meta.tileSurface.desc.handle_id) {
                engine->callbacks().releaseSurface(client_id, meta.tileSurface.desc.handle_id);
                meta.tileSurface.desc.handle_id = 0;
            }
            emitCompletion(meta, 0, false, meta.tile ? meta.tileCanvasUuid : nullptr, true);
        }
        std::deque<WorkItem> leftover;
        {
            std::lock_guard<std::mutex> lk(mu);
            leftover.swap(queue);
        }
        for (auto &w : leftover) {
            if (w.kind == WorkItem::Finish) {
                sendStatus(w.msgType, w.reqId, 0);
            } else if (w.kind == WorkItem::Frame) {
                if (w.tileSurface.desc.handle_id) {
                    engine->callbacks().releaseSurface(client_id, w.tileSurface.desc.handle_id);
                    w.tileSurface.desc.handle_id = 0;
                }
                PendingFrameMeta meta;
                meta.token = w.token;
                meta.reqId = w.reqId;
                meta.flags = w.flags;
                meta.synchronous = w.synchronous;
                meta.tile = w.tile;
                memcpy(meta.tileCanvasUuid, w.tileCanvasUuid, 16);
                emitCompletion(meta, 0, false, meta.tile ? meta.tileCanvasUuid : nullptr, true);
            }
        }
    }

    void workerLoop() {
        AVPacket *pkt = av_packet_alloc();
        AVFrame *hwFrame = av_frame_alloc();
        AVFrame *swFrame = av_frame_alloc();

        for (;;) {
            WorkItem item;
            bool doCancel = false;
            {
                std::unique_lock<std::mutex> lk(mu);
                cv.wait(lk, [&] { return stopping || cancelling || !queue.empty(); });
                if (stopping) break;
                if (cancelling) {
                    doCancel = true;
                } else {
                    item = std::move(queue.front());
                    queue.pop_front();
                }
            }

            if (doCancel) {
                retireAllPendingOnCancel();
                uint64_t replyReq = 0;
                {
                    std::lock_guard<std::mutex> lk(mu);
                    replyReq = invReqId;
                    invReqId = 0;
                    stopping = true;
                }
                if (replyReq) sendStatus(cc("dinv"), replyReq, 0);
                break;
            }

            if (item.kind == WorkItem::Finish) {
                if (avctx) {
                    avcodec_send_packet(avctx, nullptr);
                    drainDecoder(hwFrame, swFrame);
                    avcodec_flush_buffers(avctx);
                }
                // Retire any remaining inflight tokens that produced no output (e.g., invisible VP9/AV1 or RASL).
                while (!inflight.empty()) {
                    auto it = inflight.begin();
                    PendingFrameMeta meta = std::move(it->second);
                    inflight.erase(it);
                    if (meta.tileSurface.desc.handle_id) {
                        engine->callbacks().releaseSurface(client_id, meta.tileSurface.desc.handle_id);
                        meta.tileSurface.desc.handle_id = 0;
                    }
                    emitCompletion(meta, 0, false, meta.tile ? meta.tileCanvasUuid : nullptr);
                }
                sendStatus(item.msgType, item.reqId, 0);
                continue;
            }

            // WorkItem::Frame
            const bool expectShown =
                (format.codec == cc("vp09")) ? vp9PacketShowsFrame(item.sample.data(), uint32_t(item.sample.size())) :
                (format.codec == cc("av01")) ? av1PacketShowsFrame(item.sample.data(), uint32_t(item.sample.size())) :
                true;

            PendingFrameMeta meta;
            meta.token = item.token;
            meta.reqId = item.reqId;
            meta.flags = item.flags;
            meta.synchronous = item.synchronous;
            meta.tile = item.tile;
            meta.placement = item.placement;
            memcpy(meta.tileCanvasUuid, item.tileCanvasUuid, 16);
            meta.tileSurface = std::move(item.tileSurface);
            inflight[item.seqId] = std::move(meta);

            // For AV1, if first packet lacks a Sequence Header OBU and av1C carried configOBUs, prepend them.
            std::vector<uint8_t> prefixed;
            const uint8_t *payload = item.sample.data();
            size_t payloadLen = item.sample.size();
            if (format.codec == cc("av01") && !firstPacketSent && !format.av1ConfigObus.empty()) {
                prefixed.reserve(format.av1ConfigObus.size() + payloadLen);
                prefixed.insert(prefixed.end(), format.av1ConfigObus.begin(), format.av1ConfigObus.end());
                prefixed.insert(prefixed.end(), payload, payload + payloadLen);
                payload = prefixed.data();
                payloadLen = prefixed.size();
            }
            firstPacketSent = true;

            av_packet_unref(pkt);
            if (av_new_packet(pkt, int(payloadLen)) == 0) {
                memcpy(pkt->data, payload, payloadLen);
                pkt->pts = int64_t(item.seqId);
                pkt->dts = int64_t(item.seqId);
                int sret = avcodec_send_packet(avctx, pkt);
                av_packet_unref(pkt);
                if (sret < 0) {
                    auto it = inflight.find(item.seqId);
                    if (it != inflight.end()) {
                        PendingFrameMeta failed = std::move(it->second);
                        inflight.erase(it);
                        if (failed.tileSurface.desc.handle_id) {
                            engine->callbacks().releaseSurface(client_id, failed.tileSurface.desc.handle_id);
                            failed.tileSurface.desc.handle_id = 0;
                        }
                        emitCompletion(failed, kMalfunction, false, failed.tile ? failed.tileCanvasUuid : nullptr);
                    }
                    continue;
                }
                drainDecoder(hwFrame, swFrame);
                // Standalone invisible VP9/AV1 reference frame: never emits an AVFrame, so retire now.
                if (!expectShown) {
                    auto it = inflight.find(item.seqId);
                    if (it != inflight.end()) {
                        PendingFrameMeta inv = std::move(it->second);
                        inflight.erase(it);
                        if (inv.tileSurface.desc.handle_id) {
                            engine->callbacks().releaseSurface(client_id, inv.tileSurface.desc.handle_id);
                            inv.tileSurface.desc.handle_id = 0;
                        }
                        emitCompletion(inv, 0, false, inv.tile ? inv.tileCanvasUuid : nullptr);
                    }
                }
            }
        }

        // Cleanup any remaining surfaces on stop
        for (auto &kv : inflight) {
            if (kv.second.tileSurface.desc.handle_id) {
                engine->callbacks().releaseSurface(client_id, kv.second.tileSurface.desc.handle_id);
            }
        }
        inflight.clear();
        {
            std::lock_guard<std::mutex> lk(mu);
            for (auto &w : queue) {
                if (w.tileSurface.desc.handle_id) {
                    engine->callbacks().releaseSurface(client_id, w.tileSurface.desc.handle_id);
                }
            }
            queue.clear();
            if (replySurface.desc.handle_id) {
                engine->callbacks().releaseSurface(client_id, replySurface.desc.handle_id);
                replySurface = ResolvedSurface{};
            }
        }

        av_frame_free(&swFrame);
        av_frame_free(&hwFrame);
        av_packet_free(&pkt);
        if (avctx) avcodec_free_context(&avctx);
        if (engine->verbose()) {
            const CodecCaps *c = findDecoderCaps(selectedCodec);
            fprintf(stderr, "xnu-video: dec session closed pid=%d codec=%s in=%llu out=%llu\n",
                    pid, c ? c->fourccStr : "????",
                    (unsigned long long)framesIn, (unsigned long long)framesOut);
        }
    }

    void stopAndJoin() {
        {
            std::lock_guard<std::mutex> lk(mu);
            stopping = true;
            cv.notify_all();
        }
        if (worker.joinable()) worker.join();
        {
            std::lock_guard<std::mutex> lk(mu);
            workerRunning = false;
            started = false;
            frag.reset();
        }
        if (avctx) avcodec_free_context(&avctx);
    }
};

std::shared_ptr<DecodeSession> createDecodeSession(VideoEngine *engine, uint32_t client_id,
                                                   int32_t pid, const uint8_t uuid[16], uint32_t codec) {
    auto s = std::make_shared<DecodeSession>();
    s->engine = engine;
    s->client_id = client_id;
    s->pid = pid;
    memcpy(s->uuid, uuid, 16);
    s->selectedCodec = codec;
    return s;
}

void closeDecodeSession(const std::shared_ptr<DecodeSession> &s) {
    if (s) s->stopAndJoin();
}

int handleDecodeMessage(const std::shared_ptr<DecodeSession> &s, const Header &h,
                        const uint8_t *m, uint32_t n, std::vector<ResolvedSurface> &&surfaces) {
    const auto &cb = s->engine->callbacks();
    auto releaseSurfs = [&]() { releaseAllSurfaces(cb, s->client_id, surfaces); };

    if (h.flags == FlagGuestReply) {
        int32_t err = 0;
        paramS32(m, n, cc(",err"), err);
        Param uui;
        bool hasSurf = false;
        if (h.type == cc("Dbuf") && !err) {
            hasSurf = (surfaces.size() == 1 && surfaces[0].desc.handle_id != 0 &&
                       param(m, n, cc(",uui"), uui) && uui.type == cc("=uui") && uui.size == 16);
            if (!hasSurf) err = kMalfunction;
        }
        bool matched = false;
        {
            std::lock_guard<std::mutex> lk(s->mu);
            if (!s->stopping && s->waitingReqId == h.request && s->waitingType == h.type) {
                s->replyErr = err;
                s->replyHasSurface = hasSurf;
                if (hasSurf) {
                    memcpy(s->replyUuid, uui.value, 16);
                    s->replySurface = std::move(surfaces[0]);
                    surfaces.clear();
                }
                s->replyArrived = true;
                matched = true;
                s->cv.notify_all();
            }
        }
        releaseSurfs();
        return matched ? 0 : -1;
    }

    const bool isSample = (h.type == cc("dfrm") || h.type == cc("dtil"));
    const bool isFrag = (h.flags == FlagFragment && isSample);
    if (!isFrag && h.flags != FlagRequest && h.flags != 0) {
        releaseSurfs();
        return kBadData;
    }

    switch (h.type) {
    case cc("dsta"):
    case cc("dsts"): {
        releaseSurfs();
        const bool isTile = (h.type == cc("dsts"));
        DecFormat fmt;
        std::string why;
        if (!parseFormatRequest(m, n, fmt, why) || fmt.codec != s->selectedCodec) {
            if (s->engine->verbose()) {
                fprintf(stderr, "xnu-video: %s rejected pid=%d why=%s\n", isTile ? "dsts" : "dsta", s->pid, why.c_str());
            }
            s->sendStatus(h.type, h.request, kUnsupported);
            return 0;
        }
        std::lock_guard<std::mutex> lk(s->mu);
        if (s->started || s->stopping) { s->sendStatus(h.type, h.request, kBadState); return 0; }
        if (!s->openDecoder(fmt)) { s->sendStatus(h.type, h.request, kDecNotAvailableNow); return 0; }
        s->format = std::move(fmt);
        s->tiles = isTile;
        s->started = true;
        s->workerRunning = true;
        s->worker = std::thread(&DecodeSession::workerLoop, s.get());
        if (isTile) {
            Plist p;
            const int cba = buildCanvasAttrsPlist(p, s->format.pixelFormat());
            const int tdr = buildTileReqPlist(p, *findDecoderCaps(s->format.codec));
            uint8_t rb[1024];
            Writer rw(rb, sizeof rb);
            rw.header(cc("TDsr"), 0, s->uuid, 0);
            rw.plist(cc(",cba"), p, cba);
            rw.plist(cc(",tdr"), p, tdr);
            if (rw.ok()) s->sendRaw(rb, rw.size());
        } else {
            s->sendDpba(s->format.width, s->format.height, s->format.pixelFormat());
        }
        s->sendStatus(h.type, h.request, 0);
        if (s->engine->verbose()) {
            fprintf(stderr, "xnu-video: %s started pid=%d codec=%s %ux%u %ubit\n",
                    isTile ? "dsts" : "dsta", s->pid, findDecoderCaps(s->format.codec)->fourccStr,
                    s->format.width, s->format.height, s->format.bitDepth);
        }
        return 0;
    }

    case cc("dcan"): {
        releaseSurfs();
        DecFormat cand;
        std::string why;
        const bool ok = parseFormatRequest(m, n, cand, why);
        bool can = false;
        {
            std::lock_guard<std::mutex> lk(s->mu);
            can = s->started && !s->stopping && ok && s->format.sameFormat(cand);
        }
        uint8_t b[128];
        Writer w(b, sizeof b);
        w.header(h.type, FlagReply, h.uuid, h.request);
        w.s32(cc(",err"), 0);
        w.s32(cc(",can"), can ? 1 : 0);
        if (w.ok()) s->sendRaw(b, w.size());
        return 0;
    }

    case cc("dfrm"):
    case cc("dtil"): {
        const bool isTile = (h.type == cc("dtil"));
        if (isFrag) {
            releaseSurfs();
            std::lock_guard<std::mutex> lk(s->mu);
            if (!s->started || s->stopping) { s->frag.reset(); return kBadState; }
            return s->frag.push(m, n, false);
        }
        const uint8_t *msgPtr = m;
        uint32_t msgLen = n;
        bool usedFrag = false;
        {
            std::lock_guard<std::mutex> lk(s->mu);
            if (s->frag.active()) {
                if (!s->started || s->stopping) { s->frag.reset(); releaseSurfs(); return kBadState; }
                int frc = s->frag.push(m, n, true);
                if (frc) { releaseSurfs(); return frc; }
                msgPtr = s->frag.data();
                msgLen = s->frag.totalBytes();
                usedFrag = true;
            }
        }
        auto clearFrag = [&]() {
            if (usedFrag) {
                std::lock_guard<std::mutex> lk(s->mu);
                s->frag.reset();
            }
        };

        int64_t token = 0;
        if (!paramS64(msgPtr, msgLen, isTile ? cc(",til") : cc(",frm"), token)) {
            clearFrag(); releaseSurfs(); return kBadData;
        }
        uint32_t dflags = 0;
        {
            int32_t df = 0;
            if (paramS32(msgPtr, msgLen, cc(",dfl"), df)) dflags = uint32_t(df);
        }
        Placement pl;
        uint8_t canvasUuid[16] = {};
        if (isTile) {
            Param uui;
            if (!paramPair(msgPtr, msgLen, cc(",tco"), cc("=32p"), pl.x, pl.y) ||
                !paramPair(msgPtr, msgLen, cc(",tcd"), cc("=32s"), pl.width, pl.height) ||
                !paramPair(msgPtr, msgLen, cc(",opb"), cc("=32p"), pl.dx, pl.dy) ||
                !param(msgPtr, msgLen, cc(",uui"), uui) || uui.type != cc("=uui") || uui.size != 16 ||
                surfaces.size() != 1 || !surfaces[0].desc.handle_id) {
                clearFrag(); releaseSurfs(); return kBadData;
            }
            memcpy(canvasUuid, uui.value, 16);
        }

        Param sbf;
        Atom sbuf, sdat, atom;
        if (!param(msgPtr, msgLen, cc(",sbf"), sbf) || sbf.type != cc("=sbf") ||
            !uniqueAtom(sbf.value, sbf.size, cc("sbuf"), sbuf) ||
            !uniqueAtom(sbuf.body, sbuf.size, cc("sdat"), sdat) || !sdat.size) {
            if (s->engine->verbose()) {
                fprintf(stderr, "xnu-video: dfrm rejected pid=%d len=%u reason=sbf/sbuf/sdat\n", s->pid, msgLen);
            }
            clearFrag(); releaseSurfs(); return kBadData;
        }
        if (find(sbuf.body, sbuf.size, cc("crpt"), atom) || find(sbuf.body, sbuf.size, cc("kdcr"), atom)) {
            if (s->engine->verbose()) fprintf(stderr, "xnu-video: dfrm rejected pid=%d reason=encrypted\n", s->pid);
            clearFrag(); releaseSurfs(); return kBadData;
        }
        uint32_t sampleBytes = sdat.size;
        if (find(sbuf.body, sbuf.size, cc("ssiz"), atom) && atom.size == 4) {
            uint32_t declared = le32(atom.body);
            if (!declared || declared > sampleBytes) {
                if (s->engine->verbose()) fprintf(stderr, "xnu-video: dfrm rejected pid=%d reason=ssiz(%u/%u)\n", s->pid, declared, sampleBytes);
                clearFrag(); releaseSurfs(); return kBadData;
            }
            sampleBytes = declared;
        }

        WorkItem item;
        item.kind = WorkItem::Frame;
        item.token = token;
        item.reqId = h.request;
        item.flags = dflags;
        item.msgType = h.type;
        item.synchronous = !(dflags & 1u);
        item.tile = isTile;
        item.placement = pl;
        memcpy(item.tileCanvasUuid, canvasUuid, 16);
        item.sample.assign(sdat.body, sdat.body + sampleBytes);
        if (isTile) {
            item.tileSurface = std::move(surfaces[0]);
            surfaces.clear();
        } else {
            releaseSurfs();
        }
        clearFrag();

        {
            std::lock_guard<std::mutex> lk(s->mu);
            if (!s->started || s->stopping || s->tiles != isTile) {
                if (item.tileSurface.desc.handle_id) cb.releaseSurface(s->client_id, item.tileSurface.desc.handle_id);
                return kBadState;
            }
            item.seqId = s->nextSeqId++;
            s->framesIn++;
            // For async frames, immediately acknowledge admission so VT can pipeline B-frames.
            if (!item.synchronous) {
                uint8_t rb[128];
                Writer rw(rb, sizeof rb);
                rw.header(h.type, FlagReply, s->uuid, h.request);
                rw.s32(cc(",err"), 0);
                rw.u32(cc(",inf"), 1);
                if (rw.ok()) s->sendRaw(rb, rw.size());
            }
            s->queue.push_back(std::move(item));
            s->cv.notify_all();
        }
        return 0;
    }

    case cc("dfin"):
    case cc("dtfi"): {
        releaseSurfs();
        std::lock_guard<std::mutex> lk(s->mu);
        s->frag.reset();
        if (!s->started || s->stopping) {
            s->sendStatus(h.type, h.request, kBadState);
            return 0;
        }
        WorkItem item;
        item.kind = WorkItem::Finish;
        item.reqId = h.request;
        item.msgType = h.type;
        s->queue.push_back(std::move(item));
        s->cv.notify_all();
        return 0;
    }

    case cc("dinv"): {
        releaseSurfs();
        bool delegatedToWorker = false;
        {
            std::lock_guard<std::mutex> lk(s->mu);
            if (s->workerRunning && !s->stopping) {
                s->cancelling = true;
                s->invReqId = h.request;
                delegatedToWorker = true;
                s->cv.notify_all();
            }
        }
        // NOTE: Do NOT block the main ingress thread waiting for worker.join() here,
        // because workerLoop needs ingress to deliver Demt FlagGuestReply messages
        // while retiring in-flight frames before replying to dinv!
        if (!delegatedToWorker) {
            s->stopAndJoin();
            s->sendStatus(h.type, h.request, 0);
        }
        return 0;
    }

    case cc("dsup"): {
        releaseSurfs();
        Plist p;
        const int keys[] = {p.string("PropertyType"), p.string("ReadWriteStatus")};
        const int vals[] = {p.string("Boolean"), p.string("ReadOnly")};
        const int name = p.string("UsingHardwareAcceleratedVideoDecoder");
        const int type = p.dict(keys, vals, 2);
        const int root = p.dict(&name, &type, 1);
        uint8_t b[512];
        Writer w(b, sizeof b);
        w.header(h.type, FlagReply, h.uuid, h.request);
        w.s32(cc(",err"), 0);
        w.plist(cc(",sup"), p, root);
        if (w.ok()) s->sendRaw(b, w.size());
        return 0;
    }

    case cc("dcop"): {
        releaseSurfs();
        Param kp;
        char key[96] = {};
        if (param(m, n, cc(",key"), kp) && plistString(kp.value, kp.size, key, sizeof key) &&
            !strcmp(key, "UsingHardwareAcceleratedVideoDecoder")) {
            bool hw = false;
            {
                std::lock_guard<std::mutex> lk(s->mu);
                hw = s->started && !s->stopping;
            }
            Plist p;
            const int root = p.boolean(hw);
            uint8_t b[256];
            Writer w(b, sizeof b);
            w.header(h.type, FlagReply, h.uuid, h.request);
            w.s32(cc(",err"), 0);
            w.plist(cc(",val"), p, root);
            if (w.ok()) s->sendRaw(b, w.size());
        } else {
            s->sendStatus(h.type, h.request, kPropNotSupported);
        }
        return 0;
    }

    case cc("dset"):
    case cc("dmul"):
    default:
        releaseSurfs();
        if (h.flags & FlagRequest) s->sendStatus(h.type, h.request, kPropNotSupported);
        return 0;
    }
}

} // namespace xnuvideo
