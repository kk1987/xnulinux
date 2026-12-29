// SPDX-License-Identifier: GPL-2.0-only
// Real-GPU end-to-end test suite for xnu-video VideoEngine (NVDEC H.264/HEVC10/VP9/AV1-10 + Tile + NVENC H.264/HEVC).
#include "video_host.h"
#include "foreign_mem.h"

#include <assert.h>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
}

using namespace vtwire;
using namespace xnuvideo;

// Simulated guest physical memory registry for ForeignMem test hook.
static std::mutex gMemMu;
static std::map<uint64_t, std::vector<uint8_t> *> gFakePhys;
static uint64_t gNextFakePa = 0x100000000ULL;

static uint8_t *fakeForeignMap(const XnuVidRange *ranges, uint32_t count, size_t total_len) {
    std::lock_guard<std::mutex> lk(gMemMu);
    if (count != 1) return nullptr;
    auto it = gFakePhys.find(ranges[0].pa);
    if (it == gFakePhys.end() || it->second->size() < total_len) return nullptr;
    return it->second->data();
}

struct FakeSurface {
    uint32_t id = 0, handle = 0;
    uint64_t pa = 0;
    std::vector<uint8_t> backing;
    ResolvedSurface rs;
    bool released = false;

    void init(uint32_t sid, uint32_t hid, uint32_t w, uint32_t h, uint32_t pixFmt) {
        id = sid; handle = hid;
        const bool ten = (pixFmt == cc("x420") || pixFmt == cc("xf20"));
        const uint64_t bpp = ten ? 2 : 1;
        const uint64_t stride = ((w * bpp + 63) & ~63ull);
        const uint64_t ySize = stride * h;
        const uint64_t uvOff = (ySize + 63) & ~63ull;
        const uint64_t uvSize = stride * (h / 2);
        const uint64_t alloc = uvOff + uvSize;
        const uint64_t mapBytes = (alloc + 4095) & ~4095ull;
        backing.assign(size_t(mapBytes), 0x11);
        {
            std::lock_guard<std::mutex> lk(gMemMu);
            pa = gNextFakePa;
            gNextFakePa += 0x10000000ULL;
            gFakePhys[pa] = &backing;
        }
        rs = ResolvedSurface{};
        rs.desc.surface_id = sid;
        rs.desc.handle_id = hid;
        rs.desc.pixel_format = pixFmt;
        rs.desc.plane_count = 2;
        rs.desc.alloc_size = alloc;
        rs.desc.map_base_offset = 0;
        rs.desc.map_total_bytes = mapBytes;
        rs.desc.num_ranges = 1;
        rs.desc.plane[0] = {w, h, 0, stride, 0, 0};
        rs.desc.plane[1] = {w / 2, h / 2, uvOff, stride, 0, 0};
        rs.ranges.push_back({pa, mapBytes});
    }
    ~FakeSurface() {
        std::lock_guard<std::mutex> lk(gMemMu);
        gFakePhys.erase(pa);
    }
};

struct GuestHarness {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<std::vector<uint8_t>> rx;
    std::map<uint32_t, bool> releasedHandles;
    std::unique_ptr<VideoEngine> engine;
    uint32_t clientId = 1;
    uint64_t reqSeq = 1;
    uint32_t nextHandle = 1;

    GuestHarness() {
        HostCallbacks cb;
        cb.sendToGuest = [this](uint32_t, const uint8_t *b, uint32_t n) -> bool {
            std::lock_guard<std::mutex> lk(mu);
            rx.emplace_back(b, b + n);
            cv.notify_all();
            return true;
        };
        cb.releaseSurface = [this](uint32_t, uint32_t hid) {
            std::lock_guard<std::mutex> lk(mu);
            releasedHandles[hid] = true;
            cv.notify_all();
        };
        engine = std::make_unique<VideoEngine>(cb, false);
        assert(engine->initGpu());
        engine->onClientOpen(clientId, 1234, "test");
    }

    ~GuestHarness() {
        engine->onClientClose(clientId);
        engine->shutdown();
    }

