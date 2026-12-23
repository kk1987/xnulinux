// SPDX-License-Identifier: BSD-2-Clause-Patent
// XnuDisplay: the hosted macOS's display. It is DroidVMDisplay of Droid-VM/macOS-DroidVM (overlay/kext/DroidVMDisplay, BSD-2-Clause-
// Patent) as it stands, renamed: an IOMobileFramebufferLegacy whose scanout is the boot framebuffer (stage 1 below). xnu.ko reserves
// that framebuffer in the boot data and passes it as boot_args Video; Linux reads it for screenshots. There is no virtio-gpu here:
// DroidVMVirtioGpu.h in this directory stands in for the DroidVM board's transport and reports no device, so stage 2 never starts.
//
// The original notes follow.
//
// XnuDisplay: the macOS display of a DroidVM guest, an IOMobileFramebufferLegacy (IOMobileGraphicsFamily) over the firmware
// framebuffer, as AppleParavirtDisplay (AppleParavirtGPUIOGPUFamily, the vma2 display) is over the paravirtual GPU. The family runs
// the swap queue, the user client and the notifications; the driver supplies the hardware hooks AppleParavirtDisplay overrides.
//
// Stage 2: crosvm's virtio-gpu (--virtio-mmio-gpu, /arm-io/virtio-gpu) scans out the swap's surface itself: its pages become a
// guest-handle blob resource, the host blits them to the app's window on each RESOURCE_FLUSH (no copy in the guest). Without the device,
// or for a format it cannot show, stage 1 copies.
//
// Stage 1: the GOP framebuffer the bootloader set up (boot_args Video: PE_Video of the platform) is the scanout. A 16 ms timer takes
// the queued swaps (AppleParavirtDisplay::swap_begin_gated) and the CPU copies the swap's main IOSurface into it, then completes the
// swap. Display attributes, timing and color elements are published as AppleParavirtDisplay::createDisplayAttributes does.
//
// Discovery: IOMobileFramebuffer.framework (iomfb_populate_all_display_infos) expects as many framebuffers as the DisplayPortCount
// of the AppleParavirtGPU services when an /arm-io node is compatible "paravirtualizedgraphics,gpu", and waits for them. Apple's
// AppleParavirtGPUIOGPUFamily is not in the collection, so the class of that name here is the nub of that node and the provider
// of the display.
//
// Offsets into IOMobileFramebufferLegacy and its swap requests are those AppleParavirtDisplay of the same kernelcache (kc265)
// uses; the addresses noted are its code (research/re/apd/).
#include "IOMobileFramebufferABI.h"
#include "DroidVMVirtioGpu.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/device_tree.h>

extern "C" task_t kernel_task;
extern "C" vm_offset_t ml_io_map(vm_offset_t, vm_size_t);   // machine_routines.h declares it to the kernel's own files only
extern "C" void linux64_fb_notify(void);
extern "C" void linux64_fb_cursor(uint32_t width, uint32_t height, int32_t hot_x, int32_t hot_y, uint32_t visible, const void *pixels);

// Offsets into IOMobileFramebufferLegacy and its swap requests. The addresses in these comments are those of the 26.5 collection
// where each was first found; k27/TODO.md names the same instruction of the same function in 27's. They differ between macOS builds:
// macOS 27.3's IOMobileFramebufferLegacy is 1472 bytes larger and every field of it below moved, as did most of IOMFBSwapIORequest's,
// as AppleParavirtDisplay of each kernelcache reads them. start() picks the layout by the instance size of the family's MetaClass and
// refuses a size it does not know.
struct IOMFBLayout {
    const char *macOS;
    uint32_t instanceSize;
    // IOMobileFramebufferLegacy
    uint32_t currentSwap;        // the swap being programmed (swap_begin_gated 0x...dba5c, clean_queue_gated)
    uint32_t swapQueueFirst;     // TAILQ head of the pending swaps
    uint32_t swapQueueLast;      // its tqh_last
    uint32_t displayWidth;       // display_width() / display_height() (set_digital_out_mode block 0x...d6a60)
    uint32_t displayHeight;
    uint32_t lastCompletedSwap;  // u32: the ID of the last completed swap (swap_complete_gated; swap_wait_gated 0x...d3dc)
    uint32_t systemPowerState;   // u32: setPowerState's state (do_power_state_change_action_gated, request type 0)
    uint32_t apiPowerState;      // u32: setAPIPowerState's state (power_state_change_interrupt, request type 1)
    uint32_t hardwarePowered;    // u32: the display is powered ("PowerStates-Cntr" in swap_wait_gated's report); with
                                 // kHardwareStarted set, swap_wait fails kIOReturnOffline while it is 0 (0x...2d1e4)
    uint32_t swapInfoHeld;       // u16: swap info notifications are held (AppleParavirtDisplay::notify_swap_done_gated)
    // IOMFBSwapIORequest
    uint32_t swapInfoA;          // swap info words 3 and 4 (notify_swap_done_gated 0x...d93f4)
    uint32_t swapInfoB;
    uint32_t swapID;             // u32: the swap's ID (swap_queue)
    uint32_t swapLayers;         // bit i: layer i changes, to no surface: off (program_hardware_gated 0x...db858)
    uint32_t swapDropReasons;    // programmed when nothing but bit 3 is set, else dropped (swap_begin_gated 0x...dbac0)
    uint32_t swapMainSurface;    // layer i's surface at + 8 * i
    uint32_t swapNext;           // TAILQ entry of the queue
    uint32_t swapPrev;
};
static constexpr IOMFBLayout kIOMFBLayouts[] = {
    {"27.2", 0x1de0, 6720, 6728, 6736, 7152, 7156, 7164, 7180, 7184, 7188, 7642, 912, 976, 980, 984, 1004, 2944, 3384, 3392},
    {"27.3", 0x23a0, 8192, 8200, 8208, 8624, 8628, 8636, 8652, 8656, 8660, 9114, 1072, 1136, 1140, 1144, 1164, 3336, 4040, 4048},
};
static constexpr uint32_t kIOMFBLargestInstance = 0x23a0;   // XnuDisplay's own members start past it in every layout
static const IOMFBLayout *gIOMFB;                             // the running collection's, set by XnuDisplay::start()
// IOMobileFramebuffer (instance 144): set before power management in AppleParavirtDisplay's start_hardware block (0x...d8e90)
static constexpr size_t kHardwareStarted = 140;
// IOMFBSwapIORequest, the same in the layouts above
static constexpr size_t kSwapSourceRects = 16;     // layer i's {x, y, width, height} in its surface at + 16 * i, 24.8 fixed point
static constexpr size_t kSwapTargetRects = 80;     // and on the display
static constexpr unsigned kSwapLayerCount = 4;
// IOMFBNotifyRequest
static constexpr size_t kNotifyAsyncReference = 24;   // OSAsyncReference64 of the user client (do_swap_info_notify_gated 0x...d9370)
static constexpr size_t kNotifyMask = 120;            // which swap info words the client wants; bit 31: as 32-bit halves
static constexpr size_t kNotifyLastTime = 128;        // the time of the previous notification (word 1 is the delta)
// IOAVElement: the element ID and its score (createTimingElementWithDimensionsAndRate 0x...d8974, createColorElementWithDepthAndEDR)
static constexpr size_t kElementID = 16;
static constexpr size_t kElementScore = 24;

template <typename T> static T &at(void *base, size_t offset) {return *reinterpret_cast<T *>(static_cast<uint8_t *>(base) + offset);}

// Kernel interfaces of the collection's kexts with no header here.
void iomfbUpdateSwapInfoState(IOMobileFramebufferLegacy *, IOMFBSwapIORequest *, uint32_t)
    __asm("__ZN25IOMobileFramebufferLegacy28update_swap_info_state_gatedEP18IOMFBSwapIORequest24IOMFBSwapCompletionState");
void iomfbSwapInfoDispatch(IOMobileFramebufferLegacy *, void *)
    __asm("__ZN25IOMobileFramebufferLegacy31swap_info_notify_dispatch_gatedEPNS_12SwapInfoBlobE");
IOReturn iomfbRelbufInfoDispatch(IOMobileFramebufferLegacy *, uint32_t swapID, uint64_t, uint64_t)
    __asm("__ZN25IOMobileFramebufferLegacy26relbufinfo_notify_dispatchEjyy");
IOReturn userClientSendAsyncResult(io_user_reference_t *reference, IOReturn, io_user_reference_t *args, UInt32 count, IOOptionBits)
    __asm("__ZN12IOUserClient28sendAsyncResult64WithOptionsEPyiS0_jj");   // protected in IOUserClient.h
