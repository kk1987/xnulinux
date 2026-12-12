// SPDX-License-Identifier: BSD-2-Clause-Patent
// XnuEthernet: en0 of the hosted macOS, an IOEthernetController whose frames go through the host. It follows DroidVMEthernet of
// Droid-VM/macOS-DroidVM (overlay/kext/DroidVMEthernet.cpp, BSD-2-Clause-Patent) without its virtio-net: the transport is the
// hosted kernel's (bsd/kern/linux64_host.c, LINUX64_CALL_NET_SEND/RECV to the Linux netdev xnu0, where Linux routes, NATs and answers DHCP).
//
// Why a driver and not only the kernel's own ifnet: IOTimeSyncClockManager takes the TimeSync clock identifier from a built-in
// IOEthernetInterface's MAC, once, at its start; without one it never registers, clocksyncd waits for it and WindowServer
// (QuartzCore's TimeSync clock) waits on clocksyncd. The collection gates IOTimeSyncRootService on the resource published here.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-anon-enum-enum-conversion"   // the family's headers mix anonymous enums
#define __PRIVATE_SPI__   // the shipped family uses IONetworkController's reserved slots 2-5 (outputStart ... networkInterfaceNotification)
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IONetworkMedium.h>
#include <IOKit/network/IOOutputQueue.h>   // kIOReturnOutputSuccess, kIOReturnOutputDropped
#pragma clang diagnostic pop
#include <kern/clock.h>
#include <kern/thread.h>
#include <net/ethernet.h>

// bsd/kern/linux64_host.c (the xnulinux kernel patch): frames to/from the host (single and batched) and host event wakeup.
extern "C" long linux64_net_send(const void *frame, unsigned long length);
extern "C" long linux64_net_send_batch(const void *buffer, unsigned long size);
extern "C" long linux64_net_recv(void *buffer, unsigned long size);
extern "C" long linux64_net_recv_batch(void *buffer, unsigned long size);
extern "C" int linux64_event_register(unsigned int event_mask, void (*handler)(void *), void *arg);

namespace {
constexpr unsigned maxFrameBytes = 9018;        // up to MTU 9000 + Ethernet/VLAN header (without FCS)
constexpr unsigned kTxRingBytes = 256 * 1024;   // pipelined TX ring: decouples stack from hostcall latency
constexpr unsigned kTxBatchBytes = 128 * 1024;  // max bytes packed into one LINUX64_CALL_NET_SEND_BATCH
constexpr unsigned kTxBatchMaxFrames = 64;
constexpr unsigned kRxBatchBytes = 256 * 1024;
constexpr unsigned kEventNetMask = (1U << 8);   // LINUX64_EVENT_NET
constexpr unsigned eventFallbackMs = 50;
constexpr UInt64 linkSpeed = 10000 * 1000000ULL;
}

class XnuEthernet : public IOEthernetController {
    OSDeclareDefaultStructors(XnuEthernet)

    IOEthernetInterface *fInterface = nullptr;
    IONetworkStats *fStats = nullptr;   // the interface's counts of packets and errors sent: the driver keeps them (netstat's Opkts, Oerrs)
    IOEthernetAddress fAddress = {{0x02, 0x58, 0x4e, 0x55, 0x00, 0x01}};   // locally administered, "XNU" (the kernel's en0 had it)
    IOLock *fTxLock = nullptr;
    IOLock *fRxLock = nullptr;
    uint8_t *fTxRing = nullptr;
    uint8_t *fTxBatch = nullptr;
    uint32_t fTxHead = 0, fTxTail = 0, fTxUsed = 0;
    bool fTxWakePending = false;
    bool fTxBusy = false;
    bool fTxSpaceWait = false;
    uint8_t *fRxBatch = nullptr;
    bool fWakePending = false;
    bool fEventDriven = false;
    volatile bool fEnabled = false;
    volatile bool fStopping = false;
    UInt64 fRxPackets = 0, fTxPackets = 0, fRxDrops = 0, fTxDrops = 0;

    bool pollReceive();
    static void onNetEvent(void *self);
    static void pollThread(void *self, wait_result_t);
    static void txThread(void *self, wait_result_t);

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn getHardwareAddress(IOEthernetAddress *address) override;
    IOReturn getMaxPacketSize(UInt32 *maxSize) const override;
    IOReturn setMaxPacketSize(UInt32 maxSize) override;
    IOReturn enable(IONetworkInterface *interface) override;
    IOReturn disable(IONetworkInterface *interface) override;
    // IOBSD is up (our IOResourceMatch); the family's wait for it from start() needs IOResources matched, which it is not while
    // IOResources' own matching starts us (DroidVMEthernet)
    UInt32 getFeatures() const override { return kIONetworkFeatureNoBSDWait; }
    UInt32 outputPacket(mbuf_t packet, void *param) override;
    IOReturn setPromiscuousMode(bool active) override { return kIOReturnSuccess; }
    IOReturn setMulticastMode(bool active) override { return kIOReturnSuccess; }
    IOReturn setMulticastList(IOEthernetAddress *addresses, UInt32 count) override { return kIOReturnSuccess; }
};

