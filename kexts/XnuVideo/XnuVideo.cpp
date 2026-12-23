// SPDX-License-Identifier: BSD-2-Clause-Patent
// XnuVideo: VideoToolbox paravirtualization driver & user client for xnulinux (macOS 27.3).
//
// Publishes AppleVideoToolboxParavirtualizationDriver / AppleVideoToolboxParavirtualizationUserClient
// (open type 0, selectors 0..4, notification port type 0) and bridges messages over FKI byte channel 3
// (/dev/xnu-chan3) to the Linux host daemon xnu-videod (NVDEC/NVENC).
//
// Caller IOSurfaces attached to selector 3 (Dbuf reply, dtil canvas, efrm input) are resolved via
// IOSurfaceRoot::lookupSurface(id, owningTask), wired + device-locked in-kernel, and passed to
// xnu-videod as 4 KiB-aligned guest physical ranges for zero-copy mapping via XNU_HOSTCALL_FOREIGN.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOSharedDataQueue.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <linux64/linux64_abi.h>
#include "../../tools/hosted/xnu-video/XnuVideoProto.h"

extern "C" {
typedef void (*linux64_chan_handler_t)(void *arg);
int linux64_chan_open(unsigned int chan, linux64_chan_handler_t handler, void *arg);
void linux64_chan_close(unsigned int chan);
long linux64_chan_read(unsigned int chan, void *buffer, unsigned long size);
long linux64_chan_write(unsigned int chan, const void *bytes, unsigned long length);
unsigned int linux64_chan_state(unsigned int chan, unsigned long *in, unsigned long *out);
}

// IOSurface.kext exported members (same ABI as XnuCpuMetal & AppleAVD/AppleAVE2).
OSObject *ioSurfaceRootLookup(OSObject *root, uint32_t id, task_t task)
    __asm("__ZN13IOSurfaceRoot13lookupSurfaceEjP4task");
IOMemoryDescriptor *ioSurfaceMemory(const OSObject *s) __asm("__ZNK9IOSurface19getMemoryDescriptorEv");
uint64_t ioSurfaceAllocOffset(const OSObject *s) __asm("__ZNK9IOSurface14getAllocOffsetEv");
uint64_t ioSurfaceAllocSize(const OSObject *s) __asm("__ZNK9IOSurface12getAllocSizeEv");
uint32_t ioSurfacePixelFormat(const OSObject *s) __asm("__ZNK9IOSurface14getPixelFormatEv");
uint32_t ioSurfacePlaneCount(const OSObject *s) __asm("__ZNK9IOSurface13getPlaneCountEv");
uint64_t ioSurfacePlaneWidth(const OSObject *s, uint32_t p) __asm("__ZNK9IOSurface13getPlaneWidthEj");
uint64_t ioSurfacePlaneHeight(const OSObject *s, uint32_t p) __asm("__ZNK9IOSurface14getPlaneHeightEj");
uint64_t ioSurfacePlaneOffset(const OSObject *s, uint32_t p) __asm("__ZNK9IOSurface14getPlaneOffsetEj");
uint64_t ioSurfacePlaneBytesPerRow(const OSObject *s, uint32_t p)
    __asm("__ZNK9IOSurface19getPlaneBytesPerRowEj");
uint8_t ioSurfacePlaneCompression(const OSObject *s, uint32_t p)
    __asm("__ZNK9IOSurface25getCompressionTypeOfPlaneEj");
IOReturn ioSurfaceDeviceLock(OSObject *s, uint32_t opts) __asm("__ZN9IOSurface17deviceLockSurfaceEj");
IOReturn ioSurfaceDeviceUnlock(OSObject *s, uint32_t opts) __asm("__ZN9IOSurface19deviceUnlockSurfaceEj");

class AppleVideoToolboxParavirtualizationDriver;
class AppleVideoToolboxParavirtualizationUserClient;

namespace {

constexpr uint32_t kFirstSendBytes = 0x4000;
constexpr uint64_t kMaxSendBytes = XNUVID_MAX_VTPV_BYTES;
constexpr uint32_t kQueueBytes = 256 * 1024;
constexpr uint32_t kHeaderBytes = 48;
constexpr uint32_t kMaxClients = 64;
constexpr uint32_t kMaxWaiters = 32;
constexpr uint32_t kMaxPinnedSurfaces = 64;
constexpr uint32_t kMaxUuids = 64;
constexpr uint32_t kLockWrite = 0;
constexpr uint32_t kLockReadOnly = 1;
constexpr int32_t kVtNotAvailableNow = -12913;
constexpr uint32_t kChanChunk = 64 * 1024;

inline uint32_t cc4(const char (&s)[5]) {
    return (uint32_t(uint8_t(s[0])) << 24) | (uint32_t(uint8_t(s[1])) << 16) |
           (uint32_t(uint8_t(s[2])) << 8) | uint32_t(uint8_t(s[3]));
}
inline uint32_t be32(const uint8_t *p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}
inline uint64_t be64(const uint8_t *p) { return (uint64_t(be32(p)) << 32) | be32(p + 4); }
inline void put32(uint8_t *p, uint32_t v) {
    p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v);
}
inline void put64(uint8_t *p, uint64_t v) { put32(p, uint32_t(v >> 32)); put32(p + 4, uint32_t(v)); }

