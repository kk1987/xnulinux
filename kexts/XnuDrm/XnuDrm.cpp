// SPDX-License-Identifier: APSL-2.0
// XnuDrm: the hosted macOS's door to the Linux host's GPU (the DRM bridge, gpu/xnu-drm). A process opens a user client
// (libxnudrm, inside Mesa's Venus driver); each of its requests is one host call (linux64_hostcall: LINUX64_CALL_HOSTCALL, xnu.ko,
// fki) answered by xnudrmd, the Linux service that owns the DRM render node. Buffer mappings come back as the physical
// pages Linux mapped, which this kext maps into the calling task: the process and the GPU share the memory, no copies.
//
// Processes open the user client on the Metal accelerator service (kexts/XnuCpuMetal names it as its IOUserClientClass):
// the sandbox profiles of processes that draw allow user clients of an IOAccelerator (system.sb's system-graphics) and
// refuse others ("IOUC ... failed MACF"). The class is named AGXDeviceUserClient, Apple GPUs' device user client, which
// the profiles that list classes by name admit too; no AGX kext is in the hosted collection, so the name is free. The
// XnuDrm service itself only says the bridge is there.
//
// Methods (IOConnectCallScalarMethod):
//   0 call(in_ptr, in_len, out_ptr, out_max) -> reply_len   a message for xnudrmd (xnudrm_proto.h), client id filled in
//   1 map(gem_handle, size) -> (user address, map id)        XNUDRM_MAP, then the pages mapped into the task (16 KB VM
//                                                            pages: by the kernel's alias pages for Linux's 4 KB frames)
//   2 unmap(map id)
//   3 setCaps(blob)
//   4 guestBlob(user address, size) -> (GEM handle, resource id)   the task's pages, wired (XNUDRM_GUEST_BLOB)
//   5 surfaceMap(surface id) -> (user address, size, first plane's offset)   the pages of a surface IOSurface gives the
//                                                            process no address for (a protected one)
//   6 surfaceUnmap(user address)
// A task can map a mapping's pages again in the VM (the Metal plug-in does, for newBufferWithBytesNoCopy): Linux gets the
// pages back (XNUDRM_UNMAP) when the last such mapping is gone, which may be after the unmap and after the client's close.
// A guest blob's pages stay wired after its GEM_CLOSE, or its client's close, until the host holds none of them.
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <mach/kmod.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <sys/errno.h>
#include <libkern/copyio.h>
#include <sys/kauth.h>
#include "../../gpu/xnu-drm/xnudrm_proto.h"

extern "C" long linux64_hostcall(const void *req, unsigned long len, void *reply, unsigned long max);
// Alias pages: `groups` VM pages in a row, each standing for PAGE_SIZE / 4096 of `frames` in order; their physical address
// (0: none), and their end
extern "C" uint64_t linux64_alias_map(const uint64_t *frames, uint64_t groups);
extern "C" void linux64_alias_unmap(uint64_t alias, uint64_t groups);
// handler(context) runs once no mapping of the descriptor's pages exists or can be made (xnu-patches/0050)
extern "C" kern_return_t iokit_physical_descriptor_close_notify(IOMemoryDescriptor *md, void (*handler)(void *), void *context);

static constexpr unsigned kFastSlots = 8;
static constexpr size_t kFastBufBytes = 64 * 1024;
static IOLock *gCallLock;	// protects the 8 MiB large bounce slot (and XnuMetalCaps one-time init)
static uint8_t *gIn, *gOut;	// XNUDRM_MAX_MSG + header each (large slot)
static IOLock *gFastLock;	// protects the 8-slot 64 KiB concurrent fast call pool
static uint8_t *gFastIn[kFastSlots], *gFastOut[kFastSlots];
static uint32_t gFastFreeMask;

static int callAcquire(size_t needIn, size_t needOut, uint8_t **inBuf, uint8_t **outBuf, size_t *outCap)
{
	if (needIn <= kFastBufBytes && needOut <= kFastBufBytes) {
		IOLockLock(gFastLock);
		while (gFastFreeMask == 0)
			IOLockSleep(gFastLock, &gFastFreeMask, THREAD_UNINT);
		int slot = __builtin_ctz(gFastFreeMask);
		gFastFreeMask &= ~(1u << slot);
		IOLockUnlock(gFastLock);
		*inBuf = gFastIn[slot];
		*outBuf = gFastOut[slot];
		*outCap = kFastBufBytes;
		return slot;
	}
	IOLockLock(gCallLock);
	*inBuf = gIn;
	*outBuf = gOut;
	*outCap = sizeof(xnudrm_hdr) + XNUDRM_MAX_MSG;
	return -1;
}

static void callRelease(int slot)
{
	if (slot >= 0) {
		IOLockLock(gFastLock);
		gFastFreeMask |= (1u << slot);
		IOLockWakeup(gFastLock, &gFastFreeMask, true);
		IOLockUnlock(gFastLock);
	} else {
		IOLockUnlock(gCallLock);
	}
}