OSDefineMetaClassAndStructors(XnuEthernet, IOEthernetController)

bool XnuEthernet::start(IOService *provider)
{
    if (!IOEthernetController::start(provider))
        return false;
    fTxLock = IOLockAlloc();
    fRxLock = IOLockAlloc();
    fTxRing = static_cast<uint8_t *>(IOMallocData(kTxRingBytes));
    fTxBatch = static_cast<uint8_t *>(IOMallocData(kTxBatchBytes));
    fRxBatch = static_cast<uint8_t *>(IOMallocData(kRxBatchBytes));
    if (!fTxLock || !fRxLock || !fTxRing || !fTxBatch || !fRxBatch)
        return false;
    OSDictionary *media = OSDictionary::withCapacity(1);
    IONetworkMedium *medium = IONetworkMedium::medium(IOMediumType(kIOMediumEthernetAuto) | IOMediumType(kIOMediumOptionFullDuplex), linkSpeed);
    if (!media || !medium || !IONetworkMedium::addMedium(media, medium) || !publishMediumDictionary(media)) {
        OSSafeReleaseNULL(media);
        OSSafeReleaseNULL(medium);
        IOLog("XnuEthernet: cannot publish the medium\n");
        return false;
    }
    media->release();
    setSelectedMedium(medium);
    setLinkStatus(kIONetworkLinkValid | kIONetworkLinkActive, medium, linkSpeed);
    medium->release();
    if (!attachInterface(reinterpret_cast<IONetworkInterface **>(&fInterface), false)) {
        IOLog("XnuEthernet: cannot attach the interface\n");
        return false;
    }
    if (IONetworkData *data = fInterface->getNetworkData(kIONetworkStatsKey))
        fStats = static_cast<IONetworkStats *>(const_cast<void *>(data->getBuffer()));
    // IOTimeSyncClockManager takes the clock identifier from the built-in interfaces only and looks once, at its start
    fInterface->setProperty(kIOBuiltin, true);
    fInterface->registerService(kIOServiceSynchronous);
    publishResource("XnuEthernet");
    fEventDriven = (linux64_event_register(kEventNetMask, onNetEvent, this) == 0);
    thread_t thread;
    if (kernel_thread_start(pollThread, this, &thread) == KERN_SUCCESS)
        thread_deallocate(thread);
    if (kernel_thread_start(txThread, this, &thread) == KERN_SUCCESS)
        thread_deallocate(thread);
    const uint8_t *m = fAddress.bytes;
    IOLog("XnuEthernet: en0 through the host's xnu0 (%s, batch RX+TX, max MTU 9000), MAC %02x:%02x:%02x:%02x:%02x:%02x\n",
          fEventDriven ? "event-driven" : "polled", m[0], m[1], m[2], m[3], m[4], m[5]);
    return true;
}

void XnuEthernet::stop(IOService *provider)
{
    fStopping = true;
    if (fEventDriven) {
        linux64_event_register(kEventNetMask, nullptr, nullptr);
        fEventDriven = false;
    }
    if (fTxLock) {
        IOLockLock(fTxLock);
        fTxWakePending = true;
        IOLockWakeup(fTxLock, &fTxWakePending, false);
        IOLockWakeup(fTxLock, &fTxSpaceWait, false);
        IOLockUnlock(fTxLock);
    }
    if (fRxLock) {
        IOLockLock(fRxLock);
        fWakePending = true;
        IOLockWakeup(fRxLock, &fWakePending, false);
        IOLockUnlock(fRxLock);
    }
    if (fInterface) {
        detachInterface(fInterface);
        OSSafeReleaseNULL(fInterface);
    }
    IOEthernetController::stop(provider);
}

void XnuEthernet::free()
{
    if (fTxRing) {
        IOFreeData(fTxRing, kTxRingBytes);
        fTxRing = nullptr;
    }
    if (fTxBatch) {
        IOFreeData(fTxBatch, kTxBatchBytes);
        fTxBatch = nullptr;
    }
    if (fRxBatch) {
        IOFreeData(fRxBatch, kRxBatchBytes);
        fRxBatch = nullptr;
    }
    if (fRxLock) {
        IOLockFree(fRxLock);
        fRxLock = nullptr;
    }
    if (fTxLock)
        IOLockFree(fTxLock);
    fTxLock = nullptr;
    IOEthernetController::free();
}