// Cached IOSurfaceRoot service
static IOService *gSurfaceRoot = nullptr;
static IOService *cachedSurfaceRoot() {
    IOService *root = __atomic_load_n(&gSurfaceRoot, __ATOMIC_ACQUIRE);
    if (root) return root;
    OSDictionary *m = IOService::nameMatching("IOSurfaceRoot");
    IOService *found = m ? IOService::copyMatchingService(m) : nullptr;
    OSSafeReleaseNULL(m);
    if (!found) return nullptr;
    if (!found->metaCast("IOSurfaceRoot")) { found->release(); return nullptr; }
    IOService *expected = nullptr;
    if (!__atomic_compare_exchange_n(&gSurfaceRoot, &expected, found, false, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
        found->release();
        return expected;
    }
    return found;
}

// Channel 3 global state
static IOLock *gChanLock = nullptr;      // protects channel state & event sleep
static IOLock *gTxLock = nullptr;        // serializes full framed writes on channel 3
static IOLock *gTableLock = nullptr;     // protects client table & waiters
static int gChanEvent = 0;
static bool gChanOpen = false;
static bool gHostAlive = false;
static uint32_t gHostEpoch = 1;
static uint32_t gNextClientId = 1;
static uint64_t gNextCallId = 1;

struct ClientSlot {
    uint32_t id;
    AppleVideoToolboxParavirtualizationUserClient *client;
};
static ClientSlot gClients[kMaxClients] = {};

struct AckWaiter {
    bool active;
    bool done;
    uint64_t callId;
    int32_t rc;
};
static AckWaiter gWaiters[kMaxWaiters] = {};

static void chanEventCallback(void *) {
    IOLockLock(gChanLock);
    IOLockWakeup(gChanLock, &gChanEvent, false);
    IOLockUnlock(gChanLock);
}

static bool chanPeerReady() {
    if (!gChanOpen) return false;
    unsigned long in = 0, out = 0;
    unsigned int st = linux64_chan_state(XNUVID_CHAN_INDEX, &in, &out);
    return (st & LINUX64_CHAN_OPEN) && !(st & LINUX64_CHAN_HUP) && __atomic_load_n(&gHostAlive, __ATOMIC_ACQUIRE);
}

static bool chanWriteAllLocked(const uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        unsigned long in = 0, out = 0;
        unsigned int st = linux64_chan_state(XNUVID_CHAN_INDEX, &in, &out);
        if (!(st & LINUX64_CHAN_OPEN) || (st & LINUX64_CHAN_HUP)) return false;
        if (!out) {
            IOLockLock(gChanLock);
            st = linux64_chan_state(XNUVID_CHAN_INDEX, &in, &out);
            if (!(st & LINUX64_CHAN_OPEN) || (st & LINUX64_CHAN_HUP)) {
                IOLockUnlock(gChanLock);
                return false;
            }
            if (!out) {
                AbsoluteTime deadline;
                clock_interval_to_deadline(2000, kMillisecondScale, &deadline);
                wait_result_t wr = IOLockSleepDeadline(gChanLock, &gChanEvent, deadline, THREAD_UNINT);
                IOLockUnlock(gChanLock);
                if (wr == THREAD_TIMED_OUT) return false;
                continue;
            }
            IOLockUnlock(gChanLock);
        }
        size_t chunk = len - off;
        if (chunk > out) chunk = out;
        if (chunk > kChanChunk) chunk = kChanChunk;
        long w = linux64_chan_write(XNUVID_CHAN_INDEX, buf + off, chunk);
        if (w <= 0) return false;
        off += size_t(w);
    }
    return true;
}

static bool chanSendParts(uint32_t op, const void *p1, size_t l1,
                          const void *p2 = nullptr, size_t l2 = 0,
                          const void *p3 = nullptr, size_t l3 = 0) {
    if (!gChanOpen) return false;
    IOLockLock(gTxLock);
    XnuVidFrameHdr fh = {XNUVID_MAGIC, op, uint32_t(l1 + l2 + l3), 0};
    bool ok = chanWriteAllLocked(reinterpret_cast<const uint8_t *>(&fh), sizeof fh);
    if (ok && l1) ok = chanWriteAllLocked(static_cast<const uint8_t *>(p1), l1);
    if (ok && l2) ok = chanWriteAllLocked(static_cast<const uint8_t *>(p2), l2);
    if (ok && l3) ok = chanWriteAllLocked(static_cast<const uint8_t *>(p3), l3);
    IOLockUnlock(gTxLock);
    return ok;
}

static bool chanReadExact(uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        size_t want = len - off;
        if (want > kChanChunk) want = kChanChunk;
        long n = linux64_chan_read(XNUVID_CHAN_INDEX, buf + off, want);
        if (n > 0) { off += size_t(n); continue; }
        if (n < 0) return false;
        IOLockLock(gChanLock);
        unsigned long in = 0, out = 0;
        unsigned int st = linux64_chan_state(XNUVID_CHAN_INDEX, &in, &out);
        if (in) { IOLockUnlock(gChanLock); continue; }
        if (st & LINUX64_CHAN_HUP) { IOLockUnlock(gChanLock); return false; }
        IOLockSleep(gChanLock, &gChanEvent, THREAD_UNINT);
        IOLockUnlock(gChanLock);
    }
    return true;
}