    std::vector<uint8_t> popMsg(int timeoutMs = 3000) {
        std::unique_lock<std::mutex> lk(mu);
        bool ok = cv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&] { return !rx.empty(); });
        assert(ok && "timed out waiting for host->guest message");
        auto m = std::move(rx.front());
        rx.pop_front();
        return m;
    }

    std::vector<uint8_t> waitForType(uint32_t wantType, std::function<void(const Header &, const std::vector<uint8_t> &)> onOther = nullptr) {
        for (;;) {
            auto m = popMsg();
            Header h;
            assert(header(m.data(), uint32_t(m.size()), h));
            if (h.type == wantType) return m;
            if (onOther) onOther(h, m);
        }
    }
};

static std::vector<uint8_t> buildImageDesc(uint32_t codec, uint16_t w, uint16_t h,
                                           uint32_t cfgAtom, const std::vector<uint8_t> &cfg) {
    const uint32_t total = 86 + 8 + uint32_t(cfg.size());
    std::vector<uint8_t> d(total, 0);
    put32(d.data() + 0, total);
    put32(d.data() + 4, codec);
    d[32] = uint8_t(w >> 8); d[33] = uint8_t(w & 0xff);
    d[34] = uint8_t(h >> 8); d[35] = uint8_t(h & 0xff);
    put32(d.data() + 86, 8 + uint32_t(cfg.size()));
    put32(d.data() + 90, cfgAtom);
    memcpy(d.data() + 94, cfg.data(), cfg.size());
    return d;
}

static std::vector<uint8_t> buildSbuf(const uint8_t *sample, uint32_t len) {
    std::vector<uint8_t> out(len + 64);
    AtomBuf ab{out.data(), uint32_t(out.size()), 0, true};
    uint32_t sb = ab.beginAtom(cc("sbuf"));
    ab.atom(cc("sdat"), sample, len);
    uint32_t nsmp = 1;
    ab.atom(cc("nsmp"), &nsmp, 4);
    ab.atom(cc("ssiz"), &len, 4);
    ab.endAtom(sb);
    assert(ab.good);
    out.resize(ab.len);
    return out;
}

static void openClip(AVFormatContext **fmt, const char *path) {
    AVDictionary *options = nullptr;
    av_dict_set(&options, "ignore_editlist", "1", 0); // every packet counts, also those a player would skip
    assert(avformat_open_input(fmt, path, nullptr, &options) == 0);
    av_dict_free(&options);
}

static void extractMp4(const char *path, uint32_t &w, uint32_t &h,
                       std::vector<uint8_t> &extradata, std::vector<std::vector<uint8_t>> &packets) {
    AVFormatContext *fmt = nullptr;
    openClip(&fmt, path);
    assert(avformat_find_stream_info(fmt, nullptr) >= 0);
    int vidx = -1;
    for (unsigned i = 0; i < fmt->nb_streams; ++i)
        if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) { vidx = int(i); break; }
    assert(vidx >= 0);
    AVCodecParameters *par = fmt->streams[vidx]->codecpar;
    w = uint32_t(par->width);
    h = uint32_t(par->height);
    if (par->extradata && par->extradata_size > 0)
        extradata.assign(par->extradata, par->extradata + par->extradata_size);
    AVPacket *pkt = av_packet_alloc();
    while (av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index == vidx)
            packets.emplace_back(pkt->data, pkt->data + pkt->size);
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    avformat_close_input(&fmt);
}

static uint64_t hashRows(uint64_t hash, const uint8_t *p, uint64_t stride, uint32_t rows, uint64_t rowBytes) {
    for (uint32_t y = 0; y < rows; ++y)
        for (uint64_t x = 0; x < rowBytes; ++x) hash = (hash ^ p[y * stride + x]) * 1099511628211ULL;
    return hash;
}

