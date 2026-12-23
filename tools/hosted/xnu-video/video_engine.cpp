// SPDX-License-Identifier: GPL-2.0-only
// VideoEngine top-level router (client lifecycle, decs/encs/dcap/+dec/+enc/-dec/-enc).
#include "video_host.h"
#include <cstdio>
#include <cstring>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/log.h>
}

namespace xnuvideo {

using namespace vtwire;

VideoEngine::VideoEngine(HostCallbacks cb, bool verbose) : cb_(std::move(cb)), verbose_(verbose) {}

VideoEngine::~VideoEngine() { shutdown(); }

bool VideoEngine::initGpu() {
    av_log_set_level(verbose_ ? AV_LOG_INFO : AV_LOG_ERROR);
    if (av_hwdevice_ctx_create(&cuda_ctx_, AV_HWDEVICE_TYPE_CUDA, nullptr, nullptr, 0) < 0) {
        fprintf(stderr, "xnu-video: failed to create CUDA hwdevice context\n");
        cuda_ctx_ = nullptr;
        return false;
    }
    encode_ready_ = (avcodec_find_encoder_by_name("h264_nvenc") != nullptr) ||
                    (avcodec_find_encoder_by_name("hevc_nvenc") != nullptr);
    fprintf(stderr, "xnu-video: NVDEC CUDA ready, NVENC %s\n", encode_ready_ ? "ready" : "unavailable");
    return true;
}

void VideoEngine::shutdown() {
    std::unordered_map<uint32_t, std::shared_ptr<ClientState>> copy;
    {
        std::lock_guard<std::mutex> lk(clients_mu_);
        copy.swap(clients_);
    }
    for (auto &kv : copy) {
        auto &c = kv.second;
        std::lock_guard<std::mutex> clk(c->mu);
        for (auto &d : c->decoders) closeDecodeSession(d.second);
        for (auto &e : c->encoders) closeEncodeSession(e.second);
        c->decoders.clear();
        c->encoders.clear();
    }
    if (cuda_ctx_) av_buffer_unref(&cuda_ctx_);
}

std::shared_ptr<ClientState> VideoEngine::getClient(uint32_t client_id) {
    std::lock_guard<std::mutex> lk(clients_mu_);
    auto it = clients_.find(client_id);
    return it == clients_.end() ? nullptr : it->second;
}

void VideoEngine::onClientOpen(uint32_t client_id, int32_t pid, const char *name) {
    auto c = std::make_shared<ClientState>();
    c->client_id = client_id;
    c->pid = pid;
    c->name = name ? name : "?";
    {
        std::lock_guard<std::mutex> lk(clients_mu_);
        clients_[client_id] = c;
    }
    if (verbose_) fprintf(stderr, "xnu-video: client open id=%u pid=%d name=%s\n", client_id, pid, c->name.c_str());
}

void VideoEngine::onClientClose(uint32_t client_id) {
    std::shared_ptr<ClientState> c;
    {
        std::lock_guard<std::mutex> lk(clients_mu_);
        auto it = clients_.find(client_id);
        if (it == clients_.end()) return;
        c = std::move(it->second);
        clients_.erase(it);
    }
    std::unordered_map<std::string, std::shared_ptr<DecodeSession>> decs;
    std::unordered_map<std::string, std::shared_ptr<EncodeSession>> encs;
    {
        std::lock_guard<std::mutex> clk(c->mu);
        decs.swap(c->decoders);
        encs.swap(c->encoders);
    }
    for (auto &d : decs) closeDecodeSession(d.second);
    for (auto &e : encs) closeEncodeSession(e.second);
    if (verbose_) fprintf(stderr, "xnu-video: client close id=%u pid=%d\n", client_id, c->pid);
}

void VideoEngine::sendStatus(uint32_t client_id, const Header &h, int32_t err) {
    uint8_t b[128];
    Writer w(b, sizeof b);
    w.header(h.type, FlagReply, h.uuid, h.request);
    w.s32(cc(",err"), err);
    if (w.ok()) cb_.sendToGuest(client_id, b, w.size());
}

void VideoEngine::handleInventory(uint32_t client_id, const Header &h) {
    Plist p;
    int entries[8] = {};
    unsigned n = 0;
    if (h.type == cc("decs") && decodeReady()) {
        uint32_t cnt = 0;
        const CodecCaps *caps = allDecoderCaps(cnt);
        for (uint32_t i = 0; i < cnt && n < 8; ++i)
            entries[n++] = buildDecoderInventoryEntry(p, caps[i]);
    } else if (h.type == cc("encs") && encodeReady()) {
        n = buildEncoderInventory(p, entries, 8);
    }
    const int list = p.array(entries, n);
    uint8_t b[4096];
    Writer w(b, sizeof b);
    w.header(h.type, FlagReply, h.uuid, h.request);
    w.plist(h.type == cc("decs") ? cc(",dec") : cc(",enc"), p, list);
    w.u32(cc(",ver"), 6);
    if (w.ok()) cb_.sendToGuest(client_id, b, w.size());
    if (verbose_) {
        fprintf(stderr, "xnu-video: inventory %c%c%c%c client=%u count=%u\n",
                (h.type >> 24) & 255, (h.type >> 16) & 255, (h.type >> 8) & 255, h.type & 255,
                client_id, n);
    }
}

void VideoEngine::handleCapabilities(uint32_t client_id, const Header &h, const uint8_t *m, uint32_t n) {
    int32_t codec = 0, version = 0;
    const CodecCaps *caps = paramS32(m, n, cc(",cod"), codec) ? findDecoderCaps(uint32_t(codec)) : nullptr;
    if (!caps || !paramS32(m, n, cc(",ver"), version) || version != 6 || !decodeReady()) {
        sendStatus(client_id, h, kUnsupported);
        return;
    }
    Plist p;
    const int root = buildDecoderCapabilitiesPlist(p, *caps);
    uint8_t b[2048];
    Writer w(b, sizeof b);
    w.header(h.type, FlagReply, h.uuid, h.request);
    w.s32(cc(",err"), 0);
    w.u32(cc(",ver"), 6);
    w.plist(cc(",dca"), p, root);
    if (w.ok()) cb_.sendToGuest(client_id, b, w.size());
}

int VideoEngine::onGuestMessage(uint32_t client_id, const uint8_t *msg, uint32_t len,
                                std::vector<ResolvedSurface> &&surfaces) {
    auto releaseSurfs = [&]() { releaseAllSurfaces(cb_, client_id, surfaces); };
    auto client = getClient(client_id);
    Header h;
    if (!client || !msg || len > MaxMessageBytes || !header(msg, len, h) || !validMessage(msg, len)) {
        releaseSurfs();
        return -1;
    }

    if (h.type == cc("decs") || h.type == cc("encs")) {
        releaseSurfs();
        handleInventory(client_id, h);
        return 0;
    }
    if (h.type == cc("dcap")) {
        releaseSurfs();
        handleCapabilities(client_id, h, msg, len);
        return 0;
    }

    const std::string uuidKey(reinterpret_cast<const char *>(h.uuid), 16);

    if (h.type == cc("+dec")) {
        releaseSurfs();
        int32_t codec = 0;
        const CodecCaps *caps = paramS32(msg, len, cc(",cod"), codec) ? findDecoderCaps(uint32_t(codec)) : nullptr;
        if (!caps || !decodeReady()) { sendStatus(client_id, h, kUnsupported); return 0; }
        {
            std::lock_guard<std::mutex> clk(client->mu);
            if (client->decoders.count(uuidKey)) { sendStatus(client_id, h, kUnsupported); return 0; }
            client->decoders[uuidKey] = createDecodeSession(this, client_id, client->pid, h.uuid, uint32_t(codec));
        }
        Plist p;
        const int k = p.string("VTHostBuildVersion");
        const int v = p.string("XnuVideo NVDEC AVC HEVC VP9 AV1");
        const int info = p.dict(&k, &v, 1);
        uint8_t b[320];
        Writer w(b, sizeof b);
        w.header(h.type, FlagReply, h.uuid, h.request);
        w.s32(cc(",err"), 0);
        w.u32(cc(",ver"), 6);
        w.plist(cc(",hin"), p, info);
        if (w.ok()) cb_.sendToGuest(client_id, b, w.size());
        return 0;
    }

    if (h.type == cc("-dec")) {
        releaseSurfs();
        std::shared_ptr<DecodeSession> s;
        {
            std::lock_guard<std::mutex> clk(client->mu);
            auto it = client->decoders.find(uuidKey);
            if (it != client->decoders.end()) { s = std::move(it->second); client->decoders.erase(it); }
        }
        closeDecodeSession(s);
        return 0;
    }

    if (h.type == cc("+enc")) {
        releaseSurfs();
        bool isHevc = false;
        if (!encodeReady() || !parsePlusEncCodec(msg, len, isHevc)) {
            sendStatus(client_id, h, kUnsupported);
            return 0;
        }
        {
            std::lock_guard<std::mutex> clk(client->mu);
            if (client->encoders.count(uuidKey)) { sendStatus(client_id, h, kUnsupported); return 0; }
            client->encoders[uuidKey] = createEncodeSession(this, client_id, client->pid, h.uuid, isHevc);
        }
        Plist p;
        const int k = p.string("VTHostBuildVersion");
        const int v = p.string(isHevc ? "XnuVideo NVENC HEVC" : "XnuVideo NVENC H.264");
        const int info = p.dict(&k, &v, 1);
        uint8_t b[320];
        Writer w(b, sizeof b);
        w.header(h.type, FlagReply, h.uuid, h.request);
        w.s32(cc(",err"), 0);
        w.u32(cc(",ver"), 6);
        w.plist(cc(",hin"), p, info);
        if (w.ok()) cb_.sendToGuest(client_id, b, w.size());
        return 0;
    }

    if (h.type == cc("-enc")) {
        releaseSurfs();
        std::shared_ptr<EncodeSession> s;
        {
            std::lock_guard<std::mutex> clk(client->mu);
            auto it = client->encoders.find(uuidKey);
            if (it != client->encoders.end()) { s = std::move(it->second); client->encoders.erase(it); }
        }
        closeEncodeSession(s);
        return 0;
    }

    if (isEncoderMessage(h.type)) {
        std::shared_ptr<EncodeSession> es;
        {
            std::lock_guard<std::mutex> clk(client->mu);
            auto it = client->encoders.find(uuidKey);
            if (it != client->encoders.end()) es = it->second;
        }
        if (!es) {
            releaseSurfs();
            if (h.type == cc("efrm")) return kBadState;
            if (h.flags & FlagRequest) sendStatus(client_id, h, kBadState);
            return 0;
        }
        return handleEncodeMessage(es, h, msg, len, std::move(surfaces));
    }

    std::shared_ptr<DecodeSession> ds;
    {
        std::lock_guard<std::mutex> clk(client->mu);
        auto it = client->decoders.find(uuidKey);
        if (it != client->decoders.end()) ds = it->second;
    }
    if (!ds) {
        releaseSurfs();
        if (h.type == cc("dfrm") || h.type == cc("dtil")) return kBadState;
        if (h.flags & FlagRequest) sendStatus(client_id, h, kBadState);
        return 0;
    }
    return handleDecodeMessage(ds, h, msg, len, std::move(surfaces));
}

} // namespace xnuvideo