// A message to xnudrmd and its reply. Returns the reply's length or -errno.
static long hostcallBuf(const uint8_t *inBuf, unsigned long len, uint8_t *outBuf, unsigned long outCap)
{
	long r = linux64_hostcall(inBuf, len, outBuf, outCap);
	if (r >= 0 && ((size_t)r < sizeof(xnudrm_hdr) || ((const xnudrm_hdr *)outBuf)->magic != XNUDRM_MAGIC)) r = -EPROTO;
	return r;
}

static long hostcall(unsigned long len)
{
	return hostcallBuf(gIn, len, gOut, sizeof(xnudrm_hdr) + XNUDRM_MAX_MSG);
}

// The physical ranges of md's `size` bytes into rg (at most `max`), their count in *nr.
static IOReturn blobRanges(IOMemoryDescriptor *md, uint64_t size, xnudrm_range *rg, uint64_t max, uint64_t *nr)
{
	uint64_t off = 0;
	*nr = 0;
	while (off < size) {
		IOByteCount len = 0;
		addr64_t pa = md->getPhysicalSegment(off, &len, kIOMemoryMapperNone);
		if (!pa || !len || ((pa | len) & 0xfff)) return kIOReturnVMError;
		if (len > size - off) len = size - off;
		if (*nr && rg[*nr - 1].pa + rg[*nr - 1].len == pa) rg[*nr - 1].len += len;
		else if (*nr == max) return kIOReturnNoSpace;
		else rg[(*nr)++] = (xnudrm_range){ pa, len };
		off += len;
	}
	return kIOReturnSuccess;
}

// The wiring of one set of pages, shared by the guest blobs over them. After the last blob is gone it stays until the
// host says it holds none of the pages (XNUDRM_GUEST_BLOB_HELD, asked then and every 100 ms): a driver's import can
// outlive the resource.
struct Wiring { IOMemoryDescriptor *md; xnudrm_range *rg; uint64_t nr; unsigned blobs; Wiring *next; };
static IOLock *gWiringLock;	// taken inside gCallLock, never around it
static Wiring *gWirings;

// A use of the wiring of md's pages (the nr ranges at rg): the one there is, or a new one. md is prepared, and the
// caller's reference goes with it.
static Wiring *wiringUse(IOMemoryDescriptor *md, const xnudrm_range *rg, uint64_t nr)
{
	Wiring *n = (Wiring *)IOMallocData(sizeof(Wiring));
	xnudrm_range *copy = (xnudrm_range *)IOMallocData(nr * sizeof(*rg));
	Wiring *w = nullptr;
	IOLockLock(gWiringLock);
	for (w = gWirings; w; w = w->next) if (w->nr == nr && !memcmp(w->rg, rg, nr * sizeof(*rg))) break;
	if (w) {
		w->blobs++;
	} else if (n && copy) {
		memcpy(copy, rg, nr * sizeof(*rg));
		*n = (Wiring){ md, copy, nr, 1, gWirings };
		gWirings = w = n;
		n = nullptr; copy = nullptr; md = nullptr;
	}
	IOLockUnlock(gWiringLock);
	if (n) IOFreeData(n, sizeof(Wiring));
	if (copy) IOFreeData(copy, nr * sizeof(*rg));
	if (md) { md->complete(); md->release(); }	// the pages are wired by the one found, or nothing took them
	return w;
}

static void wiringDrop(Wiring *w)
{
	IOLockLock(gWiringLock);
	if (!--w->blobs) IOLockWakeup(gWiringLock, &gWirings, true);
	IOLockUnlock(gWiringLock);
}

static bool hostHolds(const Wiring *w)
{
	size_t payLen = w->nr * sizeof(xnudrm_range);
	size_t reqLen = sizeof(xnudrm_hdr) + payLen;
	uint8_t *inBuf, *outBuf;
	size_t outCap;
	int slot = callAcquire(reqLen, sizeof(xnudrm_hdr), &inBuf, &outBuf, &outCap);
	xnudrm_hdr *h = (xnudrm_hdr *)inBuf;
	*h = (xnudrm_hdr){ .magic = XNUDRM_MAGIC, .op = XNUDRM_GUEST_BLOB_HELD, .payload_len = (uint32_t)payLen };
	memcpy(inBuf + sizeof(*h), w->rg, payLen);
	long n = hostcallBuf(inBuf, reqLen, outBuf, outCap);
	const xnudrm_hdr *r = (const xnudrm_hdr *)outBuf;
	bool held = n < 0 || r->status || r->arg0;	// no answer: held
	callRelease(slot);
	return held;
}

static bool wiringUnused()
{
	for (Wiring *w = gWirings; w; w = w->next) if (!w->blobs) return true;
	return false;
}