uint64_t ioSurfaceWidth(const IOSurface *) __asm("__ZNK9IOSurface8getWidthEv");
uint64_t ioSurfaceHeight(const IOSurface *) __asm("__ZNK9IOSurface9getHeightEv");
uint64_t ioSurfaceBytesPerRow(const IOSurface *) __asm("__ZNK9IOSurface14getBytesPerRowEv");
uint64_t ioSurfaceBaseOffset(const IOSurface *) __asm("__ZNK9IOSurface13getBaseOffsetEv");
uint32_t ioSurfacePixelFormat(const IOSurface *) __asm("__ZNK9IOSurface14getPixelFormatEv");
uint32_t ioSurfaceUnlockSeed(const IOSurface *) __asm("__ZNK9IOSurface13getUnlockSeedEv");
uint32_t ioSurfaceID(const IOSurface *) __asm("__ZNK9IOSurface12getSurfaceIDEv");
OSObject *ioSurfaceCopyValue(const IOSurface *, const char *, uint32_t *) __asm("__ZNK9IOSurface9copyValueEPKcPj");
int ioSurfaceSetValue(IOSurface *, const char *, const OSMetaClassBase *, uint32_t *) __asm("__ZN9IOSurface8setValueEPKcPK15OSMetaClassBasePj");
IOMemoryDescriptor *ioSurfaceMemory(const IOSurface *) __asm("__ZNK9IOSurface19getMemoryDescriptorEv");
uint32_t ioSurfacePlaneCount(const IOSurface *) __asm("__ZNK9IOSurface13getPlaneCountEv");
uint64_t ioSurfacePlaneOffset(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface14getPlaneOffsetEj");
uint64_t ioSurfacePlaneBytesPerRow(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface19getPlaneBytesPerRowEj");
uint64_t ioSurfacePlaneBytesPerElement(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface23getPlaneBytesPerElementEj");
uint64_t ioSurfacePlaneWidth(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface13getPlaneWidthEj");
uint64_t ioSurfacePlaneHeight(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface14getPlaneHeightEj");
// IOAVVideoTimingData: per axis (horizontal, vertical) 32 bytes of which total +4, active +8, sync width +12, back porch +16,
// front porch +20, sync rate +24, sync polarity +28, then the pixel clock at +68 (IOAVVideoTimingElement's getters; the element keeps
// the data at +32).
OSObject *ioavTimingWithData(const void *data, uint32_t standardType, uint32_t timingStandard)
    __asm("__ZN22IOAVVideoTimingElement8withDataEPK19IOAVVideoTimingData16IOAVStandardType23IOAVVideoTimingStandard");
void ioavTimingSetColorElements(OSObject *, OSArray *) __asm("__ZN22IOAVVideoTimingElement16setColorElementsEP7OSArray");
OSObject *ioavColorWithCapabilities(uint32_t standardType, uint32_t depth, uint32_t encoding, uint32_t range, uint32_t eotf,
                                    uint32_t colorimetry, bool, const OSDictionary *, const OSDictionary *, const OSDictionary *,
                                    const OSSet *)
    __asm("__ZN21IOAVVideoColorElement16withCapabilitiesE16IOAVStandardTypej22IOAVVideoPixelEncoding26IOAVVideoColorDynamicRange"
          "18IOAVVideoColorEOTF20IOAVVideoColorimetrybPK12OSDictionaryS7_S7_PK5OSSet");

// The virtio-gpu of /arm-io/virtio-gpu (crosvm --virtio-mmio-gpu): the DroidVM board's transport (DroidVMVirtioGpu.cpp, exported by
// k27/build-native-display.sh), one control queue shared by the display and the 3D contexts of DroidVMVirtioGpu3D.cpp, which serve
// the GPU's user clients (NativeAdreno's methods 0x7200 on); this class is the display's view of it.
using VirtioGpuHeader = DroidVMVirtioGpu::Header;
using VirtioGpuEntry = DroidVMVirtioGpu::Entry;
struct VirtioGpuRect {uint32_t x, y, width, height;};
extern "C" volatile uint64_t droidvm_virtio_gpu_commands;
// DroidVMVirtioGpu3D.cpp: the number of the latest fenced 3D submission of any client, and whether every one up to a number has finished.
extern "C" uint64_t droidvm_virtgpu_submitted(void);
extern "C" bool droidvm_virtgpu_finished(uint64_t);
extern "C" bool droidvm_virtgpu_wait_finished(uint64_t, uint64_t);

class VirtioGpu {
public:
    static constexpr uint32_t kRequestBytes = DroidVMVirtioGpu::MaxCommand;   // a blob's page list: 8 K entries
    static constexpr uint32_t kMaxEntries = (kRequestBytes - 64) / sizeof(VirtioGpuEntry);
    const char *start() {return DroidVMVirtioGpu::start() ? nullptr : "the transport did not start (see virtio-gpu: lines)";}
    bool ready() const {return DroidVMVirtioGpu::ready();}
    uint64_t features() const {return DroidVMVirtioGpu::features();}
    IOReturn command(const void *, uint32_t, const void *extra = nullptr, uint32_t extraSize = 0, bool fenced = true);
    uint64_t commands() const {return droidvm_virtio_gpu_commands;}
};

// Sends a command (and the entries that follow it) and waits for its answer. Fenced, as the iOS board's: the host answers once it has
// done the command; a fenced RESOURCE_FLUSH, once the host's blit to the window has finished (crosvm defers it to the display fence).
// Unfenced, it answers once it has taken the command.
IOReturn VirtioGpu::command(const void *data, uint32_t size, const void *extra, uint32_t extraSize, bool fenced)
{
    if (!ready())
        return kIOReturnNotReady;
    VirtioGpuHeader reply;
    if (fenced)
        return DroidVMVirtioGpu::command(data, size, extra, extraSize, &reply, sizeof(reply));
    uint8_t copy[256];
    if (size < sizeof(VirtioGpuHeader) || size > sizeof(copy))
        return kIOReturnBadArgument;
    memcpy(copy, data, size);
    reinterpret_cast<VirtioGpuHeader *>(copy)->flags &= ~3u;
    uint32_t ticket = 0;
    if (IOReturn status = DroidVMVirtioGpu::post(copy, size, extra, extraSize, sizeof(reply), false, &ticket))
        return status;
    return DroidVMVirtioGpu::wait(ticket, 1000000, &reply, sizeof(reply));
}

class AppleParavirtGPU : public IOService {
    OSDeclareDefaultStructors(AppleParavirtGPU)
public:
    bool start(IOService *provider) override;
};

OSDefineMetaClassAndStructors(AppleParavirtGPU, IOService)

bool AppleParavirtGPU::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    setProperty("DisplayPortCount", 1ULL, 32);
    registerService();
    IOLog("XnuDisplay: AppleParavirtGPU on %s, 1 display port\n", provider->getName());
    return true;
}

class XnuDisplay : public IOMobileFramebufferLegacy {
    OSDeclareDefaultStructors(XnuDisplay)
public:
    bool start(IOService *) override;
    void stop(IOService *) override;
    bool start_hardware() override;
    IOReturn stop_hardware_gated() override;
    IOReturn swap_begin_gated() override;
    IOReturn swap_wait(IOMobileFramebufferUserClient *, unsigned int, unsigned int, unsigned int) override;
    IOReturn swap_submit(IOMFBSwapRec *, IOUserClient *, unsigned int *) override;
    IOReturn verify_swap(IOMFBSwapIORequest *) override;
    IOReturn swap_layer_map(IOMFBSwapIORequest *, unsigned int) override;
    IOReturn surface_layer_map(IOMFB::AP::DisplayedData *, unsigned int, IOSurface *) override;
    IOReturn surface_layer_unmap(IOMFB::AP::DisplayedData *, unsigned int) override;
    IOReturn set_display_device(unsigned int) override;
    IOReturn set_digital_out_mode(unsigned int, unsigned int) override;
    IOReturn get_dot_pitch(unsigned int *) override;
    IOReturn get_gamma_table(IOMFBGammaTable *) override;
    IOReturn set_gamma_table(IOMFBGammaTable *) override;
    IOReturn set_color_remap_mode(DisplayColorRemapMode) override;
    IOReturn get_color_remap_mode(DisplayColorRemapMode *) const override;
    IOReturn swap_set_color_matrix(IOMFBColorFixedMatrix *, IOMFBColorMatrixFunction, unsigned int) override;
    IOReturn set_notify_tag_mask_gated(IOMFB_NotificationType, IOMFBNotifyRequest *, unsigned int) override;
    IOReturn supported_frame_info(unsigned int, unsigned int *, char (*)[64], unsigned int *) override;
    bool finfo_support_io_shared_queue() override;
    IOReturn factory_portal(void *, task *) override;
    IOReturn executeFactoryConfigurations_gated() override;
    IOReturn set_frame_info_notification_state_gated(IOMFBNotifyRequest *, bool) override;
    IOReturn do_swap_info_notify_gated(IOMFBNotifyRequest *, const SwapInfoBlob *) override;
    IOReturn notify_swap_done_gated(unsigned int, ::SwapInfoBlob *, unsigned int *, unsigned int) override;
    IOReturn notify_crc_ready_gated(unsigned int) override;
    bool are_timings_enabled() const override;
    IOReturn do_power_state_change_gated() override;
    IOReturn set_parameter(IOMFBParameterName, const unsigned long long *, unsigned int) override;

private:
    // IOMobileFramebufferLegacy is larger in some macOS builds than in the header (IOMFBLayout): its fields there, not these members.
    [[maybe_unused]] uint8_t fLegacyGrowth[kIOMFBLargestInstance - sizeof(IOMobileFramebufferLegacy)];
    // The refresh rate of the timing published (boot-arg droidvm-display-hz, 30 to 240): the app's window shows 120 Hz (its gpu-0
    // screen's refresh rate).
    uint32_t fRefreshHz;
    // 114 dpi times the mode's density: WindowServer starts a mode of density 2 at 2x. Of the first timing published, so the
    // panel keeps its size whichever of the timings below is on.
    uint32_t widthMM() const {return static_cast<uint32_t>((fTimingCount ? fTimings[0].width : fVideo.v_width) * 286 / (1280 * fDensity));}
    uint32_t heightMM() const {return static_cast<uint32_t>((fTimingCount ? fTimings[0].height : fVideo.v_height) * 179 / (800 * fDensity));}
    // xnulinux: the mode's own timing first, then larger ones of its aspect that fit the room (fMaxWidth x fMaxHeight), which
    // WindowServer offers as more 2x modes ("More Space") in System Settings; set_digital_out_mode() switches the mode in place.
    struct TimingMode {uint32_t id, width, height;};
    static constexpr unsigned kMaxTimings = 8;
    TimingMode fTimings[kMaxTimings];
    uint32_t fTimingCount;
    static constexpr uint32_t kColorID = 100, kTimingID = 1000;  // AppleParavirtDisplay's IDs of its first color and timing element

    bool clean_queue_gated();
    void program_hardware_gated();
    void updateCursor(IOSurface *, int32_t, int32_t);
    IOReturn moveCursor(bool image);
    IOBufferMemoryDescriptor *fCursorPixels;
    IOSurface *fCursorSurface;
    uint32_t fCursorSeed;
    uint32_t fCursorResource, fCursorWidth, fCursorHeight;
    int32_t fCursorX, fCursorY, fCursorOffsetX, fCursorOffsetY;
    uint32_t fCursorCropX, fCursorCropY;
    bool fCursorVisible;
    uint64_t fCursorUpdates, fCursorMoves;
    // A video on layer 2 that the desktop's surface is transparent over: WindowServer leaves a protected one to the display.
    struct Underlay {
        IOSurface *surface;             // retained
        int32_t source[4], target[4];   // x, y, width, height in the surface and on the display
    };
    struct UnderlayView;
    Underlay fUnderlay, fCopyUnderlay;
    uint32_t *fUnderlayRow;             // one row of the video as BGRA, then its luma and its chroma
    uint32_t *fUnderlayScaled;          // and at the width it has on the display
    uint64_t fUnderlayRowWidth;
    struct YuvTables {int32_t luma[256], crRed[256], cbGreen[256], crGreen[256], cbBlue[256];};   // times 256
    YuvTables *fYuv;                    // of fUnderlayMatrix (allocated: XnuDisplay must stay within 16 KiB)
    uint32_t fUnderlayMatrix, fUnderlayRefused;
    uint32_t fUnderlayBeat, fUnderlayHeld;   // the host's frame count at the last composite, and the wait for its next
    bool viewUnderlay(const Underlay &, UnderlayView &, uint64_t width, uint64_t height);
    bool composites(IOSurface *, const Underlay &);
    void underlayRow(UnderlayView &, uint32_t *line, int64_t y);
    void copySurface(IOSurface *, bool refresh = false, const Underlay *under = nullptr);
    bool scanOut(IOSurface *);
    struct ScanoutResource;
    ScanoutResource *scanoutResource(IOSurface *, uint32_t format);
    bool releaseResource(ScanoutResource &);
    void requestCopy(IOSurface *, bool refresh, uint64_t work = 0);
    bool awaitFrame(IOSurface *);
    void copyLoop();
    static void copyThreadMain(void *, wait_result_t);
    const uint8_t *surfaceBytes(IOSurface *, IOMemoryDescriptor *);
    void releaseSurfaceMaps();
    void stopCopies();
    bool createDisplayAttributes();
    static void vblFired(OSObject *, IOTimerEventSource *);
    uint64_t nextRefresh() const;

    struct SwapInfo {   // IOMobileFramebufferLegacy::SwapInfoBlob as AppleParavirtDisplay fills it (48 bytes)
        uint32_t swapID;
        uint64_t words[5];
    };
    static_assert(sizeof(SwapInfo) == 48, "IOMobileFramebufferLegacy::SwapInfoBlob");
    static constexpr unsigned kSwapInfoRing = 6;

    // Stage 2: the blob resources of the last surfaces shown (WindowServer swaps a few framebuffers in turn), each holding its
    // surface retained and its memory prepared (the host reads the pages) until RESOURCE_UNREF.
    struct ScanoutResource {
        IOSurface *surface;
        IOMemoryDescriptor *memory;
        uint64_t offset, used;
        uint32_t id, format, width, height, stride;
    };
    static constexpr unsigned kScanoutResources = 8;
    VirtioGpu fGpu;
    ScanoutResource fResources[kScanoutResources];
    VirtioGpuEntry *fEntries;   // a blob's page list being built (copy thread)
    uint64_t fResourceClock, fFlushes, fFlushNs, fFlushMaxNs;
    uint64_t fLastFrameTime, fFrameGapMaxNs, fHitches;   // main frames apart by 50 to 500 ms (a still screen is longer)
    uint64_t fSecondStart, fSecondFrames, fPeakFps;      // main frames in each second, the most of a report's seconds
    // Scheduling latency in the guest: the copy thread from its wakeup to running, the VBL timer past its period.
    uint64_t fCopyRequestTime, fWakeMaxNs, fWakeLate, fVBLDue, fVBLLateMaxNs, fVBLLate;
    uint64_t fSubmitTime[16], fFenceWaits, fFenceWaitNs, fFenceWaitMaxNs;   // diagnostic: swap submitted -> programmed (IOSurface fences)
    // A swap's GPU work: the 3D submissions made before it (droidvm_virtgpu_submitted at swap_submit). The host reads the surface for
    // the screen in another context, which does not wait for the guest's renderers: shown before that work has finished, a frame came
    // out half drawn (the wallpaper twitched). The copy thread waits for it; the waits, their time and the ones given up after 200 ms.
    uint64_t fSubmitWork[16], fCopyWork, fGpuWaits, fGpuWaitNs, fGpuWaitMaxNs, fGpuLate;
    uint32_t fScanoutResource;
    unsigned fScanoutFailures;

    PE_Video fVideo;
    IOMemoryMap *fScanoutMap;
    // xnulinux: shared with the host, before the scanout (xnu.ko's struct fb_ctl). While presentBeat counts, a host program shows
    // the frames from their own surfaces (`ranges`) and nothing is copied. A reader has a whole frame when frameSeq is even and
    // frameSubmits == frameSerial, before and after its read: WindowServer draws into the surface again after a later swap.
    struct FramebufferControl {
        uint32_t magic, maxWidth, maxHeight, wantWidth, wantHeight, wantDensity, width, height;
        uint32_t presentBeat;
        uint32_t frameSeq, frameID, frameWidth, frameHeight, frameRowBytes;   // frameID 0: the scanout
        uint64_t frameOffset;
        uint32_t frameRanges, frameSubmits, frameSerial, reserved[13];
        struct {uint64_t pa, len;} ranges[];
    };
    static constexpr uint32_t kControlMagic = 0x4d424658;   // "XFBM"
    static constexpr uint64_t kControlBytes = 0x40000;
    static constexpr uint32_t kMaxRanges = (kControlBytes - 128) / 16;
    struct Published {
        IOSurface *surface;
        IOMemoryDescriptor *memory;
        uint64_t (*ranges)[2], lead, used;
        uint32_t count, id;
    };
    static constexpr unsigned kPublished = 4;
    Published fPublished[kPublished];
    uint64_t fPublishedClock, fPublishes;
    uint32_t fPublishedIDs, fBeatSeen, fBeatTicks, fProgrammedSerial;
    bool fPresenter, fCopying;
    void pollPresenter();
    bool publish(IOSurface *surface);
    void publishScanout(bool begin, IOSurface *surface = nullptr);
    // xnulinux: the size of the frame the host shows, which a scaled mode makes other than the timing's. The cursor's
    // position and image come in the timing's pixels and go to the host in the frame's.
    uint32_t fFrameW, fFrameH;
    void takeFrameSize(uint64_t width, uint64_t height);
    void publishDesktopGeometry();
    uint32_t fGeometry[4] = {};   // what "XnuDesktopGeometry" last said
    uint32_t fNativeW = 0, fNativeH = 0;   // DisplayAttributes' NativeFormat*Pixels
    int32_t frameX(int32_t x) const {return fFrameW && fFrameW != fVideo.v_width ? static_cast<int32_t>(static_cast<int64_t>(x) * fFrameW / static_cast<int64_t>(fVideo.v_width)) : x;}
    int32_t frameY(int32_t y) const {return fFrameH && fFrameH != fVideo.v_height ? static_cast<int32_t>(static_cast<int64_t>(y) * fFrameH / static_cast<int64_t>(fVideo.v_height)) : y;}
    void releasePublished(Published &slot);
    IOMemoryMap *fControlMap;
    volatile FramebufferControl *fControl;
    uint32_t fMaxWidth, fMaxHeight, fDensity, fSeen[3], fNext[3];
    uint32_t fTaken[3];   // xnulinux: the host's last request acted on (the mode may be another of the timings since)
    static constexpr uint32_t kReplugMs = 1000;
    uint64_t fReplugDue;
    void pollMode();
    void setMode(uint32_t width, uint32_t height);
    uint8_t *fHalfToByte;     // 'RGhA' surfaces: the 8-bit value of each half float >> 2 (a channel), clamped to [0, 1]
    uint16_t *fRow;           // one 'RGhA' row
    uint32_t *fLine;          // one converted row, written to the scanout at once (it is write-combined)
    uint8_t fXr10ToByte[1024];   // 'b3a8' surfaces: the 8-bit value of each 10-bit extended-range channel, clamped to [0, 1]
    uint64_t fRowBytes;
    uint8_t *fScanout;
    IOTimerEventSource *fVBL;
    DisplayColorRemapMode fColorRemapMode;
    uint32_t fSurfaceFormat;
    bool fDisplayOn;
    uint64_t fFrames;
    uint64_t fLayerShape;             // bring-up: the layers of the last swap, logged when they change
    uint64_t fLastLit, fLastCenter;   // bring-up: lit pixels and centre pixel of the last frame shown
    uint64_t fTicks, fDropped, fReported;   // swap_begin_gated runs, swaps dropped, fSubmitted + fFrames + fDropped + fStalled at the last report
    uint64_t fReportedTrouble;              // fDropped + fStalled at the last report: either one grown is a reason to log
    uint32_t fStatsAlways;                  // boot-arg xnudisplay-stats=1: log every report, not only those with trouble
    uint32_t fCachedSurface;                // boot-arg xnudisplay-cached=1: map IOSurfaces copyback-cached on coherent hosts
    uint32_t fNoYuvOverlay;                 // boot-arg xnudisplay-no-yuv-overlay=1: reject detached YUV video layers so WindowServer composites them
    uint64_t fYuvRejected;
    uint64_t fFormatRejected;               // detached layers refused for a format the copy cannot show
    uint8_t *fHostCursorBuf;                // 128x128x4 tightly-packed BGRA cursor buffer for linux64_fb_cursor
    uint64_t fWaitFailures;                 // diagnostic: swap_wait calls that failed (WindowServer's display readiness)
    uint64_t fWaitReleased;                 // swap_wait calls answered for the swap on screen (swap_wait)
    uint64_t fCopies, fCopyNs, fCopyMaxNs;  // diagnostic: copySurface runs and their time since the last report
    uint64_t fPrepareNs, fReadNs, fConvertNs, fWriteNs;   // diagnostic: the parts of fCopyNs
    // The kernel mappings of the last surfaces copied (WindowServer swaps a few framebuffers in turn); readBytes of each row of an
    // unmapped descriptor was most of the copy's time.
    struct SurfaceMap {
        IOSurface *surface;   // retained while mapped
        IOMemoryDescriptor *memory;   // kept prepared while the kernel mapping is cached
        IOMemoryMap *map;
        uint64_t used;
    };
    static constexpr unsigned kSurfaceMaps = 4;
    SurfaceMap fSurfaceMaps[kSurfaceMaps];
    uint64_t fSurfaceMapClock;
    // The copies run on a thread of their own: a copy is tens of milliseconds of reading write-combined GPU memory (the surfaces'
    // pages are WC for the GPU, a cached alias reads stale lines), and in the work loop it held the command gate WindowServer swaps
    // through. A swap completes at once; the thread copies the newest surface asked for, the ones it had no time for are skipped.
    IOLock *fCopyLock;
    IOSurface *fCopyNext;             // retained; the next surface to copy
    bool fCopyRefresh, fCopyStop, fCopyThreadDone;
    uint64_t fCopiesSkipped;
    // WindowServer swaps a framebuffer as soon as its frame is committed (-waitUntilScheduled); the Metal device
    // (gpu/xnu-cpu-metal) writes the pixels into the surface when the GPU is done. It need not hold WindowServer for that
    // where the display waits by itself: on the surfaces that carry "XnuDisplayFence" (set here on each surface swapped;
    // boot-arg xnudisplay-fence=0: not set, the device waits as before) it sets "XnuDisplayPending" when the frame is
    // committed and clears it after the write, and the copy thread shows a surface once it is clear.
    uint32_t fSeedFence;
    uint64_t fSeedWaits, fSeedWaitNs, fSeedWaitMaxNs, fSeedLate;
    bool framePending(IOSurface *);
    uint64_t fSubmitted, fStalled;          // swaps verified, VBL ticks with a queued swap clean_queue_gated did not hand over
    SwapInfo fSwapInfo[kSwapInfoRing];   // held while the family holds swap infos (swapInfoHeld), sent in order afterwards
    // The surface on screen, copied again on the ticks without a swap, as a display controller scans out the buffer it shows. Core
    // Animation swaps as soon as it has committed the frame's GPU work, not when the GPU is done, so the copy at the swap can take a
    // frame the GPU is still drawing; once the screen is still (no more swaps) the half-drawn frame stayed (a menu's upper half
    // missing, the outline of a closed window left over the desktop). WindowServer does not draw into the surface on screen until a
    // later swap replaces it.
    static constexpr unsigned kRefreshTicks = 30;   // about half a second after each swap, on its ticks 1, 2, 4, 8, 16 and 30 (a copy
                                                    // takes milliseconds of the work loop)
    IOSurface *fShown;
    unsigned fRefreshLeft;
    unsigned fSwapInfoRead, fSwapInfoWrite;
};

// IOKit allocates a class's objects in one block of at most 16 KB, and 27.3's IOMobileFramebufferLegacy alone is 9 KB
static_assert(sizeof(XnuDisplay) <= 16384, "XnuDisplay is larger than an IOKit object may be: allocate its tables apart");

// Registered by the name of vma2's display class: WindowServer (SLCADisplay::read_pv_preferences, GenerateClientUUIDForDisplay)
// takes an external display whose service is an AppleParavirtDisplay with a ParavirtDisplayPrefs dictionary for paravirtualized,
// and names it by its CADisplay uniqueId (IOMFBUUID) rather than a random UUID kept in the Data volume. BackBoard's hit tests look
// the touchscreen's displayUUID (DroidVMInput: IOMFBUUID, as HSTouchHIDService reads a display service's) up among those names.
// System Information lists a GPU's displays only where a service conforms to AppleCLCD, AppleCLCD2 or IOMobileFramebufferShim.
static struct DisplayDriverMeta : OSMetaClass {
    DisplayDriverMeta() : OSMetaClass("AppleCLCD2", IOMobileFramebufferLegacy::metaClass, sizeof(IOMobileFramebufferLegacy)) {}
    OSObject *alloc() const override { return nullptr; }
} gDisplayDriverMeta;
OSDefineMetaClassWithInit(XnuDisplay, IOMobileFramebufferLegacy, )
XnuDisplay::MetaClass::MetaClass() : OSMetaClass("AppleParavirtDisplay", &gDisplayDriverMeta, sizeof(XnuDisplay)) {}
OSDefineDefaultStructors(XnuDisplay, IOMobileFramebufferLegacy)

static IOPMPowerState gPowerStates[2] = {   // AppleParavirtDisplay's gPowerState
    {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
};

bool XnuDisplay::start(IOService *provider)
{
    const uint32_t legacySize = IOMobileFramebufferLegacy::metaClass->getClassSize();
    for (const IOMFBLayout &layout : kIOMFBLayouts)
        if (layout.instanceSize == legacySize)
            gIOMFB = &layout;
    if (!gIOMFB) {
        IOLog("XnuDisplay: IOMobileFramebufferLegacy of %u bytes, a layout XnuDisplay does not know\n", legacySize);
        return false;
    }
    IOLog("XnuDisplay: IOMobileFramebufferLegacy of macOS %s (%u bytes)\n", gIOMFB->macOS, legacySize);
    fRefreshHz = 120;
    PE_parse_boot_argn("droidvm-display-hz", &fRefreshHz, sizeof(fRefreshHz));
    fSeedFence = 1;
    PE_parse_boot_argn("xnudisplay-fence", &fSeedFence, sizeof(fSeedFence));
    fStatsAlways = 0;
    PE_parse_boot_argn("xnudisplay-stats", &fStatsAlways, sizeof(fStatsAlways));
    fCachedSurface = 1;
    PE_parse_boot_argn("xnudisplay-cached", &fCachedSurface, sizeof(fCachedSurface));
    fNoYuvOverlay = 1;
    PE_parse_boot_argn("xnudisplay-no-yuv-overlay", &fNoYuvOverlay, sizeof(fNoYuvOverlay));
    if (fRefreshHz < 30 || fRefreshHz > 240)
        fRefreshHz = 120;
    if (getPlatform()->getConsoleInfo(&fVideo) != kIOReturnSuccess || !fVideo.v_baseAddr || fVideo.v_depth != 32) {
        IOLog("XnuDisplay: no 32-bit boot framebuffer (base %#lx depth %lu)\n", fVideo.v_baseAddr, fVideo.v_depth);
        return false;
    }
    fMaxWidth = static_cast<uint32_t>(fVideo.v_width);
    fMaxHeight = static_cast<uint32_t>(fVideo.v_height);
    // xnulinux: a boot framebuffer of a laptop's panel (2560 or more wide) is a Retina one, unless boot-arg xnudisplay-density says
    fDensity = fVideo.v_width >= 2560 ? 2 : 1;
    PE_parse_boot_argn("xnudisplay-density", &fDensity, sizeof(fDensity));
    if (fDensity < 1 || fDensity > 2)
        fDensity = 1;
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withPhysicalAddress((fVideo.v_baseAddr & ~3UL) - kControlBytes, kControlBytes,
                                                                         kIODirectionInOut);
    if (memory) {
        fControlMap = memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapDefaultCache);
        memory->release();
    }
    if (fControlMap)
        fControl = reinterpret_cast<volatile FramebufferControl *>(fControlMap->getVirtualAddress());
    if (fControl && fControl->magic == kControlMagic && fControl->maxWidth >= fMaxWidth && fControl->maxHeight >= fMaxHeight) {
        fMaxWidth = fControl->maxWidth;
        fMaxHeight = fControl->maxHeight;
        fTaken[0] = fControl->wantWidth;
        fTaken[1] = fControl->wantHeight;
        fTaken[2] = fControl->wantDensity;
    } else {
        fControl = nullptr;
        OSSafeReleaseNULL(fControlMap);
    }
    memory = IOMemoryDescriptor::withPhysicalAddress(fVideo.v_baseAddr & ~3UL, static_cast<uint64_t>(fMaxWidth) * 4 * fMaxHeight,
                                                     kIODirectionInOut);
    if (memory) {
        // xnulinux: cacheable like Linux's own mapping of the same pages (the host reads the frames through it), not write-combined
        fScanoutMap = memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapDefaultCache);
        memory->release();
    }
    if (!fScanoutMap) {
        IOLog("XnuDisplay: cannot map the framebuffer at %#lx\n", fVideo.v_baseAddr);
        fControl = nullptr;
        OSSafeReleaseNULL(fControlMap);
        return false;
    }
    fScanout = reinterpret_cast<uint8_t *>(fScanoutMap->getVirtualAddress());
    IOLog("XnuDisplay: scanout %#lx %lux%lu row %lu, room for %ux%u\n", fVideo.v_baseAddr, fVideo.v_width, fVideo.v_height,
          fVideo.v_rowBytes, fMaxWidth, fMaxHeight);
    // Clear to a solid colour until the first frame: the boot console's text goes away and the screen shows that this mapping reaches it.
    for (unsigned long y = 0; y < fVideo.v_height; y++) {
        auto *row = reinterpret_cast<volatile uint32_t *>(fScanout + y * fVideo.v_rowBytes);
        for (unsigned long x = 0; x < fVideo.v_width; x++)
            row[x] = 0xff203050;
    }
    unsigned useGpu = 1;   // droidvm-display-virtio-gpu=0: stage 1 (the CPU copy) even with the device
    PE_parse_boot_argn("droidvm-display-virtio-gpu", &useGpu, sizeof(useGpu));
    if (useGpu) {
        const char *why = fGpu.start();
        if (!why && (fGpu.features() & 0x48) != 0x48)
            why = "no guest-handle blobs";
        if (!why)
            fEntries = static_cast<VirtioGpuEntry *>(IOMalloc(VirtioGpu::kMaxEntries * sizeof(VirtioGpuEntry)));
        if (!why && !fEntries)
            why = "no page list";
        IOLog("XnuDisplay: virtio-gpu scanout %s%s (features %#llx)\n", why ? "off: " : "on", why ? why : "", fGpu.features());
        if (why)
            fGpu = VirtioGpu();
        DroidVMVirtioGpu::selftest3D();   // vgpu-selftest=1: one DRM context through the host's drm2kgsl
    }
    fCopyLock = IOLockAlloc();
    thread_t copier = nullptr;
    if (!fCopyLock || kernel_thread_start(copyThreadMain, this, &copier) != KERN_SUCCESS) {
        IOLog("XnuDisplay: no copy thread\n");
        if (fCopyLock)
            IOLockFree(fCopyLock);
        fCopyLock = nullptr;
        if (fHostCursorBuf)
            IOFree(fHostCursorBuf, 128 * 128 * 4);
        fHostCursorBuf = nullptr;
        OSSafeReleaseNULL(fScanoutMap);
        fControl = nullptr;
        OSSafeReleaseNULL(fControlMap);
        return false;
    }
    thread_deallocate(copier);
    if (fGpu.ready())
        setProperty("CursorPlane", 1ULL, 32);
    if (!IOMobileFramebufferLegacy::start(provider)) {
        IOLog("XnuDisplay: IOMobileFramebufferLegacy::start failed\n");
        stopCopies();
        if (fHostCursorBuf)
            IOFree(fHostCursorBuf, 128 * 128 * 4);
        fHostCursorBuf = nullptr;
        OSSafeReleaseNULL(fScanoutMap);
        fControl = nullptr;
        OSSafeReleaseNULL(fControlMap);
        return false;
    }
    IOLog("XnuDisplay: started, display %ux%u at %u Hz\n", display_width(), display_height(), fRefreshHz);
    return true;
}

void XnuDisplay::stop(IOService *provider)
{
    IOMobileFramebufferLegacy::stop(provider);
    stopCopies();
    releaseSurfaceMaps();
    for (Published &slot : fPublished)
        releasePublished(slot);
    for (ScanoutResource &resource : fResources)
        releaseResource(resource);
    if (fEntries)
        IOFree(fEntries, VirtioGpu::kMaxEntries * sizeof(VirtioGpuEntry));
    fEntries = nullptr;
    if (fHalfToByte)
        IOFree(fHalfToByte, 16384);
    if (fRow)
        IOFree(fRow, fRowBytes);
    if (fLine)
        IOFree(fLine, fMaxWidth * 4ULL);
    if (fUnderlayRow)
        IOFree(fUnderlayRow, fUnderlayRowWidth * 8);
    if (fUnderlayScaled)
        IOFree(fUnderlayScaled, fMaxWidth * 4ULL);
    fUnderlayScaled = nullptr;
    if (fYuv)
        IOFree(fYuv, sizeof(YuvTables));
    fYuv = nullptr;
    fUnderlayMatrix = 0;
    fHalfToByte = nullptr;
    fRow = nullptr;
    fLine = nullptr;
    fUnderlayRow = nullptr;
    if (fShown)
        reinterpret_cast<OSObject *>(fShown)->release();
    fShown = nullptr;
    if (fUnderlay.surface)
        reinterpret_cast<OSObject *>(fUnderlay.surface)->release();
    fUnderlay = {};
    if (fCursorResource) {
        DroidVMVirtioGpu::cursor(0, 0, 0, 0, 0, true);
        DroidVMVirtioGpu::unref(fCursorResource);
    }
    OSSafeReleaseNULL(fCursorPixels);
    if (fCursorSurface)
        reinterpret_cast<OSObject *>(fCursorSurface)->release();
    fCursorSurface = nullptr;
    if (fHostCursorBuf)
        IOFree(fHostCursorBuf, 128 * 128 * 4);
    fHostCursorBuf = nullptr;
    OSSafeReleaseNULL(fScanoutMap);
    fScanout = nullptr;
}

// Called by IOMobileFramebufferLegacy::start before it creates the default surface and registers the service (it tests bit 0).
bool XnuDisplay::start_hardware()
{
    if (!createDisplayAttributes())
        return false;
    fVBL = IOTimerEventSource::timerEventSource(this, vblFired);
    if (!fVBL || getWorkLoop()->addEventSource(fVBL) != kIOReturnSuccess) {   // the work loop of the family's command gate
        IOLog("XnuDisplay: Failed to create VBL timer\n");
        OSSafeReleaseNULL(fVBL);
        return false;
    }
    fVBL->enable();
    at<uint8_t>(this, kHardwareStarted) = 1;
    PMinit();
    getPlatform()->PMRegisterDevice(getProvider(), this);   // the provider is no power-managed AppleARMIODevice here
    registerPowerDriver(this, gPowerStates, 2);
    // The panel is always there: report it plugged in (the digital out state IOMobileFramebufferGetDigitalOutState answers), as
    // AppleParavirtDisplay does when the host reports its display. Unplugged (0), WindowServer kept this display disabled and composited
    // a virtual one as the main display ("get_hotplug_state - not active").
    hotPlug_notify(1);
    IOLog("XnuDisplay: hardware started\n");
    return true;
}

IOReturn XnuDisplay::stop_hardware_gated()
{
    if (fVBL) {
        fVBL->cancelTimeout();
        getWorkLoop()->removeEventSource(fVBL);
        OSSafeReleaseNULL(fVBL);
    }
    return kIOReturnSuccess;
}

// The next edge of a grid that steps by the refresh period and does not move with the swaps: the vertical blanks of a display
// without any. WindowServer takes its frame clock from the times frames are said to be shown at. Given the moment a swap was
// programmed, it moved its clock by that much each frame, and an app that drew all the time got 100 frames a second of 120.
uint64_t XnuDisplay::nextRefresh() const
{
    uint64_t period;
    nanoseconds_to_absolutetime(1000000000ULL / fRefreshHz, &period);
    const uint64_t now = mach_absolute_time();
    return now - now % period + period;
}

void XnuDisplay::vblFired(OSObject *owner, IOTimerEventSource *)
{
    auto *display = static_cast<XnuDisplay *>(owner);
    uint64_t now = mach_absolute_time(), late = 0;
    if (display->fVBLDue && now > display->fVBLDue)
        absolutetime_to_nanoseconds(now - display->fVBLDue, &late);
    if (late > 20000000) {
        display->fVBLLate++;
        if (late > display->fVBLLateMaxNs)
            display->fVBLLateMaxNs = late;
    }
    display->pollMode();
    display->pollPresenter();
    display->swap_begin_gated();
}

// A new mode is a new display to WindowServer: unplugged, then plugged in with the new timing. The host's words are not
// written at once, so a request counts when seen twice running.
void XnuDisplay::pollMode()
{
    if (!fControl)
        return;
    if (fReplugDue) {
        if (mach_absolute_time() < fReplugDue)
            return;
        fReplugDue = 0;
        fDensity = fNext[2];
        setMode(fNext[0], fNext[1]);
        if (!createDisplayAttributes())
            return;
        IOReturn status = hotPlug_notify(1);
        IOLog("XnuDisplay: mode %ux%u density %u, plugged in (%#x)\n", fNext[0], fNext[1], fNext[2], status);
        return;
    }
    const uint32_t asked[3] = {fControl->wantWidth, fControl->wantHeight, fControl->wantDensity};
    bool settled = asked[0] == fSeen[0] && asked[1] == fSeen[1] && asked[2] == fSeen[2];
    memcpy(fSeen, asked, sizeof(fSeen));
    if (!settled || !memcmp(asked, fTaken, sizeof(fTaken)) ||
        (asked[0] == fVideo.v_width && asked[1] == fVideo.v_height && asked[2] == fDensity) || !asked[0] || !asked[1] ||
        asked[0] > fMaxWidth || asked[1] > fMaxHeight || asked[2] < 1 || asked[2] > 2)
        return;
    memcpy(fTaken, asked, sizeof(fTaken));
    memcpy(fNext, asked, sizeof(fNext));
    IOReturn status = hotPlug_notify(0);
    IOLog("XnuDisplay: mode %ux%u density %u asked, unplugged (%#x)\n", asked[0], asked[1], asked[2], status);
    clock_interval_to_deadline(kReplugMs, kMillisecondScale, &fReplugDue);
}

// 8-bit BGRA, 16-bit half-float RGBA, and 'b3a8': two planes, 10-bit extended-range BGR in 32 bits and 8-bit alpha (QuartzCore's
// four_cc_to_mtl_format: Metal's format 550), what WindowServer draws with a deep framebuffer (CADeviceUseCIF10).
static constexpr uint32_t kFormatBGRA = 'BGRA', kFormatRGhA = 'RGhA', kFormatB3A8 = 'b3a8', kFormatLosslessBGRA = '&BGA';
static constexpr uint32_t kFormat420v = '420v';   // 8-bit Y, then CbCr at half size, video range

// A host program shows the frames while its count of them moves.
void XnuDisplay::pollPresenter()
{
    if (!fControl)
        return;
    uint32_t beat = fControl->presentBeat;
    if (beat != fBeatSeen) {
        fBeatSeen = beat;
        fBeatTicks = fRefreshHz / 2;
        if (fPresenter)
            return;
        fPresenter = true;
    } else if (fPresenter && !--fBeatTicks) {
        fPresenter = false;
    } else {
        return;
    }
    IOLog("XnuDisplay: frames are %s (%llu surfaces handed over so far)\n", fPresenter ? "shown by the host from their surfaces" :
          "copied into the scanout", fPublishes);
    if (fShown)
        fRefreshLeft = kRefreshTicks;
}

void XnuDisplay::releasePublished(Published &slot)
{
    if (!slot.surface)
        return;
    IOFreeData(slot.ranges, slot.count * sizeof(*slot.ranges));
    slot.memory->complete();
    slot.memory->release();
    reinterpret_cast<OSObject *>(slot.surface)->release();
    slot = {};
}

// xnulinux: the frame is the part of the scanout the copy fills. A scaled mode's desktop is smaller than the timing (a
// 1504x940 point mode renders 3008x1880 for the 3840x2400 timing): the copy puts it in the top left corner, and the host
// scales that part to its window, as the pointer's absolute coordinates expect.
void XnuDisplay::publishScanout(bool begin, IOSurface *surface)
{
    if (!fControl)
        return;
    if (begin) {
        uint64_t width = surface ? ioSurfaceWidth(surface) : 0, height = surface ? ioSurfaceHeight(surface) : 0;
        if (!width || width > fVideo.v_width)
            width = fVideo.v_width;
        if (!height || height > fVideo.v_height)
            height = fVideo.v_height;
        fControl->frameSeq = fControl->frameSeq | 1;
        __sync_synchronize();
        fControl->frameID = 0;
        fControl->frameWidth = static_cast<uint32_t>(width);
        fControl->frameHeight = static_cast<uint32_t>(height);
        fControl->frameRowBytes = static_cast<uint32_t>(fVideo.v_rowBytes);
        takeFrameSize(width, height);
        fControl->frameOffset = 0;
        fControl->frameRanges = 0;
        return;
    }
    __sync_synchronize();
    fControl->frameSeq = (fControl->frameSeq | 1) + 1;
}

void XnuDisplay::takeFrameSize(uint64_t width, uint64_t height)
{
    if (width == (fFrameW ? fFrameW : fVideo.v_width) && height == (fFrameH ? fFrameH : fVideo.v_height))
        return;
    fFrameW = static_cast<uint32_t>(width);
    fFrameH = static_cast<uint32_t>(height);
    fCursorSeed = 0;   // the cursor's image again, at the frame's scale, when WindowServer next shows it
    publishDesktopGeometry();
}

// xnulinux: the frame (the desktop) and the display's native format, as the property "XnuDesktopGeometry" (4 x uint32:
// frame width, height, native width, height). WindowServer's direct touch maps a touchscreen onto the native format at the
// mode's backing scale (a 3840x2400 native format at 2x: 1920x1200 points, whatever the timing), so in any smaller mode a
// touch lands outside the desktop the host shows; XnuInput scales its touchscreen's contacts by frame / native from this.
void XnuDisplay::publishDesktopGeometry()
{
    const uint32_t geometry[4] = {fFrameW ? fFrameW : static_cast<uint32_t>(fVideo.v_width), fFrameH ? fFrameH : static_cast<uint32_t>(fVideo.v_height),
                                  fNativeW ? fNativeW : static_cast<uint32_t>(fVideo.v_width),
                                  fNativeH ? fNativeH : static_cast<uint32_t>(fVideo.v_height)};
    if (!memcmp(geometry, fGeometry, sizeof(geometry)))
        return;
    memcpy(fGeometry, geometry, sizeof(geometry));
    if (OSData *data = OSData::withBytes(geometry, sizeof(geometry))) {
        setProperty("XnuDesktopGeometry", data);
        data->release();
    }
}

// Names the surface's own pages as the frame. False: this one is to be copied. xnulinux: of any size, since in a scaled mode
// WindowServer's desktop is smaller or larger than the timing, for the display to scale; the host scales it to its window.
bool XnuDisplay::publish(IOSurface *surface)
{
    uint64_t width = ioSurfaceWidth(surface), height = ioSurfaceHeight(surface), rowBytes = ioSurfaceBytesPerRow(surface);
    uint64_t base = ioSurfaceBaseOffset(surface);
    uint32_t format = ioSurfacePixelFormat(surface);
    IOMemoryDescriptor *memory = ioSurfaceMemory(surface);
    if (format == kFormatLosslessBGRA) {
        if (ioSurfacePlaneCount(surface) < 1 || ioSurfacePlaneBytesPerElement(surface, 0) != 4)
            return false;
        base = ioSurfacePlaneOffset(surface, 0);
        rowBytes = ioSurfacePlaneBytesPerRow(surface, 0);
        format = kFormatBGRA;
    }
    if (!fControl || !memory || format != kFormatBGRA || !width || !height || width > 16384 || height > 16384 || rowBytes < width * 4 ||
        (rowBytes & 3) || (base & 3))
        return false;
    Published *slot = nullptr, *oldest = &fPublished[0];
    for (Published &entry : fPublished) {
        if (entry.surface == surface && entry.memory == memory)
            slot = &entry;
        if (entry.used < oldest->used)
            oldest = &entry;
    }
    if (!slot) {
        const uint64_t length = memory->getLength();
        if (base + (height - 1) * rowBytes + width * 4 > length || memory->prepare() != kIOReturnSuccess)
            return false;
        auto *ranges = static_cast<uint64_t (*)[2]>(IOMallocData(kMaxRanges * sizeof(uint64_t[2])));
        uint32_t count = 0;
        uint64_t lead = 0;
        bool whole = ranges != nullptr;
        for (uint64_t offset = 0; whole && offset < length;) {
            IOByteCount piece = 0;
            addr64_t pa = memory->getPhysicalSegment(offset, &piece, kIOMemoryMapperNone);
            if (!pa || !piece || count == kMaxRanges || (offset && (pa & 0xfff))) {
                whole = false;
                break;
            }
            if (!offset) {   // the host maps whole pages
                lead = pa & 0xfff;
                pa -= lead;
                piece += lead;
            }
            offset += piece - (offset ? 0 : lead);
            if (offset < length && (piece & 0xfff)) {
                whole = false;
                break;
            }
            ranges[count][0] = pa;
            ranges[count++][1] = (piece + 0xfff) & ~0xfffULL;
        }
        if (!whole) {
            if (ranges)
                IOFreeData(ranges, kMaxRanges * sizeof(uint64_t[2]));
            memory->complete();
            return false;
        }
        auto *kept = static_cast<uint64_t (*)[2]>(IOMallocData(count * sizeof(uint64_t[2])));
        if (kept)
            memcpy(kept, ranges, count * sizeof(uint64_t[2]));
        IOFreeData(ranges, kMaxRanges * sizeof(uint64_t[2]));
        if (!kept) {
            memory->complete();
            return false;
        }
        releasePublished(*oldest);
        slot = oldest;
        memory->retain();
        reinterpret_cast<OSObject *>(surface)->retain();
        *slot = {surface, memory, kept, lead, 0, count, ++fPublishedIDs};
        IOLog("XnuDisplay: surface %llux%llu row %llu handed to the host as frame %u: %llu bytes in %u ranges\n", width, height, rowBytes,
              slot->id, length, count);
    }
    slot->used = ++fPublishedClock;
    takeFrameSize(width, height);
    fControl->frameSeq = fControl->frameSeq | 1;
    __sync_synchronize();
    fControl->frameID = slot->id;
    fControl->frameWidth = static_cast<uint32_t>(width);
    fControl->frameHeight = static_cast<uint32_t>(height);
    fControl->frameRowBytes = static_cast<uint32_t>(rowBytes);
    fControl->frameOffset = slot->lead + base;
    fControl->frameRanges = slot->count;
    for (uint32_t i = 0; i < slot->count; i++) {
        fControl->ranges[i].pa = slot->ranges[i][0];
        fControl->ranges[i].len = slot->ranges[i][1];
    }
    __sync_synchronize();
    fControl->frameSeq = (fControl->frameSeq | 1) + 1;
    fPublishes++;
    linux64_fb_notify();   // xnulinux: /dev/xnu-fb takes the frame from the control words now
    return true;
}

void XnuDisplay::setMode(uint32_t width, uint32_t height)
{
    fControl->width = 0;
    fControl->height = 0;
    fVideo.v_width = width;
    fVideo.v_height = height;
    fVideo.v_rowBytes = width * 4UL;
    for (uint32_t y = 0; y < height; y++) {
        auto *row = reinterpret_cast<uint32_t *>(fScanout + y * fVideo.v_rowBytes);
        for (uint32_t x = 0; x < width; x++)
            row[x] = 0xff000000;
    }
    fControl->width = width;
    fControl->height = height;
    publishDesktopGeometry();
}

// AppleParavirtDisplay::clean_queue_gated: whether a queued swap is ready to be programmed.
bool XnuDisplay::clean_queue_gated()
{
    if (at<IOMFBSwapIORequest *>(this, gIOMFB->currentSwap) || !at<IOMFBSwapIORequest *>(this, gIOMFB->swapQueueFirst))
        return false;
    if (dropObsoleteSwaps_gated())
        return false;
    dropNoOpSwaps_gated();
    dropAbortedSwaps_gated(false);
    dropDummySwaps_gated();
    return at<IOMFBSwapIORequest *>(this, gIOMFB->swapQueueFirst) != nullptr;
}

// AppleParavirtDisplay::swap_begin_gated: the family calls it when a swap is submitted, the VBL timer every refresh.
IOReturn XnuDisplay::swap_begin_gated()
{
    if (!fVBL)
        return kIOReturnNotReady;
    fVBL->cancelTimeout();
    uint64_t frames = fFrames;
    while (clean_queue_gated()) {
        IOMFBSwapIORequest *swap = at<IOMFBSwapIORequest *>(this, gIOMFB->swapQueueFirst);
        at<IOMFBSwapIORequest *>(this, gIOMFB->currentSwap) = swap;
        if (fControl)   // before the swap completes
            fControl->frameSubmits = fControl->frameSubmits + 1;
        iomfbUpdateSwapInfoState(this, swap, 2);
        IOMFBSwapIORequest *next = at<IOMFBSwapIORequest *>(swap, gIOMFB->swapNext);
        IOMFBSwapIORequest **prev = at<IOMFBSwapIORequest **>(swap, gIOMFB->swapPrev);
        if (next)
            at<IOMFBSwapIORequest **>(next, gIOMFB->swapPrev) = prev;
        else
            at<IOMFBSwapIORequest **>(this, gIOMFB->swapQueueLast) = prev;
        *prev = next;
        if ((at<uint32_t>(swap, gIOMFB->swapDropReasons) & ~8u) == 0) {
            program_hardware_gated();
        } else {
            dropSwap_gated(swap, false);
            fDropped++;
        }
    }
    if (fControl && !at<IOMFBSwapIORequest *>(this, gIOMFB->swapQueueFirst)) {
        // every swap taken is done: the frame named is the one on screen unless the copy thread still has one to name
        IOLockLock(fCopyLock);
        fProgrammedSerial = fControl->frameSubmits;
        if (!fCopyNext && !fCopying)
            fControl->frameSerial = fProgrammedSerial;
        IOLockUnlock(fCopyLock);
    }
    if (fFrames == frames && fShown && fRefreshLeft) {
        unsigned elapsed = kRefreshTicks - --fRefreshLeft;
        if (!(elapsed & (elapsed - 1)) || !fRefreshLeft)
            requestCopy(fShown, true);
    } else if (fFrames == frames && fShown && fGpu.ready() && fTicks % fRefreshHz == 0) {
        // A still screen sends nothing, and the app's window (re)created meanwhile (the activity resumed, rotated) stayed black:
        // flush the surface on screen once a second, a single command when the host scans it out.
        requestCopy(fShown, true);
    }
    if (at<IOMFBSwapIORequest *>(this, gIOMFB->swapQueueFirst))
        fStalled++;
    if (++fTicks % (10 * fRefreshHz) == 0 && fSubmitted + fFrames + fDropped + fStalled != fReported) {   // about every 10 s while swaps arrive
        fReported = fSubmitted + fFrames + fDropped + fStalled;
        // The figures of a smooth interval say nothing new and filled the host log every 10 s while the screen changed: log
        // them only when the interval had trouble (a swap dropped or stalled, a frame gap, late GPU work or pixels, a late
        // wakeup or VBL tick), or always with xnudisplay-stats=1.
        bool show = fStatsAlways || fDropped + fStalled != fReportedTrouble || fHitches || fGpuLate || fSeedLate || fWakeLate || fVBLLate;
        fReportedTrouble = fDropped + fStalled;
        if (show)
            IOLog("XnuDisplay: %llu swaps submitted, %llu shown, %llu dropped, %llu ticks stalled (current %p), last frame %llu lit centre %#llx; "
              "%llu copies mean %llu us (prepare %llu read %llu convert %llu write %llu) max %llu us, %llu waits released\n",
              fSubmitted, fFrames, fDropped, fStalled, at<IOMFBSwapIORequest *>(this, gIOMFB->currentSwap), fLastLit, fLastCenter,
              fCopies, fCopies ? fCopyNs / fCopies / 1000 : 0, fCopies ? fPrepareNs / fCopies / 1000 : 0,
              fCopies ? fReadNs / fCopies / 1000 : 0, fCopies ? fConvertNs / fCopies / 1000 : 0, fCopies ? fWriteNs / fCopies / 1000 : 0,
              fCopyMaxNs / 1000, fWaitReleased);
        if (show && fCopiesSkipped)
            IOLog("XnuDisplay: %llu copies skipped for newer ones\n", fCopiesSkipped);
        if (show && fFlushes)
            IOLog("XnuDisplay: %llu virtio-gpu flushes mean %llu us max %llu us, %llu commands; %llu frame gaps of 50-500 ms, longest %llu ms\n",
                  fFlushes, fFlushNs / fFlushes / 1000, fFlushMaxNs / 1000, fGpu.commands(), fHitches, fFrameGapMaxNs / 1000000);
        if (show && fCursorUpdates)
            IOLog("XnuDisplay: cursor %ux%u, %llu image updates, %llu moves, position %d,%d\n",
                fCursorWidth, fCursorHeight, fCursorUpdates, fCursorMoves, fCursorOffsetX, fCursorOffsetY);
        if (show)
            IOLog("XnuDisplay: at most %llu frames in a second\n", fPeakFps);
        if (fSeedWaits) {
            if (show)
                IOLog("XnuDisplay: %llu waits for a frame's pixels mean %llu us max %llu us, %llu not seen\n", fSeedWaits,
                  fSeedWaitNs / fSeedWaits / 1000, fSeedWaitMaxNs / 1000, fSeedLate);
            fSeedWaits = fSeedWaitNs = fSeedWaitMaxNs = fSeedLate = 0;
        }
        if (show && fFenceWaits)
            IOLog("XnuDisplay: %llu swaps from submit to programmed mean %llu us max %llu us\n", fFenceWaits,
                  fFenceWaitNs / fFenceWaits / 1000, fFenceWaitMaxNs / 1000);
        fFenceWaits = fFenceWaitNs = fFenceWaitMaxNs = 0;
        if (show && fGpuWaits)
            IOLog("XnuDisplay: %llu frames waited for their GPU work, mean %llu us max %llu us, %llu given up\n", fGpuWaits,
                  fGpuWaitNs / fGpuWaits / 1000, fGpuWaitMaxNs / 1000, fGpuLate);
        fGpuWaits = fGpuWaitNs = fGpuWaitMaxNs = fGpuLate = 0;
        fPeakFps = 0;
        if (show)
            IOLog("XnuDisplay: scheduling: %llu copy wakeups over 20 ms (longest %llu ms), %llu VBL ticks over 20 ms late (latest by %llu ms)\n",
              fWakeLate, fWakeMaxNs / 1000000, fVBLLate, fVBLLateMaxNs / 1000000);
        fFlushes = fFlushNs = fFlushMaxNs = fHitches = fFrameGapMaxNs = 0;
        fWakeLate = fWakeMaxNs = fVBLLate = fVBLLateMaxNs = 0;
        fCopies = fCopyNs = fCopyMaxNs = fPrepareNs = fReadNs = fConvertNs = fWriteNs = 0;
    }
    fVBLDue = nextRefresh();
    return fVBL->wakeAtTime(fVBLDue);
}

// CoreAnimation asks swap_wait, without blocking, whether its last swaps are done before it composes the next frame
// (IOMFBDisplay::can_update_); after three swaps WindowServer found the display unready for good.
// The family answers kIOReturnBusy for the last completed swap (lastCompletedSwap, swap_complete_gated) as long as no later one replaces it: a
// display controller is still scanning out its surface (swap_wait_gated 0x...d3dc). Here the swap's surface was copied to the
// scanout when it was programmed, so it is free; WindowServer, told it is busy, waited for its next display update to ask again,
// and the screen updated at about 10 frames a second however little it drew.
IOReturn XnuDisplay::swap_wait(IOMobileFramebufferUserClient *client, unsigned int swapID, unsigned int options, unsigned int timeout)
{
    IOReturn result = IOMobileFramebufferLegacy::swap_wait(client, swapID, options, timeout);
    if (result == kIOReturnBusy && (options & 0x7fffffffu) == 0 && swapID == at<uint32_t>(this, gIOMFB->lastCompletedSwap)) {
        fWaitReleased++;
        return kIOReturnSuccess;
    }
    if (result != kIOReturnSuccess && (++fWaitFailures <= 20 || fWaitFailures % 1000 == 0))
        IOLog("XnuDisplay: swap_wait(%u, 0x%x, %u) = 0x%x (%llu failures): last completed %u power %u/%u powered %u started 0x%x "
              "current %p queue %p\n", swapID, options, timeout, result, fWaitFailures, at<uint32_t>(this, gIOMFB->lastCompletedSwap),
              at<uint32_t>(this, gIOMFB->systemPowerState), at<uint32_t>(this, gIOMFB->apiPowerState), at<uint32_t>(this, gIOMFB->hardwarePowered), at<uint8_t>(this, kHardwareStarted),
              at<IOMFBSwapIORequest *>(this, gIOMFB->currentSwap), at<IOMFBSwapIORequest *>(this, gIOMFB->swapQueueFirst));
    return result;
}

// Diagnostic: when each swap arrives. The family holds a swap until the GPU has written its surfaces (swap_apply_fences_gated:
// IOSurface::createFence on each layer), so submit -> programmed is how long the swap waited for its frame's GPU work.
IOReturn XnuDisplay::swap_submit(IOMFBSwapRec *rec, IOUserClient *client, unsigned int *out)
{
    if (rec)
    {
        // the swap's ID: IOMFBSwapRec ABI 2 (macOS 27.3) has it at 0xd8 (ABI 1 had it at 0x98)
        const uint32_t id = *reinterpret_cast<const uint32_t *>(reinterpret_cast<const uint8_t *>(rec) + 0xd8);
        fSubmitTime[id % 16] = mach_absolute_time();
        fSubmitWork[id % 16] = droidvm_virtgpu_submitted();
    }
    return IOMobileFramebufferLegacy::swap_submit(rec, client, out);
}

// AppleParavirtDisplay::do_power_state_change_gated: the display is on while both the system and WindowServer (setAPIPowerState)
// want it on; each change goes to WindowServer as a power state notification, which CoreAnimation waits for before it swaps.
IOReturn XnuDisplay::do_power_state_change_gated()
{
    bool on = at<uint32_t>(this, gIOMFB->systemPowerState) && at<uint32_t>(this, gIOMFB->apiPowerState);
    if (on == fDisplayOn)
        return kIOReturnSuccess;
    fDisplayOn = on;
    at<uint32_t>(this, gIOMFB->hardwarePowered) = on;
    IOLog("XnuDisplay: display %s\n", on ? "on" : "off");
    powerstate_notify(true, on);
    return kIOReturnSuccess;
}

// AppleParavirtDisplay's private parameter -1 carries timestamp, x, y and visibility in four uint64_t words.
IOReturn XnuDisplay::set_parameter(IOMFBParameterName name, const unsigned long long *values, unsigned int count)
{
    if (static_cast<uint32_t>(name) != UINT32_MAX)
        return IOMobileFramebufferLegacy::set_parameter(name, values, count);
    if (count != 4 || !values)
        return kIOReturnBadArgument;
    fCursorX = static_cast<uint16_t>(values[1]);
    fCursorY = static_cast<uint16_t>(values[2]);
    bool changed = fCursorVisible != !!values[3];
    fCursorVisible = !!values[3];
    fCursorMoves++;
    if (!fGpu.ready()) {
        int32_t cx = fCursorX + fCursorOffsetX + static_cast<int32_t>(fCursorCropX);
        int32_t cy = fCursorY + fCursorOffsetY + static_cast<int32_t>(fCursorCropY);
        linux64_fb_cursor(0, 0, frameX(cx), frameY(cy), (fCursorVisible ? 1u : 0u) | 2u, nullptr);
        return kIOReturnSuccess;
    }
    return moveCursor(changed);
}

IOReturn XnuDisplay::moveCursor(bool image)
{
    if (!fCursorResource)
        return kIOReturnSuccess;
    // WindowServer positions the cursor in the physical display mode, while its desktop surface can be scaled (e.g.
    // 1344x756 -> 1920x1080). Android overlays the cursor in scanout-buffer coordinates. The glyph is already at source scale.
    int32_t x = fCursorX + fCursorOffsetX, y = fCursorY + fCursorOffsetY;
    if (fShown) {
        x = static_cast<int64_t>(x) * static_cast<int64_t>(ioSurfaceWidth(fShown)) / static_cast<int64_t>(fVideo.v_width);
        y = static_cast<int64_t>(y) * static_cast<int64_t>(ioSurfaceHeight(fShown)) / static_cast<int64_t>(fVideo.v_height);
    }
    x += fCursorCropX;
    y += fCursorCropY;
    IOReturn status = DroidVMVirtioGpu::cursor(fCursorVisible ? fCursorResource : 0,
        x, y, 0, 0, image || !fCursorVisible);
    if (status)
        IOLog("XnuDisplay: cursor command failed %#x\n", status);
    return status;
}

void XnuDisplay::updateCursor(IOSurface *surface, int32_t x, int32_t y)
{
    if (!surface) {
        fCursorVisible = false;
        if (!fGpu.ready()) {
            linux64_fb_cursor(0, 0, 0, 0, 0, nullptr);
            return;
        }
        moveCursor(true);
        return;
    }
    uint32_t width = ioSurfaceWidth(surface), height = ioSurfaceHeight(surface);
    IOMemoryDescriptor *memory = ioSurfaceMemory(surface);
    if (!memory || ioSurfacePixelFormat(surface) != 'BGRA' || !width || !height || width > 256 || height > 256)
        return;
    fCursorOffsetX = x;
    fCursorOffsetY = y;
    uint32_t seed = ioSurfaceUnlockSeed(surface);
    if (surface == fCursorSurface && seed == fCursorSeed) {
        bool hidden = !fCursorVisible;
        fCursorVisible = true;
        fCursorMoves++;
        if (!fGpu.ready()) {
            int32_t cx = fCursorX + fCursorOffsetX + static_cast<int32_t>(fCursorCropX);
            int32_t cy = fCursorY + fCursorOffsetY + static_cast<int32_t>(fCursorCropY);
            linux64_fb_cursor(0, 0, frameX(cx), frameY(cy), 1u | 2u, nullptr);
            return;
        }
        moveCursor(hidden);
        return;
    }
    if (!fGpu.ready()) {
        constexpr uint32_t kMaxCur = 128;
        if (!fHostCursorBuf) {
            fHostCursorBuf = static_cast<uint8_t *>(IOMalloc(kMaxCur * kMaxCur * 4));
            if (!fHostCursorBuf)
                return;
        }
        IOOptionBits opts = kIOMapAnywhere | kIOMapReadOnly | (fCachedSurface ? kIOMapCopybackCache : 0);
        IOMemoryMap *map = memory->createMappingInTask(kernel_task, 0, opts);
        if (!map)
            return;
        const uint8_t *source = reinterpret_cast<const uint8_t *>(map->getVirtualAddress()) + ioSurfaceBaseOffset(surface);
        uint64_t stride = ioSurfaceBytesPerRow(surface);
        uint32_t left = width, top = height, right = 0, bottom = 0;
        for (uint32_t row = 0; row < height; row++) {
            for (uint32_t col = 0; col < width; col++) {
                if (source[row * stride + col * 4 + 3]) {
                    if (col < left) left = col;
                    if (col > right) right = col;
                    if (row < top) top = row;
                    if (row > bottom) bottom = row;
                }
            }
        }
        if (left > right || top > bottom) {
            map->release();
            fCursorVisible = false;
            linux64_fb_cursor(0, 0, 0, 0, 0, nullptr);
        } else {
            const uint32_t sw = right - left + 1, sh = bottom - top + 1;   // in the timing's pixels
            uint32_t cw = static_cast<uint32_t>(frameX(static_cast<int32_t>(sw))), ch = static_cast<uint32_t>(frameY(static_cast<int32_t>(sh)));
            if (!cw) cw = 1;
            if (!ch) ch = 1;
            if (cw > kMaxCur) cw = kMaxCur;
            if (ch > kMaxCur) ch = kMaxCur;
            if (cw == sw && ch == sh) {
                for (uint32_t row = 0; row < ch; row++)
                    memcpy(fHostCursorBuf + row * cw * 4, source + (row + top) * stride + left * 4, cw * 4);
            } else {   // a scaled mode: the frame's pixels, nearest sample
                for (uint32_t row = 0; row < ch; row++) {
                    const uint8_t *line = source + (top + row * sh / ch) * stride + left * 4;
                    for (uint32_t col = 0; col < cw; col++)
                        memcpy(fHostCursorBuf + (row * cw + col) * 4, line + (col * sw / cw) * 4, 4);
                }
            }
            map->release();
            int32_t hotX = frameX(-x - static_cast<int32_t>(left));
            int32_t hotY = frameY(-y - static_cast<int32_t>(top));
            if (hotX < 0) hotX = 0;
            if (hotX >= static_cast<int32_t>(cw)) hotX = static_cast<int32_t>(cw) - 1;
            if (hotY < 0) hotY = 0;
            if (hotY >= static_cast<int32_t>(ch)) hotY = static_cast<int32_t>(ch) - 1;
            fCursorWidth = cw;
            fCursorHeight = ch;
            fCursorCropX = left;
            fCursorCropY = top;
            fCursorVisible = true;
            fCursorUpdates++;
            linux64_fb_cursor(cw, ch, hotX, hotY, 1, fHostCursorBuf);
            linux64_fb_cursor(0, 0, frameX(fCursorX + fCursorOffsetX + static_cast<int32_t>(left)),
                              frameY(fCursorY + fCursorOffsetY + static_cast<int32_t>(top)), 1u | 2u, nullptr);
        }
        reinterpret_cast<OSObject *>(surface)->retain();
        if (fCursorSurface)
            reinterpret_cast<OSObject *>(fCursorSurface)->release();
        fCursorSurface = surface;
        fCursorSeed = seed;
        return;
    }
    // The Android app displays a 64x64 cursor view. macOS supplies a 128x128 canvas with the glyph inside transparent padding;
    // send the glyph at its original pixel scale and account for the removed padding in its position.
    constexpr uint32_t cursorSize = 64;
    if (!fCursorResource) {
        OSSafeReleaseNULL(fCursorPixels);
        fCursorPixels = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
            static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) | kIODirectionInOut, cursorSize * cursorSize * 4, 0xfffffffffffff000ULL);
        if (!fCursorPixels)
            return;
        uint32_t id = DroidVMVirtioGpu::resourceId();
        struct { VirtioGpuHeader h; uint32_t id, format, width, height; }
            create = {{0x101, 0, 0, 0, 0, {}}, id, 1 /* B8G8R8A8_UNORM */, cursorSize, cursorSize};
        if (fGpu.command(&create, sizeof(create)))
            return;
        IOByteCount length;
        VirtioGpuEntry entry = {fCursorPixels->getPhysicalSegment(0, &length), cursorSize * cursorSize * 4, 0};
        struct { VirtioGpuHeader h; uint32_t id, count; } attach = {{0x106, 0, 0, 0, 0, {}}, id, 1};
        if (fGpu.command(&attach, sizeof(attach), &entry, sizeof(entry))) {
            DroidVMVirtioGpu::unref(id);
            return;
        }
        fCursorResource = id;
        fCursorWidth = cursorSize;
        fCursorHeight = cursorSize;
    }
    IOMemoryMap *map = memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
    if (!map)
        return;
    const uint8_t *source = reinterpret_cast<const uint8_t *>(map->getVirtualAddress()) + ioSurfaceBaseOffset(surface);
    uint32_t left = width, top = height;
    uint64_t stride = ioSurfaceBytesPerRow(surface);
    for (uint32_t row = 0; row < height; row++)
        for (uint32_t column = 0; column < width; column++)
            if (source[row * stride + column * 4 + 3]) {
                if (column < left) left = column;
                if (row < top) top = row;
            }
    auto *pixels = static_cast<uint8_t *>(fCursorPixels->getBytesNoCopy());
    bzero(pixels, cursorSize * cursorSize * 4);
    uint32_t copyWidth = width - left < cursorSize ? width - left : cursorSize;
    uint32_t copyHeight = height - top < cursorSize ? height - top : cursorSize;
    for (uint32_t row = 0; row < copyHeight; row++)
        memcpy(pixels + row * cursorSize * 4, source + (row + top) * stride + left * 4, copyWidth * 4);
    map->release();
    fCursorCropX = left;
    fCursorCropY = top;
    struct { VirtioGpuHeader h; VirtioGpuRect rect; uint64_t offset; uint32_t id, padding; }
        transfer = {{0x105, 0, 0, 0, 0, {}}, {0, 0, cursorSize, cursorSize}, 0, fCursorResource, 0};
    if (fGpu.command(&transfer, sizeof(transfer)))
        return;
    reinterpret_cast<OSObject *>(surface)->retain();
    if (fCursorSurface)
        reinterpret_cast<OSObject *>(fCursorSurface)->release();
    fCursorSurface = surface;
    fCursorSeed = seed;
    fCursorVisible = true;
    fCursorUpdates++;
    moveCursor(true);
}

// Show the desktop and cursor layers independently, then complete the swap.
void XnuDisplay::program_hardware_gated()
{
    IOMFBSwapIORequest *swap = at<IOMFBSwapIORequest *>(this, gIOMFB->currentSwap);
    uint64_t &submitted = fSubmitTime[at<uint32_t>(swap, gIOMFB->swapID) % 16];
    const uint64_t work = fSubmitWork[at<uint32_t>(swap, gIOMFB->swapID) % 16];
    if (submitted) {
        uint64_t waited = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - submitted, &waited);
        submitted = 0;
        fFenceWaits++;
        fFenceWaitNs += waited;
        if (waited > fFenceWaitMaxNs)
            fFenceWaitMaxNs = waited;
    }
    // Layer 1 is the independent cursor. The largest surface is the desktop; cursor-only swaps leave its scanout unchanged.
    uint8_t layers = at<uint8_t>(swap, gIOMFB->swapLayers);
    if (layers & 2)
        updateCursor(at<IOSurface *>(swap, gIOMFB->swapMainSurface + 8), at<int32_t>(swap, 97), at<int32_t>(swap, 101));
    if (layers & 4) {
        IOSurface *video = at<IOSurface *>(swap, gIOMFB->swapMainSurface + 16);
        if (video && ioSurfacePixelFormat(video) != kFormat420v)
            video = nullptr;
        if (video)
            reinterpret_cast<OSObject *>(video)->retain();
        if (fUnderlay.surface)
            reinterpret_cast<OSObject *>(fUnderlay.surface)->release();
        fUnderlay.surface = video;
        for (unsigned i = 0; i < 4; i++) {
            fUnderlay.source[i] = at<int32_t>(swap, kSwapSourceRects + 32 + 4 * i) >> 8;
            fUnderlay.target[i] = at<int32_t>(swap, kSwapTargetRects + 32 + 4 * i) >> 8;
        }
    }
    IOSurface *surface = nullptr;
    uint64_t area = 0, shape = layers;
    for (unsigned layer = 0; layer < kSwapLayerCount; layer++) {
        IOSurface *candidate = (layers >> layer & 1) ? at<IOSurface *>(swap, gIOMFB->swapMainSurface + 8 * layer) : nullptr;
        if (!candidate)
            continue;
        uint64_t width = ioSurfaceWidth(candidate), height = ioSurfaceHeight(candidate);
        shape = shape * 31 + width * 65537 + height;
        if (width * height > area && ioSurfacePixelFormat(candidate) != kFormat420v) {
            area = width * height;
            surface = candidate;
        }
    }
    if (!surface && (layers & 4) && fShown) {   // the video alone changed: the desktop on screen, over it
        surface = fShown;
        area = ioSurfaceWidth(surface) * ioSurfaceHeight(surface);
    }
    if (shape != fLayerShape) {   // bring-up: each new combination of layers
        fLayerShape = shape;
        IOLog("XnuDisplay: swap layers %#x:", layers);
        for (unsigned layer = 0; layer < kSwapLayerCount; layer++) {
            IOSurface *candidate = (layers >> layer & 1) ? at<IOSurface *>(swap, gIOMFB->swapMainSurface + 8 * layer) : nullptr;
            if (candidate)
                IOLog(" %u: %llux%llu %#x", layer, ioSurfaceWidth(candidate), ioSurfaceHeight(candidate), ioSurfacePixelFormat(candidate));
        }
        IOLog("\n");
    }
    if (surface && area * 4 >= static_cast<uint64_t>(fVideo.v_width) * fVideo.v_height) {   // a quarter of the screen at least
        if (!fFrames++)   // WindowServer's first frame: the verbose boot console stops drawing over the framebuffer (it goes to serial)
            PE_initialize_console(nullptr, kPEDisableScreen);
        uint64_t now = mach_absolute_time(), gap = 0;
        if (fLastFrameTime)
            absolutetime_to_nanoseconds(now - fLastFrameTime, &gap);
        fLastFrameTime = now;
        uint64_t second = 0;
        absolutetime_to_nanoseconds(now - fSecondStart, &second);
        if (second >= 1000000000) {
            if (fSecondFrames > fPeakFps)
                fPeakFps = fSecondFrames;
            fSecondStart = now;
            fSecondFrames = 0;
        }
        fSecondFrames++;
        if (gap >= 50000000 && gap < 500000000) {
            fHitches++;
            if (gap > fFrameGapMaxNs)
                fFrameGapMaxNs = gap;
        }
        requestCopy(surface, false, work);
        if (surface != fShown) {
            reinterpret_cast<OSObject *>(surface)->retain();
            if (fShown)
                reinterpret_cast<OSObject *>(fShown)->release();
            fShown = surface;
        }
        fRefreshLeft = kRefreshTicks;
    }
    swap_complete_gated();
}

