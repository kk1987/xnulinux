// SPDX-License-Identifier: BSD-2-Clause-Patent
// XnuInput: a keyboard and an absolute pointer (a tablet) for the hosted macOS, as IOHIDDevices whose reports IOHIDFamily's
// event drivers turn into keyboard and pointer events. It follows DroidVMInput of Droid-VM/macOS-DroidVM
// (overlay/kext/DroidVMInput/DroidVMInput.cpp, BSD-2-Clause-Patent): the same report descriptors (QEMU's USB keyboard and tablet),
// the same evdev-to-report translation. Its events come from the host instead of virtio-input: Linux evdev records
// {u16 type, u16 code, s32 value} that tools/hosted/xnu-input.py appends to xnu.ko's input_in file, read through the hosted
// kernel's upcall (linux64_input_read, bsd/kern/linux64_host.c). Keys (EV_KEY codes below 0x100) go to the keyboard; buttons,
// absolute X/Y (0..32767 across the screen) and the wheel to the tablet; SYN_REPORT ends a frame. Without input_in the host
// says so (-ENODEV) and the polling thread ends: the devices stay registered, idle. Another read error is retried.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/hid/IOHIDEventServiceKeys.h>
#include <IOKit/hidevent/IOHIDEventService.h>
#include <kern/clock.h>
#include <kern/thread.h>

extern "C" long linux64_input_read(void *buffer, unsigned long size);
extern "C" int linux64_event_register(unsigned int event_mask, void (*handler)(void *), void *arg);

namespace {

enum : uint16_t { evSyn = 0, evKey = 1, evRel = 2, evAbs = 3, synReport = 0 };
enum : uint16_t { absX = 0x00, absY = 0x01, relHWheel = 0x06, relWheel = 0x08, relWheelHiRes = 0x0b, relHWheelHiRes = 0x0c,
                  btnLeft = 0x110, btnRight = 0x111, btnMiddle = 0x112, btnTouch = 0x14a };
enum class Kind : uint8_t { keyboard, tablet };
constexpr unsigned pollMs = 4;
constexpr unsigned eventFallbackMs = 200;
constexpr unsigned kEventInputMask = (1U << 9);   // LINUX64_EVENT_INPUT
constexpr long noInputSource = -19;   // Linux's -ENODEV (linux64_input_read): the host has no input source

// usb_kbd_keycode of Linux (drivers/hid/usbhid/usbkbd.c): HID usage -> Linux key code; inverted at start (DroidVMInput's table).
const uint8_t hidToLinux[256] = {
    0,  0,  0,  0, 30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38,
   50, 49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44,  2,  3,
    4,  5,  6,  7,  8,  9, 10, 11, 28,  1, 14, 15, 57, 12, 13, 26,
   27, 43, 43, 39, 40, 41, 51, 52, 53, 58, 59, 60, 61, 62, 63, 64,
   65, 66, 67, 68, 87, 88, 99, 70,119,110,102,104,111,107,109,106,
  105,108,103, 69, 98, 55, 74, 78, 96, 79, 80, 81, 75, 76, 77, 71,
   72, 73, 82, 83, 86,127,116,117,183,184,185,186,187,188,189,190,
  191,192,193,194,134,138,130,132,128,129,131,137,133,135,136,113,
  115,114,  0,  0,  0,121,  0, 89, 93,124, 92, 94, 95,  0,  0,  0,
  122,123, 90, 91, 85,  0,  0,  0,  0,  0,  0,  0,111,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
   29, 42, 56,125, 97, 54,100,126,164,166,165,163,161,115,114,113,
  150,158,159,128,136,177,178,176,142,152,173,140,
};
uint8_t linuxToHid[256];

// QEMU hw/input/hid.c / dev-hid.c report descriptors (as DroidVMInput).
const uint8_t keyboardDescriptor[] = {
  0x05, 0x01, 0x09, 0x06, 0xa1, 0x01,
  0x75, 0x01, 0x95, 0x08, 0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01, 0x81, 0x02,
  0x95, 0x01, 0x75, 0x08, 0x81, 0x01,
  0x95, 0x05, 0x75, 0x01, 0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x91, 0x02,
  0x95, 0x01, 0x75, 0x03, 0x91, 0x01,
  0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x26, 0xff, 0x00, 0x05, 0x07, 0x19, 0x00, 0x2a, 0xff, 0x00, 0x81, 0x00,
  0xc0,
};
const uint8_t tabletDescriptor[] = {
  0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01, 0xa1, 0x00,
  0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02,
  0x95, 0x01, 0x75, 0x05, 0x81, 0x01,
  0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x00, 0x26, 0xff, 0x7f, 0x35, 0x00, 0x46, 0xff, 0x7f, 0x75, 0x10, 0x95, 0x02,
  0x81, 0x02,
  0x05, 0x01, 0x09, 0x38, 0x15, 0x81, 0x25, 0x7f, 0x35, 0x00, 0x45, 0x00, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
  0x05, 0x0c, 0x0a, 0x38, 0x02, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,   // Consumer: AC Pan, the wheel sideways
  0xc0, 0xc0,
};

struct Event { uint16_t type, code; int32_t value; };
static_assert(sizeof(Event) == 8, "evdev record");

int8_t clamp8(int32_t v) { return static_cast<int8_t>(v < -127 ? -127 : v > 127 ? 127 : v); }
uint16_t clamp15(int32_t v) { return static_cast<uint16_t>(v < 0 ? 0 : v > 0x7fff ? 0x7fff : v); }
IOFixed clampFixed(int64_t v)
{
  return static_cast<IOFixed>(v < -0x7fffffffLL ? -0x7fffffffLL : v > 0x7fffffffLL ? 0x7fffffffLL : v);
}

}  // namespace

