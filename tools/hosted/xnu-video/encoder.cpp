// SPDX-License-Identifier: GPL-2.0-only
// FFmpeg NVENC encoder (h264_nvenc / hevc_nvenc) + macOS 27.3 VideoToolbox paravirtualization encoder host.
#include "video_host.h"
#include "foreign_mem.h"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <thread>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/opt.h>
#include <libavutil/pixfmt.h>
}

namespace xnuvideo {

using namespace vtwire;

namespace {

constexpr const char *kAvcEncId   = "org.xnulinux.video.encoder.avc";
constexpr const char *kAvcEncName = "XnuVideo NVENC H.264";
constexpr const char *kHevcEncId  = "org.xnulinux.video.encoder.hevc";
constexpr const char *kHevcEncName = "XnuVideo NVENC HEVC";

constexpr uint32_t kMaxSpsPps = 256;
constexpr uint32_t kMaxParamBox = 1024;
// The guest's driver can hold 64 surfaces for one process, which all of its sessions share. NVENC gets one frame at a
// time here, so a longer queue wouldn't make it faster.
constexpr size_t kMaxQueuedFrames = 8;

struct AvcParamSets {
    uint8_t sps[kMaxSpsPps] = {}, pps[kMaxSpsPps] = {};
    uint32_t spsLen = 0, ppsLen = 0;
    bool valid() const { return spsLen >= 4 && ppsLen >= 2; }
};

struct HevcParamSets {
    uint8_t vps[kMaxSpsPps] = {}, sps[kMaxSpsPps] = {}, pps[kMaxSpsPps] = {};
    uint32_t vpsLen = 0, spsLen = 0, ppsLen = 0;
    bool valid() const { return vpsLen >= 4 && spsLen >= 16 && ppsLen >= 2; }
};

uint32_t buildAvcC(const AvcParamSets &ps, uint8_t *out, uint32_t cap) {
    if (!ps.valid() || !out) return 0;
    const uint8_t profile = ps.sps[1], compat = ps.sps[2], level = ps.sps[3];
    const bool highExt = (profile == 100 || profile == 110 || profile == 122 || profile == 144);
    const uint32_t need = 11u + ps.spsLen + ps.ppsLen + (highExt ? 4u : 0u);
    if (need > cap) return 0;
    uint32_t at = 0;
    out[at++] = 1; out[at++] = profile; out[at++] = compat; out[at++] = level;
    out[at++] = 0xff; out[at++] = 0xe1;
    out[at++] = uint8_t(ps.spsLen >> 8); out[at++] = uint8_t(ps.spsLen & 0xff);
    memcpy(out + at, ps.sps, ps.spsLen); at += ps.spsLen;
    out[at++] = 1;
    out[at++] = uint8_t(ps.ppsLen >> 8); out[at++] = uint8_t(ps.ppsLen & 0xff);
    memcpy(out + at, ps.pps, ps.ppsLen); at += ps.ppsLen;
    if (highExt) { out[at++] = 0xfd; out[at++] = 0xf8; out[at++] = 0xf8; out[at++] = 0x00; }
    return at;
}

uint32_t buildHvcC(const HevcParamSets &ps, uint8_t *out, uint32_t cap) {
    if (!ps.valid() || !out) return 0;
    const uint32_t need = 23u + 15u + ps.vpsLen + ps.spsLen + ps.ppsLen;
    if (need > cap) return 0;
    struct EbspBits {
        const uint8_t *p; uint32_t n, byte = 0, bit = 0, zeros = 0; bool good = true;
        uint32_t read(unsigned count) {
            if (!good || count > 32) { good = false; return 0; }
            uint32_t v = 0;
            for (unsigned i = 0; i < count; ++i) {
                if (!bit && byte < n && zeros >= 2 && p[byte] == 3) { ++byte; zeros = 0; }
                if (byte >= n) { good = false; return 0; }
                v = (v << 1) | ((p[byte] >> (7 - bit)) & 1u);
                if (++bit == 8) { zeros = p[byte] ? 0 : zeros + 1; ++byte; bit = 0; }
            }
            return v;
        }
        uint32_t ue() {
            unsigned z = 0;
            while (good && !read(1)) if (++z > 31) { good = false; return 0; }
            return good ? ((1u << z) - 1u) + read(z) : 0;
        }
    } b{ps.sps + 2, ps.spsLen - 2};
    (void)b.read(4);
    const uint32_t maxSubMinus1 = b.read(3);
    const uint32_t numTemporalLayers = maxSubMinus1 + 1;
    const uint32_t temporalNested = b.read(1);
    if (maxSubMinus1 > 6) return 0;
    const uint32_t profileSpace = b.read(2), tierFlag = b.read(1), profileIdc = b.read(5);
    const uint32_t compat = b.read(32), cHi = b.read(16), cLo = b.read(32), levelIdc = b.read(8);
    bool subProf[7] = {}, subLvl[7] = {};
    for (uint32_t i = 0; i < maxSubMinus1; ++i) { subProf[i] = b.read(1); subLvl[i] = b.read(1); }
    if (maxSubMinus1 > 0) for (uint32_t i = maxSubMinus1; i < 8; ++i) (void)b.read(2);
    for (uint32_t i = 0; i < maxSubMinus1; ++i) {
        if (subProf[i]) { (void)b.read(32); (void)b.read(32); (void)b.read(24); }
        if (subLvl[i]) (void)b.read(8);
    }
    (void)b.ue();
    const uint32_t chromaFmt = b.ue();
    if (chromaFmt > 3) return 0;
    if (chromaFmt == 3) (void)b.read(1);
    (void)b.ue(); (void)b.ue();
    if (b.read(1)) { (void)b.ue(); (void)b.ue(); (void)b.ue(); (void)b.ue(); }
    const uint32_t bdLuma = b.ue(), bdChroma = b.ue();
    if (!b.good || bdLuma > 6 || bdChroma > 6) return 0;

    uint32_t at = 0;
    out[at++] = 1;
    out[at++] = uint8_t((profileSpace << 6) | (tierFlag << 5) | (profileIdc & 0x1fu));
    put32(out + at, compat); at += 4;
    out[at++] = uint8_t(cHi >> 8); out[at++] = uint8_t(cHi & 0xffu);
    put32(out + at, cLo); at += 4;
    out[at++] = uint8_t(levelIdc);
    out[at++] = 0xf0; out[at++] = 0x00;
    out[at++] = 0xfc;
    out[at++] = uint8_t(0xfcu | (chromaFmt & 3u));
    out[at++] = uint8_t(0xf8u | (bdLuma & 7u));
    out[at++] = uint8_t(0xf8u | (bdChroma & 7u));
    out[at++] = 0; out[at++] = 0;
    out[at++] = uint8_t(((numTemporalLayers & 7u) << 3) | (temporalNested ? 4u : 0u) | 3u);
    out[at++] = 3;
    const struct { uint8_t type; const uint8_t *data; uint32_t len; } arrays[3] = {
        {32, ps.vps, ps.vpsLen}, {33, ps.sps, ps.spsLen}, {34, ps.pps, ps.ppsLen},
    };
    for (const auto &a : arrays) {
        out[at++] = uint8_t(0x80u | a.type);
        out[at++] = 0; out[at++] = 1;
        out[at++] = uint8_t(a.len >> 8); out[at++] = uint8_t(a.len & 0xffu);
        memcpy(out + at, a.data, a.len);
        at += a.len;
    }
    return at;
}

bool convertAnnexBToAvcc(const uint8_t *in, uint32_t inLen, std::vector<uint8_t> &out,
                         AvcParamSets &ps, bool &isSync, bool &psUpdated) {
    out.clear(); isSync = false; psUpdated = false;
    auto findStart = [&](uint32_t from, uint32_t &scLen) -> uint32_t {
        for (uint32_t i = from; i + 2 < inLen; ++i) {
            if (in[i] == 0 && in[i + 1] == 0) {
                if (in[i + 2] == 1) { scLen = 3; return i; }
                if (i + 3 < inLen && in[i + 2] == 0 && in[i + 3] == 1) { scLen = 4; return i; }
            }
        }
        scLen = 0; return inLen;
    };
    uint32_t scLen = 0, pos = findStart(0, scLen);
    bool hasVcl = false;
    while (pos < inLen) {
        const uint32_t nalStart = pos + scLen;
        uint32_t nextSc = 0;
        const uint32_t nextPos = findStart(nalStart, nextSc);
        uint32_t nalEnd = nextPos;
        while (nalEnd > nalStart && in[nalEnd - 1] == 0) --nalEnd;
        if (nalEnd > nalStart) {
            const uint32_t len = nalEnd - nalStart;
            const uint8_t nalType = in[nalStart] & 0x1fu;
            if (nalType == 7 && len <= kMaxSpsPps) {
                if (ps.spsLen != len || memcmp(ps.sps, in + nalStart, len)) {
                    memcpy(ps.sps, in + nalStart, len); ps.spsLen = len; psUpdated = true;
                }
            } else if (nalType == 8 && len <= kMaxSpsPps) {
                if (ps.ppsLen != len || memcmp(ps.pps, in + nalStart, len)) {
                    memcpy(ps.pps, in + nalStart, len); ps.ppsLen = len; psUpdated = true;
                }
            } else if (nalType == 1 || nalType == 5 || nalType == 6) {
                if (nalType == 5) { isSync = true; hasVcl = true; }
                else if (nalType == 1) hasVcl = true;
                const size_t off = out.size();
                out.resize(off + 4 + len);
                put32(out.data() + off, len);
                memcpy(out.data() + off + 4, in + nalStart, len);
            }
        }
        pos = nextPos; scLen = nextSc;
    }
    return hasVcl && !out.empty();
}

bool convertHevcAnnexBToHvcc(const uint8_t *in, uint32_t inLen, std::vector<uint8_t> &out,
                             HevcParamSets &ps, bool &isSync, bool &psUpdated) {
    out.clear(); isSync = false; psUpdated = false;
    auto findStart = [&](uint32_t from, uint32_t &scLen) -> uint32_t {
        for (uint32_t i = from; i + 2 < inLen; ++i) {
            if (in[i] == 0 && in[i + 1] == 0) {
                if (in[i + 2] == 1) { scLen = 3; return i; }
                if (i + 3 < inLen && in[i + 2] == 0 && in[i + 3] == 1) { scLen = 4; return i; }
            }
        }
        scLen = 0; return inLen;
    };
    auto storePs = [&](uint8_t *dst, uint32_t &dstLen, const uint8_t *src, uint32_t len) {
        if (len > kMaxSpsPps) return;
        if (dstLen != len || memcmp(dst, src, len)) {
            memcpy(dst, src, len); dstLen = len; psUpdated = true;
        }
    };
    uint32_t scLen = 0, pos = findStart(0, scLen);
    bool hasVcl = false;
    while (pos < inLen) {
        const uint32_t nalStart = pos + scLen;
        uint32_t nextSc = 0;
        const uint32_t nextPos = findStart(nalStart, nextSc);
        uint32_t nalEnd = nextPos;
        while (nalEnd > nalStart && in[nalEnd - 1] == 0) --nalEnd;
        if (nalEnd > nalStart + 1) {
            const uint32_t len = nalEnd - nalStart;
            const uint8_t nalType = (in[nalStart] >> 1) & 0x3fu;
            if (nalType == 32) storePs(ps.vps, ps.vpsLen, in + nalStart, len);
            else if (nalType == 33) storePs(ps.sps, ps.spsLen, in + nalStart, len);
            else if (nalType == 34) storePs(ps.pps, ps.ppsLen, in + nalStart, len);
            else if (nalType <= 31 || nalType == 39 || nalType == 40) {
                if (nalType <= 31) hasVcl = true;
                if (nalType == 19 || nalType == 20 || nalType == 21) isSync = true;
                const size_t off = out.size();
                out.resize(off + 4 + len);
                put32(out.data() + off, len);
                memcpy(out.data() + off + 4, in + nalStart, len);
            }
        }
        pos = nextPos; scLen = nextSc;
    }
    return hasVcl && !out.empty();
}

// VideoToolbox's profile and level strings (kVTProfileLevel_*) and NVENC's names for them. The list is what "esup" offers.
struct Profile { const char *name; const char *nvenc; bool autoLevelOnly; };
constexpr Profile kAvcProfiles[] = {
    {"H264_ConstrainedBaseline", "baseline", true}, {"H264_Baseline", "baseline", false}, {"H264_Main", "main", false},
    {"H264_ConstrainedHigh", "high", true}, {"H264_High", "high", false},
};
constexpr Profile kHevcProfiles[] = {{"HEVC_Main", "main", true}, {"HEVC_Main10", "main10", true}};
// H.264's levels (Table A-1): macroblocks a second and a frame
struct Level { const char *name; const char *nvenc; uint32_t maxMbps, maxFrame; };
constexpr Level kAvcLevels[] = {
    {"1_3", "1.3", 11880, 396}, {"3_0", "3.0", 40500, 1620}, {"3_1", "3.1", 108000, 3600}, {"3_2", "3.2", 216000, 5120},
    {"4_0", "4.0", 245760, 8192}, {"4_1", "4.1", 245760, 8192}, {"4_2", "4.2", 522240, 8704}, {"5_0", "5.0", 589824, 22080},
    {"5_1", "5.1", 983040, 36864}, {"5_2", "5.2", 2073600, 36864},
};

// The strings of CoreVideo's color attachments (kCVImageBuffer*) and FFmpeg's numbers for them
struct ColorName { const char *name; int value; };
constexpr ColorName kPrimaries[] = {
    {"ITU_R_709_2", AVCOL_PRI_BT709}, {"EBU_3213", AVCOL_PRI_BT470BG}, {"SMPTE_C", AVCOL_PRI_SMPTE170M},
    {"P3_D65", AVCOL_PRI_SMPTE432}, {"DCI_P3", AVCOL_PRI_SMPTE431}, {"ITU_R_2020", AVCOL_PRI_BT2020},
};
constexpr ColorName kTransfers[] = {
    {"ITU_R_709_2", AVCOL_TRC_BT709}, {"SMPTE_240M_1995", AVCOL_TRC_SMPTE240M}, {"ITU_R_2020", AVCOL_TRC_BT2020_10},
    {"SMPTE_ST_2084_PQ", AVCOL_TRC_SMPTE2084}, {"ITU_R_2100_HLG", AVCOL_TRC_ARIB_STD_B67}, {"IEC_sRGB", AVCOL_TRC_IEC61966_2_1},
    {"Linear", AVCOL_TRC_LINEAR},
};
constexpr ColorName kMatrices[] = {
    {"ITU_R_709_2", AVCOL_SPC_BT709}, {"ITU_R_601_4", AVCOL_SPC_SMPTE170M}, {"SMPTE_240M_1995", AVCOL_SPC_SMPTE240M},
    {"ITU_R_2020", AVCOL_SPC_BT2020_NCL},
};
static_assert(AVCOL_PRI_UNSPECIFIED == 2 && AVCOL_TRC_UNSPECIFIED == 2 && AVCOL_SPC_UNSPECIFIED == 2, "one value for all three");
template <size_t N> int colorValue(const ColorName (&names)[N], const std::string &s) {
    for (const ColorName &c : names) if (s == c.name) return c.value;
    return AVCOL_PRI_UNSPECIFIED;   // none given, or one the bitstream has no number for
}

struct EncSettings {
    bool hevc = false;
    uint32_t width = 0, height = 0;
    double fps = 30;
    uint32_t averageBitRate = 0;
    uint32_t constantBitRate = 0;
    uint32_t maxKeyFrameInterval = 0;
    uint32_t maxKeyFrameDurationMs = 0;
    double quality = -1.0;
    uint32_t bitDepth = 8;
    bool realTime = false;
    bool allowTemporal = true;
    bool prioritizeSpeed = false;
    std::string profileLevel = "H264_High_AutoLevel";
    std::string entropyMode;                    // H264EntropyMode: "CAVLC", "CABAC"; empty: the profile's
    double limitBytes = 0, limitSeconds = 0;    // DataRateLimits' tightest pair; 0: none
    std::string colorPrimaries, transferFunction, ycbcrMatrix;