// Only this thread takes a wiring off the list, so one it looks at stays while the lock is dropped.
static void wiringThread(void *, wait_result_t)
{
	IOLockLock(gWiringLock);
	for (;;) {
		while (!wiringUnused()) IOLockSleep(gWiringLock, &gWirings, THREAD_UNINT);
		for (Wiring *w = gWirings, *next; w; w = next) {
			bool held = true;
			if (!w->blobs) {
				IOLockUnlock(gWiringLock);
				held = hostHolds(w);
				IOLockLock(gWiringLock);
			}
			next = w->next;
			if (held || w->blobs) continue;
			for (Wiring **pp = &gWirings; *pp; pp = &(*pp)->next) if (*pp == w) { *pp = next; break; }
			IOLockUnlock(gWiringLock);
			w->md->complete();
			w->md->release();
			IOFreeData(w->rg, w->nr * sizeof(xnudrm_range));
			IOFreeData(w, sizeof(Wiring));
			IOLockLock(gWiringLock);
		}
		if (wiringUnused()) {
			IOLockUnlock(gWiringLock);
			IOSleep(100);
			IOLockLock(gWiringLock);
		}
	}
}

// A message without payload for a client; the reply's header into *reply.
static long sendFor(uint32_t client, uint32_t op, uint64_t a0, uint64_t a1, xnudrm_hdr *reply)
{
	uint8_t *inBuf, *outBuf;
	size_t outCap;
	int slot = callAcquire(sizeof(xnudrm_hdr), sizeof(xnudrm_hdr), &inBuf, &outBuf, &outCap);
	xnudrm_hdr *h = (xnudrm_hdr *)inBuf;
	*h = (xnudrm_hdr){ .magic = XNUDRM_MAGIC, .op = op, .client = client, .arg0 = a0, .arg1 = a1 };
	long n = hostcallBuf(inBuf, sizeof(*h), outBuf, outCap);
	if (n >= 0) *reply = *(xnudrm_hdr *)outBuf;
	callRelease(slot);
	return n;
}

// Linux's pages behind a mapping. Two hold them: the client's slot, and the VM, which says when nothing maps them any more
// (pagesUnmapped). The last to let go gives them back. The VM's word can come with locks held that a host call must not wait
// under, so then a thread call does it.
struct Pages { uint32_t client; int refs; uint64_t id, alias, groups; Pages *next; };
static IOSimpleLock *gGoneLock;
static Pages *gGone;
static thread_call_t gGoneCall;

static void pagesReturn(Pages *p)
{
	if (p->alias) linux64_alias_unmap(p->alias, p->groups);
	xnudrm_hdr r;
	long n = sendFor(p->client, XNUDRM_UNMAP, p->id, 0, &r);
	if (n < 0 || r.status) IOLog("XnuDrm: unmap %llu of client %u failed (%ld, %d)\n", p->id, p->client, n, n < 0 ? 0 : r.status);
	IOFreeType(p, Pages);
}

static bool pagesRelease(Pages *p) { return __atomic_sub_fetch(&p->refs, 1, __ATOMIC_ACQ_REL) == 0; }

static void pagesUnmapped(void *context)
{
	Pages *p = (Pages *)context;
	if (!pagesRelease(p)) return;
	IOInterruptState s = IOSimpleLockLockDisableInterrupt(gGoneLock);
	p->next = gGone;
	gGone = p;
	IOSimpleLockUnlockEnableInterrupt(gGoneLock, s);
	thread_call_enter(gGoneCall);
}

static void pagesGone(thread_call_param_t, thread_call_param_t)
{
	IOInterruptState s = IOSimpleLockLockDisableInterrupt(gGoneLock);
	Pages *p = gGone, *next;
	gGone = nullptr;
	IOSimpleLockUnlockEnableInterrupt(gGoneLock, s);
	for (; p; p = next) { next = p->next; pagesReturn(p); }
}

class XnuDrm : public IOService {
	OSDeclareDefaultStructors(XnuDrm)
public:
	bool start(IOService *provider) override;
};