// A half float's value in [0, 1] as a byte, in integer arithmetic (no floating point in the kernel).
static uint8_t halfToByte(uint16_t half)
{
    unsigned exponent = (half >> 10) & 31, mantissa = half & 1023;
    if (half & 0x8000 || (exponent == 31 && mantissa))   // negative or NaN
        return 0;
    if (exponent >= 15)                                  // 1.0 and above
        return 255;
    uint32_t scaled = (exponent ? 1024 + mantissa : mantissa) * 255;   // value * 255 = scaled * 2^(exponent - 25), subnormals 2^-24
    unsigned shift = exponent ? 25 - exponent : 24;
    return static_cast<uint8_t>((scaled + (1u << (shift - 1))) >> shift);
}

void XnuDisplay::requestCopy(IOSurface *surface, bool refresh, uint64_t work)
{
    reinterpret_cast<OSObject *>(surface)->retain();
    IOLockLock(fCopyLock);
    IOSurface *skipped = fCopyNext;
    if (skipped && refresh && !fCopyRefresh) {   // a swap's surface waiting is newer than the one on screen
        IOLockUnlock(fCopyLock);
        reinterpret_cast<OSObject *>(surface)->release();
        return;
    }
    IOSurface *skippedUnder = fCopyUnderlay.surface;
    fCopyUnderlay = fUnderlay;
    if (fUnderlay.surface)
        reinterpret_cast<OSObject *>(fUnderlay.surface)->retain();
    fCopyNext = surface;
    fCopyRefresh = refresh;
    fCopyWork = work;
    if (!skipped)
        fCopyRequestTime = mach_absolute_time();
    IOLockWakeup(fCopyLock, &fCopyNext, true);
    IOLockUnlock(fCopyLock);
    if (skipped) {
        fCopiesSkipped++;
        reinterpret_cast<OSObject *>(skipped)->release();
    }
    if (skippedUnder)
        reinterpret_cast<OSObject *>(skippedUnder)->release();
}