    void init(bool isHevc) {
        hevc = isHevc;
        bitDepth = 8;
        profileLevel = isHevc ? "HEVC_Main_AutoLevel" : "H264_High_AutoLevel";
    }
    uint32_t effectiveBitrate() const {
        uint32_t br = constantBitRate ? constantBitRate : averageBitRate;
        if (!br) {
            const uint64_t px = uint64_t(width) * height;
            br = px >= 3840ull * 2160 ? 20000000u : px >= 1920ull * 1080 ? 8000000u : 4000000u;
        }
        return br < 64000u ? 64000u : br > 200000000u ? 200000000u : br;
    }
    // The profile and, for one of H.264's with a level, the level. False: not one of the names offered.
    bool parseProfile(const std::string &name, const Profile *&profile, const Level *&level) const {
        profile = nullptr; level = nullptr;
        auto find = [&](const Profile *list, size_t count) {
            for (size_t i = 0; i < count && !profile; ++i) {
                const std::string prefix = std::string(list[i].name) + "_";
                if (name.compare(0, prefix.size(), prefix)) continue;
                const std::string rest = name.substr(prefix.size());
                if (rest == "AutoLevel") { profile = &list[i]; return; }
                if (list[i].autoLevelOnly) continue;
                for (const Level &l : kAvcLevels) if (rest == l.name) { profile = &list[i]; level = &l; }
            }
        };
        if (hevc) find(kHevcProfiles, sizeof kHevcProfiles / sizeof *kHevcProfiles);
        else find(kAvcProfiles, sizeof kAvcProfiles / sizeof *kAvcProfiles);
        return profile != nullptr;
    }
    bool levelHolds(const Level &l) const {
        const uint32_t mbs = ((width + 15) / 16) * ((height + 15) / 16);
        return mbs <= l.maxFrame && mbs * fps <= l.maxMbps;
    }
    uint32_t effectiveGop() const {
        if (!allowTemporal) return 1;
        uint32_t g = maxKeyFrameInterval;
        if (!g && maxKeyFrameDurationMs) g = uint32_t((maxKeyFrameDurationMs * fps + 500) / 1000);
        if (!g) g = uint32_t(fps * 2 + 0.5);
        return g < 1 ? 1 : g > 600 ? 600 : g;
    }