// Empty inventory reply when host daemon is offline so VideoToolbox cleanly falls back to software decode.
static void buildEmptyInventoryReply(uint32_t type, const uint8_t uuid[16], uint64_t req,
                                     uint8_t out[160], uint32_t &outLen) {
    // Minimal bplist00 encoding an empty array [] (42 bytes).
    static const uint8_t kEmptyArrayPlist[42] = {
        'b','p','l','i','s','t','0','0',
        0xa0,                                   // empty array at offset 8
        0x08,                                   // offset table (1-byte offsets): [8]
        0,0,0,0,0,0, 1, 1,                      // trailer: offsetSize=1, refSize=1
        0,0,0,0,0,0,0,1,                        // numObjects=1
        0,0,0,0,0,0,0,0,                        // topObject=0
        0,0,0,0,0,0,0,9                         // offsetTable=9
    };
    uint32_t at = 0;
    memset(out, 0, 160);
    // vtpv header (48 bytes)
    put32(out + 0, kHeaderBytes);
    put32(out + 4, cc4("vtpv"));
    put32(out + 8, type);
    put32(out + 12, 4u); // FlagReply
    memcpy(out + 16, uuid, 16);
    put64(out + 32, req);
    at = kHeaderBytes;
    // para: ,dec or ,enc = empty bplist00 array
    put32(out + at + 0, 16u + sizeof(kEmptyArrayPlist));
    put32(out + at + 4, cc4("para"));
    put32(out + at + 8, type == cc4("decs") ? cc4(",dec") : cc4(",enc"));
    put32(out + at + 12, cc4("=pls"));
    memcpy(out + at + 16, kEmptyArrayPlist, sizeof(kEmptyArrayPlist));
    at += 16u + sizeof(kEmptyArrayPlist);
    // para: ,ver = 6
    put32(out + at + 0, 20u);
    put32(out + at + 4, cc4("para"));
    put32(out + at + 8, cc4(",ver"));
    put32(out + at + 12, cc4("=u32"));
    put32(out + at + 16, 6u);
    at += 20u;
    outLen = at;
}
} // namespace

class AppleVideoToolboxParavirtualizationDriver : public IOService {
    OSDeclareDefaultStructors(AppleVideoToolboxParavirtualizationDriver)
public:
    bool start(IOService *provider) override;
};
OSDefineMetaClassAndStructors(AppleVideoToolboxParavirtualizationDriver, IOService)

class AppleVideoToolboxParavirtualizationUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleVideoToolboxParavirtualizationUserClient)
    typedef IOUserClient super;

    task_t owner = nullptr;
    int ownerPid = -1;
    char ownerName[32] = {};
    uint32_t clientId = 0;
    uint32_t announcedEpoch = 0;

    IOLock *lock = nullptr;       // protects buffers, uuids, lifecycle
    IOLock *sendLock = nullptr;   // protects IOSharedDataQueue enqueue
    IOLock *surfLock = nullptr;   // protects pinnedSurfaces[]

    IOBufferMemoryDescriptor *sendBuf = nullptr;
    IOMemoryMap *sendMap = nullptr;
    IOSharedDataQueue *queue = nullptr;
    IOMemoryMap *queueMap = nullptr;
    uint64_t capacity = 0;

    uint8_t uuids[kMaxUuids][16] = {};
    unsigned uuidCount = 0;

    struct PinnedSurface {
        uint32_t handleId;
        OSObject *surface;
        IOMemoryDescriptor *memory;
        uint32_t lockOpts;
    };
    PinnedSurface pinned[kMaxPinnedSurfaces] = {};
    uint32_t nextHandleId = 1;

    IOReturn buffers(uint64_t size, uint64_t *out);
    IOReturn handleMessage(uint64_t length, const uint64_t *surfaces, unsigned count, uint64_t *status);
    bool pinSurface(uint32_t surfaceId, uint32_t lockOpts, XnuVidSurfaceDesc &desc,
                    XnuVidRange *ranges, uint32_t maxRanges);

public:
    bool initWithTask(task_t task, void *token, UInt32 type, OSDictionary *properties) override;
    bool start(IOService *provider) override;
    IOReturn clientClose() override;
    void free() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                            IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) override;
    IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) override;

    bool sendToGuest(const uint8_t *bytes, uint32_t size);
    void releasePinnedSurface(uint32_t handleId);
    void releaseAllPinnedSurfaces();
};
OSDefineMetaClassAndStructors(AppleVideoToolboxParavirtualizationUserClient, IOUserClient)

static AppleVideoToolboxParavirtualizationUserClient *findClientRetained(uint32_t id) {
    AppleVideoToolboxParavirtualizationUserClient *c = nullptr;
    IOLockLock(gTableLock);
    for (unsigned i = 0; i < kMaxClients; ++i) {
        if (gClients[i].client && gClients[i].id == id) {
            c = gClients[i].client;
            c->retain();
            break;
        }
    }
    IOLockUnlock(gTableLock);
    return c;
}

static void failAllWaitersAndReleaseSurfaces() {
    AppleVideoToolboxParavirtualizationUserClient *list[kMaxClients] = {};
    unsigned n = 0;
    IOLockLock(gTableLock);
    for (unsigned i = 0; i < kMaxWaiters; ++i) {
        if (gWaiters[i].active) {
            gWaiters[i].rc = kVtNotAvailableNow;
            gWaiters[i].done = true;
        }
    }
    IOLockWakeup(gTableLock, &gWaiters, false);
    for (unsigned i = 0; i < kMaxClients; ++i) {
        if (gClients[i].client) {
            list[n++] = gClients[i].client;
            list[n - 1]->retain();
        }
    }
    IOLockUnlock(gTableLock);
    for (unsigned i = 0; i < n; ++i) {
        list[i]->releaseAllPinnedSurfaces();
        list[i]->release();
    }
}