void XnuDisplay::copyThreadMain(void *owner, wait_result_t)
{
    static_cast<XnuDisplay *>(owner)->copyLoop();
    thread_terminate(current_thread());
}

void XnuDisplay::copyLoop()
{
    IOLockLock(fCopyLock);
    while (!fCopyStop) {
        IOSurface *surface = fCopyNext;
        if (!surface) {
            IOLockSleep(fCopyLock, &fCopyNext, THREAD_UNINT);
            continue;
        }
        // WindowServer swaps several times for a frame the host shows once: composite the newest swap, once a frame of the host
        if (fCopyUnderlay.surface && fPresenter && fControl && fControl->presentBeat == fUnderlayBeat && fUnderlayHeld < 50) {
            fUnderlayHeld++;
            AbsoluteTime deadline;
            clock_interval_to_deadline(1, kMillisecondScale, &deadline);
            IOLockSleepDeadline(fCopyLock, &fUnderlayBeat, deadline, THREAD_UNINT);
            continue;
        }
        fUnderlayHeld = 0;
        if (fControl)
            fUnderlayBeat = fControl->presentBeat;
        bool refresh = fCopyRefresh;
        const uint64_t work = fCopyWork;
        const Underlay under = fCopyUnderlay;
        fCopyNext = nullptr;
        fCopyUnderlay = {};
        fCopying = true;
        uint64_t waited = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - fCopyRequestTime, &waited);
        IOLockUnlock(fCopyLock);
        if (waited > 20000000) {
            fWakeLate++;
            if (waited > fWakeMaxNs)
                fWakeMaxNs = waited;
        }
        if (!droidvm_virtgpu_finished(work)) {
            const uint64_t begin = mach_absolute_time();
            const bool drawn = droidvm_virtgpu_wait_finished(work, 200000);
            uint64_t took = 0;
            absolutetime_to_nanoseconds(mach_absolute_time() - begin, &took);
            fGpuWaits++;
            fGpuWaitNs += took;
            if (took > fGpuWaitMaxNs)
                fGpuWaitMaxNs = took;
            if (!drawn)
                fGpuLate++;
        }
        const bool composite = under.surface && composites(surface, under);
        if ((refresh ? !framePending(surface) : awaitFrame(surface)) &&
            (composite || (!scanOut(surface) && !(fPresenter && publish(surface))))) {
            publishScanout(true, surface);
            copySurface(surface, refresh, composite ? &under : nullptr);
            publishScanout(false);
        }
        reinterpret_cast<OSObject *>(surface)->release();
        if (under.surface)
            reinterpret_cast<OSObject *>(under.surface)->release();
        IOLockLock(fCopyLock);
        fCopying = false;
        if (fControl && !(fCopyNext && !fCopyRefresh))
            fControl->frameSerial = fProgrammedSerial;
    }
    fCopyThreadDone = true;
    IOLockWakeup(fCopyLock, &fCopyThreadDone, false);
    IOLockUnlock(fCopyLock);
}