    int applyProp(const char *key, const PlistView &pv, uint64_t vr, bool locked) {
        if (!strcmp(key, "ProfileLevel")) {
            if (locked) return kPropReadOnly;
            char s[64];
            if (!pv.asString(vr, s, sizeof s)) return kParamErr;
            const Profile *profile; const Level *level;
            if (!parseProfile(s, profile, level)) return kParamErr;
            bitDepth = !strcmp(profile->nvenc, "main10") ? 10 : 8;
            profileLevel = s;
            return 0;
        }
        double d = 0; bool b = false; char s[64];
        if (!strcmp(key, "AverageBitRate")) { if (!pv.asDouble(vr, d) || d < 0) return kParamErr; averageBitRate = uint32_t(d); return 0; }
        if (!strcmp(key, "ConstantBitRate")) { if (!pv.asDouble(vr, d) || d < 0) return kParamErr; constantBitRate = uint32_t(d); return 0; }
        if (!strcmp(key, "Quality")) { if (!pv.asDouble(vr, d) || d < 0 || d > 1) return kParamErr; quality = d; return 0; }
        if (!strcmp(key, "MaxKeyFrameInterval")) { if (!pv.asDouble(vr, d) || d < 0) return kParamErr; maxKeyFrameInterval = uint32_t(d); return 0; }
        if (!strcmp(key, "MaxKeyFrameIntervalDuration")) { if (!pv.asDouble(vr, d) || d < 0) return kParamErr; maxKeyFrameDurationMs = uint32_t(d * 1000.0); return 0; }
        if (!strcmp(key, "ExpectedFrameRate")) { if (!pv.asDouble(vr, d) || d <= 0) return kParamErr; fps = d > 120 ? 120 : d < 1 ? 1 : d; return 0; }
        if (!strcmp(key, "DataRateLimits")) {   // bytes, seconds, bytes, seconds...: not more than that in any such time
            uint64_t refs[16]; uint32_t count = 0;
            if (!pv.arrayItems(vr, refs, 16, count) || (count & 1)) return kParamErr;
            double bytes = 0, seconds = 0;
            for (uint32_t i = 0; i < count; i += 2) {
                double by = 0, se = 0;
                if (!pv.asDouble(refs[i], by) || !pv.asDouble(refs[i + 1], se) || !(by > 0) || !(se > 0)) return kParamErr;
                if (!seconds || by / se < bytes / seconds) { bytes = by; seconds = se; }
            }
            limitBytes = bytes; limitSeconds = seconds;
            return 0;
        }
        if (!hevc && !strcmp(key, "H264EntropyMode")) {
            if (!pv.asString(vr, s, sizeof s) || (strcmp(s, "CAVLC") && strcmp(s, "CABAC"))) return kParamErr;
            entropyMode = s;
            return 0;
        }
        if (!strcmp(key, "RealTime")) { if (!pv.asBool(vr, b)) return kParamErr; realTime = b; return 0; }
        if (!strcmp(key, "AllowFrameReordering")) { if (!pv.asBool(vr, b)) return kParamErr; return 0; }
        if (!strcmp(key, "AllowTemporalCompression")) { if (!pv.asBool(vr, b)) return kParamErr; allowTemporal = b; return 0; }
        if (!strcmp(key, "PrioritizeEncodingSpeedOverQuality")) { if (!pv.asBool(vr, b)) return kParamErr; prioritizeSpeed = b; return 0; }
        if (!strcmp(key, "ColorPrimaries")) { if (!pv.asString(vr, s, sizeof s)) return kParamErr; colorPrimaries = s; return 0; }
        if (!strcmp(key, "TransferFunction")) { if (!pv.asString(vr, s, sizeof s)) return kParamErr; transferFunction = s; return 0; }
        if (!strcmp(key, "YCbCrMatrix")) { if (!pv.asString(vr, s, sizeof s)) return kParamErr; ycbcrMatrix = s; return 0; }
        return kPropNotSupported;
    }