IOReturn XnuEthernet::getHardwareAddress(IOEthernetAddress *address)
{
    *address = fAddress;
    return kIOReturnSuccess;
}

IOReturn XnuEthernet::getMaxPacketSize(UInt32 *maxSize) const
{
    *maxSize = maxFrameBytes + 4;   // include FCS per IOEthernetController convention
    return kIOReturnSuccess;
}

IOReturn XnuEthernet::setMaxPacketSize(UInt32 maxSize)
{
    return (maxSize <= maxFrameBytes + 4) ? kIOReturnSuccess : kIOReturnBadArgument;
}

IOReturn XnuEthernet::enable(IONetworkInterface *interface)
{
    fEnabled = true;
    return kIOReturnSuccess;
}

IOReturn XnuEthernet::disable(IONetworkInterface *interface)
{
    fEnabled = false;
    return kIOReturnSuccess;
}

// Pipelined TX ring: enqueues framed [u32 len, bytes...] records into fTxRing and returns immediately so the TCP stack
// keeps filling the next batch while txThread flushes the current batch in one LINUX64_CALL_NET_SEND_BATCH host call.
UInt32 XnuEthernet::outputPacket(mbuf_t packet, void *param)
{
    size_t length = mbuf_pkthdr_len(packet);
    if (!fEnabled || fStopping || length < ETHER_HDR_LEN || length > maxFrameBytes) {
        ++fTxDrops;
        freePacket(packet);
        return kIOReturnOutputSuccess;
    }
    uint32_t recBytes = static_cast<uint32_t>((4 + length + 3) & ~3UL);

    IOLockLock(fTxLock);
    for (;;) {
        if (fStopping || !fEnabled) {
            ++fTxDrops;
            if (fStats)
                ++fStats->outputErrors;
            IOLockUnlock(fTxLock);
            freePacket(packet);
            return kIOReturnOutputSuccess;
        }
        uint32_t tailRoom = kTxRingBytes - fTxHead;
        bool needWrap = (tailRoom < recBytes + 4);
        uint32_t need = needWrap ? (tailRoom + recBytes) : recBytes;
        if (kTxRingBytes - fTxUsed >= need) {
            if (needWrap) {
                uint32_t zero = 0;
                if (tailRoom >= 4)
                    memcpy(fTxRing + fTxHead, &zero, 4);
                fTxHead = 0;
                fTxUsed += tailRoom;
            }
            if (mbuf_copydata(packet, 0, length, fTxRing + fTxHead + 4) != 0) {
                ++fTxDrops;
                if (fStats)
                    ++fStats->outputErrors;
                IOLockUnlock(fTxLock);
                freePacket(packet);
                return kIOReturnOutputSuccess;
            }
            uint32_t flen = static_cast<uint32_t>(length);
            memcpy(fTxRing + fTxHead, &flen, 4);
            fTxHead += recBytes;
            if (fTxHead == kTxRingBytes)
                fTxHead = 0;
            fTxUsed += recBytes;
            if (!fTxBusy && !fTxWakePending) {
                fTxWakePending = true;
                IOLockWakeup(fTxLock, &fTxWakePending, true);
            }
            if (fStats)
                ++fStats->outputPackets;
            ++fTxPackets;
            IOLockUnlock(fTxLock);
            freePacket(packet);
            return kIOReturnOutputSuccess;
        }
        fTxSpaceWait = true;
        IOLockSleep(fTxLock, &fTxSpaceWait, THREAD_UNINT);
    }
}

