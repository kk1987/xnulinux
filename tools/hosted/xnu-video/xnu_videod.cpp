// SPDX-License-Identifier: GPL-2.0-only
// xnu-videod: Linux host daemon serving macOS VideoToolbox paravirtualization (kexts/XnuVideo)
// over FKI byte channel 3 (/dev/xnu-chan3) with NVIDIA NVDEC/NVENC + zero-copy XNU_HOSTCALL_FOREIGN.
#include "XnuVideoProto.h"
#include "video_host.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <atomic>
#include <mutex>
#include <vector>

static std::atomic<bool> gStop{false};

static void onSignal(int) { gStop.store(true); }

static bool writeAll(int fd, const void *buf, size_t len) {
    const uint8_t *p = static_cast<const uint8_t *>(buf);
    while (len > 0 && !gStop.load()) {
        ssize_t n = write(fd, p, len);
        if (n > 0) { p += n; len -= size_t(n); continue; }
        if (n < 0 && errno == EINTR) continue;
        return false;
    }
    return len == 0;
}

static bool readAll(int fd, void *buf, size_t len) {
    uint8_t *p = static_cast<uint8_t *>(buf);
    while (len > 0 && !gStop.load()) {
        struct pollfd pfd = {fd, POLLIN, 0};
        int pr = poll(&pfd, 1, 500);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (pr == 0) continue;
        if (pfd.revents & (POLLERR | POLLNVAL)) return false;
        ssize_t n = read(fd, p, len);
        if (n > 0) { p += n; len -= size_t(n); continue; }
        if (n == 0) return false; // EOF / HUP (guest rebooted or closed channel)
        if (errno == EINTR || errno == EAGAIN) continue;
        return false;
    }
    return len == 0;
}

class ChanTransport {
public:
    int fd = -1;
    std::mutex tx_mu;

    bool sendFrame(uint32_t op, const void *hdr, size_t hdrLen,
                   const void *body = nullptr, size_t bodyLen = 0) {
        std::lock_guard<std::mutex> lk(tx_mu);
        if (fd < 0) return false;
        XnuVidFrameHdr fh = {XNUVID_MAGIC, op, uint32_t(hdrLen + bodyLen), 0};
        if (!writeAll(fd, &fh, sizeof fh)) return false;
        if (hdrLen && !writeAll(fd, hdr, hdrLen)) return false;
        if (bodyLen && !writeAll(fd, body, bodyLen)) return false;
        return true;
    }
};