    int copyProp(const char *key, bool started, Plist &p, int &outVal) const {
        if (!strcmp(key, "UsingHardwareAcceleratedVideoEncoder")) { outVal = p.boolean(started); return 0; }
        if (!strcmp(key, "AllowFrameReordering")) { outVal = p.boolean(false); return 0; }
        if (!strcmp(key, "AllowTemporalCompression")) { outVal = p.boolean(allowTemporal); return 0; }
        if (!strcmp(key, "RealTime")) { outVal = p.boolean(realTime); return 0; }
        if (!strcmp(key, "AverageBitRate")) { outVal = p.integer(effectiveBitrate()); return 0; }
        if (!strcmp(key, "ConstantBitRate")) { outVal = p.integer(constantBitRate); return 0; }
        if (!strcmp(key, "ExpectedFrameRate")) { outVal = p.real(fps); return 0; }
        if (!strcmp(key, "MaxKeyFrameInterval")) { outVal = p.integer(maxKeyFrameInterval); return 0; }
        if (!strcmp(key, "ProfileLevel")) { outVal = p.string(profileLevel.c_str()); return 0; }
        if (!strcmp(key, "PrioritizeEncodingSpeedOverQuality")) { outVal = p.boolean(prioritizeSpeed); return 0; }
        if (!strcmp(key, "MaxKeyFrameIntervalDuration")) { outVal = p.real(maxKeyFrameDurationMs / 1000.0); return 0; }
        if (!strcmp(key, "Quality") && quality >= 0) { outVal = p.real(quality); return 0; }
        if (!strcmp(key, "DataRateLimits") && limitSeconds > 0) {
            const int pair[2] = {p.real(limitBytes), p.real(limitSeconds)};
            outVal = p.array(pair, 2);
            return 0;
        }
        const struct { const char *key; const std::string &value; } strings[] = {
            {"H264EntropyMode", entropyMode}, {"ColorPrimaries", colorPrimaries}, {"TransferFunction", transferFunction},
            {"YCbCrMatrix", ycbcrMatrix},
        };
        for (const auto &e : strings) if (!strcmp(key, e.key) && !e.value.empty()) { outVal = p.string(e.value.c_str()); return 0; }
        return kPropNotSupported;
    }
};

uint32_t serializeSampleBuffer(const uint8_t *avcc, uint32_t avccLen,
                               const uint8_t *paramBox, uint32_t paramBoxLen,
                               uint32_t width, uint32_t height,
                               const Time &pts, const Time &dur,
                               bool isSync, bool includeFdsc,
                               const EncSettings &st, bool fullRange,
                               std::vector<uint8_t> &out) {
    out.resize(avccLen + paramBoxLen + 4096);
    AtomBuf ab{out.data(), uint32_t(out.size()), 0, true};
    const uint32_t sbuf = ab.beginAtom(cc("sbuf"));

    struct LeTime { int64_t val; int32_t scale; uint32_t flags; int64_t epoch; };
    const LeTime lePts = {pts.value, pts.timescale, pts.flags, pts.epoch};
    const LeTime leDur = {dur.value, dur.timescale, dur.flags, dur.epoch};
    const LeTime stia[3] = {leDur, lePts, lePts};
    ab.atom(cc("opts"), &lePts, sizeof lePts);
    ab.atom(cc("stia"), stia, sizeof stia);
    ab.atom(cc("sdat"), avcc, avccLen);
    const uint32_t nsmp = 1;
    ab.atom(cc("nsmp"), &nsmp, 4);
    ab.atom(cc("ssiz"), &avccLen, 4);

    if (includeFdsc && paramBox && paramBoxLen) {
        const uint32_t fdsc = ab.beginAtom(cc("fdsc"));
        const uint32_t mdia = cc("vide"), codc = cc(st.hevc ? "hvc1" : "avc1");
        const uint32_t vdim[2] = {width, height};
        ab.atom(cc("mdia"), &mdia, 4);
        ab.atom(cc("vdim"), vdim, 8);
        ab.atom(cc("codc"), &codc, 4);
        const uint32_t extn = ab.beginAtom(cc("extn"));
        const uint32_t dict = ab.beginAtom(cc("dict"));
        {
            const uint32_t kv = ab.beginAtom(cc("keyv"));
            ab.idxKey(49);
            const uint32_t innerDict = ab.beginAtom(cc("dict"));
            const uint32_t innerKv = ab.beginAtom(cc("keyv"));
            ab.idxKey(st.hevc ? 112 : 105);
            ab.dataPlistAtom(cc("datv"), paramBox, paramBoxLen);
            ab.endAtom(innerKv); ab.endAtom(innerDict); ab.endAtom(kv);
        }
        {
            const uint32_t kv = ab.beginAtom(cc("keyv"));
            ab.idxKey(52);
            ab.stringPlistAtom(cc("strk"), st.hevc ? "HEVC" : "H.264");
            ab.endAtom(kv);
        }
        // The app's samples have this description, not the one of "Efds"; AVAssetWriter's 'colr' box comes from it
        auto named = [&](const char *key, const std::string &value) {
            if (value.empty()) return;
            const uint32_t kv = ab.beginAtom(cc("keyv"));
            ab.stringPlistAtom(cc("strk"), key); ab.stringPlistAtom(cc("strk"), value.c_str());
            ab.endAtom(kv);
        };
        named("CVImageBufferColorPrimaries", st.colorPrimaries);
        named("CVImageBufferTransferFunction", st.transferFunction);
        named("CVImageBufferYCbCrMatrix", st.ycbcrMatrix);
        if (fullRange) {
            const uint32_t kv = ab.beginAtom(cc("keyv"));
            ab.stringPlistAtom(cc("strk"), "FullRangeVideo"); ab.boolPlistAtom(cc("bulv"), true);
            ab.endAtom(kv);
        }
        ab.endAtom(dict); ab.endAtom(extn); ab.endAtom(fdsc);
    }
    {
        const uint32_t sary = ab.beginAtom(cc("sary"));
        const uint32_t aray = ab.beginAtom(cc("aray"));
        const uint32_t dict = ab.beginAtom(cc("dict"));
        auto addBoolAtt = [&](uint16_t idx, bool val) {
            const uint32_t kv = ab.beginAtom(cc("keyv"));
            ab.idxKey(idx); ab.boolPlistAtom(cc("bulv"), val); ab.endAtom(kv);
        };
        if (isSync) addBoolAtt(4, false);
        else { addBoolAtt(0, true); addBoolAtt(4, true); }
        ab.endAtom(dict); ab.endAtom(aray); ab.endAtom(sary);
    }
    ab.endAtom(sbuf);
    if (!ab.good) return 0;
    out.resize(ab.len);
    return ab.len;
}

bool readSurfaceToAVFrame(const ResolvedSurface &surf, uint32_t w, uint32_t h,
                          AVFrame *dst, bool dst10) {
    if (!surf.desc.handle_id || surf.ranges.empty() || surf.desc.plane_count < 2) return false;
    const XnuVidSurfaceDesc &sd = surf.desc;
    const bool src10 = (sd.pixel_format == cc("x420") || sd.pixel_format == cc("xf20"));
    const bool src8  = (sd.pixel_format == cc("420v") || sd.pixel_format == cc("420f"));
    if (!src10 && !src8) return false;
    if (sd.plane[0].width < w || sd.plane[0].height < h ||
        sd.plane[1].width < w / 2 || sd.plane[1].height < h / 2) return false;
    if (sd.map_base_offset > sd.map_total_bytes || sd.alloc_size > sd.map_total_bytes - sd.map_base_offset)
        return false;

    ForeignMem mem;
    if (!mem.map(surf.ranges.data(), uint32_t(surf.ranges.size()), size_t(sd.map_total_bytes)))
        return false;
    const uint8_t *base = mem.ptr + sd.map_base_offset;
    const uint8_t *srcY = base + sd.plane[0].offset;
    const uint8_t *srcUV = base + sd.plane[1].offset;

    auto copyPlane = [&](uint8_t *dBase, int dStride, const uint8_t *sBase, uint64_t sStride, uint32_t rows) {
        for (uint32_t y = 0; y < rows; ++y) {
            uint8_t *d = dBase + size_t(y) * dStride;
            const uint8_t *s = sBase + size_t(y) * sStride;
            if (src10 == dst10) {
                memcpy(d, s, size_t(w) * (dst10 ? 2 : 1));
            } else if (src10) {
                for (uint32_t x = 0; x < w; ++x) d[x] = s[x * 2 + 1];
            } else {
                for (uint32_t x = 0; x < w; ++x) { d[x * 2] = 0; d[x * 2 + 1] = s[x]; }
            }
        }
    };
    copyPlane(dst->data[0], dst->linesize[0], srcY, sd.plane[0].stride, h);
    copyPlane(dst->data[1], dst->linesize[1], srcUV, sd.plane[1].stride, h / 2);
    return true;
}

// Of the surface's samples: a video's format says it, and readSurfaceToAVFrame leaves them as they are.
AVColorRange surfaceRange(const ResolvedSurface &surf) {
    return surf.desc.pixel_format == cc("420f") || surf.desc.pixel_format == cc("xf20") ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
}

struct EncWorkItem {
    enum Kind { Frame, Complete } kind = Frame;
    int64_t token = 0;
    Time pts, dur;
    uint8_t inputUuid[16] = {};
    ResolvedSurface surface;
    bool forceKeyFrame = false;
    uint64_t reqId = 0;
};

} // namespace

bool isEncoderMessage(uint32_t t) {
    switch (t) {
    case cc("+enc"): case cc("-enc"): case cc("esup"): case cc("ecop"):
    case cc("eset"): case cc("emul"): case cc("esta"): case cc("epfr"):
    case cc("efrm"): case cc("ecfr"): case cc("einv"): case cc("Epba"):
    case cc("Efds"): case cc("Eemt"): case cc("ebps"): case cc("eeps"):
    case cc("ests"): case cc("etil"): case cc("epti"): case cc("ecti"):
    case cc("emif"):
        return true;
    default:
        return false;
    }
}

unsigned buildEncoderInventory(Plist &p, int *entries, unsigned maxEntries) {
    unsigned n = 0;
    auto add = [&](bool hevc) {
        const int keys[5] = {
            p.string("CMClassImplementationID"), p.string("CMClassImplementationName"),
            p.string("VTCodecName"), p.string("VTCodecType"), p.string("VTRating"),
        };
        const int vals[5] = {
            p.string(hevc ? kHevcEncId : kAvcEncId),
            p.string(hevc ? kHevcEncName : kAvcEncName),
            p.string(hevc ? "HEVC" : "H.264"),
            p.integer(int64_t(cc(hevc ? "hvc1" : "avc1"))),
            p.integer(400),
        };
        entries[n++] = p.dict(keys, vals, 5);
    };
    if (n < maxEntries && avcodec_find_encoder_by_name("h264_nvenc")) add(false);
    if (n < maxEntries && avcodec_find_encoder_by_name("hevc_nvenc")) add(true);
    return n;
}

bool parsePlusEncCodec(const uint8_t *m, uint32_t n, bool &isHevc) {
    Param cidP;
    char cid[96] = {};
    if (param(m, n, cc(",cid"), cidP) && cidP.type == cc("=pls") &&
        plistString(cidP.value, cidP.size, cid, sizeof cid)) {
        if (!strcmp(cid, kAvcEncId)) { isHevc = false; return true; }
        if (!strcmp(cid, kHevcEncId)) { isHevc = true; return true; }
    }
    int32_t cod = 0;
    if (paramS32(m, n, cc(",cod"), cod)) {
        if (uint32_t(cod) == cc("avc1")) { isHevc = false; return true; }
        if (uint32_t(cod) == cc("hvc1")) { isHevc = true; return true; }
    }
    return false;
}

class EncodeSession {
public:
    VideoEngine *engine = nullptr;
    uint32_t client_id = 0;
    int32_t pid = 0;
    uint8_t uuid[16] = {};