void XnuEthernet::txThread(void *self, wait_result_t)
{
    XnuEthernet *ethernet = static_cast<XnuEthernet *>(self);
    for (;;) {
        IOLockLock(ethernet->fTxLock);
        while (ethernet->fTxUsed == 0 && !ethernet->fStopping) {
            ethernet->fTxBusy = false;
            ethernet->fTxWakePending = false;
            IOLockSleep(ethernet->fTxLock, &ethernet->fTxWakePending, THREAD_UNINT);
        }
        if (ethernet->fStopping) {
            IOLockUnlock(ethernet->fTxLock);
            thread_terminate(current_thread());
            return;
        }
        ethernet->fTxBusy = true;
        uint32_t batchOff = 0;
        unsigned count = 0;
        while (ethernet->fTxUsed > 0 && count < kTxBatchMaxFrames) {
            uint32_t rem = kTxRingBytes - ethernet->fTxTail;
            if (rem < 4) {
                ethernet->fTxTail = 0;
                ethernet->fTxUsed -= rem;
                continue;
            }
            uint32_t flen = 0;
            memcpy(&flen, ethernet->fTxRing + ethernet->fTxTail, 4);
            if (flen == 0) {
                /* wrap sentinel written by producer */
                ethernet->fTxTail = 0;
                ethernet->fTxUsed -= rem;
                continue;
            }
            uint32_t recBytes = (4 + flen + 3u) & ~3u;
            if (batchOff + recBytes > kTxBatchBytes)
                break;
            memcpy(ethernet->fTxBatch + batchOff, ethernet->fTxRing + ethernet->fTxTail, recBytes);
            batchOff += recBytes;
            ethernet->fTxTail += recBytes;
            if (ethernet->fTxTail == kTxRingBytes)
                ethernet->fTxTail = 0;
            ethernet->fTxUsed -= recBytes;
            count++;
        }
        if (ethernet->fTxSpaceWait) {
            ethernet->fTxSpaceWait = false;
            IOLockWakeup(ethernet->fTxLock, &ethernet->fTxSpaceWait, false);
        }
        IOLockUnlock(ethernet->fTxLock);

        if (batchOff > 0) {
            long r = linux64_net_send_batch(ethernet->fTxBatch, batchOff);
            if (r < 0) {
                /* Fallback for hosts without LINUX64_CALL_NET_SEND_BATCH */
                uint32_t off = 0;
                while (off + 4 <= batchOff) {
                    uint32_t flen = 0;
                    memcpy(&flen, ethernet->fTxBatch + off, 4);
                    off += 4;
                    if (flen < ETHER_HDR_LEN || off + flen > batchOff)
                        break;
                    linux64_net_send(ethernet->fTxBatch + off, flen);
                    off = (off + flen + 3u) & ~3u;
                }
            }
        }
    }
}

void XnuEthernet::onNetEvent(void *self)
{
    XnuEthernet *ethernet = static_cast<XnuEthernet *>(self);
    IOLockLock(ethernet->fRxLock);
    ethernet->fWakePending = true;
    IOLockWakeup(ethernet->fRxLock, &ethernet->fWakePending, true);
    IOLockUnlock(ethernet->fRxLock);
}

// Drains queued frames from the host in batches (up to 64 per host call) and flushes the interface input queue once per batch.
// Returns true if more frames may still be queued (hit round cap), so pollThread continues immediately without sleeping 50 ms.
bool XnuEthernet::pollReceive()
{
    for (unsigned round = 0; round < 64; round++) {
        long bytes = linux64_net_recv_batch(fRxBatch, kRxBatchBytes);
        if (bytes <= 0)
            return false;
        unsigned long off = 0;
        unsigned queued = 0;
        while (off + 4 <= static_cast<unsigned long>(bytes)) {
            uint32_t length = 0;
            memcpy(&length, fRxBatch + off, 4);
            off += 4;
            if (length < ETHER_HDR_LEN || off + length > static_cast<unsigned long>(bytes))
                break;
            mbuf_t packet = nullptr;
            int copied = -1;
            if (fEnabled && fInterface && length <= maxFrameBytes && (packet = allocatePacket(length)) &&
                (copied = mbuf_copyback(packet, 0, length, fRxBatch + off, MBUF_DONTWAIT)) == 0) {
                fInterface->inputPacket(packet, length, IONetworkInterface::kInputOptionQueuePacket);
                ++fRxPackets;
                ++queued;
            } else {
                if (packet)
                    freePacket(packet);
                if (++fRxDrops <= 3 && fEnabled)
                    IOLog("XnuEthernet: frame of %u bytes dropped (packet %p, copyback %d)\n", length, packet, copied);
            }
            off = (off + length + 3UL) & ~3UL;
        }
        if (queued && fInterface)
            fInterface->flushInputQueue();
    }
    return true;
}

void XnuEthernet::pollThread(void *self, wait_result_t)
{
    XnuEthernet *ethernet = static_cast<XnuEthernet *>(self);
    for (;;) {
        if (ethernet->fStopping) {
            thread_terminate(current_thread());
            return;
        }
        bool more = ethernet->pollReceive();
        if (more)
            continue;
        if (ethernet->fEventDriven) {
            IOLockLock(ethernet->fRxLock);
            if (!ethernet->fWakePending && !ethernet->fStopping) {
                uint64_t deadline = 0;
                clock_interval_to_deadline(eventFallbackMs, kMillisecondScale, &deadline);
                IOLockSleepDeadline(ethernet->fRxLock, &ethernet->fWakePending, deadline, THREAD_UNINT);
            }
            ethernet->fWakePending = false;
            IOLockUnlock(ethernet->fRxLock);
        } else {
            IOSleep(1);
        }
    }
}

// Module start/stop for the collection's kext entry; the driver starts through IOKit matching.
#include <mach/kmod.h>
extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