// Hashes what a software decoder makes of each packet, as NV12 or P010, indexed by packet.
static std::map<size_t, uint64_t> referenceHashes(const char *path, bool tenBit) {
    std::map<size_t, uint64_t> hashes;
    AVFormatContext *fmt = nullptr;
    openClip(&fmt, path);
    assert(avformat_find_stream_info(fmt, nullptr) >= 0);
    const int vidx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    assert(vidx >= 0);
    const AVCodecParameters *par = fmt->streams[vidx]->codecpar;
    const AVCodec *codec = par->codec_id == AV_CODEC_ID_AV1 ? avcodec_find_decoder_by_name("libdav1d")
                                                            : avcodec_find_decoder(par->codec_id);
    assert(codec);
    AVCodecContext *ctx = avcodec_alloc_context3(codec);
    assert(avcodec_parameters_to_context(ctx, par) >= 0 && avcodec_open2(ctx, codec, nullptr) >= 0);
    AVPacket *pkt = av_packet_alloc();
    AVFrame *f = av_frame_alloc();
    auto drain = [&] {
        while (avcodec_receive_frame(ctx, f) >= 0) {
            assert(f->format == (tenBit ? AV_PIX_FMT_YUV420P10LE : AV_PIX_FMT_YUV420P));
            const uint32_t w = uint32_t(f->width), h = uint32_t(f->height);
            const size_t bpp = tenBit ? 2 : 1;
            std::vector<uint8_t> row(w * bpp);
            uint64_t hash = 14695981039346656037ULL;
            auto sample = [&](int plane, uint32_t x, uint32_t y, uint8_t *out) {
                const uint8_t *in = f->data[plane] + size_t(y) * f->linesize[plane] + x * bpp;
                if (!tenBit) { *out = *in; return; }
                const uint16_t v = uint16_t((in[0] | (in[1] << 8)) << 6);
                out[0] = uint8_t(v); out[1] = uint8_t(v >> 8);
            };
            for (uint32_t y = 0; y < h; ++y) {
                for (uint32_t x = 0; x < w; ++x) sample(0, x, y, &row[x * bpp]);
                hash = hashRows(hash, row.data(), 0, 1, row.size());
            }
            for (uint32_t y = 0; y < h / 2; ++y) {
                for (uint32_t x = 0; x < w / 2; ++x) {
                    sample(1, x, y, &row[2 * x * bpp]);
                    sample(2, x, y, &row[(2 * x + 1) * bpp]);
                }
                hash = hashRows(hash, row.data(), 0, 1, row.size());
            }
            hashes[size_t(f->pts)] = hash;
            av_frame_unref(f);
        }
    };
    size_t index = 0;
    while (av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index == vidx) {
            pkt->pts = pkt->dts = int64_t(index++);
            assert(avcodec_send_packet(ctx, pkt) >= 0);
            drain();
        }
        av_packet_unref(pkt);
    }
    avcodec_send_packet(ctx, nullptr);
    drain();
    av_frame_free(&f);
    av_packet_free(&pkt);
    avcodec_free_context(&ctx);
    avformat_close_input(&fmt);
    return hashes;
}

// How a VideoToolbox client drives its session.
enum class Drive {
    Async,        // queue every frame, then wait once (browsers, AVFoundation)
    Sync,         // each frame is out before the next one goes in
    SyncAndWait,  // and VTDecompressionSessionWaitForAsynchronousFrames after each one (FFmpeg: mpv, IINA)
};