class XnuHIDDevice : public IOHIDDevice {
  OSDeclareDefaultStructors(XnuHIDDevice)

public:
  Kind fKind = Kind::keyboard;

  IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override;
  OSString *newTransportString() const override { return OSString::withCString("Virtual"); }
  OSString *newManufacturerString() const override { return OSString::withCString("xnulinux"); }
  OSString *newProductString() const override
  {
    return OSString::withCString(fKind == Kind::keyboard ? "xnulinux Keyboard" : "xnulinux Tablet");
  }
  OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(0x1209, 32); }   // pid.codes' open-source vendor ID
  OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(fKind == Kind::keyboard ? 0x5801 : 0x5802, 32); }
  OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(fKind == Kind::keyboard ? 0x58550001 : 0x58550002, 32); }
  OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(kHIDPage_GenericDesktop, 32); }
  OSNumber *newPrimaryUsageNumber() const override
  {
    return OSNumber::withNumber(fKind == Kind::keyboard ? kHIDUsage_GD_Keyboard : kHIDUsage_GD_Mouse, 32);
  }
};

OSDefineMetaClassAndStructors(XnuHIDDevice, IOHIDDevice)

IOReturn XnuHIDDevice::newReportDescriptor(IOMemoryDescriptor **descriptor) const
{
  const uint8_t *bytes = fKind == Kind::keyboard ? keyboardDescriptor : tabletDescriptor;
  size_t length = fKind == Kind::keyboard ? sizeof(keyboardDescriptor) : sizeof(tabletDescriptor);
  *descriptor = IOBufferMemoryDescriptor::withBytes(bytes, length, kIODirectionNone);
  return *descriptor ? kIOReturnSuccess : kIOReturnNoMemory;
}

// Pixel-precise scrolling as a trackpad gives it. A HID wheel is no use for a viewer's two fingers: the event system
// scales a wheel by how fast its reports come, not by what they say (one report 4 pixels, twenty in a third of a second
// 2400, whatever the value in them), and the settings that turn that off did nothing here. This service dispatches
// unaccelerated fixed-point scroll events directly, publishing HIDScrollResolution = 20<<16 so
// IOHIDPointerEventTranslator marks them continuous (hasPreciseScrollingDeltas == YES, pointDeltaAxis = ceil(|delta| * 10)
// in every app) while staying below 50<<16 so its scroll-consume accumulator stays off (clearThreshold == 0). Linux
// REL_WHEEL_HI_RES and REL_HWHEEL_HI_RES carry 3 units per pixel (120 units = 40 px); BTN_TOUCH brackets the gesture
// phases (began, changed, ended). WindowServer applies the guest's natural-scrolling setting
// (com.apple.swipescrolldirection, on by default) after HID translation, so positive deltas scroll down/right with
// natural scrolling on and invert if the guest disables it.
class XnuScroll : public IOHIDEventService {
  OSDeclareDefaultStructors(XnuScroll)