class AGXDeviceUserClient : public IOUserClient {
	OSDeclareDefaultStructors(AGXDeviceUserClient)
	task_t fTask = nullptr;
	uint32_t fClient = 0;		// xnudrmd's client id (0: not open)
	struct Slot { uint64_t id; IOMemoryMap *map; IOMemoryDescriptor *md; Pages *pages; };
	IOLock *fLock = nullptr;	// fSlots, fBlobs, fClosed
	bool fClosed = false;		// clientClose has dropped the slots: no new ones
	Slot *fSlots = nullptr;
	unsigned fNSlots = 0;
	long simple(uint32_t op, uint64_t a0, uint64_t a1, xnudrm_hdr *reply);
	IOReturn doCall(IOExternalMethodArguments *a);
	IOReturn doMap(IOExternalMethodArguments *a);
	IOReturn doUnmap(IOExternalMethodArguments *a);
	IOReturn doSetCaps(IOExternalMethodArguments *a);
	struct Blob { uint64_t handle; Wiring *w; };
	Blob *fBlobs = nullptr;
	unsigned fNBlobs = 0;
	IOReturn doGuestBlob(IOExternalMethodArguments *a);
	Wiring *takeBlob(uint64_t handle);
	IOMemoryMap **fSurfaces = nullptr;
	unsigned fNSurfaces = 0;
	IOReturn doSurfaceMap(IOExternalMethodArguments *a);
	IOReturn doSurfaceUnmap(IOExternalMethodArguments *a);
public:
	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) override;
	IOReturn clientClose() override;
	void free() override;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments, IOExternalMethodDispatch *dispatch,
	    OSObject *target, void *reference) override;
};

OSDefineMetaClassAndStructors(XnuDrm, IOService)
OSDefineMetaClassAndStructors(AGXDeviceUserClient, IOUserClient)

static bool bridgeInit()
{
	if (gCallLock) return true;
	gIn = (uint8_t *)IOMallocData(sizeof(xnudrm_hdr) + XNUDRM_MAX_MSG);
	gOut = (uint8_t *)IOMallocData(sizeof(xnudrm_hdr) + XNUDRM_MAX_MSG);
	gFastLock = IOLockAlloc();
	gWiringLock = IOLockAlloc();
	gGoneLock = IOSimpleLockAlloc();
	gGoneCall = thread_call_allocate_with_options(pagesGone, nullptr, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
	if (!gIn || !gOut || !gFastLock || !gWiringLock || !gGoneLock || !gGoneCall) return false;
	gFastFreeMask = 0;
	for (unsigned i = 0; i < kFastSlots; i++) {
		gFastIn[i] = (uint8_t *)IOMallocData(kFastBufBytes);
		gFastOut[i] = (uint8_t *)IOMallocData(kFastBufBytes);
		if (!gFastIn[i] || !gFastOut[i]) return false;
		gFastFreeMask |= (1u << i);
	}
	thread_t thread;
	if (kernel_thread_start(wiringThread, nullptr, &thread) != KERN_SUCCESS) return false;
	thread_deallocate(thread);
	gCallLock = IOLockAlloc();
	return gCallLock != nullptr;
}

bool XnuDrm::start(IOService *provider)
{
	if (!IOService::start(provider)) return false;
	if (!bridgeInit()) return false;
	setProperty("IOUserClientClass", "AGXDeviceUserClient");
	registerService();
	IOLog("XnuDrm: GPU bridge ready\n");
	return true;
}

bool AGXDeviceUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	// only libxnudrm's opens (type 'XNDR'): Metal or anything else opening the accelerator gets no bridge client
	if (type != XNUDRM_CONNECT_TYPE) return false;
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) return false;
	if (!bridgeInit()) return false;	// opened on the accelerator before XnuDrm started
	if (!(fLock = IOLockAlloc())) return false;
	fTask = owningTask;
	xnudrm_hdr r;
	long n = simple(XNUDRM_OPEN, XNUDRM_VERSION, 0, &r);
	if (n < 0 || r.status) {
		IOLog("XnuDrm: xnudrmd did not open a client (%ld, %d)\n", n, n < 0 ? 0 : r.status);
		return false;
	}
	fClient = r.client;
	return true;
}

// A message without payload; the reply's header into *reply.
long AGXDeviceUserClient::simple(uint32_t op, uint64_t a0, uint64_t a1, xnudrm_hdr *reply)
{
	return sendFor(fClient, op, a0, a1, reply);
}