static void rxThreadMain(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "xnu-video-rx");
    uint8_t *rxBuf = nullptr;
    size_t rxCap = 0;

    for (;;) {
        XnuVidFrameHdr fh = {};
        if (!chanReadExact(reinterpret_cast<uint8_t *>(&fh), sizeof fh)) {
            __atomic_store_n(&gHostAlive, false, __ATOMIC_RELEASE);
            __atomic_add_fetch(&gHostEpoch, 1u, __ATOMIC_ACQ_REL);
            failAllWaitersAndReleaseSurfaces();
            // Reopen channel 3 to clear HUP and accept next xnu-videod connection.
            linux64_chan_close(XNUVID_CHAN_INDEX);
            IOSleep(100);
            int err = linux64_chan_open(XNUVID_CHAN_INDEX, chanEventCallback, nullptr);
            if (err) {
                IOLog("XnuVideo: reopen chan %u failed (%d)\n", XNUVID_CHAN_INDEX, err);
                IOSleep(1000);
            }
            continue;
        }
        if (fh.magic != XNUVID_MAGIC || fh.payload_len > XNUVID_MAX_FRAME_BYTES) {
            IOLog("XnuVideo: bad host frame magic=%#x len=%u\n", fh.magic, fh.payload_len);
            __atomic_store_n(&gHostAlive, false, __ATOMIC_RELEASE);
            linux64_chan_close(XNUVID_CHAN_INDEX);
            IOSleep(100);
            linux64_chan_open(XNUVID_CHAN_INDEX, chanEventCallback, nullptr);
            continue;
        }
        if (fh.payload_len > rxCap) {
            if (rxBuf) IOFreeData(rxBuf, rxCap);
            rxCap = (fh.payload_len + 4095u) & ~size_t(4095u);
            if (rxCap < 65536u) rxCap = 65536u;
            rxBuf = static_cast<uint8_t *>(IOMallocData(rxCap));
            if (!rxBuf) { rxCap = 0; IOSleep(100); continue; }
        }
        if (fh.payload_len && !chanReadExact(rxBuf, fh.payload_len)) {
            continue;
        }

        switch (fh.op) {
        case XNUVID_OP_HELLO: {
            if (fh.payload_len >= sizeof(XnuVidHello)) {
                XnuVidHello hello;
                memcpy(&hello, rxBuf, sizeof hello);
                __atomic_store_n(&gHostAlive, true, __ATOMIC_RELEASE);
                IOLog("XnuVideo: host xnu-videod connected (proto v%u flags=%#x)\n", hello.version, hello.flags);
            }
            break;
        }
        case XNUVID_OP_MSG_ACK: {
            if (fh.payload_len >= sizeof(XnuVidMsgAck)) {
                XnuVidMsgAck ack;
                memcpy(&ack, rxBuf, sizeof ack);
                IOLockLock(gTableLock);
                for (unsigned i = 0; i < kMaxWaiters; ++i) {
                    if (gWaiters[i].active && gWaiters[i].callId == ack.call_id) {
                        gWaiters[i].rc = ack.rc;
                        gWaiters[i].done = true;
                        IOLockWakeup(gTableLock, &gWaiters, false);
                        break;
                    }
                }
                IOLockUnlock(gTableLock);
            }
            break;
        }
        case XNUVID_OP_HOST_MSG: {
            if (fh.payload_len >= sizeof(XnuVidHostMsg)) {
                XnuVidHostMsg hm;
                memcpy(&hm, rxBuf, sizeof hm);
                if (sizeof(hm) + hm.vtpv_len <= fh.payload_len) {
                    if (auto *c = findClientRetained(hm.client_id)) {
                        c->sendToGuest(rxBuf + sizeof(hm), hm.vtpv_len);
                        c->release();
                    }
                }
            }
            break;
        }
        case XNUVID_OP_SURFACE_RELEASE: {
            if (fh.payload_len >= sizeof(XnuVidSurfaceRelease)) {
                XnuVidSurfaceRelease sr;
                memcpy(&sr, rxBuf, sizeof sr);
                if (auto *c = findClientRetained(sr.client_id)) {
                    c->releasePinnedSurface(sr.handle_id);
                    c->release();
                }
            }
            break;
        }
        default:
            break;
        }
    }
}

bool AppleVideoToolboxParavirtualizationDriver::start(IOService *provider) {
    if (!IOService::start(provider)) return false;
    gChanLock = IOLockAlloc();
    gTxLock = IOLockAlloc();
    gTableLock = IOLockAlloc();
    if (!gChanLock || !gTxLock || !gTableLock) return false;

    int err = linux64_chan_open(XNUVID_CHAN_INDEX, chanEventCallback, nullptr);
    if (err == 0) {
        gChanOpen = true;
        thread_t t = nullptr;
        if (kernel_thread_start(rxThreadMain, nullptr, &t) == KERN_SUCCESS) {
            thread_deallocate(t);
        } else {
            IOLog("XnuVideo: failed to start rx thread\n");
            linux64_chan_close(XNUVID_CHAN_INDEX);
            gChanOpen = false;
        }
    } else {
        IOLog("XnuVideo: host channel %u unavailable (%d); running in fallback mode\n", XNUVID_CHAN_INDEX, err);
    }

    setProperty("IOUserClientClass", "AppleVideoToolboxParavirtualizationUserClient");
    registerService(kIOServiceSynchronous);
    IOLog("XnuVideo: AppleVideoToolboxParavirtualizationDriver ready (chan=%u open=%u)\n",
          XNUVID_CHAN_INDEX, unsigned(gChanOpen));
    return true;
}