bool XnuDisplay::framePending(IOSurface *surface)
{
    uint32_t unused = 0;
    OSObject *value = ioSurfaceCopyValue(surface, "XnuDisplayPending", &unused);
    const bool pending = value == kOSBooleanTrue;
    OSSafeReleaseNULL(value);
    return pending;
}

// Wait until the frame of a swap is in its surface. False: a newer swap came first, this one is not shown.
bool XnuDisplay::awaitFrame(IOSurface *surface)
{
    // The surface itself says whether it carries the value, at every swap: a surface of a new WindowServer can come with
    // the id of one that is gone.
    if (fSeedFence) {
        uint32_t unused = 0;
        OSObject *value = ioSurfaceCopyValue(surface, "XnuDisplayFence", &unused);
        if (value != kOSBooleanTrue)
            ioSurfaceSetValue(surface, "XnuDisplayFence", kOSBooleanTrue, &unused);
        OSSafeReleaseNULL(value);
    }
    if (!framePending(surface))
        return true;
    const uint64_t begin = mach_absolute_time();
    uint64_t ns = 0;
    bool pending = true, newer = false;
    IOLockLock(fCopyLock);
    while (!fCopyStop && (pending = framePending(surface)) && !(newer = fCopyNext && !fCopyRefresh) && ns < 100000000) {
        AbsoluteTime deadline;
        clock_interval_to_deadline(250, kMicrosecondScale, &deadline);
        IOLockSleepDeadline(fCopyLock, &fCopyNext, deadline, THREAD_UNINT);
        absolutetime_to_nanoseconds(mach_absolute_time() - begin, &ns);
    }
    IOLockUnlock(fCopyLock);
    absolutetime_to_nanoseconds(mach_absolute_time() - begin, &ns);
    fSeedWaits++;
    fSeedWaitNs += ns;
    if (ns > fSeedWaitMaxNs)
        fSeedWaitMaxNs = ns;
    if (pending)
        fSeedLate++;
    return !(pending && newer);
}