IOReturn AGXDeviceUserClient::doCall(IOExternalMethodArguments *a)
{
	user_addr_t in = a->scalarInput[0], out = a->scalarInput[2];
	uint64_t inlen = a->scalarInput[1], outmax = a->scalarInput[3];
	if (inlen < sizeof(xnudrm_hdr) || inlen > sizeof(xnudrm_hdr) + XNUDRM_MAX_MSG) return kIOReturnBadArgument;
	uint8_t *inBuf, *outBuf;
	size_t outCap;
	/*
	 * libxnudrm passes outmax = XNUDRM_MAX_MSG + hdr, so the fast slot is chosen by inlen: the ops let through here
	 * answer with no more than they were sent (xnudrmd's XNUDRM_IOCTL reply is the request's payload, the fence ops'
	 * a header). An op that answered with more would fail with -EMSGSIZE, after xnudrmd had run it.
	 */
	size_t maxOut = outmax < (sizeof(xnudrm_hdr) + XNUDRM_MAX_MSG) ? (size_t)outmax : (sizeof(xnudrm_hdr) + XNUDRM_MAX_MSG);
	size_t wantOut = (inlen <= kFastBufBytes) ? (maxOut < kFastBufBytes ? maxOut : kFastBufBytes) : maxOut;
	int slot = callAcquire((size_t)inlen, wantOut, &inBuf, &outBuf, &outCap);
	if (outCap > maxOut) outCap = maxOut;
	IOReturn ret = kIOReturnSuccess;
	xnudrm_hdr *h = (xnudrm_hdr *)inBuf;
	long n = -1;
	uint64_t closed = 0;
	if (copyin(in, inBuf, inlen)) { ret = kIOReturnVMError; goto out; }
	h->magic = XNUDRM_MAGIC;
	h->client = fClient;
	h->payload_len = (uint32_t)(inlen - sizeof(*h));
	if (h->op != XNUDRM_IOCTL && h->op != XNUDRM_FENCE_WAIT && h->op != XNUDRM_FENCE_CLOSE) { ret = kIOReturnUnsupported; goto out; }
	n = hostcallBuf(inBuf, inlen, outBuf, outCap);
	if (n < 0) { IOLog("XnuDrm: host call failed (%ld)\n", n); ret = kIOReturnNotResponding; goto out; }
	if (h->op == XNUDRM_IOCTL && (h->arg0 & 0xff) == 0x09 && h->payload_len >= 4 && !((xnudrm_hdr *)outBuf)->status)
		closed = *(uint32_t *)(inBuf + sizeof(*h));	// DRM_IOCTL_GEM_CLOSE's handle
	if ((uint64_t)n > outmax) { ret = kIOReturnNoSpace; goto out; }
	if (copyout(outBuf, out, n)) { ret = kIOReturnVMError; goto out; }
	a->scalarOutput[0] = n;
out:
	callRelease(slot);
	if (closed) {
		Wiring *w = takeBlob(closed);
		if (w) wiringDrop(w);
	}
	return ret;
}

// The client's guest blob of this GEM handle, out of its table.
Wiring *AGXDeviceUserClient::takeBlob(uint64_t handle)
{
	Wiring *w = nullptr;
	IOLockLock(fLock);
	for (unsigned i = 0; i < fNBlobs && !w; i++) {
		if (fBlobs[i].w && fBlobs[i].handle == handle) {
			w = fBlobs[i].w;
			fBlobs[i] = (Blob){};
		}
	}
	IOLockUnlock(fLock);
	return w;
}

// The mapping of a slot, and its hold on the pages behind it.
static void slotDrop(IOMemoryMap *map, IOMemoryDescriptor *md, Pages *pages)
{
	if (map) map->release();
	if (md) md->release();	// with it, pagesUnmapped runs here if the task has not mapped the pages again
	if (pagesRelease(pages)) pagesReturn(pages);
}