bool AppleVideoToolboxParavirtualizationUserClient::initWithTask(task_t task, void *token, UInt32 type,
                                                                 OSDictionary *properties) {
    if (type != 0 || !super::initWithTask(task, token, type, properties)) return false;
    owner = task;
    ownerPid = -1;
    strlcpy(ownerName, "?", sizeof ownerName);
    proc_t p = task ? reinterpret_cast<proc_t>(get_bsdtask_info(task)) : nullptr;
    if (p) {
        ownerPid = proc_pid(p);
        proc_name(ownerPid, ownerName, sizeof ownerName);
    }
    lock = IOLockAlloc();
    sendLock = IOLockAlloc();
    surfLock = IOLockAlloc();
    return lock && sendLock && surfLock;
}

bool AppleVideoToolboxParavirtualizationUserClient::start(IOService *provider) {
    if (!super::start(provider)) return false;
    IOLockLock(gTableLock);
    unsigned slot = kMaxClients;
    for (unsigned i = 0; i < kMaxClients; ++i) {
        if (!gClients[i].client) { slot = i; break; }
    }
    if (slot == kMaxClients) {
        IOLockUnlock(gTableLock);
        return false;
    }
    clientId = gNextClientId++;
    if (!clientId) clientId = gNextClientId++;
    gClients[slot] = {clientId, this};
    IOLockUnlock(gTableLock);

    if (chanPeerReady()) {
        XnuVidClientOpen co = {};
        co.client_id = clientId;
        co.pid = ownerPid;
        strlcpy(co.name, ownerName, sizeof co.name);
        if (chanSendParts(XNUVID_OP_CLIENT_OPEN, &co, sizeof co)) {
            announcedEpoch = __atomic_load_n(&gHostEpoch, __ATOMIC_ACQUIRE);
        }
    }
    return true;
}

IOReturn AppleVideoToolboxParavirtualizationUserClient::clientClose() {
    IOLockLock(gTableLock);
    for (unsigned i = 0; i < kMaxClients; ++i) {
        if (gClients[i].client == this) {
            gClients[i] = {0, nullptr};
            break;
        }
    }
    IOLockUnlock(gTableLock);

    if (clientId && chanPeerReady()) {
        XnuVidClientClose cc = {clientId, 0};
        chanSendParts(XNUVID_OP_CLIENT_CLOSE, &cc, sizeof cc);
    }
    releaseAllPinnedSurfaces();
    if (!isInactive()) terminate();
    return kIOReturnSuccess;
}

void AppleVideoToolboxParavirtualizationUserClient::free() {
    releaseAllPinnedSurfaces();
    OSSafeReleaseNULL(sendMap);
    OSSafeReleaseNULL(sendBuf);
    OSSafeReleaseNULL(queueMap);
    OSSafeReleaseNULL(queue);
    if (lock) IOLockFree(lock);
    if (sendLock) IOLockFree(sendLock);
    if (surfLock) IOLockFree(surfLock);
    super::free();
}

bool AppleVideoToolboxParavirtualizationUserClient::sendToGuest(const uint8_t *bytes, uint32_t size) {
    IOLockLock(sendLock);
    const bool ok = queue && queue->enqueue(const_cast<uint8_t *>(bytes), size);
    IOLockUnlock(sendLock);
    if (!ok) IOLog("XnuVideo: queue DROP pid=%d size=%u\n", ownerPid, size);
    return ok;
}

