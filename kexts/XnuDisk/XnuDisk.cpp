// SPDX-License-Identifier: APSL-2.0
// XnuDisk: the hosted macOS's internal disk, a block storage device whose blocks are a file on the Linux side.
//
// The file is a whole disk as macOS makes one: a GUID partition table and an APFS container (System and Data volumes),
// built on a macOS host with Apple's own tools (scripts/mk-macvm-disk.sh). IOStorageFamily's IOBlockStorageDriver takes
// this device, publishes its media, the GUID partition scheme finds the container partition and APFS mounts its volumes,
// as on a Mac's internal SSD. I/O goes through the host: xnu.ko disk=, LINUX64_CALL_DISK_RW and _SIZE in
// bsd/kern/linux64_host.c, done synchronously through a bounce buffer (the host reads and writes the file in Linux context).
// A write returns once it is in Linux's page cache; a flush (doSynchronize: DKIOCSYNCHRONIZE, which F_FULLFSYNC and the file
// systems' barriers come down to) has the host fsync the file, LINUX64_CALL_DISK_SYNC.
// The interconnect is Virtual Interface, but PCI-Express when /chosen has a root-snapshot-name (xnu.ko root_snapshot=,
// an A/B slot boot: docs/ab-upgrade.md): apfs.kext roots from the named snapshot, with the read-only System volume and
// firmlinks of a Mac, only for a disk on such an interconnect.
// IOBlockStorageDevice.h declares some of its virtual methods (doLockUnlockMedia, reportLockability,
// reportPollRequirements, doDiscard) only under TARGET_OS_OSX; the collection's IOStorageFamily is the macOS one, so
// without it this class's vtable is three slots short of the family's and the family's calls land on the wrong methods
// (a PAC failure at the first, reportRemovability, from IOBlockStorageDriver::handleStart).
#include <TargetConditionals.h>
#undef TARGET_OS_OSX
#define TARGET_OS_OSX 1
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOStorageProtocolCharacteristics.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#include <kern/clock.h>
#include <kern/thread.h>

struct linux64_disk_seg {
    uint64_t pa;
    uint64_t len;
};
struct linux64_disk_cqe {
    uint64_t tag;
    int64_t result;
};

extern "C" uint64_t linux64_disk_size(void);
extern "C" long linux64_disk_rw(int write, void *buffer, unsigned long length, unsigned long offset);
extern "C" long linux64_disk_sync(void);
extern "C" long linux64_disk_discard(unsigned long offset, unsigned long length);
extern "C" long linux64_disk_submit(uint64_t tag, int write, uint64_t offset, const struct linux64_disk_seg *segs, uint32_t nsegs);
extern "C" long linux64_disk_poll(struct linux64_disk_cqe *cqes, uint32_t max);
extern "C" int linux64_event_register(unsigned int event_mask, void (*handler)(void *), void *arg);

namespace {
constexpr UInt64 kBlockSize = 512;          // the partition table's LBA size as the host tools wrote it
constexpr unsigned kSlots = 8;              // concurrent sync fallback bounce slots
constexpr IOByteCount kBounce = 512 * 1024; // the largest piece one sync upcall moves
constexpr unsigned kAsyncSlots = 32;        // concurrent zero-copy async I/O slots (QD32)
constexpr unsigned kMaxSegs = 32;           // max physical scatter-gather segments per async I/O
constexpr unsigned kEventDiskMask = (1U << 10); // LINUX64_EVENT_DISK
constexpr unsigned kDiskFallbackMs = 50;
}

class XnuDisk : public IOBlockStorageDevice {
    OSDeclareDefaultStructors(XnuDisk)
    struct AsyncSlot {
        IOMemoryDescriptor *buffer;
        IOStorageCompletion completion;
        IOByteCount total;
        bool write;
        UInt64 block;
        bool inUse;
    };
    UInt64 fBlocks = 0, fBlockSize = kBlockSize;
    IOLock *fLock = nullptr;
    uint8_t *fBounce[kSlots] = {};
    uint32_t fFreeMask = 0;
    IOLock *fAsyncLock = nullptr;
    IOLock *fCqLock = nullptr;
    AsyncSlot fAsync[kAsyncSlots] = {};
    uint32_t fAsyncFreeMask = 0;
    bool fCqWakePending = false;
    bool fAsyncReady = false;
    bool fUnmapSupported = true;
    volatile bool fStopping = false;
    char fVendor[8] = "Apple", fProduct[24] = "xnulinux Disk", fRevision[8] = "1.0", fInfo[4] = "";