static void testDecodeCodec(GuestHarness &gh, const char *label, const char *mp4Path,
                            uint32_t codec, uint32_t cfgAtom, uint32_t expectPixFmt,
                            const std::vector<uint8_t> *overrideCfg = nullptr, bool testFrag = false,
                            Drive drive = Drive::Async) {
    const bool tenBit = expectPixFmt == cc("x420") || expectPixFmt == cc("xf20");
    const std::map<size_t, uint64_t> reference = referenceHashes(mp4Path, tenBit);
    const uint32_t dfl = drive == Drive::Async ? 1u : 0u;
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> extra;
    std::vector<std::vector<uint8_t>> pkts;
    extractMp4(mp4Path, w, h, extra, pkts);
    if (overrideCfg) extra = *overrideCfg;
    assert(!pkts.empty());

    uint8_t uuid[16] = {};
    uuid[0] = uint8_t(codec & 0xff); uuid[15] = uint8_t(gh.reqSeq & 0xff);

    // +dec
    {
        uint8_t b[128]; Writer wr(b, sizeof b);
        wr.header(cc("+dec"), FlagRequest, uuid, gh.reqSeq++);
        wr.s32(cc(",cod"), int32_t(codec));
        assert(gh.engine->onGuestMessage(gh.clientId, b, wr.size(), {}) == 0);
        auto rep = gh.waitForType(cc("+dec"));
        int32_t err = -1; assert(paramS32(rep.data(), uint32_t(rep.size()), cc(",err"), err) && err == 0);
    }

    // dsta
    uint32_t gotDpbaFmt = 0;
    {
        auto fds = buildImageDesc(codec, uint16_t(w), uint16_t(h), cfgAtom, extra);
        std::vector<uint8_t> b(fds.size() + 128);
        Writer wr(b.data(), uint32_t(b.size()));
        wr.header(cc("dsta"), FlagRequest, uuid, gh.reqSeq++);
        wr.raw(cc(",fds"), cc("=fds"), fds.data(), uint32_t(fds.size()));
        assert(gh.engine->onGuestMessage(gh.clientId, b.data(), wr.size(), {}) == 0);
        auto rep = gh.waitForType(cc("dsta"), [&](const Header &oh, const std::vector<uint8_t> &om) {
            if (oh.type == cc("Dpba")) {
                Param p; PlistView pv;
                if (param(om.data(), uint32_t(om.size()), cc(",pba"), p) && pv.parse(p.value, p.size)) {
                    pv.forEachDict(pv.topObject, [&](const char *k, uint64_t vr) {
                        if (!strcmp(k, "PixelFormatType")) {
                            uint64_t refs[4]; uint32_t cnt = 0; int64_t f = 0;
                            if (pv.arrayItems(vr, refs, 4, cnt) && cnt >= 1 && pv.asInt(refs[0], f))
                                gotDpbaFmt = uint32_t(f);
                        }
                        return true;
                    });
                }
            }
        });
        int32_t err = -1; assert(paramS32(rep.data(), uint32_t(rep.size()), cc(",err"), err) && err == 0);
        assert(gotDpbaFmt == expectPixFmt);
    }

    // dcop UsingHardwareAcceleratedVideoDecoder == true
    {
        Plist p; int k = p.string("UsingHardwareAcceleratedVideoDecoder");
        uint8_t b[256]; Writer wr(b, sizeof b);
        wr.header(cc("dcop"), FlagRequest, uuid, gh.reqSeq++);
        wr.plist(cc(",key"), p, k);
        assert(gh.engine->onGuestMessage(gh.clientId, b, wr.size(), {}) == 0);
        auto rep = gh.waitForType(cc("dcop"));
        Param v; PlistView pv; bool hw = false;
        assert(param(rep.data(), uint32_t(rep.size()), cc(",val"), v) && pv.parse(v.value, v.size) && pv.asBool(pv.topObject, hw) && hw);
    }

    std::vector<std::unique_ptr<FakeSurface>> surfs;
    size_t emitted = 0, completed = 0;
    int64_t lastToken = 999;
    auto handleHostReq = [&](const Header &oh, const std::vector<uint8_t> &om) {
        if (oh.type == cc("Dbuf")) {
            auto fs = std::make_unique<FakeSurface>();
            uint32_t hid = gh.nextHandle++;
            fs->init(hid, hid, w, h, expectPixFmt);
            uint8_t suuid[16] = {0xAA, uint8_t(hid)};
            uint8_t rb[128]; Writer rw(rb, sizeof rb);
            rw.header(cc("Dbuf"), FlagGuestReply, uuid, oh.request);
            rw.s32(cc(",err"), 0);
            rw.uuid(cc(",uui"), suuid);
            std::vector<ResolvedSurface> sv;
            sv.push_back(fs->rs);
            surfs.push_back(std::move(fs));
            assert(gh.engine->onGuestMessage(gh.clientId, rb, rw.size(), std::move(sv)) == 0);
        } else if (oh.type == cc("Demt")) {
            int32_t err = -1; uint32_t inf = 0; int32_t infs = 0;
            assert(paramS32(om.data(), uint32_t(om.size()), cc(",err"), err) && err == 0);
            assert(paramS32(om.data(), uint32_t(om.size()), cc(",inf"), infs));
            inf = uint32_t(infs);
            // Every sample completes once, in decode order.
            int64_t token = 0;
            assert(paramS64(om.data(), uint32_t(om.size()), cc(",frm"), token));
            assert(token == lastToken + 1 && "frames must come out in decode order");
            lastToken = token;
            ++completed;
            const auto want = reference.find(size_t(token - 1000));
            assert((want != reference.end()) == !(inf & 2));
            if (!(inf & 2)) {
                ++emitted;
                const FakeSurface &fs = *surfs.back();
                const auto &pl = fs.rs.desc.plane;
                const uint64_t rowBytes = w * (tenBit ? 2 : 1);
                uint64_t hash = 14695981039346656037ULL;
                hash = hashRows(hash, fs.backing.data(), pl[0].stride, h, rowBytes);
                hash = hashRows(hash, fs.backing.data() + pl[1].offset, pl[1].stride, h / 2, rowBytes);
                assert(hash == want->second && "decoded picture differs from the software decoder's");
            }
            uint8_t rb[128]; Writer rw(rb, sizeof rb);
            rw.header(cc("Demt"), FlagGuestReply, uuid, oh.request);
            rw.s32(cc(",err"), 0);
            assert(gh.engine->onGuestMessage(gh.clientId, rb, rw.size(), {}) == 0);
        }
    };

    auto finish = [&] {
        uint8_t b[128]; Writer wr(b, sizeof b);
        wr.header(cc("dfin"), FlagRequest, uuid, gh.reqSeq++);
        assert(gh.engine->onGuestMessage(gh.clientId, b, wr.size(), {}) == 0);
        auto rep = gh.waitForType(cc("dfin"), handleHostReq);
        int32_t err = -1; assert(paramS32(rep.data(), uint32_t(rep.size()), cc(",err"), err) && err == 0);
    };

    for (size_t i = 0; i < pkts.size(); ++i) {
        auto sbuf = buildSbuf(pkts[i].data(), uint32_t(pkts[i].size()));
        if (testFrag && i == 0 && sbuf.size() > 64) {
            // Split into 2 FlagFragment chunks to test reassembler
            uint32_t half = uint32_t(sbuf.size() / 2);
            std::vector<uint8_t> c1(half + 256), c2(sbuf.size() - half + 128);
            Writer w1(c1.data(), uint32_t(c1.size()));
            w1.header(cc("dfrm"), FlagFragment, uuid, 0);
            w1.s64(cc(",frm"), int64_t(1000 + i));
            w1.u32(cc(",dfl"), dfl);
            w1.raw(cc(",sbf"), cc("=sbf"), sbuf.data(), half);
            assert(gh.engine->onGuestMessage(gh.clientId, c1.data(), w1.size(), {}) == 0);

            Writer w2(c2.data(), uint32_t(c2.size()));
            w2.header(cc("dfrm"), FlagRequest, uuid, gh.reqSeq++);
            w2.raw(cc(",sbf"), cc("=sbf"), sbuf.data() + half, uint32_t(sbuf.size() - half));
            assert(gh.engine->onGuestMessage(gh.clientId, c2.data(), w2.size(), {}) == 0);
        } else {
            std::vector<uint8_t> b(sbuf.size() + 256);
            Writer wr(b.data(), uint32_t(b.size()));
            wr.header(cc("dfrm"), FlagRequest, uuid, gh.reqSeq++);
            wr.s64(cc(",frm"), int64_t(1000 + i));
            wr.u32(cc(",dfl"), dfl);
            wr.raw(cc(",sbf"), cc("=sbf"), sbuf.data(), uint32_t(sbuf.size()));
            assert(gh.engine->onGuestMessage(gh.clientId, b.data(), wr.size(), {}) == 0);
        }
        auto rep = gh.waitForType(cc("dfrm"), handleHostReq);
        int32_t err = -1; assert(paramS32(rep.data(), uint32_t(rep.size()), cc(",err"), err) && err == 0);
        if (drive != Drive::Async) assert(completed == i + 1);
        if (drive == Drive::SyncAndWait) finish();
    }

    finish();

    assert(completed == pkts.size());
    assert(emitted == reference.size());
    assert(!surfs.empty());
    // Verify real non-constant decoded pixels were written and every surface handle was released!
    bool pixelChanged = false;
    for (uint8_t v : surfs[0]->backing) if (v != 0x11) { pixelChanged = true; break; }
    assert(pixelChanged && "decoded pixels were not written to surface");
    for (auto &fs : surfs) {
        std::lock_guard<std::mutex> lk(gh.mu);
        assert(gh.releasedHandles[fs->handle] && "surface handle leaked!");
    }

    // dinv + -dec
    {
        uint8_t b[128]; Writer wr(b, sizeof b);
        wr.header(cc("dinv"), FlagRequest, uuid, gh.reqSeq++);
        assert(gh.engine->onGuestMessage(gh.clientId, b, wr.size(), {}) == 0);
        gh.waitForType(cc("dinv"), handleHostReq);

        Writer wr2(b, sizeof b);
        wr2.header(cc("-dec"), 0, uuid, 0);
        assert(gh.engine->onGuestMessage(gh.clientId, b, wr2.size(), {}) == 0);
    }
    static const char *const drives[] = {"async", "sync", "sync+wait"};
    printf("  [PASS] %-20s %-9s %ux%u frames=%zu/%zu\n", label, drives[int(drive)], w, h, emitted, pkts.size());
}