bool AppleVideoToolboxParavirtualizationUserClient::pinSurface(uint32_t surfaceId, uint32_t lockOpts,
                                                              XnuVidSurfaceDesc &desc,
                                                              XnuVidRange *ranges, uint32_t maxRanges) {
    memset(&desc, 0, sizeof desc);
    desc.surface_id = surfaceId;
    desc.lock_options = lockOpts;
    if (!owner || !surfaceId) return false;
    IOService *root = cachedSurfaceRoot();
    OSObject *surf = root ? ioSurfaceRootLookup(root, surfaceId, owner) : nullptr;
    if (!surf) return false;

    IOMemoryDescriptor *md = ioSurfaceMemory(surf);
    const uint64_t allocOff = ioSurfaceAllocOffset(surf);
    const uint64_t allocSize = ioSurfaceAllocSize(surf);
    if (!md || !allocSize || allocOff > md->getLength() || allocSize > md->getLength() - allocOff) {
        surf->release();
        return false;
    }
    if (md->prepare() != kIOReturnSuccess) {
        surf->release();
        return false;
    }
    ioSurfaceDeviceLock(surf, lockOpts);

    const uint64_t startAligned = allocOff & ~4095ull;
    const uint64_t endAligned = (allocOff + allocSize + 4095ull) & ~4095ull;
    const uint64_t mdLen = md->getLength();
    const uint64_t walkEnd = endAligned <= mdLen ? endAligned : mdLen;
    uint32_t nr = 0;
    uint64_t off = startAligned;
    uint64_t totalMapped = 0;
    bool walkOk = (walkEnd > startAligned) && (((walkEnd - startAligned) & 4095ull) == 0);
    while (walkOk && off < walkEnd) {
        IOByteCount segLen = 0;
        addr64_t pa = md->getPhysicalSegment(IOByteCount(off), &segLen, kIOMemoryMapperNone);
        if (!pa || !segLen || ((pa | segLen) & 4095ull)) { walkOk = false; break; }
        if (segLen > walkEnd - off) segLen = IOByteCount(walkEnd - off);
        if (nr && ranges[nr - 1].pa + ranges[nr - 1].len == pa) {
            ranges[nr - 1].len += segLen;
        } else if (nr < maxRanges) {
            ranges[nr++] = {pa, uint64_t(segLen)};
        } else {
            walkOk = false;
            break;
        }
        totalMapped += segLen;
        off += segLen;
    }
    if (!walkOk || !nr) {
        ioSurfaceDeviceUnlock(surf, lockOpts);
        md->complete();
        surf->release();
        return false;
    }

    uint32_t hid = 0;
    IOLockLock(surfLock);
    for (unsigned i = 0; i < kMaxPinnedSurfaces; ++i) {
        if (!pinned[i].surface) {
            hid = nextHandleId++;
            if (!hid) hid = nextHandleId++;
            pinned[i] = {hid, surf, md, lockOpts};
            break;
        }
    }
    IOLockUnlock(surfLock);
    if (!hid) {
        ioSurfaceDeviceUnlock(surf, lockOpts);
        md->complete();
        surf->release();
        return false;
    }

    desc.handle_id = hid;
    desc.pixel_format = ioSurfacePixelFormat(surf);
    desc.plane_count = ioSurfacePlaneCount(surf);
    desc.alloc_size = allocSize;
    desc.map_base_offset = allocOff - startAligned;
    desc.map_total_bytes = totalMapped;
    desc.num_ranges = nr;
    for (uint32_t p = 0; p < 2 && p < desc.plane_count; ++p) {
        desc.plane[p].width = ioSurfacePlaneWidth(surf, p);
        desc.plane[p].height = ioSurfacePlaneHeight(surf, p);
        desc.plane[p].offset = ioSurfacePlaneOffset(surf, p);
        desc.plane[p].stride = ioSurfacePlaneBytesPerRow(surf, p);
        desc.plane[p].compression = ioSurfacePlaneCompression(surf, p);
    }
    return true;
}

void AppleVideoToolboxParavirtualizationUserClient::releasePinnedSurface(uint32_t handleId) {
    if (!handleId) return;
    PinnedSurface p = {};
    IOLockLock(surfLock);
    for (unsigned i = 0; i < kMaxPinnedSurfaces; ++i) {
        if (pinned[i].surface && pinned[i].handleId == handleId) {
            p = pinned[i];
            pinned[i] = {};
            break;
        }
    }
    IOLockUnlock(surfLock);
    if (p.surface) {
        ioSurfaceDeviceUnlock(p.surface, p.lockOpts);
        p.memory->complete();
        p.surface->release();
    }
}

void AppleVideoToolboxParavirtualizationUserClient::releaseAllPinnedSurfaces() {
    PinnedSurface copy[kMaxPinnedSurfaces] = {};
    IOLockLock(surfLock);
    for (unsigned i = 0; i < kMaxPinnedSurfaces; ++i) {
        copy[i] = pinned[i];
        pinned[i] = {};
    }
    IOLockUnlock(surfLock);
    for (unsigned i = 0; i < kMaxPinnedSurfaces; ++i) {
        if (copy[i].surface) {
            ioSurfaceDeviceUnlock(copy[i].surface, copy[i].lockOpts);
            copy[i].memory->complete();
            copy[i].surface->release();
        }
    }
}

IOReturn AppleVideoToolboxParavirtualizationUserClient::buffers(uint64_t size, uint64_t *out) {
    if (size > kMaxSendBytes) return kIOReturnNoMemory;
    size = size < kFirstSendBytes ? kFirstSendBytes : (size + page_size - 1) & ~uint64_t(page_size - 1);
    if (size > kMaxSendBytes + page_size) return kIOReturnNoMemory;

    if (!queue) {
        queue = IOSharedDataQueue::withCapacity(kQueueBytes);
        if (!queue) return kIOReturnNoMemory;
        IOMemoryDescriptor *memory = queue->getMemoryDescriptor();
        queueMap = memory ? memory->createMappingInTask(owner, 0, kIOMapAnywhere) : nullptr;
        OSSafeReleaseNULL(memory);
        if (!queueMap) return kIOReturnNoMemory;
    }
    if (!sendBuf || size > capacity) {
        IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryKernelUserShared),
            size, page_size);
        IOMemoryMap *map = buf ? buf->createMappingInTask(owner, 0, kIOMapAnywhere) : nullptr;
        if (!map) {
            OSSafeReleaseNULL(buf);
            return kIOReturnNoMemory;
        }
        OSSafeReleaseNULL(sendMap);
        OSSafeReleaseNULL(sendBuf);
        sendBuf = buf;
        sendMap = map;
        capacity = size;
    }
    out[0] = capacity;
    out[1] = sendMap->getAddress();
    out[2] = queueMap->getAddress();
    return kIOReturnSuccess;
}