    std::mutex mu;
    std::condition_variable cv;
    EncSettings settings;
    bool started = false;
    bool cancelling = false;
    bool stopping = false;
    uint64_t invReqId = 0;
    bool estaPending = false;
    uint64_t estaReq = 0, epbaReq = 0;
    bool efdsDone = false;

    uint64_t nextHostReq = 200;
    uint64_t waitingReqId = 0;
    uint32_t waitingType = 0;
    bool replyArrived = false;
    int32_t replyErr = 0;

    AvcParamSets avcPs;
    HevcParamSets hevcPs;
    uint8_t paramBox[kMaxParamBox] = {};
    uint32_t paramBoxLen = 0;

    AVCodecContext *avctx = nullptr;
    std::deque<EncWorkItem> queue;
    std::vector<uint64_t> heldReplies;   // "efrm" requests that wait for room in the queue
    std::thread worker;
    bool workerRunning = false;
    uint64_t framesIn = 0, framesOut = 0;
    int64_t framesEncoded = 0;   // the worker's: given to the encoder

    ~EncodeSession() { stopAndJoin(); }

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

    // VTCompressionSessionEncodeFrame returns when it has this.
    void acceptFrame(uint64_t req) {
        uint8_t b[128];
        Writer w(b, sizeof b);
        w.header(cc("efrm"), FlagReply, uuid, req);
        w.s32(cc(",err"), 0);
        w.u32(cc(",inf"), 1);
        if (w.ok()) sendRaw(b, w.size());
    }

    // With mu held.
    void acceptHeldFrames() {
        for (uint64_t req : heldReplies) acceptFrame(req);
        heldReplies.clear();
    }

    bool waitGuestReply(uint64_t reqId, uint32_t type, int32_t &outErr) {
        std::unique_lock<std::mutex> lk(mu);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
        cv.wait_until(lk, deadline, [&] {
            return stopping || (replyArrived && waitingReqId == reqId && waitingType == type);
        });
        const bool ok = !stopping && replyArrived && waitingReqId == reqId && waitingType == type;
        if (ok) outErr = replyErr;
        waitingReqId = 0; waitingType = 0; replyArrived = false;
        return ok;
    }

    // range: the first frame's; "epfr", before there is one, opens it for the usual one.
    bool ensureEncoderOpen(AVColorRange range = AVCOL_RANGE_UNSPECIFIED) {
        if (avctx && !framesEncoded && range != AVCOL_RANGE_UNSPECIFIED && avctx->color_range != range)
            avcodec_free_context(&avctx);
        if (avctx) return true;
        const AVCodec *codec = avcodec_find_encoder_by_name(settings.hevc ? "hevc_nvenc" : "h264_nvenc");
        if (!codec) return false;
        avctx = avcodec_alloc_context3(codec);
        if (!avctx) return false;
        avctx->width = int(settings.width);
        avctx->height = int(settings.height);
        avctx->pix_fmt = (settings.hevc && settings.bitDepth == 10) ? AV_PIX_FMT_P010LE : AV_PIX_FMT_NV12;
        avctx->framerate = av_d2q(settings.fps, 1001000);   // 29.97 and the like are not whole numbers
        avctx->time_base = av_inv_q(avctx->framerate);
        avctx->bit_rate = int64_t(settings.effectiveBitrate());
        avctx->color_primaries = AVColorPrimaries(colorValue(kPrimaries, settings.colorPrimaries));
        avctx->color_trc = AVColorTransferCharacteristic(colorValue(kTransfers, settings.transferFunction));
        avctx->colorspace = AVColorSpace(colorValue(kMatrices, settings.ycbcrMatrix));
        avctx->color_range = range == AVCOL_RANGE_JPEG ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
        avctx->gop_size = int(settings.effectiveGop());
        avctx->max_b_frames = 0;
        avctx->flags &= ~AV_CODEC_FLAG_GLOBAL_HEADER;

        av_opt_set(avctx->priv_data, "preset", (settings.realTime || settings.prioritizeSpeed) ? "p1" : "p4", 0);
        av_opt_set(avctx->priv_data, "tune", settings.realTime ? "ull" : "hq", 0);
        av_opt_set_int(avctx->priv_data, "delay", 0, 0);
        av_opt_set_int(avctx->priv_data, "forced-idr", 1, 0);
        av_opt_set_int(avctx->priv_data, "zerolatency", 1, 0);
        const Profile *profile = nullptr; const Level *level = nullptr;
        settings.parseProfile(settings.profileLevel, profile, level);
        av_opt_set(avctx->priv_data, "profile", profile->nvenc, 0);
        if (level && settings.levelHolds(*level)) {
            av_opt_set(avctx->priv_data, "level", level->nvenc, 0);
        } else if (level) {   // NVENC refuses to start, where the video would play: the level it needs is written instead
            fprintf(stderr, "xnu-videod: %s does not hold %ux%u at %.2f frames a second: the level is chosen\n",
                    settings.profileLevel.c_str(), settings.width, settings.height, settings.fps);
        }
        if (!settings.entropyMode.empty() && strcmp(profile->nvenc, "baseline"))   // baseline has CAVLC only
            av_opt_set(avctx->priv_data, "coder", settings.entropyMode == "CAVLC" ? "cavlc" : "cabac", 0);
        if (settings.limitSeconds > 0) {
            const double rate = settings.limitBytes * 8 / settings.limitSeconds, buffer = settings.limitBytes * 8;
            avctx->rc_max_rate = rate < 64000 ? 64000 : rate > 800000000 ? 800000000 : int64_t(rate);
            avctx->rc_buffer_size = buffer > INT32_MAX ? INT32_MAX : int(buffer);
            if (avctx->bit_rate > avctx->rc_max_rate) avctx->bit_rate = avctx->rc_max_rate;
        }
        if (settings.constantBitRate) {
            av_opt_set(avctx->priv_data, "rc", "cbr", 0);
        } else if (!settings.averageBitRate && settings.quality >= 0.0) {
            av_opt_set(avctx->priv_data, "rc", "vbr", 0);
            int cq = int(46.0 - settings.quality * 28.0);
            av_opt_set_int(avctx->priv_data, "cq", cq < 14 ? 14 : cq > 48 ? 48 : cq, 0);
        } else if (settings.limitSeconds > 0) {
            av_opt_set(avctx->priv_data, "rc", "vbr", 0);
        }

        if (avcodec_open2(avctx, codec, nullptr) < 0) {
            avcodec_free_context(&avctx);
            return false;
        }
        return true;
    }