IOReturn AGXDeviceUserClient::doMap(IOExternalMethodArguments *a)
{
	uint64_t handle = a->scalarInput[0], size = a->scalarInput[1];
	bool blob = false;
	IOLockLock(fLock);
	for (unsigned i = 0; i < fNBlobs && !blob; i++) blob = fBlobs[i].w && fBlobs[i].handle == handle;
	IOLockUnlock(fLock);
	if (blob) return kIOReturnNotPermitted;	// the task has these pages already; a second mapping would outlive their wiring
	IOLockLock(gCallLock);
	xnudrm_hdr *h = (xnudrm_hdr *)gIn;
	*h = (xnudrm_hdr){ .magic = XNUDRM_MAGIC, .op = XNUDRM_MAP, .client = fClient, .arg0 = handle, .arg1 = size };
	long n = hostcall(sizeof(*h));
	xnudrm_hdr *r = (xnudrm_hdr *)gOut;
	if (n < (long)sizeof(xnudrm_hdr) || r->status) {
		int rstatus = (n >= (long)sizeof(xnudrm_hdr)) ? r->status : 0;
		IOLockUnlock(gCallLock);
		IOLog("XnuDrm: map of handle %llu failed (%ld, %d)\n", handle, n, rstatus);
		return kIOReturnNoMemory;
	}
	uint64_t id = r->arg0;
	size_t avail = (size_t)n - sizeof(xnudrm_hdr);
	uint32_t nr = r->payload_len / sizeof(xnudrm_range);
	const xnudrm_range *rg = (const xnudrm_range *)(gOut + sizeof(xnudrm_hdr));
	IOReturn ret = kIOReturnSuccess;
	uint64_t bytes = 0, alias = 0, groups = 0;
	IOAddressRange *ranges = nullptr;
	uint64_t *frames = nullptr;
	IOMemoryDescriptor *md = nullptr;
	IOMemoryMap *map = nullptr;
	Pages *pages = IOMallocType(Pages);	// waits, never fails
	*pages = (Pages){ .client = fClient, .refs = 1, .id = id };
	if (r->payload_len != avail || r->payload_len == 0 || (r->payload_len % sizeof(xnudrm_range)) != 0) ret = kIOReturnBadArgument;
	for (uint32_t i = 0; ret == kIOReturnSuccess && i < nr; i++) {
		if (!rg[i].len || ((rg[i].pa | rg[i].len) & 0xfff) || rg[i].len > (1ull << 36) - bytes) ret = kIOReturnBadArgument;
		else bytes += rg[i].len;
	}
	// Linux's frames are 4 KB and lie wherever Linux has them. A task whose VM pages are larger takes several for a page,
	// and the kernel names a physical page by one number: the kernel's alias pages stand for each page's frames
	// (linux64_alias_map), and the mapping is of those
	if (ret == kIOReturnSuccess && PAGE_SIZE > 4096) {
		if (bytes % PAGE_SIZE) {
			IOLog("XnuDrm: handle %llu: %llu bytes are not whole VM pages\n", handle, bytes);
			ret = kIOReturnBadArgument;
		} else if (!(frames = (uint64_t *)IOMallocData(bytes / 4096 * sizeof(uint64_t)))) {
			ret = kIOReturnNoMemory;
		} else {
			uint64_t f = 0;
			for (uint32_t i = 0; i < nr; i++) for (uint64_t o = 0; o < rg[i].len; o += 4096) frames[f++] = rg[i].pa + o;
		}
	} else if (ret == kIOReturnSuccess) {
		if (!(ranges = (IOAddressRange *)IOMallocData(nr * sizeof(IOAddressRange)))) ret = kIOReturnNoMemory;
		else for (uint32_t i = 0; i < nr; i++) ranges[i] = (IOAddressRange){ rg[i].pa, rg[i].len };
	}
	IOLockUnlock(gCallLock);

	// Linux's pages, outside of XNU's own memory: normal cacheable memory, as Linux maps them (the host keeps blob memory
	// coherent with the GPU)
	IOOptionBits opts = kIODirectionInOut;
	opts |= kIOMemoryTypePhysical64;
	opts |= kIOMemoryMapperNone;
	if (frames) {
		groups = bytes / PAGE_SIZE;
		alias = linux64_alias_map(frames, groups);
		IOFreeData(frames, bytes / 4096 * sizeof(uint64_t));
		if (alias) {
			IOAddressRange all = { alias, bytes };
			md = IOMemoryDescriptor::withAddressRanges(&all, 1, opts, nullptr);
		} else {
			IOLog("XnuDrm: handle %llu: no alias pages for %llu bytes\n", handle, bytes);
		}
	} else if (ranges) {
		md = IOMemoryDescriptor::withAddressRanges(ranges, nr, opts, nullptr);
		IOFreeData(ranges, nr * sizeof(IOAddressRange));
	}
	pages->alias = alias;
	pages->groups = groups;
	if (md) {
		pages->refs = 2;
		if (iokit_physical_descriptor_close_notify(md, pagesUnmapped, pages) != KERN_SUCCESS) {
			pages->refs = 1;	// never mapped, then
			ret = kIOReturnInternalError;
		}
	}
	if (ret == kIOReturnSuccess && md) map = md->createMappingInTask(fTask, 0, kIOMapAnywhere | kIOMapCopybackCache);
	if (ret == kIOReturnSuccess && !map) ret = kIOReturnNoMemory;
	unsigned i = 0;
	if (ret == kIOReturnSuccess) {
		IOLockLock(fLock);
		for (i = 0; i < fNSlots && fSlots[i].map; i++) ;
		if (fClosed) {
			ret = kIOReturnNotOpen;
		} else if (i == fNSlots) {
			unsigned nn = fNSlots ? fNSlots * 2 : 64;
			Slot *s = (Slot *)IOMallocZeroData(nn * sizeof(Slot));
			if (s) {
				if (fSlots) { memcpy(s, fSlots, fNSlots * sizeof(Slot)); IOFreeData(fSlots, fNSlots * sizeof(Slot)); }
				fSlots = s; fNSlots = nn;
			} else {
				ret = kIOReturnNoMemory;
			}
		}
		if (ret == kIOReturnSuccess) fSlots[i] = (Slot){ id, map, md, pages };
		IOLockUnlock(fLock);
	}
	if (ret != kIOReturnSuccess) {
		slotDrop(map, md, pages);
		return ret;
	}
	a->scalarOutput[0] = map->getAddress();
	a->scalarOutput[1] = id;
	return kIOReturnSuccess;
}

IOReturn AGXDeviceUserClient::doUnmap(IOExternalMethodArguments *a)
{
	uint64_t id = a->scalarInput[0];
	Slot found = {};
	IOLockLock(fLock);
	for (unsigned i = 0; i < fNSlots && !found.map; i++) {
		if (fSlots[i].map && fSlots[i].id == id) {
			found = fSlots[i];
			fSlots[i] = (Slot){};
		}
	}
	IOLockUnlock(fLock);
	if (!found.map) return kIOReturnBadArgument;
	slotDrop(found.map, found.md, found.pages);
	return kIOReturnSuccess;
}