  OSString *fTransport = nullptr, *fManufacturer = nullptr, *fProduct = nullptr;
  OSArray *fElements = nullptr;

public:
  bool handleStart(IOService *provider) override
  {
    if (!IOHIDEventService::handleStart(provider))
      return false;
    fTransport = OSString::withCString("Virtual");
    fManufacturer = OSString::withCString("xnulinux");
    fProduct = OSString::withCString("xnulinux Scroll");
    fElements = OSArray::withCapacity(1);
    if (!fTransport || !fManufacturer || !fProduct || !fElements)
      return false;
    // > 18<<16 sets isContinuousScroll (pixel-precise deltas in every app); < 50<<16 keeps scrollConsume threshold 0.
    setProperty(kIOHIDScrollResolutionKey, 20 << 16, 32);
    setProperty(kIOHIDScrollAccelerationSupportKey, kOSBooleanFalse);
    return true;
  }
  void free() override
  {
    OSSafeReleaseNULL(fTransport);
    OSSafeReleaseNULL(fManufacturer);
    OSSafeReleaseNULL(fProduct);
    OSSafeReleaseNULL(fElements);
    IOHIDEventService::free();
  }
  OSString *getTransport() override { return fTransport; }
  OSString *getManufacturer() override { return fManufacturer; }
  OSString *getProduct() override { return fProduct; }
  UInt32 getVendorID() override { return 0x1209; }
  UInt32 getProductID() override { return 0x5803; }
  UInt32 getLocationID() override { return 0x58550003; }
  UInt32 getPrimaryUsagePage() override { return kHIDPage_GenericDesktop; }
  UInt32 getPrimaryUsage() override { return kHIDUsage_GD_Mouse; }
  OSArray *getReportElements() override { return fElements; }

  void scroll(int32_t x, int32_t y, IOOptionBits options)   // 3 units per pixel (120 units = 40 px)
  {
    AbsoluteTime now;
    clock_get_uptime(&now);
    // IOHIDPointerEventTranslator computes pointDelta = copysign(ceil(|delta| * 10), delta); truncating
    // (units * 65536 / 30) toward zero lands in (px - 10/65536, px] so ceil recovers exact integer pixels.
    IOFixed fy = clampFixed(static_cast<int64_t>(y) * 65536 / 30);
    IOFixed fx = clampFixed(static_cast<int64_t>(x) * 65536 / 30);
    dispatchScrollWheelEventWithFixed(now, fy, fx, 0, options | kHIDDispatchOptionScrollNoAcceleration);
  }
};

OSDefineMetaClassAndStructors(XnuScroll, IOHIDEventService)

class XnuInput : public IOService {
  OSDeclareDefaultStructors(XnuInput)

  XnuHIDDevice *fKeyboard = nullptr, *fTablet = nullptr;
  uint8_t fModifiers = 0, fKeys[6] = {}, fLastKeyboard[8] = {};
  XnuScroll *fScroll = nullptr;
  int32_t fScrollX = 0, fScrollY = 0;
  bool fTouchDown = false, fTouchUp = false, fGesture = false, fGestureBegan = false;
  int32_t fX = 0, fY = 0, fWheel = 0, fPan = 0;
  uint8_t fButtons = 0, fLastTablet[7] = {};
  bool fFirstTablet = true;
  Event fEvents[64];
  IOLock *fWakeLock = nullptr;
  bool fWakePending = false;
  bool fEventDriven = false;

  XnuHIDDevice *makeDevice(Kind kind);
  XnuScroll *makeScroll();
  void event(const Event &e);
  void report();
  void scrollReport();
  static void onHostInputEvent(void *arg);
  static void pollThread(void *self, wait_result_t);

public:
  bool start(IOService *provider) override;
};