    bool emitEemtChunked(uint64_t reqId, int64_t token, int32_t err, uint32_t efl,
                         const uint8_t *inputUuid, const uint8_t *sbuf, uint32_t sbufLen) {
        uint8_t chunk[EemtChunkLimit];
        if (!sbuf || !sbufLen) {
            Writer w(chunk, sizeof chunk);
            w.header(cc("Eemt"), FlagHostRequest, uuid, reqId);
            w.s64(cc(",frm"), token);
            w.s32(cc(",err"), err);
            w.u32(cc(",efl"), efl);
            if (inputUuid) w.uuid(cc(",uui"), inputUuid);
            if (!w.ok()) return false;
            sendRaw(chunk, w.size());
            return true;
        }
        const uint32_t firstMeta = HeaderBytes + 24 + 20 + 20 + (inputUuid ? 32u : 0u) + 16;
        const uint32_t firstMax = EemtChunkLimit - firstMeta;
        const uint32_t contMax = EemtChunkLimit - (HeaderBytes + 16);
        uint32_t off = 0;
        bool first = true;
        while (off < sbufLen) {
            const uint32_t maxSlice = first ? firstMax : contMax;
            const uint32_t slice = (sbufLen - off) < maxSlice ? (sbufLen - off) : maxSlice;
            const bool isFinal = (off + slice) == sbufLen;
            Writer w(chunk, sizeof chunk);
            w.header(cc("Eemt"), isFinal ? FlagHostRequest : FlagFragment, uuid, isFinal ? reqId : 0);
            if (first) {
                w.s64(cc(",frm"), token);
                w.s32(cc(",err"), err);
                w.u32(cc(",efl"), efl);
                if (inputUuid) w.uuid(cc(",uui"), inputUuid);
            }
            w.raw(cc(",sbf"), cc("=sbf"), sbuf + off, slice);
            if (!w.ok()) return false;
            sendRaw(chunk, w.size());
            off += slice;
            first = false;
        }
        return true;
    }

    bool sendEfds() {
        Plist p;
        const int ak = p.string(settings.hevc ? "hvcC" : "avcC");
        const int av = p.data(paramBox, paramBoxLen);
        const int extAtoms = p.dict(&ak, &av, 1);
        int keys[6] = {p.string("FormatName"), p.string("SampleDescriptionExtensionAtoms")};
        int vals[6] = {p.string(settings.hevc ? "HEVC" : "H.264"), extAtoms};
        uint32_t count = 2;
        auto add = [&](const char *key, int value) { keys[count] = p.string(key); vals[count++] = value; };
        if (!settings.colorPrimaries.empty()) add("CVImageBufferColorPrimaries", p.string(settings.colorPrimaries.c_str()));
        if (!settings.transferFunction.empty()) add("CVImageBufferTransferFunction", p.string(settings.transferFunction.c_str()));
        if (!settings.ycbcrMatrix.empty()) add("CVImageBufferYCbCrMatrix", p.string(settings.ycbcrMatrix.c_str()));
        if (avctx->color_range == AVCOL_RANGE_JPEG) add("FullRangeVideo", p.boolean(true));
        const int extDict = p.dict(keys, vals, count);

        uint64_t reqId = 0;
        {
            std::lock_guard<std::mutex> lk(mu);
            if (stopping) return false;
            reqId = nextHostReq++;
            waitingReqId = reqId;
            waitingType = cc("Efds");
            replyArrived = false;
        }
        uint8_t b[2048];
        Writer w(b, sizeof b);
        w.header(cc("Efds"), FlagHostRequest, uuid, reqId);
        w.s32(cc(",cod"), int32_t(cc(settings.hevc ? "hvc1" : "avc1")));
        w.s32(cc(",wdt"), int32_t(settings.width));
        w.s32(cc(",hgt"), int32_t(settings.height));
        w.plist(cc(",ext"), p, extDict);
        if (!w.ok()) return false;
        sendRaw(b, w.size());

        int32_t rErr = 0;
        return waitGuestReply(reqId, cc("Efds"), rErr) && !rErr;
    }

    void workerLoop() {
        AVFrame *frame = av_frame_alloc();
        AVPacket *pkt = av_packet_alloc();
        std::vector<uint8_t> avccBuf, sbufBuf;

        for (;;) {
            EncWorkItem item;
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
                    if (queue.size() <= kMaxQueuedFrames) acceptHeldFrames();
                }
            }

            if (doCancel) {
                std::deque<EncWorkItem> leftover;
                uint64_t replyReq = 0;
                {
                    std::lock_guard<std::mutex> lk(mu);
                    leftover.swap(queue);
                    acceptHeldFrames();
                    replyReq = invReqId;
                    invReqId = 0;
                }
                for (auto &w : leftover) {
                    if (w.kind == EncWorkItem::Complete) {
                        sendStatus(cc("ecfr"), w.reqId, 0);
                    } else {
                        if (w.surface.desc.handle_id) {
                            engine->callbacks().releaseSurface(client_id, w.surface.desc.handle_id);
                            w.surface.desc.handle_id = 0;
                        }
                        emitEemtChunked(nextHostReq++, w.token, 0, 3u, w.inputUuid, nullptr, 0);
                    }
                }
                {
                    std::lock_guard<std::mutex> lk(mu);
                    stopping = true;
                }
                if (replyReq) sendStatus(cc("einv"), replyReq, 0);
                break;
            }

            if (item.kind == EncWorkItem::Complete) {
                sendStatus(cc("ecfr"), item.reqId, 0);
                continue;
            }

            if (!ensureEncoderOpen(surfaceRange(item.surface))) {
                if (item.surface.desc.handle_id) engine->callbacks().releaseSurface(client_id, item.surface.desc.handle_id);
                uint64_t reqId = nextHostReq++;
                emitEemtChunked(reqId, item.token, kMalfunction, 3u, item.inputUuid, nullptr, 0);
                continue;
            }

            av_frame_unref(frame);
            frame->format = avctx->pix_fmt;
            frame->width = avctx->width;
            frame->height = avctx->height;
            frame->pts = framesEncoded;   // (framesIn is ahead of it by the frames queued)
            frame->color_range = avctx->color_range;
            frame->pict_type = item.forceKeyFrame ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
            if (av_frame_get_buffer(frame, 32) < 0) {
                if (item.surface.desc.handle_id) engine->callbacks().releaseSurface(client_id, item.surface.desc.handle_id);
                emitEemtChunked(nextHostReq++, item.token, kNoMemory, 3u, item.inputUuid, nullptr, 0);
                continue;
            }

            const bool dst10 = (avctx->pix_fmt == AV_PIX_FMT_P010LE);
            const bool readOk = readSurfaceToAVFrame(item.surface, settings.width, settings.height, frame, dst10);
            if (item.surface.desc.handle_id) {
                engine->callbacks().releaseSurface(client_id, item.surface.desc.handle_id);
                item.surface.desc.handle_id = 0;
            }
            if (!readOk || avcodec_send_frame(avctx, frame) < 0) {
                emitEemtChunked(nextHostReq++, item.token, kMalfunction, 3u, item.inputUuid, nullptr, 0);
                continue;
            }
            ++framesEncoded;

            av_packet_unref(pkt);
            int r = avcodec_receive_packet(avctx, pkt);
            if (r < 0) {
                emitEemtChunked(nextHostReq++, item.token, kMalfunction, 3u, item.inputUuid, nullptr, 0);
                continue;
            }

            bool isSync = false, psUpdated = false;
            const bool convOk = settings.hevc
                ? convertHevcAnnexBToHvcc(pkt->data, uint32_t(pkt->size), avccBuf, hevcPs, isSync, psUpdated)
                : convertAnnexBToAvcc(pkt->data, uint32_t(pkt->size), avccBuf, avcPs, isSync, psUpdated);
            av_packet_unref(pkt);