    static void onDiskEvent(void *self);
    static void completeThread(void *self, wait_result_t);
    void drainCompletions();

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    static void publishAfterBSD(void *self, wait_result_t);
    void free() override;
    IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
    IOReturn doFormatMedia(UInt64) override { return kIOReturnUnsupported; }
    UInt32 doGetFormatCapacities(UInt64 *capacities, UInt32 max) const override
    {
        if (capacities && max)
            capacities[0] = fBlocks * fBlockSize;
        return 1;
    }
    char *getVendorString() override { return fVendor; }
    char *getProductString() override { return fProduct; }
    char *getRevisionString() override { return fRevision; }
    char *getAdditionalDeviceInfoString() override { return fInfo; }
    IOReturn reportBlockSize(UInt64 *size) override { *size = fBlockSize; return kIOReturnSuccess; }
    IOReturn reportEjectability(bool *ejectable) override { *ejectable = false; return kIOReturnSuccess; }
    IOReturn reportMaxValidBlock(UInt64 *block) override { *block = fBlocks - 1; return kIOReturnSuccess; }
    IOReturn reportMediaState(bool *present, bool *changed) override
    {
        *present = true;
        if (changed)
            *changed = false;
        return kIOReturnSuccess;
    }
    IOReturn reportRemovability(bool *removable) override { *removable = false; return kIOReturnSuccess; }
    IOReturn reportWriteProtection(bool *protect) override { *protect = false; return kIOReturnSuccess; }
    IOReturn getWriteCacheState(bool *enabled) override { *enabled = false; return kIOReturnSuccess; }
    IOReturn setWriteCacheState(bool) override { return kIOReturnSuccess; }
    IOReturn doSynchronize(UInt64, UInt64, IOStorageSynchronizeOptions) override;
    IOReturn doDiscard(UInt64 block, UInt64 nblks) override;
    IOReturn doUnmap(IOBlockStorageDeviceExtent *extents, UInt32 extentsCount, IOStorageUnmapOptions options) override;
    IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks, IOStorageAttributes *attributes,
                              IOStorageCompletion *completion) override;
};

OSDefineMetaClassAndStructors(XnuDisk, IOBlockStorageDevice)