OSDefineMetaClassAndStructors(XnuInput, IOService)

XnuHIDDevice *XnuInput::makeDevice(Kind kind)
{
  XnuHIDDevice *device = OSTypeAlloc(XnuHIDDevice);
  if (!device)
    return nullptr;
  device->fKind = kind;
  if (!device->init(nullptr) || !device->attach(this)) {
    device->release();
    return nullptr;
  }
  if (!device->start(this)) {
    device->detach(this);
    device->release();
    return nullptr;
  }
  return device;
}

XnuScroll *XnuInput::makeScroll()
{
  XnuScroll *scroll = OSTypeAlloc(XnuScroll);
  if (!scroll)
    return nullptr;
  if (!scroll->init(nullptr) || !scroll->attach(this)) {
    scroll->release();
    return nullptr;
  }
  if (!scroll->start(this)) {
    scroll->detach(this);
    scroll->release();
    return nullptr;
  }
  return scroll;
}

bool XnuInput::start(IOService *provider)
{
  if (!IOService::start(provider))
    return false;
  for (unsigned usage = 0; usage < 256; usage++)
    if (hidToLinux[usage] && !linuxToHid[hidToLinux[usage]])
      linuxToHid[hidToLinux[usage]] = static_cast<uint8_t>(usage);
  fKeyboard = makeDevice(Kind::keyboard);
  fTablet = makeDevice(Kind::tablet);
  fScroll = makeScroll();
  if (!fKeyboard || !fTablet || !fScroll) {
    IOLog("XnuInput: cannot start the HID devices (keyboard %p, tablet %p, scroll %p)\n", fKeyboard, fTablet, fScroll);
    return false;
  }
  fWakeLock = IOLockAlloc();
  if (fWakeLock && linux64_event_register(kEventInputMask, onHostInputEvent, this) == 0)
    fEventDriven = true;
  registerService();
  thread_t thread;
  if (kernel_thread_start(pollThread, this, &thread) != KERN_SUCCESS)
    return false;
  thread_deallocate(thread);
  IOLog("XnuInput: keyboard and tablet, events from /dev/xnu-input (%s)\n", fEventDriven ? "event-driven" : "polling");
  return true;
}

void XnuInput::onHostInputEvent(void *arg)
{
  XnuInput *input = static_cast<XnuInput *>(arg);
  IOLockLock(input->fWakeLock);
  input->fWakePending = true;
  IOLockWakeup(input->fWakeLock, &input->fWakePending, true);
  IOLockUnlock(input->fWakeLock);
}

void XnuInput::event(const Event &e)
{
  if (e.type == evSyn) {
    if (e.code == synReport)
      report();
    return;
  }
  if (e.type == evKey && e.code < 0x100) {
    if (e.value == 2)   // autorepeat: the event system repeats on its own
      return;
    uint8_t usage = linuxToHid[e.code];
    if (usage >= 0xe0) {
      uint8_t mask = static_cast<uint8_t>(1 << (usage - 0xe0));
      fModifiers = e.value ? fModifiers | mask : fModifiers & ~mask;
    } else if (usage) {
      for (auto &key : fKeys)
        if (key == usage)
          key = 0;
      for (auto &key : fKeys)
        if (e.value && !key) {
          key = usage;
          break;
        }
    }
  } else if (e.type == evKey && e.code == btnTouch) {
    (e.value ? fTouchDown : fTouchUp) = true;
  } else if (e.type == evKey) {
    uint8_t mask = e.code == btnLeft ? 1 : e.code == btnRight ? 2 : e.code == btnMiddle ? 4 : 0;
    fButtons = e.value ? fButtons | mask : fButtons & ~mask;
  } else if (e.type == evAbs) {
    if (e.code == absX)
      fX = e.value;
    else if (e.code == absY)
      fY = e.value;
  } else if (e.type == evRel && e.code == relWheel) {
    fWheel += e.value;
  } else if (e.type == evRel && e.code == relHWheel) {
    fPan += e.value;
  } else if (e.type == evRel && e.code == relWheelHiRes) {
    fScrollY += e.value;
  } else if (e.type == evRel && e.code == relHWheelHiRes) {
    fScrollX += e.value;
  }
}