IOReturn AGXDeviceUserClient::doGuestBlob(IOExternalMethodArguments *a)
{
	uint64_t va = a->scalarInput[0], size = a->scalarInput[1];
	const uint64_t maxr = XNUDRM_MAX_MSG / sizeof(xnudrm_range);
	if (!size || ((va | size) & 0xfff) || size > (1ull << 30)) return kIOReturnBadArgument;
	IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(va, size, kIODirectionInOut, fTask);
	if (!md) return kIOReturnNoMemory;
	if (md->prepare() != kIOReturnSuccess) { md->release(); return kIOReturnVMError; }
	IOLockLock(gCallLock);
	xnudrm_hdr *h = (xnudrm_hdr *)gIn;
	xnudrm_range *rg = (xnudrm_range *)(gIn + sizeof(*h));
	uint64_t nr = 0;
	IOReturn ret = blobRanges(md, size, rg, maxr, &nr);
	if (ret != kIOReturnSuccess) {
		IOLockUnlock(gCallLock);
		md->complete();
		md->release();
		return ret;
	}
	Wiring *w = wiringUse(md, rg, nr);
	// its slot, taken before the host knows the pages (handle 0: no GEM handle yet)
	unsigned slot = 0;
	IOLockLock(fLock);
	if (w) for (; slot < fNBlobs && fBlobs[slot].w; slot++) ;
	if (w && slot == fNBlobs) {
		unsigned nn = fNBlobs ? fNBlobs * 2 : 64;
		Blob *b = (Blob *)IOMallocZeroData(nn * sizeof(Blob));
		if (b) {
			if (fBlobs) { memcpy(b, fBlobs, fNBlobs * sizeof(Blob)); IOFreeData(fBlobs, fNBlobs * sizeof(Blob)); }
			fBlobs = b; fNBlobs = nn;
		}
	}
	if (w && slot < fNBlobs) fBlobs[slot] = (Blob){ 0, w };
	else ret = kIOReturnNoMemory;
	IOLockUnlock(fLock);
	if (ret != kIOReturnSuccess) {
		IOLockUnlock(gCallLock);
		if (w) wiringDrop(w);
		return ret;
	}
	*h = (xnudrm_hdr){ .magic = XNUDRM_MAGIC, .op = XNUDRM_GUEST_BLOB, .client = fClient,
	    .payload_len = (uint32_t)(nr * sizeof(xnudrm_range)) };
	long n = hostcall(sizeof(*h) + h->payload_len);
	xnudrm_hdr r = {};
	if (n >= 0) r = *(xnudrm_hdr *)gOut;
	IOLockUnlock(gCallLock);
	if (n < 0 || r.status) {
		IOLog("XnuDrm: guest blob of %llu bytes failed (%ld, %d)\n", size, n, n < 0 ? 0 : r.status);
		IOLockLock(fLock);
		fBlobs[slot] = (Blob){};
		IOLockUnlock(fLock);
		wiringDrop(w);	// the host may have taken the pages before it failed
		return kIOReturnNotResponding;
	}
	IOLockLock(fLock);
	fBlobs[slot].handle = r.arg0;
	IOLockUnlock(fLock);
	a->scalarOutput[0] = r.arg0;
	a->scalarOutput[1] = r.arg1;
	return kIOReturnSuccess;
}

// The accelerator (kexts/XnuCpuMetal) finds the surface: this kext is also in the collection without IOSurface.
IOReturn AGXDeviceUserClient::doSurfaceMap(IOExternalMethodArguments *a)
{
	IOService *sv = getProvider();
	if (!sv) return kIOReturnNotAttached;
	unsigned slot = 0;
	IOLockLock(fLock);
	for (; slot < fNSurfaces && fSurfaces[slot]; slot++) ;
	if (slot == fNSurfaces) {
		unsigned nn = fNSurfaces ? fNSurfaces * 2 : 16;
		IOMemoryMap **m = (IOMemoryMap **)IOMallocZeroData(nn * sizeof(*m));
		if (m) {
			if (fSurfaces) { memcpy(m, fSurfaces, fNSurfaces * sizeof(*m)); IOFreeData(fSurfaces, fNSurfaces * sizeof(*m)); }
			fSurfaces = m; fNSurfaces = nn;
		}
	}
	IOMemoryMap *map = nullptr;
	uint64_t offset = 0;
	IOReturn ret = slot < fNSurfaces ? sv->callPlatformFunction("XnuSurfaceMap", false, fTask,
	    (void *)a->scalarInput[0], &map, &offset) : kIOReturnNoMemory;
	if (ret == kIOReturnSuccess) {
		fSurfaces[slot] = map;
		a->scalarOutput[0] = map->getAddress();
		a->scalarOutput[1] = map->getLength();
		a->scalarOutput[2] = offset;
	}
	IOLockUnlock(fLock);
	return ret;
}