            if (!convOk || !(settings.hevc ? hevcPs.valid() : avcPs.valid())) {
                emitEemtChunked(nextHostReq++, item.token, kMalfunction, 3u, item.inputUuid, nullptr, 0);
                continue;
            }

            bool sendFdsc = false;
            if (!efdsDone || psUpdated) {
                paramBoxLen = settings.hevc ? buildHvcC(hevcPs, paramBox, sizeof paramBox)
                                            : buildAvcC(avcPs, paramBox, sizeof paramBox);
                if (!paramBoxLen || !sendEfds()) {
                    emitEemtChunked(nextHostReq++, item.token, kMalfunction, 3u, item.inputUuid, nullptr, 0);
                    continue;
                }
                efdsDone = true;
                sendFdsc = true;
            }

            const uint32_t sbufLen = serializeSampleBuffer(
                avccBuf.data(), uint32_t(avccBuf.size()), paramBox, paramBoxLen,
                settings.width, settings.height, item.pts, item.dur,
                isSync, sendFdsc, settings, avctx->color_range == AVCOL_RANGE_JPEG, sbufBuf);
            if (!sbufLen) {
                emitEemtChunked(nextHostReq++, item.token, kMalfunction, 3u, item.inputUuid, nullptr, 0);
                continue;
            }

            uint64_t eemtReq = 0;
            {
                std::lock_guard<std::mutex> lk(mu);
                if (stopping) break;
                eemtReq = nextHostReq++;
                waitingReqId = eemtReq;
                waitingType = cc("Eemt");
                replyArrived = false;
            }
            if (emitEemtChunked(eemtReq, item.token, 0, 1u, item.inputUuid, sbufBuf.data(), sbufLen)) {
                int32_t rErr = 0;
                if (waitGuestReply(eemtReq, cc("Eemt"), rErr) && !rErr) ++framesOut;
            }
        }

        {
            std::lock_guard<std::mutex> lk(mu);
            for (auto &w : queue) {
                if (w.surface.desc.handle_id) engine->callbacks().releaseSurface(client_id, w.surface.desc.handle_id);
            }
            queue.clear();
        }
        av_packet_free(&pkt);
        av_frame_free(&frame);
        if (avctx) avcodec_free_context(&avctx);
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
        }
        if (avctx) avcodec_free_context(&avctx);
    }
};

std::shared_ptr<EncodeSession> createEncodeSession(VideoEngine *engine, uint32_t client_id,
                                                   int32_t pid, const uint8_t uuid[16], bool hevc) {
    auto s = std::make_shared<EncodeSession>();
    s->engine = engine;
    s->client_id = client_id;
    s->pid = pid;
    memcpy(s->uuid, uuid, 16);
    s->settings.init(hevc);
    return s;
}

void closeEncodeSession(const std::shared_ptr<EncodeSession> &s) {
    if (s) s->stopAndJoin();
}