// The kernel address of a surface's memory, kept prepared and mapped for the next copies.
const uint8_t *XnuDisplay::surfaceBytes(IOSurface *surface, IOMemoryDescriptor *memory)
{
    SurfaceMap *slot = &fSurfaceMaps[0];
    for (SurfaceMap &entry : fSurfaceMaps) {
        if (entry.surface == surface && entry.memory == memory) {
            entry.used = ++fSurfaceMapClock;
            return reinterpret_cast<const uint8_t *>(entry.map->getVirtualAddress());
        }
        if (entry.used < slot->used)
            slot = &entry;
    }
    if (slot->surface) {
        slot->map->release();
        slot->memory->complete();
        slot->memory->release();
        reinterpret_cast<OSObject *>(slot->surface)->release();
        *slot = {};
    }
    if (memory->prepare() != kIOReturnSuccess)
        return nullptr;
    IOMemoryMap *map = memory->createMappingInTask(kernel_task, 0,
        kIOMapAnywhere | kIOMapReadOnly | (fCachedSurface ? kIOMapCopybackCache : 0));
    if (!map) {
        memory->complete();
        return nullptr;
    }
    memory->retain();
    reinterpret_cast<OSObject *>(surface)->retain();
    *slot = {surface, memory, map, ++fSurfaceMapClock};
    return reinterpret_cast<const uint8_t *>(map->getVirtualAddress());
}

void XnuDisplay::stopCopies()
{
    if (!fCopyLock)
        return;
    IOLockLock(fCopyLock);
    fCopyStop = true;
    IOLockWakeup(fCopyLock, &fCopyNext, true);
    while (!fCopyThreadDone)
        IOLockSleep(fCopyLock, &fCopyThreadDone, THREAD_UNINT);
    IOSurface *left = fCopyNext, *leftUnder = fCopyUnderlay.surface;
    fCopyNext = nullptr;
    fCopyUnderlay = {};
    IOLockUnlock(fCopyLock);
    if (left)
        reinterpret_cast<OSObject *>(left)->release();
    if (leftUnder)
        reinterpret_cast<OSObject *>(leftUnder)->release();
    IOLockFree(fCopyLock);
    fCopyLock = nullptr;
}

void XnuDisplay::releaseSurfaceMaps()
{
    for (SurfaceMap &entry : fSurfaceMaps) {
        if (!entry.surface)
            continue;
        entry.map->release();
        entry.memory->complete();
        entry.memory->release();
        reinterpret_cast<OSObject *>(entry.surface)->release();
        entry = {};
    }
}

// virtio-gpu formats: crosvm's B8G8R8X8, and its half-float RGBA ('RGhA', DRM_FORMAT_ABGR16161616F on the host).
static constexpr uint32_t kVirtioFormatBGRX = 2, kVirtioFormatRGhA = 0x52476841;

bool XnuDisplay::releaseResource(ScanoutResource &resource)
{
    if (!resource.surface)
        return true;
    struct {VirtioGpuHeader h; uint32_t id, padding;} unref = {{0x102, 0, 0, 0, 0, {}}, resource.id, 0};
    if (fGpu.command(&unref, sizeof(unref)))
        return false;   // the host may still read the pages: they stay prepared
    if (fScanoutResource == resource.id)
        fScanoutResource = 0;
    resource.memory->complete();
    reinterpret_cast<OSObject *>(resource.surface)->release();
    resource = {};
    return true;
}

// The blob resource of a surface: its pages as a guest-handle blob (RESOURCE_CREATE_BLOB, VIRTIO_GPU_BLOB_MEM_GUEST).
XnuDisplay::ScanoutResource *XnuDisplay::scanoutResource(IOSurface *surface, uint32_t format)
{
    uint64_t width = ioSurfaceWidth(surface), height = ioSurfaceHeight(surface), stride = ioSurfaceBytesPerRow(surface);
    uint64_t offset = ioSurfaceBaseOffset(surface);
    IOMemoryDescriptor *memory = ioSurfaceMemory(surface);
    for (ScanoutResource &resource : fResources) {
        if (resource.surface == surface && resource.memory == memory && resource.format == format && resource.width == width &&
            resource.height == height && resource.stride == stride && resource.offset == offset) {
            resource.used = ++fResourceClock;
            return &resource;
        }
    }
    ScanoutResource *slot = nullptr;   // a free one, else the least recently used one not on screen
    for (ScanoutResource &resource : fResources) {
        if (!resource.surface) {
            slot = &resource;
            break;
        }
        if (resource.id != fScanoutResource && (!slot || resource.used < slot->used))
            slot = &resource;
    }
    if (!slot || !releaseResource(*slot))
        return nullptr;
    uint64_t pixelBytes = format == kVirtioFormatRGhA ? 8 : 4;
    uint64_t bytes = (offset + stride * height + 4095) & ~4095ULL;
    if (!memory || !width || !height || width > 16384 || height > 16384 || stride < width * pixelBytes || stride > 65536 ||
        bytes > memory->getLength() || memory->prepare() != kIOReturnSuccess)
        return nullptr;
    uint32_t count = 0;
    for (uint64_t at = 0; at < bytes;) {
        IOByteCount length = 0;
        uint64_t pa = memory->getPhysicalSegment(at, &length, kIOMemoryMapperNone);
        if (length > bytes - at)
            length = bytes - at;
        if (count && fEntries[count - 1].address + fEntries[count - 1].length == pa && fEntries[count - 1].length + length <= UINT32_MAX) {
            fEntries[count - 1].length += static_cast<uint32_t>(length);   // physically contiguous with the last entry
        } else {
            if (!pa || !length || length > UINT32_MAX || count == VirtioGpu::kMaxEntries || ((pa | length) & 4095)) {
                memory->complete();
                return nullptr;
            }
            fEntries[count++] = {pa, static_cast<uint32_t>(length), 0};
        }
        at += length;
    }
    uint32_t id = DroidVMVirtioGpu::resourceId();   // the 3D contexts' blobs take theirs from the same counter
    struct {VirtioGpuHeader h; uint32_t id, memory, flags, count; uint64_t blob, size;}
        create = {{0x10c, 0, 0, 0, 0, {}}, id, 1 /* VIRTIO_GPU_BLOB_MEM_GUEST */, 8 /* crosvm: a guest handle */, count, 0, bytes};
    if (IOReturn status = fGpu.command(&create, sizeof(create), fEntries, count * sizeof(VirtioGpuEntry))) {
        IOLog("XnuDisplay: virtio-gpu blob of %llu bytes in %u entries: %#x\n", bytes, count, status);
        memory->complete();
        return nullptr;
    }
    reinterpret_cast<OSObject *>(surface)->retain();
    *slot = {surface, memory, offset, ++fResourceClock, id, format, static_cast<uint32_t>(width), static_cast<uint32_t>(height),
             static_cast<uint32_t>(stride)};
    IOLog("XnuDisplay: scanout resource %u: %llux%llu row %llu offset %llu format %#x, %llu bytes in %u entries\n", id, width,
          height, stride, offset, format, bytes, count);
    return slot;
}

// Stage 2: the host shows the surface (SET_SCANOUT_BLOB when it changes) and blits it now (RESOURCE_FLUSH). False: copy it instead.
bool XnuDisplay::scanOut(IOSurface *surface)
{
    if (!fGpu.ready() || fScanoutFailures >= 8)
        return false;
    uint32_t pixelFormat = ioSurfacePixelFormat(surface);
    uint32_t format = pixelFormat == kFormatBGRA ? kVirtioFormatBGRX : pixelFormat == kFormatRGhA ? kVirtioFormatRGhA : 0;
    if (!format)
        return false;
    uint64_t began = mach_absolute_time();
    ScanoutResource *resource = scanoutResource(surface, format);
    IOReturn status = resource ? kIOReturnSuccess : kIOReturnNoResources;
    uint32_t width = resource ? (resource->width < fVideo.v_width ? resource->width : static_cast<uint32_t>(fVideo.v_width)) : 0;
    uint32_t height = resource ? (resource->height < fVideo.v_height ? resource->height : static_cast<uint32_t>(fVideo.v_height)) : 0;
    if (resource && fScanoutResource != resource->id) {
        struct {VirtioGpuHeader h; VirtioGpuRect rect; uint32_t scanout, id, width, height, format, padding, strides[4], offsets[4];}
            scanout = {{0x10d, 0, 0, 0, 0, {}}, {0, 0, width, height}, 0, resource->id, resource->width, resource->height, format, 0,
                       {resource->stride}, {static_cast<uint32_t>(resource->offset)}};
        status = fGpu.command(&scanout, sizeof(scanout), nullptr, 0, false);
        if (!status)
            fScanoutResource = resource->id;
    }
    if (!status) {
        struct {VirtioGpuHeader h; VirtioGpuRect rect; uint32_t id, padding;} flush = {{0x104, 0, 0, 0, 0, {}}, {0, 0, width, height}, resource->id, 0};
        // Unfenced: waiting for the host's blit (5 ms on average, 25 at worst) held this thread while newer swaps arrived, and the
        // frames it had no time for were skipped -- the hitches of a window drag. The host reads a surface WindowServer does not
        // draw into before a later swap replaces it.
        status = fGpu.command(&flush, sizeof(flush), nullptr, 0, false);
    }
    if (status) {
        if (++fScanoutFailures == 8)
            IOLog("XnuDisplay: virtio-gpu scanout failed 8 times (last %#x); copying from now on\n", status);
        return false;
    }
    if (pixelFormat != fSurfaceFormat) {
        IOLog("XnuDisplay: virtio-gpu scanout of format %#x\n", pixelFormat);
        fSurfaceFormat = pixelFormat;
    }
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
    fFlushes++;
    fFlushNs += ns;
    if (ns > fFlushMaxNs)
        fFlushMaxNs = ns;
    return true;
}

struct XnuDisplay::UnderlayView {
    const uint8_t *luma, *chroma;
    uint64_t lumaRow, chromaRow;
    int64_t left, right, top, bottom;     // on the display, within the copy
    int64_t sourceX, sourceY, targetX, targetY, stepX, stepY;   // steps in 16.16
    int64_t width;
    int64_t row;                          // the video's row in fUnderlayRow
    const uint32_t *scaled;               // that row's pixels for left..right
};

// False: the video is not shown, and the log says why once.
bool XnuDisplay::viewUnderlay(const Underlay &under, UnderlayView &view, uint64_t copyWidth, uint64_t copyHeight)
{
    IOSurface *surface = under.surface;
    IOMemoryDescriptor *memory = ioSurfaceMemory(surface);
    const int64_t width = static_cast<int64_t>(ioSurfaceWidth(surface)), height = static_cast<int64_t>(ioSurfaceHeight(surface));
    const int32_t *source = under.source, *target = under.target;
    uint32_t refused = 0;
    uint64_t lumaOffset = 0, chromaOffset = 0;
    if (!memory || ioSurfacePlaneCount(surface) != 2 || ioSurfacePlaneBytesPerElement(surface, 0) != 1 ||
        ioSurfacePlaneBytesPerElement(surface, 1) != 2) {
        refused = 1;
    } else {
        view.lumaRow = ioSurfacePlaneBytesPerRow(surface, 0);
        view.chromaRow = ioSurfacePlaneBytesPerRow(surface, 1);
        lumaOffset = ioSurfacePlaneOffset(surface, 0);
        chromaOffset = ioSurfacePlaneOffset(surface, 1);
        const uint64_t length = memory->getLength();
        if (width <= 0 || height <= 0 || view.lumaRow < static_cast<uint64_t>(width) || view.chromaRow < static_cast<uint64_t>(width + 1) / 2 * 2 ||
            lumaOffset + view.lumaRow * height > length || chromaOffset + view.chromaRow * ((height + 1) / 2) > length)
            refused = 2;
        else if (source[0] < 0 || source[1] < 0 || source[2] <= 0 || source[3] <= 0 || source[0] + source[2] > width ||
                 source[1] + source[3] > height || target[2] <= 0 || target[3] <= 0)
            refused = 3;
    }
    if (!refused && fUnderlayRowWidth < static_cast<uint64_t>(width)) {
        if (fUnderlayRow)
            IOFree(fUnderlayRow, fUnderlayRowWidth * 8);
        fUnderlayRow = static_cast<uint32_t *>(IOMalloc(width * 8ULL));
        fUnderlayRowWidth = fUnderlayRow ? width : 0;
        if (!fUnderlayRow)
            refused = 4;
    }
    if (!refused && !fUnderlayScaled && !(fUnderlayScaled = static_cast<uint32_t *>(IOMalloc(fMaxWidth * 4ULL))))
        refused = 4;
    if (!refused && !fYuv && !(fYuv = static_cast<YuvTables *>(IOMalloc(sizeof(YuvTables)))))
        refused = 4;
    const uint8_t *bytes = refused ? nullptr : surfaceBytes(surface, memory);
    if (!refused && !bytes)
        refused = 5;
    if (refused != fUnderlayRefused) {
        fUnderlayRefused = refused;
        if (refused)
            IOLog("XnuDisplay: video layer not shown (%u): %lldx%lld, %d,%d %dx%d to %d,%d %dx%d\n", refused, width, height, source[0],
                  source[1], source[2], source[3], target[0], target[1], target[2], target[3]);
    }
    if (refused)
        return false;
    // BT.709 unless the surface says BT.601; both in video range
    uint32_t unused = 0, matrix = 709;
    OSObject *value = ioSurfaceCopyValue(surface, "IOSurfaceYCbCrMatrix", &unused);
    OSString *name = OSDynamicCast(OSString, value);
    if (name && name->isEqualTo("ITU_R_601_4"))
        matrix = 601;
    OSSafeReleaseNULL(value);
    if (matrix != fUnderlayMatrix) {
        fUnderlayMatrix = matrix;
        const int32_t crRed = matrix == 601 ? 409 : 459, cbGreen = matrix == 601 ? -100 : -55, crGreen = matrix == 601 ? -208 : -136,
                      cbBlue = matrix == 601 ? 516 : 541;
        for (int32_t i = 0; i < 256; i++) {
            fYuv->luma[i] = 298 * (i - 16) + 128;
            fYuv->crRed[i] = crRed * (i - 128);
            fYuv->cbGreen[i] = cbGreen * (i - 128);
            fYuv->crGreen[i] = crGreen * (i - 128);
            fYuv->cbBlue[i] = cbBlue * (i - 128);
        }
    }
    view.luma = bytes + lumaOffset;
    view.chroma = bytes + chromaOffset;
    view.sourceX = source[0];
    view.sourceY = source[1];
    view.targetX = target[0];
    view.targetY = target[1];
    view.stepX = (static_cast<int64_t>(source[2]) << 16) / target[2];
    view.stepY = (static_cast<int64_t>(source[3]) << 16) / target[3];
    view.left = target[0] < 0 ? 0 : target[0];
    view.top = target[1] < 0 ? 0 : target[1];
    view.right = target[0] + target[2] < static_cast<int64_t>(copyWidth) ? target[0] + target[2] : static_cast<int64_t>(copyWidth);
    view.bottom = target[1] + target[3] < static_cast<int64_t>(copyHeight) ? target[1] + target[3] : static_cast<int64_t>(copyHeight);
    view.width = width;
    view.row = -1;
    return view.left < view.right && view.top < view.bottom;
}