static void testEncodeCodec(GuestHarness &gh, const char *label, bool hevc) {
    uint8_t uuid[16] = {0xE0, uint8_t(hevc ? 2 : 1)};
    const uint32_t w = 640, h = 360;

    // +enc
    {
        Plist p; int cid = p.string(hevc ? "org.xnulinux.video.encoder.hevc" : "org.xnulinux.video.encoder.avc");
        uint8_t b[256]; Writer wr(b, sizeof b);
        wr.header(cc("+enc"), FlagRequest, uuid, gh.reqSeq++);
        wr.plist(cc(",cid"), p, cid);
        wr.s32(cc(",cod"), int32_t(cc(hevc ? "hvc1" : "avc1")));
        assert(gh.engine->onGuestMessage(gh.clientId, b, wr.size(), {}) == 0);
        auto rep = gh.waitForType(cc("+enc"));
        int32_t err = -1; assert(paramS32(rep.data(), uint32_t(rep.size()), cc(",err"), err) && err == 0);
    }

    // esta -> Epba -> esta reply
    {
        uint8_t b[128]; Writer wr(b, sizeof b);
        wr.header(cc("esta"), FlagRequest, uuid, gh.reqSeq++);
        uint8_t wh[8]; put32(wh, w); put32(wh + 4, h);
        wr.raw(cc(",vdi"), cc("=wxh"), wh, 8);
        assert(gh.engine->onGuestMessage(gh.clientId, b, wr.size(), {}) == 0);
        auto rep = gh.waitForType(cc("esta"), [&](const Header &oh, const std::vector<uint8_t> &) {
            if (oh.type == cc("Epba")) {
                uint8_t rb[128]; Writer rw(rb, sizeof rb);
                rw.header(cc("Epba"), FlagGuestReply, uuid, oh.request);
                rw.s32(cc(",err"), 0);
                assert(gh.engine->onGuestMessage(gh.clientId, rb, rw.size(), {}) == 0);
            }
        });
        int32_t err = -1; assert(paramS32(rep.data(), uint32_t(rep.size()), cc(",err"), err) && err == 0);
    }

    bool gotEfds = false;
    int gotEemt = 0;
    size_t totalBytes = 0;
    auto handleEncHost = [&](const Header &oh, const std::vector<uint8_t> &om) {
        if (oh.type == cc("Efds")) {
            gotEfds = true;
            uint8_t rb[128]; Writer rw(rb, sizeof rb);
            rw.header(cc("Efds"), FlagGuestReply, uuid, oh.request);
            rw.s32(cc(",err"), 0);
            assert(gh.engine->onGuestMessage(gh.clientId, rb, rw.size(), {}) == 0);
        } else if (oh.type == cc("Eemt")) {
            Param sbf;
            if (param(om.data(), uint32_t(om.size()), cc(",sbf"), sbf)) totalBytes += sbf.size;
            if (oh.flags == FlagHostRequest) {
                ++gotEemt;
                uint8_t rb[128]; Writer rw(rb, sizeof rb);
                rw.header(cc("Eemt"), FlagGuestReply, uuid, oh.request);
                rw.s32(cc(",err"), 0);
                assert(gh.engine->onGuestMessage(gh.clientId, rb, rw.size(), {}) == 0);
            }
        }
    };

    // Encode 5 synthetic NV12 frames, then many at once, as fast as an app can that doesn't keep to real time. The
    // guest's driver has 64 surfaces for a process, so the frames must not pile up here.
    constexpr int kFrames = 5, kBurst = 120;
    std::vector<std::unique_ptr<FakeSurface>> surfs;
    for (int i = 0; i < kFrames + kBurst; ++i) {
        auto fs = std::make_unique<FakeSurface>();
        uint32_t hid = gh.nextHandle++;
        fs->init(hid, hid, w, h, cc("420v"));
        surfs.push_back(std::move(fs));
    }
    size_t mostHeld = 0;
    for (int i = 0; i < kFrames + kBurst; ++i) {
        FakeSurface *fs = surfs[size_t(i)].get();
        // Paint moving gradient so encoder produces real compressed data
        for (uint32_t y = 0; i < kFrames && y < h; ++y)
            for (uint32_t x = 0; x < w; ++x)
                fs->backing[y * fs->rs.desc.plane[0].stride + x] = uint8_t((x + y + i * 17) & 0xff);
        uint8_t inUuid[16] = {0xBB, uint8_t(i)};
        uint8_t b[256]; Writer wr(b, sizeof b);
        wr.header(cc("efrm"), FlagRequest, uuid, gh.reqSeq++);
        wr.s64(cc(",frm"), 500 + i);
        uint8_t tm[24] = {}; put64(tm, uint64_t(i * 1000)); put32(tm + 8, 30000); put32(tm + 12, 1);
        wr.raw(cc(",pts"), cc("=tim"), tm, 24);
        put64(tm, 1000);
        wr.raw(cc(",dur"), cc("=tim"), tm, 24);
        wr.uuid(cc(",uui"), inUuid);
        std::vector<ResolvedSurface> sv; sv.push_back(fs->rs);
        assert(gh.engine->onGuestMessage(gh.clientId, b, wr.size(), std::move(sv)) == 0);
        auto rep = gh.waitForType(cc("efrm"), handleEncHost);
        int32_t err = -1; assert(paramS32(rep.data(), uint32_t(rep.size()), cc(",err"), err) && err == 0);
        std::lock_guard<std::mutex> lk(gh.mu);
        size_t held = size_t(i) + 1;
        for (int j = 0; j <= i; ++j) held -= gh.releasedHandles[surfs[size_t(j)]->handle];
        if (held > mostHeld) mostHeld = held;
    }

    // ecfr
    {
        uint8_t b[128]; Writer wr(b, sizeof b);
        wr.header(cc("ecfr"), FlagRequest, uuid, gh.reqSeq++);
        assert(gh.engine->onGuestMessage(gh.clientId, b, wr.size(), {}) == 0);
        auto rep = gh.waitForType(cc("ecfr"), handleEncHost);
        int32_t err = -1; assert(paramS32(rep.data(), uint32_t(rep.size()), cc(",err"), err) && err == 0);
    }
    assert(gotEfds && gotEemt == kFrames + kBurst && totalBytes > 1000);
    assert(mostHeld <= 16 && "frames pile up");
    for (auto &fs : surfs) {
        std::lock_guard<std::mutex> lk(gh.mu);
        assert(gh.releasedHandles[fs->handle] && "encode surface handle leaked!");
    }

    // einv + -enc
    {
        uint8_t b[128]; Writer wr(b, sizeof b);
        wr.header(cc("einv"), FlagRequest, uuid, gh.reqSeq++);
        assert(gh.engine->onGuestMessage(gh.clientId, b, wr.size(), {}) == 0);
        gh.waitForType(cc("einv"), handleEncHost);
        Writer wr2(b, sizeof b); wr2.header(cc("-enc"), 0, uuid, 0);
        assert(gh.engine->onGuestMessage(gh.clientId, b, wr2.size(), {}) == 0);
    }
    printf("  [PASS] %-18s %ux%u frames=%d bytes=%zu most held=%zu\n", label, w, h, gotEemt, totalBytes, mostHeld);
}