int handleEncodeMessage(const std::shared_ptr<EncodeSession> &s, const Header &h,
                        const uint8_t *m, uint32_t n, std::vector<ResolvedSurface> &&surfaces) {
    const auto &cb = s->engine->callbacks();
    auto releaseSurfs = [&]() { releaseAllSurfaces(cb, s->client_id, surfaces); };

    if (h.flags == FlagGuestReply) {
        releaseSurfs();
        int32_t err = 0;
        paramS32(m, n, cc(",err"), err);
        if (h.type == cc("Epba")) {
            uint64_t estaReq = 0;
            bool match = false;
            {
                std::lock_guard<std::mutex> lk(s->mu);
                if (s->estaPending && s->epbaReq == h.request && !s->stopping) {
                    s->estaPending = false;
                    estaReq = s->estaReq;
                    if (!err) s->started = true;
                    match = true;
                }
            }
            if (!match) return -1;
            s->sendStatus(cc("esta"), estaReq, err);
            return 0;
        }
        std::lock_guard<std::mutex> lk(s->mu);
        if (!s->stopping && s->waitingReqId == h.request && s->waitingType == h.type) {
            s->replyErr = err;
            s->replyArrived = true;
            s->cv.notify_all();
            return 0;
        }
        return -1;
    }

    switch (h.type) {
    case cc("esup"): {
        releaseSurfs();
        Plist p;
        const int kPT = p.string("PropertyType"), kRW = p.string("ReadWriteStatus");
        const int vRO = p.string("ReadOnly"), vRW = p.string("ReadWrite");
        const int vBool = p.string("Boolean"), vNum = p.string("Number"), vStr = p.string("String");
        auto mk = [&](int pt, int rw) { const int ks[2] = {kPT, kRW}, vs[2] = {pt, rw}; return p.dict(ks, vs, 2); };
        const int dBoolRO = mk(vBool, vRO), dBoolRW = mk(vBool, vRW), dNumRW = mk(vNum, vRW), dStrRW = mk(vStr, vRW);
        // The names an app may choose from: kVTPropertySupportedValueListKey
        std::vector<std::string> names;
        const bool hevc = s->settings.hevc;
        if (hevc) for (const Profile &pr : kHevcProfiles) names.push_back(std::string(pr.name) + "_AutoLevel");
        else for (const Profile &pr : kAvcProfiles) {
            names.push_back(std::string(pr.name) + "_AutoLevel");
            if (!pr.autoLevelOnly) for (const Level &l : kAvcLevels) names.push_back(std::string(pr.name) + "_" + l.name);
        }
        const int kList = p.string("SupportedValueList"), vEnum = p.string("Enumeration");
        auto mkEnum = [&](const std::vector<const char *> &list) {
            std::vector<int> items;
            for (const char *v : list) items.push_back(p.string(v));
            const int ks[3] = {kPT, kRW, kList}, vs[3] = {vEnum, vRW, p.array(items.data(), uint32_t(items.size()))};
            return p.dict(ks, vs, 3);
        };
        std::vector<const char *> profiles;
        for (const std::string &name : names) profiles.push_back(name.c_str());
        const int dProfiles = mkEnum(profiles), dLimits = p.dict(&kRW, &vRW, 1);
        std::vector<int> keys = {
            p.string("UsingHardwareAcceleratedVideoEncoder"), p.string("ProfileLevel"),
            p.string("AverageBitRate"), p.string("ConstantBitRate"), p.string("Quality"),
            p.string("MaxKeyFrameInterval"), p.string("MaxKeyFrameIntervalDuration"),
            p.string("ExpectedFrameRate"), p.string("RealTime"), p.string("AllowFrameReordering"),
            p.string("AllowTemporalCompression"), p.string("PrioritizeEncodingSpeedOverQuality"),
            p.string("ColorPrimaries"), p.string("TransferFunction"), p.string("YCbCrMatrix"),
        };
        std::vector<int> vals = {
            dBoolRO, dProfiles, dNumRW, dNumRW, dNumRW, dNumRW, dNumRW,
            dNumRW, dBoolRW, dBoolRW, dBoolRW, dBoolRW, dStrRW, dStrRW, dStrRW,
        };
        keys.push_back(p.string("DataRateLimits")); vals.push_back(dLimits);
        if (!hevc) { keys.push_back(p.string("H264EntropyMode")); vals.push_back(mkEnum({"CAVLC", "CABAC"})); }
        const int root = p.dict(keys.data(), vals.data(), uint32_t(keys.size()));
        uint8_t b[8192];
        Writer w(b, sizeof b);
        w.header(h.type, FlagReply, h.uuid, h.request);
        w.s32(cc(",err"), 0);
        w.plist(cc(",sup"), p, root);
        if (w.ok()) s->sendRaw(b, w.size());
        else s->sendStatus(h.type, h.request, kMalfunction);
        return 0;
    }

    case cc("ecop"): {
        releaseSurfs();
        Param kp;
        char key[96] = {};
        if (!param(m, n, cc(",key"), kp) || kp.type != cc("=pls") ||
            !plistString(kp.value, kp.size, key, sizeof key)) {
            s->sendStatus(h.type, h.request, kParamErr);
            return 0;
        }
        Plist p;
        int valNode = -1;
        int rc = 0;
        {
            std::lock_guard<std::mutex> lk(s->mu);
            rc = s->settings.copyProp(key, s->started && !s->stopping, p, valNode);
        }
        if (rc) { s->sendStatus(h.type, h.request, rc); return 0; }
        uint8_t b[512];
        Writer w(b, sizeof b);
        w.header(h.type, FlagReply, h.uuid, h.request);
        w.s32(cc(",err"), 0);
        w.plist(cc(",val"), p, valNode);
        if (w.ok()) s->sendRaw(b, w.size());
        return 0;
    }

    case cc("eset"): {
        releaseSurfs();
        Param kp, vp; char key[96] = {}; PlistView pv;
        if (!param(m, n, cc(",key"), kp) || !plistString(kp.value, kp.size, key, sizeof key) ||
            !param(m, n, cc(",val"), vp) || !pv.parse(vp.value, vp.size)) {
            s->sendStatus(h.type, h.request, kParamErr);
            return 0;
        }
        int rc = 0;
        {
            std::lock_guard<std::mutex> lk(s->mu);
            rc = s->settings.applyProp(key, pv, pv.topObject, s->avctx != nullptr);
        }
        s->sendStatus(h.type, h.request, rc);
        return 0;
    }

    case cc("emul"): {
        releaseSurfs();
        Param pp; PlistView pv;
        if (!param(m, n, cc(",pro"), pp) || !pv.parse(pp.value, pp.size)) {
            s->sendStatus(h.type, h.request, kParamErr);
            return 0;
        }
        int firstRc = 0;
        std::lock_guard<std::mutex> lk(s->mu);
        bool ok = pv.forEachDict(pv.topObject, [&](const char *k, uint64_t vr) {
            int rc = s->settings.applyProp(k, pv, vr, s->avctx != nullptr);
            if ((rc == kParamErr || rc == kPropReadOnly) && !firstRc) firstRc = rc;
            return true;
        });
        s->sendStatus(h.type, h.request, ok ? firstRc : kParamErr);
        return 0;
    }

    case cc("esta"): {
        releaseSurfs();
        int32_t w = 0, ht = 0;
        if (!paramWxh(m, n, cc(",vdi"), w, ht) || w < 64 || ht < 64 || w > 4096 || ht > 4096 || ((w | ht) & 1)) {
            s->sendStatus(h.type, h.request, kUnsupported);
            return 0;
        }
        uint64_t epbaReq = 0;
        bool isHevc = false;
        {
            std::lock_guard<std::mutex> lk(s->mu);
            if (s->started || s->estaPending || s->stopping) {
                s->sendStatus(h.type, h.request, kBadState);
                return 0;
            }
            s->settings.width = uint32_t(w);
            s->settings.height = uint32_t(ht);
            isHevc = s->settings.hevc;
            epbaReq = s->nextHostReq++;
            s->estaPending = true;
            s->estaReq = h.request;
            s->epbaReq = epbaReq;
        }
        Plist p;
        int fmts[4] = {}; unsigned nf = 0;
        fmts[nf++] = p.integer(int64_t(cc("420v")));
        fmts[nf++] = p.integer(int64_t(cc("420f")));
        if (isHevc) {
            fmts[nf++] = p.integer(int64_t(cc("x420")));
            fmts[nf++] = p.integer(int64_t(cc("xf20")));
        }
        const int keys[] = {p.string("Width"), p.string("Height"), p.string("PixelFormatType"),
                            p.string("BytesPerRowAlignment"), p.string("IOSurfaceProperties")};
        const int vals[] = {p.integer(w), p.integer(ht), p.array(fmts, nf), p.integer(16), p.dict(nullptr, nullptr, 0)};
        const int pba = p.dict(keys, vals, 5);
        uint8_t b[640];
        Writer wr(b, sizeof b);
        wr.header(cc("Epba"), FlagHostRequest, s->uuid, epbaReq);
        wr.plist(cc(",pba"), p, pba);
        if (wr.ok()) s->sendRaw(b, wr.size());
        return 0;
    }

    case cc("epfr"): {
        releaseSurfs();
        std::lock_guard<std::mutex> lk(s->mu);
        if (!s->started || s->stopping) { s->sendStatus(h.type, h.request, kBadState); return 0; }
        if (!s->ensureEncoderOpen()) { s->sendStatus(h.type, h.request, kEncNotAvailableNow); return 0; }
        if (!s->workerRunning) {
            s->workerRunning = true;
            s->worker = std::thread(&EncodeSession::workerLoop, s.get());
        }
        s->sendStatus(h.type, h.request, 0);
        return 0;
    }

    case cc("efrm"): {
        int64_t token = 0;
        Time pts, dur;
        Param uuiP, fprP;
        if (!paramS64(m, n, cc(",frm"), token) || !paramTime(m, n, cc(",pts"), pts) ||
            !paramTime(m, n, cc(",dur"), dur) || !param(m, n, cc(",uui"), uuiP) ||
            uuiP.type != cc("=uui") || uuiP.size != 16 ||
            surfaces.empty() || !surfaces[0].desc.handle_id) {
            releaseSurfs();
            return kBadData;
        }
        bool forceKey = false;
        if (param(m, n, cc(",fpr"), fprP) && fprP.type == cc("=pls")) {
            PlistView pv;
            if (pv.parse(fprP.value, fprP.size)) {
                pv.forEachDict(pv.topObject, [&](const char *k, uint64_t vr) {
                    if (!strcmp(k, "ForceKeyFrame")) { bool b = false; if (pv.asBool(vr, b)) forceKey = b; }
                    return true;
                });
            }
        }
        EncWorkItem item;
        item.kind = EncWorkItem::Frame;
        item.token = token;
        item.pts = pts;
        item.dur = dur;
        memcpy(item.inputUuid, uuiP.value, 16);
        item.forceKeyFrame = forceKey;
        item.surface = std::move(surfaces[0]);
        surfaces.erase(surfaces.begin());
        releaseSurfs();

        std::lock_guard<std::mutex> lk(s->mu);
        if (!s->started || s->stopping) {
            cb.releaseSurface(s->client_id, item.surface.desc.handle_id);
            return kBadState;
        }
        if (!s->workerRunning) {
            s->workerRunning = true;
            s->worker = std::thread(&EncodeSession::workerLoop, s.get());
        }
        ++s->framesIn;
        if (s->queue.size() < kMaxQueuedFrames) s->acceptFrame(h.request);
        else s->heldReplies.push_back(h.request);   // have the app wait

        s->queue.push_back(std::move(item));
        s->cv.notify_all();
        return 0;
    }

    case cc("ecfr"): {
        releaseSurfs();
        std::lock_guard<std::mutex> lk(s->mu);
        if (!s->started || s->stopping) { s->sendStatus(h.type, h.request, kBadState); return 0; }
        if (!s->workerRunning) { s->sendStatus(h.type, h.request, 0); return 0; }
        EncWorkItem item;
        item.kind = EncWorkItem::Complete;
        item.reqId = h.request;
        s->queue.push_back(std::move(item));
        s->cv.notify_all();
        return 0;
    }

    case cc("einv"): {
        releaseSurfs();
        bool delegated = false;
        {
            std::lock_guard<std::mutex> lk(s->mu);
            if (s->workerRunning && !s->stopping) {
                s->cancelling = true;
                s->invReqId = h.request;
                delegated = true;
                s->cv.notify_all();
            }
        }
        if (!delegated) {
            s->stopAndJoin();
            s->sendStatus(h.type, h.request, 0);
        }
        return 0;
    }

    case cc("ebps"): case cc("eeps"): case cc("ests"): case cc("etil"):
    case cc("epti"): case cc("ecti"): case cc("emif"):
        releaseSurfs();
        s->sendStatus(h.type, h.request, kUnsupported);
        return 0;

    default:
        releaseSurfs();
        if (h.flags & FlagRequest) s->sendStatus(h.type, h.request, kPropNotSupported);
        return 0;
    }
}

} // namespace xnuvideo