// At the end of a frame: a report from each device whose state changed.
void XnuInput::report()
{
  uint8_t keyboard[8] = {fModifiers, 0};
  memcpy(keyboard + 2, fKeys, sizeof(fKeys));
  if (memcmp(keyboard, fLastKeyboard, sizeof(keyboard))) {
    memcpy(fLastKeyboard, keyboard, sizeof(keyboard));
    if (IOBufferMemoryDescriptor *r = IOBufferMemoryDescriptor::withBytes(keyboard, sizeof(keyboard), kIODirectionNone)) {
      fKeyboard->handleReport(r);
      r->release();
    }
  }
  uint16_t x = clamp15(fX), y = clamp15(fY);
  int8_t wheel = clamp8(fWheel), pan = clamp8(fPan);
  fWheel = fPan = 0;
  uint8_t tablet[7] = {fButtons, static_cast<uint8_t>(x), static_cast<uint8_t>(x >> 8), static_cast<uint8_t>(y),
                       static_cast<uint8_t>(y >> 8), static_cast<uint8_t>(wheel), static_cast<uint8_t>(pan)};
  if (fFirstTablet || wheel || pan || memcmp(tablet, fLastTablet, sizeof(tablet))) {
    fFirstTablet = false;
    memcpy(fLastTablet, tablet, sizeof(tablet));
    if (IOBufferMemoryDescriptor *r = IOBufferMemoryDescriptor::withBytes(tablet, sizeof(tablet), kIODirectionNone)) {
      fTablet->handleReport(r);
      r->release();
    }
  }
  scrollReport();
}

// The frame's scrolling, with its place in the gesture.
void XnuInput::scrollReport()
{
  if (fTouchDown) {
    fTouchDown = false;
    fGesture = true;
    fGestureBegan = false;
  }
  if (fScrollX || fScrollY) {
    IOOptionBits phase = !fGesture ? 0 : fGestureBegan ? kHIDDispatchOptionPhaseChanged : kHIDDispatchOptionPhaseBegan;
    fGestureBegan = fGesture;
    fScroll->scroll(fScrollX, fScrollY, phase);
    fScrollX = fScrollY = 0;
  }
  if (fTouchUp) {
    fTouchUp = false;
    if (fGesture && fGestureBegan)
      fScroll->scroll(0, 0, kHIDDispatchOptionPhaseEnded);
    fGesture = fGestureBegan = false;
  }
}

void XnuInput::pollThread(void *self, wait_result_t)
{
  XnuInput *input = static_cast<XnuInput *>(self);
  bool failing = false;
  for (;;) {
    long bytes = linux64_input_read(input->fEvents, sizeof(input->fEvents));
    if (bytes == noInputSource) {
      // no input_in: no event will come. The polling ends here; the devices stay, so the system still sees a keyboard
      // (no Keyboard Setup Assistant).
      IOLog("XnuInput: the host has no input source: polling stops\n");
      break;
    }
    // another error is the source's (a failed allocation for the read, say): said once, and the next poll reads the
    // same records again (the host's offset did not move)
    if (bytes < 0 && !failing)
      IOLog("XnuInput: reading the host's input failed (%ld): trying again\n", bytes);
    failing = bytes < 0;
    for (long i = 0; i + 8 <= bytes; i += 8)
      input->event(input->fEvents[i / 8]);
    if (bytes < static_cast<long>(sizeof(input->fEvents))) {
      if (input->fEventDriven) {
        IOLockLock(input->fWakeLock);
        if (!input->fWakePending) {
          AbsoluteTime deadline;
          clock_interval_to_deadline(eventFallbackMs, kMillisecondScale, &deadline);
          IOLockSleepDeadline(input->fWakeLock, &input->fWakePending, deadline, THREAD_UNINT);
        }
        input->fWakePending = false;
        IOLockUnlock(input->fWakeLock);
      } else {
        IOSleep(pollMs);
      }
    }
  }
  thread_terminate(current_thread());
}

// Module start/stop for the collection's kext entry; the driver starts through IOKit matching.
#include <mach/kmod.h>
extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