bool XnuDisk::start(IOService *provider)
{
    UInt64 bytes = linux64_disk_size();
    if (bytes < 2 * 4096 || !IOBlockStorageDevice::start(provider))
        return false;
    fLock = IOLockAlloc();
    fAsyncLock = IOLockAlloc();
    fCqLock = IOLockAlloc();
    if (!fLock || !fAsyncLock || !fCqLock)
        return false;
    fAsyncFreeMask = 0xffffffffU;
    for (unsigned i = 0; i < kSlots; i++) {
        fBounce[i] = (uint8_t *)IOMallocData(kBounce);
        if (!fBounce[i])
            return false;
        fFreeMask |= (1u << i);
    }
    // ... or 4096, when the GPT header (LBA 1) is at byte 4096 and not at 512
    if (linux64_disk_rw(0, fBounce[0], 8, 4096) == 8 && !memcmp(fBounce[0], "EFI PART", 8) &&
        !(linux64_disk_rw(0, fBounce[0], 8, 512) == 8 && !memcmp(fBounce[0], "EFI PART", 8)))
        fBlockSize = 4096;
    fBlocks = bytes / fBlockSize;
    // Advertise UNMAP / TRIM support so APFS issues doUnmap() to punch holes in the host image file.
    if (OSDictionary *features = OSDictionary::withCapacity(1)) {
        features->setObject(kIOStorageFeatureUnmap, kOSBooleanTrue);
        setProperty(kIOStorageFeaturesKey, features);
        features->release();
    }
    // an internal disk, as the Mac's own: APFS and the system treat the container on it as the boot disk's
    OSDictionary *protocol = OSDictionary::withCapacity(2);
    OSDictionary *device = OSDictionary::withCapacity(2);
    if (protocol && device) {
        IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
        OSData *rootSnap = chosen ? OSDynamicCast(OSData, chosen->getProperty("root-snapshot-name")) : nullptr;
        bool hasRootSnap = rootSnap && rootSnap->getLength() > 1 && ((const char *)rootSnap->getBytesNoCopy())[0] != 0;
        OSString *interconnect = OSString::withCString(
            hasRootSnap ? kIOPropertyPhysicalInterconnectTypePCIExpress : kIOPropertyPhysicalInterconnectTypeVirtual);
        OSString *internal = OSString::withCString(kIOPropertyInternalKey);
        OSString *product = OSString::withCString(fProduct);
        OSString *vendor = OSString::withCString(fVendor);
        protocol->setObject(kIOPropertyPhysicalInterconnectTypeKey, interconnect);
        protocol->setObject(kIOPropertyPhysicalInterconnectLocationKey, internal);
        device->setObject(kIOPropertyProductNameKey, product);
        device->setObject(kIOPropertyVendorNameKey, vendor);
        OSData *medium = chosen ? OSDynamicCast(OSData, chosen->getProperty("disk-medium-type")) : nullptr;
        if (medium && medium->getLength() > 1 && !((const char *)medium->getBytesNoCopy())[medium->getLength() - 1]) {
            OSString *type = OSString::withCString((const char *)medium->getBytesNoCopy());
            if (type)
                device->setObject(kIOPropertyMediumTypeKey, type);
            OSSafeReleaseNULL(type);
        }
        OSSafeReleaseNULL(chosen);
        setProperty(kIOPropertyProtocolCharacteristicsKey, protocol);
        setProperty(kIOPropertyDeviceCharacteristicsKey, device);
        OSSafeReleaseNULL(interconnect);
        OSSafeReleaseNULL(internal);
        OSSafeReleaseNULL(product);
        OSSafeReleaseNULL(vendor);
    }
    OSSafeReleaseNULL(protocol);
    OSSafeReleaseNULL(device);
    /*
     * The disk is published once the IOBSD resource is (bsd_init's IOKitBSDInit publishes it, then waits for the root
     * disk). Published earlier, it can deadlock the boot: APFS starts the first container's volumes holding its lock and
     * waits there for IOBSD on IOResources, while IOResources' own matching (re-run when IOBSD is published) probes
     * an APFS personality that needs that lock; the main container is never probed and bsd_init waits for its root
     * volume forever (often, on one CPU). A Mac's internal disk sits under its PCIe controller and
     * appears in its own time; ours hangs off IOResources and appears at once.
     */
    thread_t thread;
    if (linux64_event_register(kEventDiskMask, onDiskEvent, this) == 0) {
        retain();   // the completion thread's, released when it ends (after stop())
        if (kernel_thread_start(&XnuDisk::completeThread, this, &thread) == KERN_SUCCESS) {
            thread_deallocate(thread);
            fAsyncReady = true;
        } else {
            linux64_event_register(kEventDiskMask, nullptr, nullptr);
            release();
        }
    }
    retain();
    if (kernel_thread_start(&XnuDisk::publishAfterBSD, this, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        release();
        registerService();
    }
    IOLog("XnuDisk: %llu blocks of %llu bytes (%llu MB, %s)\n", fBlocks, fBlockSize, bytes >> 20,
          fAsyncReady ? "async zero-copy QD32" : "sync bounce");
    return true;
}

void XnuDisk::stop(IOService *provider)
{
    fStopping = true;
    if (fAsyncReady) {
        linux64_event_register(kEventDiskMask, nullptr, nullptr);
        fAsyncReady = false;
    }
    if (fCqLock) {
        IOLockLock(fCqLock);
        fCqWakePending = true;
        IOLockWakeup(fCqLock, &fCqWakePending, false);
        IOLockUnlock(fCqLock);
    }
    IOBlockStorageDevice::stop(provider);
}

void XnuDisk::onDiskEvent(void *self)
{
    XnuDisk *disk = static_cast<XnuDisk *>(self);
    IOLockLock(disk->fCqLock);
    disk->fCqWakePending = true;
    IOLockWakeup(disk->fCqLock, &disk->fCqWakePending, true);
    IOLockUnlock(disk->fCqLock);
}

void XnuDisk::drainCompletions()
{
    linux64_disk_cqe cqes[kAsyncSlots];
    for (;;) {
        long n = linux64_disk_poll(cqes, kAsyncSlots);
        if (n <= 0)
            return;
        for (long i = 0; i < n; i++) {
            uint64_t idx = cqes[i].tag;
            if (idx >= kAsyncSlots)
                continue;
            AsyncSlot slot = {};
            IOLockLock(fAsyncLock);
            if (fAsync[idx].inUse) {
                slot = fAsync[idx];
                fAsync[idx].inUse = false;
                fAsync[idx].buffer = nullptr;
                fAsyncFreeMask |= (1u << idx);
            }
            IOLockUnlock(fAsyncLock);
            if (!slot.buffer)
                continue;
            IOReturn st = (cqes[i].result == (int64_t)slot.total) ? kIOReturnSuccess : kIOReturnIOError;
            if (st != kIOReturnSuccess)
                IOLog("XnuDisk: async %s of %llu bytes at block %llu failed (%lld)\n",
                      slot.write ? "write" : "read", (UInt64)slot.total, slot.block, (long long)cqes[i].result);
            UInt64 actual = (cqes[i].result > 0) ? (UInt64)cqes[i].result : 0;
            slot.buffer->complete();
            slot.buffer->release();
            IOStorage::complete(&slot.completion, st, st == kIOReturnSuccess ? slot.total : actual);
        }
    }
}

void XnuDisk::completeThread(void *arg, wait_result_t)
{
    XnuDisk *disk = static_cast<XnuDisk *>(arg);
    for (;;) {
        disk->drainCompletions();
        if (disk->fStopping) {
            disk->release();
            thread_terminate(current_thread());
            return;
        }
        IOLockLock(disk->fCqLock);
        if (!disk->fCqWakePending && !disk->fStopping) {
            uint64_t deadline = 0;
            clock_interval_to_deadline(kDiskFallbackMs, kMillisecondScale, &deadline);
            IOLockSleepDeadline(disk->fCqLock, &disk->fCqWakePending, deadline, THREAD_UNINT);
        }
        disk->fCqWakePending = false;
        IOLockUnlock(disk->fCqLock);
    }
}

void XnuDisk::publishAfterBSD(void *arg, wait_result_t)
{
    XnuDisk *self = (XnuDisk *)arg;
    OSDictionary *match = IOService::resourceMatching("IOBSD");
    IOService *bsd = match ? IOService::waitForMatchingService(match) : nullptr;
    OSSafeReleaseNULL(match);
    OSSafeReleaseNULL(bsd);
    self->registerService();
    IOLog("XnuDisk: published after IOBSD\n");
    self->release();
    thread_terminate(current_thread());
}

void XnuDisk::free()
{
    for (unsigned i = 0; i < kSlots; i++) {
        if (fBounce[i]) {
            IOFreeData(fBounce[i], kBounce);
            fBounce[i] = nullptr;
        }
    }
    if (fCqLock)
        IOLockFree(fCqLock);
    if (fAsyncLock)
        IOLockFree(fAsyncLock);
    if (fLock)
        IOLockFree(fLock);
    IOBlockStorageDevice::free();
}

IOReturn XnuDisk::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks, IOStorageAttributes *,
                                   IOStorageCompletion *completion)
{
    if (!buffer || block + nblks > fBlocks)
        return kIOReturnBadArgument;
    bool write = buffer->getDirection() == kIODirectionOut;
    IOByteCount total = nblks * fBlockSize, done = 0;
    if (total == 0) {
        IOStorage::complete(completion, kIOReturnSuccess, 0);
        return kIOReturnSuccess;
    }
    IOReturn status = buffer->prepare();
    if (status == kIOReturnSuccess && fAsyncReady && !fStopping) {
        linux64_disk_seg segs[kMaxSegs];
        uint32_t nsegs = 0;
        IOByteCount off = 0;
        bool segOk = true;
        while (off < total) {
            IOByteCount segLen = 0;
            addr64_t pa = buffer->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone);
            if (!pa || !segLen) {
                segOk = false;
                break;
            }
            if (segLen > total - off)
                segLen = total - off;
            if (nsegs > 0 && segs[nsegs - 1].pa + segs[nsegs - 1].len == pa) {
                segs[nsegs - 1].len += segLen;
            } else if (nsegs < kMaxSegs) {
                segs[nsegs].pa = pa;
                segs[nsegs].len = segLen;
                nsegs++;
            } else {
                segOk = false;
                break;
            }
            off += segLen;
        }
        if (segOk && nsegs > 0) {
            int aslot = -1;
            IOLockLock(fAsyncLock);
            if (fAsyncFreeMask) {
                aslot = __builtin_ctz(fAsyncFreeMask);
                fAsyncFreeMask &= ~(1u << aslot);
                fAsync[aslot].buffer = buffer;
                fAsync[aslot].completion = completion ? *completion : (IOStorageCompletion){};
                fAsync[aslot].total = total;
                fAsync[aslot].write = write;
                fAsync[aslot].block = block;
                fAsync[aslot].inUse = true;
            }
            IOLockUnlock(fAsyncLock);
            if (aslot >= 0) {
                buffer->retain();
                long r = linux64_disk_submit((uint64_t)aslot, write ? 1 : 0, block * fBlockSize, segs, nsegs);
                if (r == 0)
                    return kIOReturnSuccess;
                IOLockLock(fAsyncLock);
                fAsync[aslot].inUse = false;
                fAsync[aslot].buffer = nullptr;
                fAsyncFreeMask |= (1u << aslot);
                IOLockUnlock(fAsyncLock);
                buffer->release();
                if (r == 1) {
                    buffer->complete();
                    IOStorage::complete(completion, kIOReturnSuccess, total);
                    return kIOReturnSuccess;
                }
                if (r == -95)   // -EOPNOTSUPP (e.g., EL0 host or older host kernel): disable async permanently
                    fAsyncReady = false;
            }
        }
    }
    if (status == kIOReturnSuccess) {
        IOLockLock(fLock);
        while (fFreeMask == 0)
            IOLockSleep(fLock, &fFreeMask, THREAD_UNINT);
        unsigned slot = (unsigned)__builtin_ctz(fFreeMask);
        fFreeMask &= ~(1u << slot);
        IOLockUnlock(fLock);
        uint8_t *bounce = fBounce[slot];
        while (done < total) {
            IOByteCount piece = total - done < kBounce ? total - done : kBounce;
            if (write && buffer->readBytes(done, bounce, piece) != piece) {
                status = kIOReturnIOError;
                break;
            }
            long moved = linux64_disk_rw(write, bounce, piece, block * fBlockSize + done);
            if (moved != (long)piece) {
                IOLog("XnuDisk: %s of %llu bytes at block %llu failed (%ld)\n", write ? "write" : "read", (UInt64)piece,
                      block + done / fBlockSize, moved);
                status = kIOReturnIOError;
                break;
            }
            if (!write && buffer->writeBytes(done, bounce, piece) != piece) {
                status = kIOReturnIOError;
                break;
            }
            done += piece;
        }
        IOLockLock(fLock);
        fFreeMask |= (1u << slot);
        IOLockWakeup(fLock, &fFreeMask, true);
        IOLockUnlock(fLock);
        buffer->complete();
    }
    IOStorage::complete(completion, status, status == kIOReturnSuccess ? total : done);
    return kIOReturnSuccess;
}