IOReturn AppleVideoToolboxParavirtualizationUserClient::handleMessage(uint64_t length, const uint64_t *surfaces,
                                                                      unsigned count, uint64_t *status) {
    if (!sendBuf || length < kHeaderBytes || length > capacity || length > kMaxSendBytes) {
        return kIOReturnBadArgument;
    }
    uint8_t *snap = static_cast<uint8_t *>(IOMallocData(size_t(length)));
    if (!snap) return kIOReturnNoMemory;
    memcpy(snap, sendBuf->getBytesNoCopy(), size_t(length));

    if (be32(snap) != kHeaderBytes || be32(snap + 4) != cc4("vtpv")) {
        IOFreeData(snap, size_t(length));
        return kIOReturnBadArgument;
    }
    const uint32_t msgType = be32(snap + 8);
    const uint8_t *msgUuid = snap + 16;
    const uint64_t msgReq = be64(snap + 32);

    bool owned = (msgType == cc4("decs") || msgType == cc4("encs"));
    for (unsigned i = 0; !owned && i < uuidCount; ++i) {
        if (!memcmp(uuids[i], msgUuid, 16)) owned = true;
    }
    if (!owned) {
        IOFreeData(snap, size_t(length));
        return kIOReturnNotPermitted;
    }

    // If host daemon is not connected, answer decs/encs with empty inventory so VT uses software fallback.
    if (!chanPeerReady()) {
        if (msgType == cc4("decs") || msgType == cc4("encs")) {
            uint8_t reply[160];
            uint32_t rlen = 0;
            buildEmptyInventoryReply(msgType, msgUuid, msgReq, reply, rlen);
            sendToGuest(reply, rlen);
            *status = 0;
        } else {
            *status = uint64_t(int64_t(kVtNotAvailableNow));
        }
        IOFreeData(snap, size_t(length));
        return kIOReturnSuccess;
    }

    // Announce client if host daemon reconnected in a new epoch.
    const uint32_t curEpoch = __atomic_load_n(&gHostEpoch, __ATOMIC_ACQUIRE);
    if (announcedEpoch != curEpoch) {
        XnuVidClientOpen co = {};
        co.client_id = clientId;
        co.pid = ownerPid;
        strlcpy(co.name, ownerName, sizeof co.name);
        if (chanSendParts(XNUVID_OP_CLIENT_OPEN, &co, sizeof co)) {
            announcedEpoch = curEpoch;
        }
    }

    // Collect non-zero surface IDs and resolve/pin them.
    uint32_t sids[XNUVID_MAX_SURFACES] = {};
    unsigned surfCount = 0;
    for (unsigned i = 0; i < count && i < XNUVID_MAX_SURFACES && surfaces[i]; ++i) {
        sids[surfCount++] = uint32_t(surfaces[i]);
    }

    // Pack surface descriptors + physical ranges into a temporary buffer.
    uint8_t *surfBlob = nullptr;
    size_t surfBlobLen = 0, surfBlobCap = 0;
    uint32_t pinnedHandles[XNUVID_MAX_SURFACES] = {};
    const uint32_t lockOpts = (msgType == cc4("efrm")) ? kLockReadOnly : kLockWrite;

    if (surfCount > 0) {
        XnuVidRange *tmpRanges = static_cast<XnuVidRange *>(IOMallocData(XNUVID_MAX_RANGES * sizeof(XnuVidRange)));
        if (!tmpRanges) { IOFreeData(snap, size_t(length)); return kIOReturnNoMemory; }

        // First collect into dynamic buffer.
        surfBlobCap = surfCount * (sizeof(XnuVidSurfaceDesc) + 256 * sizeof(XnuVidRange));
        surfBlob = static_cast<uint8_t *>(IOMallocData(surfBlobCap));
        if (!surfBlob) {
            IOFreeData(tmpRanges, XNUVID_MAX_RANGES * sizeof(XnuVidRange));
            IOFreeData(snap, size_t(length));
            return kIOReturnNoMemory;
        }
        for (unsigned i = 0; i < surfCount; ++i) {
            XnuVidSurfaceDesc sd = {};
            if (pinSurface(sids[i], lockOpts, sd, tmpRanges, XNUVID_MAX_RANGES)) {
                pinnedHandles[i] = sd.handle_id;
            }
            const size_t need = sizeof(sd) + size_t(sd.num_ranges) * sizeof(XnuVidRange);
            if (surfBlobLen + need > surfBlobCap) {
                size_t newCap = surfBlobLen + need + 4096;
                uint8_t *nb = static_cast<uint8_t *>(IOMallocData(newCap));
                if (!nb) {
                    for (unsigned j = 0; j < surfCount; ++j) releasePinnedSurface(pinnedHandles[j]);
                    IOFreeData(surfBlob, surfBlobCap);
                    IOFreeData(tmpRanges, XNUVID_MAX_RANGES * sizeof(XnuVidRange));
                    IOFreeData(snap, size_t(length));
                    return kIOReturnNoMemory;
                }
                if (surfBlobLen) memcpy(nb, surfBlob, surfBlobLen);
                IOFreeData(surfBlob, surfBlobCap);
                surfBlob = nb;
                surfBlobCap = newCap;
            }
            memcpy(surfBlob + surfBlobLen, &sd, sizeof sd);
            surfBlobLen += sizeof sd;
            if (sd.num_ranges) {
                memcpy(surfBlob + surfBlobLen, tmpRanges, size_t(sd.num_ranges) * sizeof(XnuVidRange));
                surfBlobLen += size_t(sd.num_ranges) * sizeof(XnuVidRange);
            }
        }
        IOFreeData(tmpRanges, XNUVID_MAX_RANGES * sizeof(XnuVidRange));
    }

    // Reserve a synchronous ACK waiter slot.
    int wIdx = -1;
    uint64_t callId = 0;
    IOLockLock(gTableLock);
    for (unsigned i = 0; i < kMaxWaiters; ++i) {
        if (!gWaiters[i].active) {
            wIdx = int(i);
            callId = gNextCallId++;
            if (!callId) callId = gNextCallId++;
            gWaiters[i] = {true, false, callId, kVtNotAvailableNow};
            break;
        }
    }
    IOLockUnlock(gTableLock);

    if (wIdx < 0) {
        for (unsigned j = 0; j < surfCount; ++j) releasePinnedSurface(pinnedHandles[j]);
        if (surfBlob) IOFreeData(surfBlob, surfBlobCap);
        IOFreeData(snap, size_t(length));
        *status = uint64_t(int64_t(kVtNotAvailableNow));
        return kIOReturnSuccess;
    }

    XnuVidGuestMsg gm = {callId, clientId, surfCount, uint32_t(length), 0};
    // Release client->lock around host I/O + ACK wait so concurrent notification/close cannot deadlock.
    IOLockUnlock(lock);
    const bool sent = chanSendParts(XNUVID_OP_GUEST_MSG, &gm, sizeof gm, surfBlob, surfBlobLen, snap, size_t(length));
    if (surfBlob) IOFreeData(surfBlob, surfBlobCap);
    IOFreeData(snap, size_t(length));

    int32_t rc = kVtNotAvailableNow;
    if (sent) {
        IOLockLock(gTableLock);
        AbsoluteTime deadline;
        clock_interval_to_deadline(5000, kMillisecondScale, &deadline);
        while (!gWaiters[wIdx].done) {
            wait_result_t wr = IOLockSleepDeadline(gTableLock, &gWaiters, deadline, THREAD_UNINT);
            if (wr == THREAD_TIMED_OUT) break;
        }
        if (gWaiters[wIdx].done) rc = gWaiters[wIdx].rc;
        gWaiters[wIdx] = {};
        IOLockUnlock(gTableLock);
    } else {
        IOLockLock(gTableLock);
        gWaiters[wIdx] = {};
        IOLockUnlock(gTableLock);
        for (unsigned j = 0; j < surfCount; ++j) releasePinnedSurface(pinnedHandles[j]);
    }
    IOLockLock(lock);

    *status = uint64_t(int64_t(rc));
    return kIOReturnSuccess;
}