// False: the desktop is shown as without the video, by its own path.
bool XnuDisplay::composites(IOSurface *desktop, const Underlay &under)
{
    const uint32_t format = ioSurfacePixelFormat(desktop);
    if (format != kFormatBGRA &&
        !(format == kFormatLosslessBGRA && ioSurfacePlaneCount(desktop) >= 1 && ioSurfacePlaneBytesPerElement(desktop, 0) == 4)) {
        if (fUnderlayRefused != 6) {
            fUnderlayRefused = 6;
            IOLog("XnuDisplay: video layer not shown (6): under a desktop of format %#x\n", format);
        }
        return false;
    }
    const uint64_t width = ioSurfaceWidth(desktop), height = ioSurfaceHeight(desktop);
    UnderlayView view;
    return viewUnderlay(under, view, width < fVideo.v_width ? width : fVideo.v_width, height < fVideo.v_height ? height : fVideo.v_height);
}

static inline uint32_t byteOf(int32_t value)
{
    return value < 0 ? 0 : value > 255 ? 255 : static_cast<uint32_t>(value);
}

// A row of the display: the video where the desktop's pixels (premultiplied) let it through.
void XnuDisplay::underlayRow(UnderlayView &view, uint32_t *line, int64_t y)
{
    const int64_t row = view.sourceY + ((y - view.targetY) * view.stepY >> 16), count = view.right - view.left;
    if (row != view.row) {   // the rows of the display a row of the video scales to share its conversion
        int64_t position = (view.left - view.targetX) * view.stepX;
        const int64_t first = view.sourceX + (position >> 16);
        const int64_t last = view.sourceX + ((view.right - 1 - view.targetX) * view.stepX >> 16);
        // read at once, as the desktop's rows are
        uint8_t *luma = reinterpret_cast<uint8_t *>(fUnderlayRow + fUnderlayRowWidth), *chroma = luma + fUnderlayRowWidth * 2;
        memcpy(luma + first, view.luma + row * view.lumaRow + first, last - first + 1);
        memcpy(chroma + (first & ~1LL), view.chroma + (row / 2) * view.chromaRow + (first & ~1LL), (last | 1) - (first & ~1LL) + 1);
        const YuvTables &yuv = *fYuv;
        for (int64_t x = first & ~1LL; x <= last; x += 2) {   // two pixels share their chroma
            const uint8_t cb = chroma[x], cr = chroma[x + 1];
            const int32_t red = yuv.crRed[cr], green = yuv.cbGreen[cb] + yuv.crGreen[cr], blue = yuv.cbBlue[cb];
            int32_t l = yuv.luma[luma[x]];
            fUnderlayRow[x] = 0xff000000u | byteOf((l + red) >> 8) << 16 | byteOf((l + green) >> 8) << 8 | byteOf((l + blue) >> 8);
            if (x + 1 < view.width) {
                l = yuv.luma[luma[x + 1]];
                fUnderlayRow[x + 1] = 0xff000000u | byteOf((l + red) >> 8) << 16 | byteOf((l + green) >> 8) << 8 | byteOf((l + blue) >> 8);
            }
        }
        if (view.stepX == 1 << 16) {
            view.scaled = fUnderlayRow + first;
        } else {
            for (int64_t i = 0; i < count; i++, position += view.stepX)
                fUnderlayScaled[i] = fUnderlayRow[view.sourceX + (position >> 16)];
            view.scaled = fUnderlayScaled;
        }
        view.row = row;
    }
    uint32_t *over = line + view.left;
    const uint32_t *video = view.scaled;
    const uint64_t alphas = 0xff000000ff000000ULL;
    uint64_t pair;
    for (int64_t i = 0; i < count;) {
        const int64_t clear = i;   // a run of transparent pixels is the video's
        for (; i + 2 <= count && (memcpy(&pair, over + i, 8), !(pair & alphas)); i += 2) {}
        for (; i < count && !(over[i] >> 24); i++) {}
        memcpy(over + clear, video + clear, (i - clear) * 4);
        for (; i < count; i++) {
            if (i + 2 <= count && (memcpy(&pair, over + i, 8), (pair & alphas) == alphas)) {
                i++;
                continue;
            }
            const uint32_t alpha = over[i] >> 24;
            if (!alpha)
                break;
            if (alpha == 255)
                continue;
            // each channel saturates: the desktop's colour can be more than its alpha allows (additive layers, rounding)
            const uint32_t keep = 256 - alpha, under = video[i];
            uint32_t sides = (over[i] & 0xff00ff) + ((under & 0xff00ff) * keep >> 8 & 0xff00ff);
            uint32_t green = (over[i] & 0x00ff00) + ((under & 0x00ff00) * keep >> 8 & 0x00ff00);
            sides |= (sides >> 8 & 0x010001) * 0xff;
            green |= (green >> 8 & 0x000100) * 0xff;
            over[i] = 0xff000000u | (sides & 0xff00ff) | (green & 0x00ff00);
        }
    }
}

void XnuDisplay::copySurface(IOSurface *surface, bool refresh, const Underlay *under)
{
    uint64_t width = ioSurfaceWidth(surface), height = ioSurfaceHeight(surface), rowBytes = ioSurfaceBytesPerRow(surface);
    uint64_t base = ioSurfaceBaseOffset(surface);
    uint32_t format = ioSurfacePixelFormat(surface);
    IOMemoryDescriptor *memory = ioSurfaceMemory(surface);
    if (format != fSurfaceFormat || !fFrames) {
        IOLog("XnuDisplay: surface %llux%llu row %llu offset %llu format %#x memory %p\n", width, height, rowBytes, base, format, memory);
        for (uint32_t plane = 0, planes = ioSurfacePlaneCount(surface); plane < planes; plane++)
            IOLog("XnuDisplay:  plane %u: %llux%llu offset %llu row %llu element %llu\n", plane, ioSurfacePlaneWidth(surface, plane),
                  ioSurfacePlaneHeight(surface, plane), ioSurfacePlaneOffset(surface, plane), ioSurfacePlaneBytesPerRow(surface, plane),
                  ioSurfacePlaneBytesPerElement(surface, plane));
        fSurfaceFormat = format;
    }
    // xnulinux: WindowServer's framebuffers are '&BGA' (Apple's lossless-compressed 32-bit BGRA). The CPU Metal device never
    // compresses: plane 0 holds plain BGRA rows (the surface's own row bytes are those of the compressed layout).
    if (format == kFormatLosslessBGRA) {
        if (ioSurfacePlaneCount(surface) < 1 || ioSurfacePlaneBytesPerElement(surface, 0) != 4)
            return;
        base = ioSurfacePlaneOffset(surface, 0);
        rowBytes = ioSurfacePlaneBytesPerRow(surface, 0);
        format = kFormatBGRA;
    }
    if (format == kFormatB3A8) {   // the colour plane; alpha is not shown
        if (ioSurfacePlaneCount(surface) < 1 || ioSurfacePlaneBytesPerElement(surface, 0) != 4)
            return;
        base = ioSurfacePlaneOffset(surface, 0);
        rowBytes = ioSurfacePlaneBytesPerRow(surface, 0);
    }
    uint64_t pixelBytes = format == kFormatRGhA ? 8 : 4;
    if (!memory || !fScanout || rowBytes < width * pixelBytes || (format != kFormatBGRA && format != kFormatRGhA && format != kFormatB3A8))
        return;
    uint64_t copyWidth = width < fVideo.v_width ? width : fVideo.v_width;
    uint64_t copyHeight = height < fVideo.v_height ? height : fVideo.v_height;
    if (!fLine) {
        fRowBytes = fMaxWidth * 8ULL;
        fRow = static_cast<uint16_t *>(IOMalloc(fRowBytes));
        fLine = static_cast<uint32_t *>(IOMalloc(fMaxWidth * 4ULL));
        fHalfToByte = static_cast<uint8_t *>(IOMalloc(16384));
        if (!fRow || !fLine || !fHalfToByte) {
            if (fRow)
                IOFree(fRow, fRowBytes);
            if (fLine)
                IOFree(fLine, fMaxWidth * 4ULL);
            if (fHalfToByte)
                IOFree(fHalfToByte, 16384);
            fRow = nullptr;
            fLine = nullptr;
            fHalfToByte = nullptr;
            return;
        }
        // Indexed by the half float >> 2 (16 KiB, in the L1 cache where all 64 KiB were not): 8 bits of mantissa left, finer than
        // a byte's step anywhere in [0, 1].
        for (uint32_t index = 0; index < 16384; index++)
            fHalfToByte[index] = halfToByte(static_cast<uint16_t>(index << 2 | 2));
        for (uint32_t value = 0; value < 1024; value++)   // extended range: 384 is 0.0, 894 is 1.0
            fXr10ToByte[value] = value <= 384 ? 0 : value >= 894 ? 255 : static_cast<uint8_t>((value - 384) * 255 / 510);
    }
    uint64_t began = mach_absolute_time(), mark = began, now;
    auto lap = [&](uint64_t &total) {
        now = mach_absolute_time();
        uint64_t ns;
        absolutetime_to_nanoseconds(now - mark, &ns);
        total += ns;
        mark = now;
    };
    const uint8_t *bytes = surfaceBytes(surface, memory);
    lap(fPrepareNs);
    if (!bytes)
        return;
    UnderlayView view;
    if (under && (format != kFormatBGRA || !viewUnderlay(*under, view, copyWidth, copyHeight)))
        under = nullptr;
    uint64_t lit = 0, raw = 0, center = 0;
    bool sample = !refresh;   // bring-up: the first frames and every 50th are logged, the last one goes into the periodic report
    if (format == kFormatBGRA && !under) {   // a video under the desktop goes row by row below
        if (copyWidth == fVideo.v_width && rowBytes == fVideo.v_rowBytes) {
            memcpy(fScanout, bytes + base, copyHeight * rowBytes);
        } else {
            const size_t span = copyWidth * 4;
            for (uint64_t y = 0; y < copyHeight; y++)
                memcpy(fScanout + y * fVideo.v_rowBytes, bytes + base + y * rowBytes, span);
        }
        lap(fWriteNs);
    } else for (uint64_t y = 0; y < copyHeight; y++) {
        uint8_t *line = fScanout + y * fVideo.v_rowBytes;
        const uint8_t *source = bytes + base + y * rowBytes;
        if (format == kFormatBGRA) {
            memcpy(fLine, source, copyWidth * 4);
            lap(fReadNs);
            if (under && static_cast<int64_t>(y) >= view.top && static_cast<int64_t>(y) < view.bottom) {
                underlayRow(view, fLine, static_cast<int64_t>(y));
                lap(fConvertNs);
            }
            memcpy(line, fLine, copyWidth * 4);
            lap(fWriteNs);
            continue;
        }
        if (format == kFormatB3A8) {   // blue in the low bits, as BGR10A2
            memcpy(fLine, source, copyWidth * 4);
            lap(fReadNs);
            for (uint64_t x = 0; x < copyWidth; x++) {
                uint32_t bgr = fLine[x];
                fLine[x] = 0xff000000u | fXr10ToByte[bgr >> 20 & 1023] << 16 | fXr10ToByte[bgr >> 10 & 1023] << 8 | fXr10ToByte[bgr & 1023];
                if (sample) {
                    lit += (fLine[x] & 0xffffff) != 0;
                    raw += bgr != 0;
                    if (y == copyHeight / 2 && x == copyWidth / 2)
                        center = bgr;
                }
            }
            lap(fConvertNs);
            memcpy(line, fLine, copyWidth * 4);
            lap(fWriteNs);
            continue;
        }
        memcpy(fRow, source, copyWidth * 8);
        lap(fReadNs);
        const uint64_t *pixels = reinterpret_cast<const uint64_t *>(fRow);
        for (uint64_t x = 0; x < copyWidth; x++) {
            uint64_t rgba = pixels[x];
            fLine[x] = 0xff000000u | fHalfToByte[rgba >> 2 & 0x3fff] << 16 | fHalfToByte[rgba >> 18 & 0x3fff] << 8 |
                       fHalfToByte[rgba >> 34 & 0x3fff];
            if (sample) {
                lit += (fLine[x] & 0xffffff) != 0;
                raw += rgba != 0;
                if (y == copyHeight / 2 && x == copyWidth / 2)
                    center = rgba;
            }
        }
        lap(fConvertNs);
        memcpy(line, fLine, copyWidth * 4);
        lap(fWriteNs);
    }
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
    linux64_fb_notify();
    fCopies++;
    fCopyNs += ns;
    if (ns > fCopyMaxNs)
        fCopyMaxNs = ns;
    if (refresh)
        return;
    fLastLit = lit;
    fLastCenter = center;
    if (format != kFormatBGRA && (fFrames <= 8 || fFrames % 50 == 0))
        IOLog("XnuDisplay: frame %llu: %llu pixels lit, %llu nonzero, centre %#llx\n", fFrames, lit, raw, center);
}

static bool appendNumber(OSDictionary *dictionary, const char *key, uint64_t value, unsigned bits = 32)
{
    OSNumber *number = OSNumber::withNumber(value, bits);
    bool done = number && dictionary->setObject(key, number);
    OSSafeReleaseNULL(number);
    return done;
}

static bool appendString(OSDictionary *dictionary, const char *key, const char *value)
{
    OSString *string = OSString::withCString(value);
    bool done = string && dictionary->setObject(key, string);
    OSSafeReleaseNULL(string);
    return done;
}

static bool appendDictionary(OSDictionary *dictionary, const char *key, OSDictionary *value)
{
    bool done = value && dictionary->setObject(key, value);
    OSSafeReleaseNULL(value);
    return done;
}

static OSDictionary *point(uint32_t x, uint32_t y)
{
    OSDictionary *dictionary = OSDictionary::withCapacity(3);
    if (dictionary && !(appendNumber(dictionary, "X", x) && appendNumber(dictionary, "Y", y)))
        OSSafeReleaseNULL(dictionary);
    return dictionary;
}