IOReturn XnuDisk::doDiscard(UInt64 block, UInt64 nblks)
{
    if (!fUnmapSupported)
        return kIOReturnUnsupported;
    if (block + nblks > fBlocks)
        return kIOReturnBadArgument;
    if (nblks == 0)
        return kIOReturnSuccess;
    long r = linux64_disk_discard(block * fBlockSize, nblks * fBlockSize);
    if (r == -95) { // -EOPNOTSUPP
        fUnmapSupported = false;
        return kIOReturnUnsupported;
    }
    return r == 0 ? kIOReturnSuccess : kIOReturnIOError;
}

IOReturn XnuDisk::doUnmap(IOBlockStorageDeviceExtent *extents, UInt32 extentsCount, IOStorageUnmapOptions)
{
    if (!fUnmapSupported)
        return kIOReturnUnsupported;
    if (!extents && extentsCount)
        return kIOReturnBadArgument;
    for (UInt32 i = 0; i < extentsCount; i++) {
        UInt64 start = extents[i].blockStart;
        UInt64 count = extents[i].blockCount;
        if (start + count > fBlocks)
            return kIOReturnBadArgument;
        if (count == 0)
            continue;
        long r = linux64_disk_discard(start * fBlockSize, count * fBlockSize);
        if (r == -95) { // -EOPNOTSUPP
            fUnmapSupported = false;
            return kIOReturnUnsupported;
        }
        if (r != 0)
            return kIOReturnIOError;
    }
    return kIOReturnSuccess;
}

// The whole file to stable storage, whatever range was asked (an fsync has no smaller unit). No lock: the bounce buffer is
// not used, and reads and writes may go on meanwhile.
IOReturn XnuDisk::doSynchronize(UInt64, UInt64, IOStorageSynchronizeOptions)
{
    long status = linux64_disk_sync();
    if (status == 0)
        return kIOReturnSuccess;
    IOLog("XnuDisk: the host could not flush the disk (%ld)\n", status);
    return kIOReturnIOError;
}

// Module start/stop for the collection's kext entry; the driver starts through IOKit matching.
#include <mach/kmod.h>
extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