static void runStream(const char *devPath, bool verbose) {
    while (!gStop.load()) {
        int fd = open(devPath, O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            if (errno != ENOENT && errno != EBUSY) {
                fprintf(stderr, "xnu-videod: open %s: %s\n", devPath, strerror(errno));
            }
            usleep(250000);
            continue;
        }

        fprintf(stderr, "xnu-videod: opened %s, waiting for guest XnuVideo...\n", devPath);
        ChanTransport tx;
        tx.fd = fd;

        // Wait for the guest XnuVideo kext to open channel 3 BEFORE initializing CUDA,
        // so we never pin GPU memory inside ZONE_MOVABLE while xnu.ko allocates guest DRAM.
        XnuVidHello hello = {
            XNUVID_PROTO_VERSION,
            3u, // decode + encode
        };
        bool peerUp = false;
        while (!gStop.load()) {
            if (tx.sendFrame(XNUVID_OP_HELLO, &hello, sizeof hello)) {
                peerUp = true;
                break;
            }
            if (errno == EPIPE) {
                usleep(250000);
                continue;
            }
            break;
        }
        if (!peerUp) {
            close(fd);
            usleep(200000);
            continue;
        }

        xnuvideo::HostCallbacks cb;
        cb.sendToGuest = [&](uint32_t client_id, const uint8_t *bytes, uint32_t len) -> bool {
            XnuVidHostMsg hm = {client_id, len};
            return tx.sendFrame(XNUVID_OP_HOST_MSG, &hm, sizeof hm, bytes, len);
        };
        cb.releaseSurface = [&](uint32_t client_id, uint32_t handle_id) {
            XnuVidSurfaceRelease sr = {client_id, handle_id};
            tx.sendFrame(XNUVID_OP_SURFACE_RELEASE, &sr, sizeof sr);
        };

        xnuvideo::VideoEngine engine(cb, verbose);
        if (!engine.initGpu()) {
            fprintf(stderr, "xnu-videod: GPU init failed; retrying in 2s\n");
            close(fd);
            sleep(2);
            continue;
        }
        fprintf(stderr, "xnu-videod: guest connected and GPU ready\n");

        std::vector<uint8_t> payload;
        while (!gStop.load()) {
            XnuVidFrameHdr fh = {};
            if (!readAll(fd, &fh, sizeof fh)) break;
            if (fh.magic != XNUVID_MAGIC || fh.payload_len > XNUVID_MAX_FRAME_BYTES) {
                fprintf(stderr, "xnu-videod: bad frame magic=%#x len=%u\n", fh.magic, fh.payload_len);
                break;
            }
            payload.resize(fh.payload_len);
            if (fh.payload_len && !readAll(fd, payload.data(), fh.payload_len)) break;

            switch (fh.op) {
            case XNUVID_OP_CLIENT_OPEN: {
                if (payload.size() < sizeof(XnuVidClientOpen)) break;
                XnuVidClientOpen co;
                memcpy(&co, payload.data(), sizeof co);
                co.name[sizeof(co.name) - 1] = 0;
                engine.onClientOpen(co.client_id, co.pid, co.name);
                break;
            }
            case XNUVID_OP_CLIENT_CLOSE: {
                if (payload.size() < sizeof(XnuVidClientClose)) break;
                XnuVidClientClose cc;
                memcpy(&cc, payload.data(), sizeof cc);
                engine.onClientClose(cc.client_id);
                break;
            }
            case XNUVID_OP_GUEST_MSG: {
                if (payload.size() < sizeof(XnuVidGuestMsg)) break;
                XnuVidGuestMsg gm;
                memcpy(&gm, payload.data(), sizeof gm);
                size_t off = sizeof(XnuVidGuestMsg);
                std::vector<xnuvideo::ResolvedSurface> surfs;
                bool ok = (gm.surface_count <= XNUVID_MAX_SURFACES);
                for (uint32_t i = 0; ok && i < gm.surface_count; ++i) {
                    if (off + sizeof(XnuVidSurfaceDesc) > payload.size()) { ok = false; break; }
                    xnuvideo::ResolvedSurface rs;
                    memcpy(&rs.desc, payload.data() + off, sizeof(XnuVidSurfaceDesc));
                    off += sizeof(XnuVidSurfaceDesc);
                    const size_t rbytes = size_t(rs.desc.num_ranges) * sizeof(XnuVidRange);
                    if (rs.desc.num_ranges > XNUVID_MAX_RANGES || off + rbytes > payload.size()) {
                        ok = false; break;
                    }
                    rs.ranges.resize(rs.desc.num_ranges);
                    if (rbytes) memcpy(rs.ranges.data(), payload.data() + off, rbytes);
                    off += rbytes;
                    surfs.push_back(std::move(rs));
                }
                if (!ok || off + gm.vtpv_len > payload.size()) {
                    xnuvideo::releaseAllSurfaces(cb, gm.client_id, surfs);
                    XnuVidMsgAck ack = {gm.call_id, -12909, 0};
                    tx.sendFrame(XNUVID_OP_MSG_ACK, &ack, sizeof ack);
                    break;
                }
                int rc = engine.onGuestMessage(gm.client_id, payload.data() + off, gm.vtpv_len, std::move(surfs));
                XnuVidMsgAck ack = {gm.call_id, rc, 0};
                tx.sendFrame(XNUVID_OP_MSG_ACK, &ack, sizeof ack);
                break;
            }
            default:
                if (verbose) fprintf(stderr, "xnu-videod: unknown op %u\n", fh.op);
                break;
            }
        }

        fprintf(stderr, "xnu-videod: stream closed (%s), cleaning up\n", devPath);
        engine.shutdown();
        close(fd);
        usleep(100000);
    }
}

int main(int argc, char **argv) {
    const char *dev = "/dev/xnu-chan3";
    bool verbose = false;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "-v") || !strcmp(argv[i], "--verbose")) verbose = true;
        else if (!strcmp(argv[i], "-d") && i + 1 < argc) dev = argv[++i];
        else {
            fprintf(stderr, "Usage: %s [-v] [-d /dev/xnu-chan3]\n", argv[0]);
            return 1;
        }
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, onSignal);
    signal(SIGINT, onSignal);
    runStream(dev, verbose);
    return 0;
}