// AppleParavirtDisplay::createDisplayAttributes, with the display of the boot framebuffer: one timing (the GOP mode) with one
// 8-bit SDR color element. Chromaticities are sRGB's (16.16 fixed point, as the panel's EDID would give them).
bool XnuDisplay::createDisplayAttributes()
{
    uint32_t width = static_cast<uint32_t>(fVideo.v_width), height = static_cast<uint32_t>(fVideo.v_height);
    bool done = false;
    OSDictionary *attributes = OSDictionary::withCapacity(16), *product = OSDictionary::withCapacity(8);
    OSDictionary *chromaticity = OSDictionary::withCapacity(3), *whitePoint = point(20493, 21561);
    OSDictionary *transport = OSDictionary::withCapacity(2), *sourceLimits = OSDictionary::withCapacity(5);
    OSDictionary *scalingLimits = OSDictionary::withCapacity(2);
    OSArray *colors = OSArray::withCapacity(1), *timings = OSArray::withCapacity(kMaxTimings), *timingColors = OSArray::withCapacity(1);
    OSObject *color = ioavColorWithCapabilities(2, 8, 0, 0, 0, 16, false, nullptr, nullptr, nullptr, nullptr);
    fTimingCount = 0;
    auto addTiming = [&](uint32_t tw, uint32_t th) {
        if (fTimingCount >= kMaxTimings || !tw || !th || (fTimingCount && (tw > fMaxWidth || th > fMaxHeight)))
            return;
        for (uint32_t i = 0; i < fTimingCount; i++)
            if (fTimings[i].width == tw && fTimings[i].height == th)
                return;
        fTimings[fTimingCount] = {kTimingID + fTimingCount, tw, th};
        fTimingCount++;
    };
    addTiming(width, height);
    if (fControl && !fGpu.ready() && width >= 2000 && height >= 1200) {   // the others need the room and a switch in place
        if (width * 10u == height * 16u) {
            static constexpr uint32_t k16x10Widths[] = {2560, 2880, 3072, 3200, 3360, 3840};
            for (uint32_t tw : k16x10Widths)
                addTiming(tw, tw * 10u / 16u);
        } else {
            static constexpr uint32_t kScalePct[] = {115, 125, 135, 150};
            for (uint32_t pct : kScalePct)
                addTiming(((width * pct / 100u) + 16u) & ~31u, ((height * pct / 100u) + 8u) & ~15u);
        }
    }
    // CVT reduced blanking as IOAVFamily's sCVTTimingData has it (1280x800@60: 1440x823, 71 MHz). Sync rates are 16.16 fixed point
    // (IOAVVideoTimingGetSyncRateRounded); the table leaves the horizontal one 0.
    auto makeTiming = [&](const TimingMode &m) -> OSObject * {
        uint8_t timingData[80] = {};
        uint32_t hTotal = m.width + 160, vTotal = m.height + 23;
        at<uint32_t>(timingData, 4) = hTotal;
        at<uint32_t>(timingData, 8) = m.width;
        at<uint32_t>(timingData, 12) = 32;                   // horizontal sync width, back porch, front porch
        at<uint32_t>(timingData, 16) = 80;
        at<uint32_t>(timingData, 20) = 48;
        at<uint32_t>(timingData, 28) = 1;                    // horizontal sync polarity (positive)
        at<uint32_t>(timingData, 36) = vTotal;
        at<uint32_t>(timingData, 40) = m.height;
        at<uint32_t>(timingData, 44) = 6;                    // vertical sync width, back porch, front porch
        at<uint32_t>(timingData, 48) = 14;
        at<uint32_t>(timingData, 52) = 3;
        at<uint32_t>(timingData, 56) = fRefreshHz << 16;
        at<uint32_t>(timingData, 68) = static_cast<uint32_t>(static_cast<uint64_t>(hTotal) * vTotal * fRefreshHz);   // pixel clock in Hz
        OSObject *t = ioavTimingWithData(timingData, 2, 4);
        if (t) {
            at<uint64_t>(t, kElementID) = m.id;
            // the larger the score the more WindowServer prefers the timing's 2x mode over 1x ones scaled from smaller timings
            at<uint32_t>(t, kElementScore) = m.width;
            ioavTimingSetColorElements(t, timingColors);
        }
        return t;
    };
    uint32_t nativeWidth = width, nativeHeight = height;   // the largest timing: WindowServer finds all 2x modes usable then
    for (uint32_t i = 0; i < fTimingCount; i++) {
        if (fTimings[i].width > nativeWidth) {
            nativeWidth = fTimings[i].width;
            nativeHeight = fTimings[i].height;
        }
    }
    fNativeW = nativeWidth;
    fNativeH = nativeHeight;
    publishDesktopGeometry();
    const char *failed = "the color element";   // what a failure below says failed
    do {
        if (!color)
            break;
        failed = fTimingCount ? "an allocation" : "the timings (no boot framebuffer size)";
        if (!attributes || !product || !chromaticity || !whitePoint || !transport || !sourceLimits || !scalingLimits || !colors ||
            !timings || !timingColors || !fTimingCount)
            break;
        at<uint64_t>(color, kElementID) = kColorID;
        at<uint32_t>(color, kElementScore) = kColorID;
        if (!colors->setObject(color) || !timingColors->setObject(color))
            break;
        failed = "a timing element";
        bool timingsDone = true;
        for (uint32_t i = 0; i < fTimingCount && timingsDone; i++) {
            OSObject *t = makeTiming(fTimings[i]);
            timingsDone = t && timings->setObject(t);
            OSSafeReleaseNULL(t);
        }
        if (!timingsDone)
            break;
        failed = "the display attributes";
        if (!(appendString(product, "ManufacturerID", "APP") && appendNumber(product, "ProductID", 0) &&
              appendNumber(product, "SerialNumber", 0) && appendString(product, "ProductName", "xnulinux Display") &&
              appendNumber(product, "WeekOfManufacture", 24) && appendNumber(product, "YearOfManufacture", 2021)))
            break;
        if (!(appendDictionary(chromaticity, "Red", point(41943, 21627)) && appendDictionary(chromaticity, "Green", point(19661, 39322)) &&
              appendDictionary(chromaticity, "Blue", point(9830, 3932))))
            break;
        if (!appendNumber(whitePoint, "Gamma", 144179))   // 2.2
            break;
        if (!(attributes->setObject("SupportsPQEOTF", kOSBooleanFalse) && attributes->setObject("ProductAttributes", product) &&
              attributes->setObject("Chromaticity", chromaticity) && attributes->setObject("DefaultColorSpaceIsSRGB", kOSBooleanFalse) &&
              attributes->setObject("DefaultWhitePoint", whitePoint) && attributes->setObject("SupportsStandby", kOSBooleanTrue) &&
              appendNumber(attributes, "ContinuousFrequencySupport", 3) &&
              appendNumber(attributes, "MaxHorizontalImageSize", (widthMM() + 5) / 10) &&
              appendNumber(attributes, "MaxVerticalImageSize", (heightMM() + 5) / 10) &&
              appendNumber(attributes, "NativeFormatHorizontalPixels", nativeWidth) &&
              appendNumber(attributes, "NativeFormatVerticalPixels", nativeHeight) &&
              appendNumber(attributes, "PreciseAspectRatio", (static_cast<uint64_t>(nativeWidth) << 16) / nativeHeight)))
            break;
        if (!(appendString(transport, "Upstream", "Other") && appendString(transport, "Downstream", "Other")))
            break;
        if (!(appendNumber(sourceLimits, "MaxSrcBufferWidth", 16384) && appendNumber(sourceLimits, "MaxSrcBufferHeight", 16384) &&
              appendNumber(sourceLimits, "MaxSrcRectWidth", 8192) && appendNumber(sourceLimits, "MaxSrcRectTotal", 0) &&
              appendNumber(sourceLimits, "IOMFBMaxCompressedSizeInBytes", 0)))
            break;
        // no scaler: WindowServer offers the display's own size only (xnulinux: the scaling the timings above were published with)
        const uint32_t scale = fTimingCount > 1 ? 4 : 1;
        if (!(appendNumber(scalingLimits, "RGBLayer_MinScaleFraction", scale) && appendNumber(scalingLimits, "RGBLayer_MaxScale", scale)))
            break;
        setProperty("IOMFBUUID", "44726F69-6456-4D00-0000-000000000001");
        setProperty("DisplayContainerID", "44726F69-6456-4D00-0000-000000000001");
        if (OSDictionary *prefs = OSDictionary::withCapacity(0)) {   // paravirtualized for WindowServer (see the class registration)
            setProperty("ParavirtDisplayPrefs", prefs);
            prefs->release();
        }
        setProperty("external", true);
        setProperty("SupportRelbufInfoCb", 1ULL, 32);
        setProperty("primary", 0ULL, 32);   // AppleParavirtDisplay's display index
        const struct {const char *key; OSObject *value;} published[] = {
            {"DisplayAttributes", attributes}, {"Transport", transport}, {"ColorElements", colors}, {"TimingElements", timings},
            {"IOMFBMaxSrcPixels", sourceLimits}, {"IOMFBScalingLimits", scalingLimits}};
        done = true;
        for (const auto &p : published) {
            if (!setProperty(p.key, p.value)) {
                failed = p.key;
                done = false;
                break;
            }
        }
    } while (false);
    OSSafeReleaseNULL(attributes);
    OSSafeReleaseNULL(product);
    OSSafeReleaseNULL(chromaticity);
    OSSafeReleaseNULL(whitePoint);
    OSSafeReleaseNULL(transport);
    OSSafeReleaseNULL(sourceLimits);
    OSSafeReleaseNULL(scalingLimits);
    OSSafeReleaseNULL(colors);
    OSSafeReleaseNULL(timings);
    OSSafeReleaseNULL(timingColors);
    OSSafeReleaseNULL(color);
    if (!done) {
        IOLog("XnuDisplay: createDisplayAttributes failed: %s\n", failed);
        return false;
    }
    if (IOReturn status = set_digital_out_mode(kColorID, kTimingID); status != kIOReturnSuccess) {
        IOLog("XnuDisplay: createDisplayAttributes failed: set_digital_out_mode %#x\n", status);
        return false;
    }
    IOLog("XnuDisplay: %u timing(s) published, the first %ux%u at %u Hz, density %u\n", fTimingCount, width, height, fRefreshHz, fDensity);
    return true;
}

// The mode of a color and a timing element (the IDs published above); AppleParavirtDisplay's block takes the timing's active size.
IOReturn XnuDisplay::set_digital_out_mode(unsigned int colorID, unsigned int timingID)
{
    const TimingMode *mode = nullptr;
    for (uint32_t i = 0; i < fTimingCount; i++)
        if (fTimings[i].id == timingID)
            mode = &fTimings[i];
    if (colorID != kColorID || !mode)
        return kIOReturnBadArgument;
    // xnulinux: another of the timings is the mode now, in place: the scanout (and the host's /dev/xnu-fb) take its size
    if (mode->width != fVideo.v_width || mode->height != fVideo.v_height) {
        if (!fControl)
            return kIOReturnBadArgument;
        IOLockLock(fCopyLock);
        setMode(mode->width, mode->height);
        IOLockUnlock(fCopyLock);
        IOLog("XnuDisplay: timing %u, mode %ux%u\n", timingID, mode->width, mode->height);
    }
    at<uint32_t>(this, gIOMFB->displayWidth) = static_cast<uint32_t>(fVideo.v_width);
    at<uint32_t>(this, gIOMFB->displayHeight) = static_cast<uint32_t>(fVideo.v_height);
    setProperty("DisplayWidth", fVideo.v_width, 32);
    setProperty("DisplayHeight", fVideo.v_height, 32);
    setProperty("DPTimingModeId", timingID, 32);
    return kIOReturnSuccess;
}

// AppleParavirtDisplay: dots per inch from the physical width (IOMobileFramebufferLegacy's reads "dot-pitch" of the AppleARMIODevice).
IOReturn XnuDisplay::get_dot_pitch(unsigned int *pitch)
{
    *pitch = static_cast<unsigned int>(fVideo.v_width * 25.46 / widthMM() + 0.5);
    return kIOReturnSuccess;
}

// AppleParavirtDisplay's hooks with nothing to do on a CPU-copied scanout: the swap and its layers need no mapping, there is no
// gamma or color hardware (the family's defaults are unsupported, AppleParavirtDisplay accepts them).
IOReturn XnuDisplay::verify_swap(IOMFBSwapIORequest *swap)   // AppleParavirtDisplay returns 1 (IOMobileFramebufferLegacy: 0)
{
    if (!fSubmitted++)
        IOLog("XnuDisplay: first swap submitted\n");
    if (fNoYuvOverlay && swap) {
        uint8_t layers = at<uint8_t>(swap, gIOMFB->swapLayers);
        for (unsigned layer = 0; layer < kSwapLayerCount; layer++) {
            if (!((layers >> layer) & 1))
                continue;
            IOSurface *candidate = at<IOSurface *>(swap, gIOMFB->swapMainSurface + 8 * layer);
            if (!candidate)
                continue;
            uint32_t fmt = ioSurfacePixelFormat(candidate);
            if (fmt == kFormat420v && layer == 2)   // shown under the desktop by the copy (Underlay)
                continue;
            if (fmt == '420v' || fmt == '420f' || fmt == 'x420' || fmt == 'xf20' || fmt == 'y420' || fmt == 'v420') {
                if (++fYuvRejected <= 5)
                    IOLog("XnuDisplay: rejected detached YUV layer %u (%#x), forcing composite\n", layer, fmt);
                return 0;
            }
        }
    }
    // A fullscreen app's own surface arrives here detached, in whatever format it draws (e.g. 'l10r' for a BGR10A2 CAMetalLayer).
    // The copy shows only the formats below and leaves the last frame up for any other, so refuse the swap: WindowServer then
    // composites the layer into its own framebuffer.
    if (swap) {
        uint8_t layers = at<uint8_t>(swap, gIOMFB->swapLayers);
        for (unsigned layer = 0; layer < kSwapLayerCount; layer++) {
            IOSurface *candidate = (layers >> layer & 1) ? at<IOSurface *>(swap, gIOMFB->swapMainSurface + 8 * layer) : nullptr;
            if (!candidate || layer == 1)   // the cursor
                continue;
            uint32_t fmt = ioSurfacePixelFormat(candidate);
            if (fmt == kFormatBGRA || fmt == kFormatLosslessBGRA || fmt == kFormatRGhA || fmt == kFormatB3A8 ||
                (fmt == kFormat420v && layer == 2))
                continue;
            if (++fFormatRejected <= 5)
                IOLog("XnuDisplay: rejected detached layer %u of format %#x, forcing composite\n", layer, fmt);
            return 0;
        }
    }
    return 1;
}
IOReturn XnuDisplay::swap_layer_map(IOMFBSwapIORequest *, unsigned int) {return kIOReturnSuccess;}
IOReturn XnuDisplay::surface_layer_map(IOMFB::AP::DisplayedData *, unsigned int, IOSurface *) {return kIOReturnSuccess;}
IOReturn XnuDisplay::surface_layer_unmap(IOMFB::AP::DisplayedData *, unsigned int) {return kIOReturnSuccess;}
IOReturn XnuDisplay::set_display_device(unsigned int) {return kIOReturnSuccess;}
IOReturn XnuDisplay::get_gamma_table(IOMFBGammaTable *) {return kIOReturnUnsupported;}
IOReturn XnuDisplay::set_gamma_table(IOMFBGammaTable *) {return kIOReturnSuccess;}
IOReturn XnuDisplay::set_color_remap_mode(DisplayColorRemapMode mode)
{
    fColorRemapMode = mode;
    return kIOReturnSuccess;
}
IOReturn XnuDisplay::get_color_remap_mode(DisplayColorRemapMode *mode) const
{
    *mode = fColorRemapMode;
    return kIOReturnSuccess;
}
IOReturn XnuDisplay::swap_set_color_matrix(IOMFBColorFixedMatrix *, IOMFBColorMatrixFunction, unsigned int) {return kIOReturnSuccess;}

// The slots IOMobileFramebufferLegacy leaves pure, as AppleParavirtDisplay implements them.
IOReturn XnuDisplay::set_notify_tag_mask_gated(IOMFB_NotificationType type, IOMFBNotifyRequest *request, unsigned int mask)
{
    if (type != 3)
        return kIOReturnBadArgument;
    at<uint32_t>(request, kNotifyMask) = mask;
    return kIOReturnSuccess;
}
// The frame info a panel's driver offers, where AppleParavirtDisplay has none. Without it WindowServer never tells an app when its
// drawable was shown (MTLDrawable's presentedTime stayed 0) and Metal's performance HUD has no frame rate. No key has a mask bit of
// its own: the times go out as swap info and release-buffer info (notify_swap_done_gated), not through a shared queue.
// After UniXNU-caihong's display driver (BSD-2-Clause-Patent).
IOReturn XnuDisplay::supported_frame_info(unsigned int index, unsigned int *count, char (*key)[64], unsigned int *mask)
{
    static const char *const keys[] = {"Presentation_time", "Presentation_delta", "Requested_presentation", "Flags", "CA_mode"};
    constexpr unsigned int keyCount = sizeof(keys) / sizeof(keys[0]);
    if (!count || !key || !mask)
        return kIOReturnBadArgument;
    *count = keyCount;
    *mask = 0;
    bzero(*key, sizeof(*key));
    if (index >= keyCount)
        return kIOReturnBadArgument;
    strlcpy(*key, keys[index], sizeof(*key));
    return kIOReturnSuccess;
}
bool XnuDisplay::finfo_support_io_shared_queue() {return false;}
IOReturn XnuDisplay::factory_portal(void *, task *) {return kIOReturnUnsupported;}
IOReturn XnuDisplay::executeFactoryConfigurations_gated() {return kIOReturnUnsupported;}
IOReturn XnuDisplay::set_frame_info_notification_state_gated(IOMFBNotifyRequest *, bool) {return kIOReturnSuccess;}

// AppleParavirtDisplay::notify_swap_done_gated: the family calls it as the current swap completes; the swap info goes to the
// clients (swap_info_notify_dispatch_gated, which calls do_swap_info_notify_gated per request) unless notifications are held.
IOReturn XnuDisplay::notify_swap_done_gated(unsigned int swapID, ::SwapInfoBlob *, unsigned int *, unsigned int)
{
    IOMFBSwapIORequest *swap = at<IOMFBSwapIORequest *>(this, gIOMFB->currentSwap);
    if (at<uint32_t>(swap, gIOMFB->swapDropReasons))
        return kIOReturnUnsupported;
    // When the swap's surfaces replaced the last ones: the clients that asked for it (WindowServer) learn when a frame was shown.
    // It goes out twice, here and as the swap info's time below, which is the one an app's presentedTime comes from: the family's own
    // (at 264, notify_swap_done_gated 0x...d93f0) stays 0 with no display hardware to write it.
    const uint64_t shown = nextRefresh();
    iomfbRelbufInfoDispatch(this, swapID, shown, shown);
    SwapInfo *info = &fSwapInfo[fSwapInfoWrite];
    *info = {swapID, {shown, 0, at<uint64_t>(swap, gIOMFB->swapInfoA), at<uint32_t>(swap, gIOMFB->swapInfoB), 0}};
    if (at<uint16_t>(this, gIOMFB->swapInfoHeld)) {
        fSwapInfoWrite = (fSwapInfoWrite + 1) % kSwapInfoRing;
        return kIOReturnSuccess;
    }
    for (; fSwapInfoRead != fSwapInfoWrite; fSwapInfoRead = (fSwapInfoRead + 1) % kSwapInfoRing)
        iomfbSwapInfoDispatch(this, &fSwapInfo[fSwapInfoRead]);
    iomfbSwapInfoDispatch(this, info);
    return kIOReturnSuccess;
}

// AppleParavirtDisplay::do_swap_info_notify_gated: the request's async result is the mask, the swap ID and the words it asks for.
IOReturn XnuDisplay::do_swap_info_notify_gated(IOMFBNotifyRequest *request, const SwapInfoBlob *blob)
{
    const SwapInfo *info = reinterpret_cast<const SwapInfo *>(blob);
    uint32_t mask = at<uint32_t>(request, kNotifyMask);
    io_user_reference_t args[12] = {mask, info->swapID};
    unsigned count = 2;
    for (unsigned word = 0; word < 5; word++) {
        if (!(mask >> word & 1))
            continue;
        uint64_t value = word == 1 ? info->words[0] - at<uint64_t>(request, kNotifyLastTime) : info->words[word];
        unsigned need = mask >> 31 ? 2 : 1;
        if (count + need > 12) {
            IOLog("IOMFB Packer put: ran out of space\n");
            continue;
        }
        if (need == 2) {
            args[count++] = static_cast<uint32_t>(value);
            args[count++] = value >> 32;
        } else {
            args[count++] = value;
        }
    }
    at<uint64_t>(request, kNotifyLastTime) = info->words[0];
    return userClientSendAsyncResult(&at<io_user_reference_t>(request, kNotifyAsyncReference), kIOReturnSuccess, args, count,
                                     kIOUserNotifyOptionCanDrop);
}
IOReturn XnuDisplay::notify_crc_ready_gated(unsigned int) {return kIOReturnSuccess;}
bool XnuDisplay::are_timings_enabled() const {return false;}

// Module start/stop for the collection's kext entry (as DroidVM's NativeKextGlue.cpp); the driver starts through IOKit matching.
#include <mach/kmod.h>
extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
