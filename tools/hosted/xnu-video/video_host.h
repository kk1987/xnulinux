// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdint.h>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "XnuVideoProto.h"
#include "vtwire.h"

extern "C" {
#include <libavutil/buffer.h>
}

namespace xnuvideo {

// Standard VideoToolbox OSStatus codes
constexpr int kPropNotSupported     = -12900;
constexpr int kPropReadOnly         = -12901;
constexpr int kParamErr             = -12902;
constexpr int kBadState             = -12903;
constexpr int kNoMemory             = -12904;
constexpr int kBadData              = -12909;
constexpr int kUnsupported          = -12910;
constexpr int kMalfunction          = -12911;
constexpr int kDecNotAvailableNow   = -12913;
constexpr int kEncNotAvailableNow   = -12915;

struct ResolvedSurface {
    XnuVidSurfaceDesc desc = {};
    std::vector<XnuVidRange> ranges;
};

struct HostCallbacks {
    // Sends a vtpv message from host -> guest IOSharedDataQueue.
    std::function<bool(uint32_t client_id, const uint8_t *bytes, uint32_t len)> sendToGuest;
    // Tells guest kext to unlock + complete + release a previously pinned IOSurface handle.
    std::function<void(uint32_t client_id, uint32_t handle_id)> releaseSurface;
};

struct CodecCaps {
    uint32_t fourcc;
    uint32_t configAtom;
    uint32_t maxLevel;
    uint32_t maxBitDepth;
    uint32_t maxWidth;
    uint32_t maxHeight;
    uint8_t  profileCount;
    uint32_t profiles[4];
    const char *profileStrs[4];
    const char *fourccStr;
    const char *configAtomStr;
    const char *vtName;
    const char *vtId;
    const char *ffDecoderName;
};

constexpr uint32_t kMinWidth = 64, kMinHeight = 64;
constexpr uint32_t kMaxCanvasSide = 8192;
constexpr uint32_t kMaxCanvasBytes = 256u << 20;
constexpr uint32_t kMaxSurfaceBytes = 128u << 20;

const CodecCaps *findDecoderCaps(uint32_t fourcc);
const CodecCaps *allDecoderCaps(uint32_t &count);
int buildDecoderCapabilitiesPlist(vtwire::Plist &p, const CodecCaps &c);
int buildDecoderInventoryEntry(vtwire::Plist &p, const CodecCaps &c);

class DecodeSession;
class EncodeSession;

struct ClientState {
    uint32_t client_id = 0;
    int32_t pid = 0;
    std::string name;
    std::mutex mu;
    // Keyed by 16-byte session UUID string.
    std::unordered_map<std::string, std::shared_ptr<DecodeSession>> decoders;
    std::unordered_map<std::string, std::shared_ptr<EncodeSession>> encoders;
};

class VideoEngine {
public:
    explicit VideoEngine(HostCallbacks cb, bool verbose = false);
    ~VideoEngine();

    bool initGpu();
    bool decodeReady() const { return cuda_ctx_ != nullptr; }
    bool encodeReady() const { return encode_ready_; }
    AVBufferRef *cudaCtx() const { return cuda_ctx_; }
    bool verbose() const { return verbose_; }
    const HostCallbacks &callbacks() const { return cb_; }

    void onClientOpen(uint32_t client_id, int32_t pid, const char *name);
    void onClientClose(uint32_t client_id);
    // Returns synchronous selector-3 status (0 on normal dispatch, negative VT OSStatus on immediate reject).
    // Always takes ownership of releasing any surface handles in `surfaces`.
    int onGuestMessage(uint32_t client_id, const uint8_t *msg, uint32_t len,
                       std::vector<ResolvedSurface> &&surfaces);

    void shutdown();

private:
    HostCallbacks cb_;
    bool verbose_ = false;
    AVBufferRef *cuda_ctx_ = nullptr;
    bool encode_ready_ = false;
    std::mutex clients_mu_;
    std::unordered_map<uint32_t, std::shared_ptr<ClientState>> clients_;

    std::shared_ptr<ClientState> getClient(uint32_t client_id);
    void sendStatus(uint32_t client_id, const vtwire::Header &h, int32_t err);
    void handleInventory(uint32_t client_id, const vtwire::Header &h);
    void handleCapabilities(uint32_t client_id, const vtwire::Header &h, const uint8_t *m, uint32_t n);
};

// Implemented in decoder.cpp
std::shared_ptr<DecodeSession> createDecodeSession(VideoEngine *engine, uint32_t client_id,
                                                   int32_t pid, const uint8_t uuid[16], uint32_t codec);
int handleDecodeMessage(const std::shared_ptr<DecodeSession> &s, const vtwire::Header &h,
                        const uint8_t *m, uint32_t n, std::vector<ResolvedSurface> &&surfaces);
void closeDecodeSession(const std::shared_ptr<DecodeSession> &s);

// Implemented in encoder.cpp
bool isEncoderMessage(uint32_t type);
unsigned buildEncoderInventory(vtwire::Plist &p, int *entries, unsigned maxEntries);
std::shared_ptr<EncodeSession> createEncodeSession(VideoEngine *engine, uint32_t client_id,
                                                   int32_t pid, const uint8_t uuid[16], bool hevc);
int handleEncodeMessage(const std::shared_ptr<EncodeSession> &s, const vtwire::Header &h,
                        const uint8_t *m, uint32_t n, std::vector<ResolvedSurface> &&surfaces);
void closeEncodeSession(const std::shared_ptr<EncodeSession> &s);
bool parsePlusEncCodec(const uint8_t *m, uint32_t n, bool &isHevc);

// Helper to release all surface handles in a vector.
inline void releaseAllSurfaces(const HostCallbacks &cb, uint32_t client_id,
                               std::vector<ResolvedSurface> &surfaces) {
    for (auto &s : surfaces) {
        if (s.desc.handle_id) {
            cb.releaseSurface(client_id, s.desc.handle_id);
            s.desc.handle_id = 0;
        }
    }
    surfaces.clear();
}

} // namespace xnuvideo