IOReturn AppleVideoToolboxParavirtualizationUserClient::externalMethod(uint32_t selector,
                                                                       IOExternalMethodArguments *a,
                                                                       IOExternalMethodDispatch *,
                                                                       OSObject *, void *) {
    IOReturn result = kIOReturnUnsupported;
    IOLockLock(lock);
    switch (selector) {
    case 0:
        if (a->scalarInputCount != 1 || a->scalarOutputCount < 3) { result = kIOReturnBadArgument; break; }
        result = buffers(a->scalarInput[0], a->scalarOutput);
        if (!result) a->scalarOutputCount = 3;
        break;
    case 1:
    case 2: {
        if (a->structureInputSize != 16 || !a->structureInput) { result = kIOReturnBadArgument; break; }
        unsigned found = uuidCount;
        for (unsigned i = 0; i < uuidCount; ++i) {
            if (!memcmp(uuids[i], a->structureInput, 16)) { found = i; break; }
        }
        if (selector == 1) {
            if (found == uuidCount) {
                if (uuidCount == kMaxUuids) { result = kIOReturnNoResources; break; }
                memcpy(uuids[uuidCount++], a->structureInput, 16);
            }
        } else {
            if (found == uuidCount) { result = kIOReturnBadArgument; break; }
            memcpy(uuids[found], uuids[--uuidCount], 16);
        }
        result = kIOReturnSuccess;
        break;
    }
    case 3:
        if (a->scalarInputCount < 1 || a->scalarInputCount > 1 + XNUVID_MAX_SURFACES || a->scalarOutputCount < 1) {
            result = kIOReturnBadArgument;
            break;
        }
        result = handleMessage(a->scalarInput[0], a->scalarInput + 1, a->scalarInputCount - 1, a->scalarOutput);
        if (!result) a->scalarOutputCount = 1;
        break;
    case 4:
        result = kIOReturnSuccess;
        break;
    }
    IOLockUnlock(lock);
    return result;
}

IOReturn AppleVideoToolboxParavirtualizationUserClient::registerNotificationPort(mach_port_t port, UInt32 type,
                                                                                 io_user_reference_t) {
    if (type != 0) return kIOReturnBadArgument;
    IOLockLock(lock);
    IOReturn result = kIOReturnNotReady;
    if (!queue) {
        uint64_t out[3];
        result = buffers(kFirstSendBytes, out);
    }
    if (queue) {
        queue->setNotificationPort(port);
        result = kIOReturnSuccess;
    }
    IOLockUnlock(lock);
    return result;
}

extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