IOReturn AGXDeviceUserClient::doSurfaceUnmap(IOExternalMethodArguments *a)
{
	IOMemoryMap *map = nullptr;
	IOLockLock(fLock);
	for (unsigned i = 0; i < fNSurfaces && !map; i++) {
		if (fSurfaces[i] && fSurfaces[i]->getAddress() == a->scalarInput[0]) { map = fSurfaces[i]; fSurfaces[i] = nullptr; }
	}
	IOLockUnlock(fLock);
	if (!map) return kIOReturnBadArgument;
	map->release();
	return kIOReturnSuccess;
}

// What the Metal device can do (a blob the Metal plugin makes and reads: gpu/xnu-cpu-metal, XcmCaps), kept on the service
// the client was opened on as the property "XnuMetalCaps". The first process to open the GPU after a boot (WindowServer)
// leaves it here once it has the device; a process that starts later takes it from the registry and does not wait for
// its own device to answer. Written once a boot, by WindowServer's user or root: it says what every later process will
// believe of the GPU.
IOReturn AGXDeviceUserClient::doSetCaps(IOExternalMethodArguments *a)
{
	if (!a->structureInput || a->structureInputSize < 16 || a->structureInputSize > 4096) return kIOReturnBadArgument;
	uid_t uid = kauth_cred_getuid(kauth_cred_get());
	if (uid != 0 && uid != 88) return kIOReturnNotPermitted;	// 88: _windowserver
	IOService *sv = getProvider();
	if (!sv) return kIOReturnNotAttached;
	OSData *d = OSData::withBytes(a->structureInput, a->structureInputSize);
	if (!d) return kIOReturnNoMemory;
	IOLockLock(gCallLock);	// written once: of two callers at once, one finds it there
	IOReturn ret = kIOReturnExclusiveAccess;
	if (!sv->getProperty("XnuMetalCaps")) ret = sv->setProperty("XnuMetalCaps", d) ? kIOReturnSuccess : kIOReturnNoMemory;
	IOLockUnlock(gCallLock);
	d->release();
	return ret;
}

IOReturn AGXDeviceUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *,
    OSObject *, void *)
{
	switch (selector) {
	case 0: if (a->scalarInputCount != 4 || a->scalarOutputCount != 1) return kIOReturnBadArgument; return doCall(a);
	case 1: if (a->scalarInputCount != 2 || a->scalarOutputCount != 2) return kIOReturnBadArgument; return doMap(a);
	case 2: if (a->scalarInputCount != 1) return kIOReturnBadArgument; return doUnmap(a);
	case 3: return doSetCaps(a);
	case 4: if (a->scalarInputCount != 2 || a->scalarOutputCount != 2) return kIOReturnBadArgument; return doGuestBlob(a);
	case 5: if (a->scalarInputCount != 1 || a->scalarOutputCount != 3) return kIOReturnBadArgument; return doSurfaceMap(a);
	case 6: if (a->scalarInputCount != 1) return kIOReturnBadArgument; return doSurfaceUnmap(a);
	}
	return kIOReturnUnsupported;
}

IOReturn AGXDeviceUserClient::clientClose()
{
	IOLockLock(fLock);
	fClosed = true;
	for (unsigned i = 0; i < fNSlots; i++) {
		if (fSlots[i].map) { slotDrop(fSlots[i].map, fSlots[i].md, fSlots[i].pages); fSlots[i] = (Slot){}; }
	}
	for (unsigned i = 0; i < fNSurfaces; i++) OSSafeReleaseNULL(fSurfaces[i]);
	IOLockUnlock(fLock);
	if (fClient) {
		xnudrm_hdr r;
		simple(XNUDRM_CLOSE, 1, 0, &r);	// xnudrmd drops the client's fences and DRM file, and each mapping at its XNUDRM_UNMAP
		fClient = 0;
	}
	for (unsigned i = 0; i < fNBlobs; i++) {
		IOLockLock(fLock);
		Wiring *w = fBlobs[i].w;
		fBlobs[i] = (Blob){};
		IOLockUnlock(fLock);
		if (w) wiringDrop(w);
	}
	terminate();
	return kIOReturnSuccess;
}

void AGXDeviceUserClient::free()
{
	if (fSlots) IOFreeData(fSlots, fNSlots * sizeof(Slot));
	if (fBlobs) IOFreeData(fBlobs, fNBlobs * sizeof(Blob));
	if (fSurfaces) IOFreeData(fSurfaces, fNSurfaces * sizeof(*fSurfaces));
	if (fLock) IOLockFree(fLock);
	IOUserClient::free();
}

extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