int main() {
    ForeignMem::testHook() = fakeForeignMap;

    // Generate synthetic test clips with real hardware/software encoders
    assert(system("ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=640x360:rate=30 -t 0.35 -c:v h264_nvenc -bf 2 -pix_fmt yuv420p /tmp/xvt_h264.mp4") == 0);
    assert(system("ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=640x360:rate=30 -t 0.35 -c:v libx265 -x265-params log-level=error:bframes=3:b-pyramid=1 -tag:v hvc1 -pix_fmt yuv420p /tmp/xvt_hevc.mp4") == 0);
    // Starts at a CRA whose leading pictures refer to a GOP that is not there: they complete without an image.
    assert(system("ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=640x360:rate=30 -t 1 -c:v libx265 -x265-params log-level=error:bframes=3:open-gop=1:keyint=10:min-keyint=10:scenecut=0 -pix_fmt yuv420p -f hevc - | "
                  "ffmpeg -hide_banner -loglevel error -y -r 30 -f hevc -i - -c copy -bsf:v \"noise=drop='lt(n\\,9)'\" -tag:v hvc1 /tmp/xvt_cra.mp4") == 0);
    assert(system("ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=640x360:rate=30 -t 0.35 -c:v hevc_nvenc -bf 2 -tag:v hvc1 -pix_fmt p010le /tmp/xvt_hevc10.mp4") == 0);
    assert(system("ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=640x360:rate=30 -t 0.35 -c:v libvpx-vp9 -pix_fmt yuv420p /tmp/xvt_vp9.mp4") == 0);
    assert(system("ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=640x360:rate=30 -t 0.35 -c:v av1_nvenc -pix_fmt p010le /tmp/xvt_av1_10.mp4") == 0);

    GuestHarness gh;

    // Check decs & encs inventory
    {
        uint8_t zero[16] = {}, b[128];
        Writer w1(b, sizeof b); w1.header(cc("decs"), FlagRequest, zero, gh.reqSeq++);
        assert(gh.engine->onGuestMessage(gh.clientId, b, w1.size(), {}) == 0);
        auto r1 = gh.waitForType(cc("decs"));
        Param p; assert(param(r1.data(), uint32_t(r1.size()), cc(",dec"), p) && p.type == cc("=pls"));

        Writer w2(b, sizeof b); w2.header(cc("encs"), FlagRequest, zero, gh.reqSeq++);
        assert(gh.engine->onGuestMessage(gh.clientId, b, w2.size(), {}) == 0);
        auto r2 = gh.waitForType(cc("encs"));
        assert(param(r2.data(), uint32_t(r2.size()), cc(",enc"), p) && p.type == cc("=pls"));
        printf("  [PASS] inventory decs+encs\n");
    }

    // Synthesize standard ISO BMFF vpcC v1 box (12 bytes: v1, profile 0, level 31, 8-bit 4:2:0 limited)
    std::vector<uint8_t> vpcc = {1, 0, 0, 0, 0, 31, 0x80, 1, 1, 1, 0, 0};
    for (Drive drive : {Drive::Async, Drive::Sync, Drive::SyncAndWait}) {
        testDecodeCodec(gh, "H.264 B-frames+frag", "/tmp/xvt_h264.mp4", cc("avc1"), cc("avcC"), cc("420v"), nullptr, true, drive);
        testDecodeCodec(gh, "HEVC 8-bit B-pyramid", "/tmp/xvt_hevc.mp4", cc("hvc1"), cc("hvcC"), cc("420v"), nullptr, false, drive);
        testDecodeCodec(gh, "HEVC from a CRA",     "/tmp/xvt_cra.mp4", cc("hvc1"), cc("hvcC"), cc("420v"), nullptr, false, drive);
        testDecodeCodec(gh, "HEVC 10-bit P010",    "/tmp/xvt_hevc10.mp4", cc("hvc1"), cc("hvcC"), cc("x420"), nullptr, false, drive);
        testDecodeCodec(gh, "VP9 8-bit",           "/tmp/xvt_vp9.mp4", cc("vp09"), cc("vpcC"), cc("420v"), &vpcc, false, drive);
        testDecodeCodec(gh, "AV1 10-bit P010",     "/tmp/xvt_av1_10.mp4", cc("av01"), cc("av1C"), cc("x420"), nullptr, false, drive);
    }

    testEncodeCodec(gh, "NVENC H.264", false);
    testEncodeCodec(gh, "NVENC HEVC",  true);

    remove("/tmp/xvt_h264.mp4");
    remove("/tmp/xvt_hevc.mp4");
    remove("/tmp/xvt_cra.mp4");
    remove("/tmp/xvt_hevc10.mp4");
    remove("/tmp/xvt_vp9.mp4");
    remove("/tmp/xvt_av1_10.mp4");
    printf("ALL REAL-GPU XNU-VIDEO TESTS PASSED!\n");
    return 0;
}
