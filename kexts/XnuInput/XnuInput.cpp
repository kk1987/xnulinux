// SPDX-License-Identifier: BSD-2-Clause-Patent
// XnuInput: a keyboard, an absolute pointer (tablet), a continuous scroll service, and a Magic Trackpad 2 multitouch
// trackpad (+ actuator) for the hosted macOS, as IOHIDDevices whose reports IOHIDFamily and AppleMultitouchDriver turn
// into native macOS keyboard, pointer, and multi-finger trackpad gesture events.
//
// Events arrive from the host as Linux evdev records {u16 type, u16 code, s32 value} written to /dev/xnu-input (or
// xnu.ko's input_in file), read through linux64_input_read().
// - EV_KEY (< 0x100): keyboard
// - EV_ABS (ABS_X/ABS_Y) + EV_KEY (BTN_LEFT/RIGHT/MIDDLE) + EV_REL (REL_WHEEL/REL_HWHEEL): absolute tablet
// - EV_REL (REL_WHEEL_HI_RES/REL_HWHEEL_HI_RES) + EV_KEY (BTN_TOUCH): XnuScroll pixel-precise scroll
// - EV_ABS (ABS_MT_*) + EV_KEY (BTN_0 = 0x100): Magic Trackpad 2 (0x05AC:0x0281) raw multi-touch passthrough
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOService.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/hid/IOHIDEventServiceKeys.h>
#include <IOKit/hidevent/IOHIDEventService.h>
#include <IOKit/hidevent/IOHIDEventDriver.h>
#include <IOKit/hid/IOHIDEvent.h>
#include <kern/clock.h>
#include <kern/thread.h>

extern "C" long linux64_input_read(void *buffer, unsigned long size);
extern "C" int linux64_event_register(unsigned int event_mask, void (*handler)(void *), void *arg);

namespace {

enum : uint16_t { evSyn = 0, evKey = 1, evRel = 2, evAbs = 3, synReport = 0 };
// The host's touchscreen: ABS_MT_* codes under a type Linux does not use (EV_MAX is 0x1f), so its contacts stay
// apart from the trackpad's.
constexpr uint16_t evTouchscreen = 0x1e;
enum : uint16_t {
  absX = 0x00, absY = 0x01,
  absMtSlot = 0x2f, absMtTouchMajor = 0x30, absMtTouchMinor = 0x31,
  absMtPositionX = 0x35, absMtPositionY = 0x36, absMtTrackingId = 0x39, absMtPressure = 0x3a,
  relHWheel = 0x06, relWheel = 0x08, relWheelHiRes = 0x0b, relHWheelHiRes = 0x0c,
  keyNextSong = 163, keyPlayPause = 164, keyPreviousSong = 165, keyStopCd = 166,
  btnTrackpad = 0x100,   // BTN_0: physical clickpad button (distinct from tablet BTN_LEFT)
  btnLeft = 0x110, btnRight = 0x111, btnMiddle = 0x112, btnTouch = 0x14a,
};
enum class Kind : uint8_t { keyboard, tablet, trackpad, actuator, consumer, backlight, touchscreen };
constexpr char kDisplayContainerUUID[] = "44726F69-6456-4D00-0000-000000000001";
constexpr uint32_t kBacklightMinNits = 400;      // 4.00 nits (unit exponent -2)
constexpr uint32_t kBacklightMaxNits = 50000;    // 500.00 nits
constexpr uint32_t kBacklightDefaultNits = 22720;
constexpr unsigned pollMs = 4;
constexpr unsigned eventFallbackMs = 200;
constexpr unsigned kEventInputMask = (1U << 9);   // LINUX64_EVENT_INPUT
constexpr long noInputSource = -19;               // Linux's -ENODEV

// Apple Magic Trackpad 2 / MacBookAir10,1 built-in SPI trackpad protocol constants.
// The range of the positions the host writes.
constexpr int32_t kMt2MaxX = 8134;
constexpr int32_t kMt2MaxY = 5206;
// Physical sensor dimensions in 0.01 mm units (121.0 mm x 76.0 mm: HP OmniBook X 14 Synaptics clickpad).
constexpr uint32_t kMt2PhysWidth = 12100;
constexpr uint32_t kMt2PhysHeight = 7600;
// A report's position is in 0.02 mm from the center, y up; macOS adds 50 mm to y. The sensor region (report 0xD9, four
// little-endian int16: left, bottom, right, top in 0.01 mm of macOS's coordinates) is the pad's own, so that its edges
// are the edges macOS sees.
constexpr int32_t kMt2HalfW = kMt2PhysWidth / 2;
constexpr int32_t kMt2HalfH = kMt2PhysHeight / 2;
constexpr int32_t kMt2CenterY = 5000;
#define MT2_LE16(v) static_cast<uint8_t>(static_cast<uint16_t>(v) & 0xFFu), static_cast<uint8_t>(static_cast<uint16_t>(v) >> 8)
#define MT2_SENSOR_REGION MT2_LE16(-kMt2HalfW), MT2_LE16(kMt2CenterY - kMt2HalfH), MT2_LE16(kMt2HalfW), MT2_LE16(kMt2CenterY + kMt2HalfH)
// Two contacts at least this far apart (host units, 20 mm), and more so up and down than sideways: thumb and index.
constexpr int32_t kMt2ThumbMinDy = kMt2MaxY * 20 / 76;
constexpr unsigned kMt2MaxFingers = 10;

constexpr uint8_t kTouchStateInactive = 0x0;
constexpr uint8_t kTouchStateStart    = 0x3;   // NEAR | TRANSITION
constexpr uint8_t kTouchStateActive   = 0x4;   // CONTACT
constexpr uint8_t kTouchStateStop     = 0x7;   // CONTACT | NEAR | TRANSITION
constexpr uint8_t kMt2FingerUndefined = 0;
constexpr uint8_t kMt2FingerThumb     = 1;
constexpr uint8_t kMt2FingerIndex     = 2;
constexpr uint8_t kMt2FingerMiddle    = 3;
constexpr uint8_t kMt2FingerRing      = 4;
constexpr uint8_t kMt2FingerLittle    = 5;

struct __attribute__((packed)) Mt2Finger {
  int16_t x : 13;
  int16_t y : 13;
  uint8_t finger : 3;
  uint8_t state : 3;
  uint8_t touchMajor;
  uint8_t touchMinor;
  uint8_t size;
  uint8_t pressure;
  uint8_t identifier : 4;
  uint8_t reserved : 1;
  uint8_t angle : 3;
};
static_assert(sizeof(Mt2Finger) == 9, "MT2 finger struct size");

struct __attribute__((packed)) Mt2ReportHeader {
  uint8_t reportId;
  uint8_t button;
  uint8_t unused[5];
  uint8_t touchActive;
  uint8_t multitouchReportId;
  uint8_t timestamp[3];
};
static_assert(sizeof(Mt2ReportHeader) == 12, "MT2 header size");

struct __attribute__((packed)) Mt2Report {
  Mt2ReportHeader hdr;
  Mt2Finger fingers[kMt2MaxFingers];
};

// usb_kbd_keycode of Linux (drivers/hid/usbhid/usbkbd.c): HID usage -> Linux key code; inverted at start.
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
  0x05, 0x0c, 0x0a, 0x38, 0x02, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,   // Consumer: AC Pan
  0xc0, 0xc0,
};
// Magic Trackpad 2 HID report descriptor (Mouse 0x02 + TouchPad 0x3F + Vendor MT 0x44).
const uint8_t trackpadDescriptor[] = {
  0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01, 0xa1, 0x00, 0x05, 0x09, 0x19, 0x01, 0x29, 0x03,
  0x15, 0x00, 0x25, 0x01, 0x85, 0x02, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x05,
  0x81, 0x01, 0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x02,
  0x81, 0x06, 0x95, 0x04, 0x75, 0x08, 0x81, 0x01, 0xc0, 0xc0, 0x05, 0x0d, 0x09, 0x05, 0xa1, 0x01,
  0x06, 0x00, 0xff, 0x09, 0x0c, 0x15, 0x00, 0x26, 0xff, 0x00, 0x75, 0x08, 0x95, 0x10, 0x85, 0x3f,
  0x81, 0x22, 0xc0, 0x06, 0x00, 0xff, 0x09, 0x0c, 0xa1, 0x01, 0x06, 0x00, 0xff, 0x09, 0x0c, 0x15,
  0x00, 0x26, 0xff, 0x00, 0x85, 0x44, 0x75, 0x08, 0x96, 0x6b, 0x05, 0x81, 0x00, 0xc0,
};
// The host's touchscreen as a standard HID multi-touch digitizer (Digitizer / Touch Screen). The generic
// IOHIDEventDriver turns its reports into digitizer events (XnuTouchscreenDriver below; its personality,
// XnuInput.json's XnuTouchscreenEventDriver, also names the display it covers for WindowServer's direct touch).
// Report 1 carries kTsMaxContacts contacts of {tip switch, in range, confidence, contact id, x, y} and the contact
// count; feature report 2 the contact count maximum.
constexpr unsigned kTsMaxContacts = 10;
constexpr unsigned kTsPhysW = 3016;   // 301.6 mm x 188.5 mm: the HP OmniBook X 14's 14" 16:10 panel
constexpr unsigned kTsPhysH = 1885;
#define XNU_TS_FINGER \
  0x09, 0x22, 0xa1, 0x02,                         /* Finger, Collection (Logical) */ \
  0x35, 0x00, 0x45, 0x00, 0x55, 0x00, 0x65, 0x00, /* no physical range or unit */ \
  0x09, 0x42, 0x09, 0x32, 0x09, 0x47, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x03, 0x81, 0x02, \
                                                  /* Tip Switch, In Range, Confidence */ \
  0x75, 0x05, 0x95, 0x01, 0x81, 0x03,             /* padding */ \
  0x09, 0x51, 0x26, 0xff, 0x00, 0x75, 0x08, 0x81, 0x02, /* Contact Identifier */ \
  0x05, 0x01, 0x26, 0xff, 0x7f, 0x75, 0x10, 0x55, 0x0e, 0x65, 0x11, /* X, Y: 0..32767, 0.1 mm */ \
  0x46, kTsPhysW & 0xff, kTsPhysW >> 8, 0x09, 0x30, 0x81, 0x02, \
  0x46, kTsPhysH & 0xff, kTsPhysH >> 8, 0x09, 0x31, 0x81, 0x02, \
  0x05, 0x0d, 0xc0,
const uint8_t touchscreenDescriptor[] = {
  0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01, 0x85, 0x01,
  XNU_TS_FINGER XNU_TS_FINGER XNU_TS_FINGER XNU_TS_FINGER XNU_TS_FINGER
  XNU_TS_FINGER XNU_TS_FINGER XNU_TS_FINGER XNU_TS_FINGER XNU_TS_FINGER
  0x35, 0x00, 0x45, 0x00, 0x55, 0x00, 0x65, 0x00,
  0x09, 0x54, 0x25, kTsMaxContacts, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,   // Contact Count
  0x85, 0x02, 0x09, 0x55, 0xb1, 0x02,                                       // Contact Count Maximum
  0xc0,
};
#undef XNU_TS_FINGER
struct __attribute__((packed)) TsContact {
  // bit 0 tip switch, bit 1 in range, bit 2 confidence: IOHIDEventDriver makes a contact a finger only when its
  // Confidence (Touch Valid) is 1, a hand otherwise, and Dock takes only fingers
  uint8_t flags;
  uint8_t id;
  uint16_t x, y;
};
struct __attribute__((packed)) TsReport {
  uint8_t reportId;
  TsContact contacts[kTsMaxContacts];
  uint8_t count;
};
static_assert(sizeof(TsReport) == 2 + 6 * kTsMaxContacts, "touchscreen report size");

// Paired Apple Actuator HID report descriptor (Vendor 0xFF00 / 0x0D).
const uint8_t actuatorDescriptor[] = {
  0x06, 0x00, 0xff, 0x09, 0x0d, 0xa1, 0x01, 0x06, 0x00, 0xff, 0x09, 0x0d, 0x15, 0x00, 0x26, 0xff,
  0x00, 0x75, 0x08, 0x85, 0x3f, 0x96, 0x0f, 0x00, 0x81, 0x02, 0x09, 0x0d, 0x85, 0x53, 0x96, 0x3f,
  0x00, 0x91, 0x02, 0xc0,
};
// Standard USB HID Consumer Control media keys (Usage Page 0x0C): Play/Pause, Next, Previous, Stop.
const uint8_t consumerDescriptor[] = {
  0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01,
  0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x04,
  0x09, 0xcd,   // Play/Pause (bit 0)
  0x09, 0xb5,   // Scan Next Track (bit 1)
  0x09, 0xb6,   // Scan Previous Track (bit 2)
  0x09, 0xb7,   // Stop (bit 3)
  0x81, 0x02,
  0x75, 0x04, 0x95, 0x01, 0x81, 0x01,
  0xc0,
};
// Standard USB HID Monitor Control (0x80/0x01) with VESA Virtual Controls Brightness (0x82/0x10)
// Feature Report in centi-nits (4.00 .. 500.00 nits), matching CoreBrightness BCHIDBrtControl.
const uint8_t backlightDescriptor[] = {
  0x05, 0x80,                   // Usage Page (Monitor)
  0x09, 0x01,                   // Usage (Monitor Control)
  0xa1, 0x01,                   // Collection (Application)
  0x85, 0x01,                   //   Report ID (1)
  0x05, 0x82,                   //   Usage Page (VESA Virtual Controls)
  0x09, 0x10,                   //   Usage (Brightness)
  0x16, 0x90, 0x01,             //   Logical Minimum (400)
  0x27, 0x50, 0xc3, 0x00, 0x00, //   Logical Maximum (50000)
  0x36, 0x90, 0x01,             //   Physical Minimum (400)
  0x47, 0x50, 0xc3, 0x00, 0x00, //   Physical Maximum (50000)
  0x55, 0x0e,                   //   Unit Exponent (-2 => 0.01 nits/LSB)
  0x75, 0x20,                   //   Report Size (32)
  0x95, 0x01,                   //   Report Count (1)
  0xb1, 0x02,                   //   Feature (Data, Var, Abs)
  0xc0,                         // End Collection
};

struct Event { uint16_t type, code; int32_t value; };
static_assert(sizeof(Event) == 8, "evdev record");

int8_t clamp8(int32_t v) { return static_cast<int8_t>(v < -127 ? -127 : v > 127 ? 127 : v); }
uint8_t clampU8(int32_t v) { return static_cast<uint8_t>(v < 0 ? 0 : v > 255 ? 255 : v); }
uint16_t clamp15(int32_t v) { return static_cast<uint16_t>(v < 0 ? 0 : v > 0x7fff ? 0x7fff : v); }
int32_t clampRange(int32_t v, int32_t lo, int32_t hi) { return v < lo ? lo : v > hi ? hi : v; }
IOFixed clampFixed(int64_t v)
{
  return static_cast<IOFixed>(v < -0x7fffffffLL ? -0x7fffffffLL : v > 0x7fffffffLL ? 0x7fffffffLL : v);
}

void encodeMt2Timestamp(uint64_t ms, uint8_t out[3])
{
  out[0] = static_cast<uint8_t>(((ms << 3) & 0xFFu) | 0x04u);
  out[1] = static_cast<uint8_t>((ms >> 5) & 0xFFu);
  out[2] = static_cast<uint8_t>((ms >> 13) & 0xFFu);
}

}  // namespace

class XnuHIDDevice : public IOHIDDevice {
  OSDeclareDefaultStructors(XnuHIDDevice)

  IOLock *fReportLock = nullptr;
  uint8_t fPending[32] = {};
  size_t fPendingLen = 0;
  uint32_t fBacklightNits = kBacklightDefaultNits;
  uint64_t fBacklightSeq = 0;

public:
  Kind fKind = Kind::keyboard;

  bool start(IOService *provider) override;
  void free() override;
  IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override;
  IOReturn getReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options) override;
  IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options) override;
  IOReturn setProperties(OSObject *properties) override;

  OSString *newTransportString() const override
  {
    return OSString::withCString((fKind == Kind::trackpad || fKind == Kind::actuator) ? "I2C" : "Virtual");
  }
  OSString *newManufacturerString() const override
  {
    return OSString::withCString((fKind == Kind::trackpad || fKind == Kind::actuator) ? "Apple Inc." : "xnulinux");
  }
  OSString *newProductString() const override
  {
    switch (fKind) {
      case Kind::keyboard:  return OSString::withCString("xnulinux Keyboard");
      case Kind::tablet:    return OSString::withCString("xnulinux Tablet");
      case Kind::trackpad:  return OSString::withCString("Magic Trackpad 2");
      case Kind::actuator:  return OSString::withCString("Magic Trackpad 2");
      case Kind::consumer:  return OSString::withCString("xnulinux Media");
      case Kind::backlight: return OSString::withCString("xnulinux Display Backlight");
      case Kind::touchscreen: return OSString::withCString("xnulinux Touchscreen");
    }
    return OSString::withCString("xnulinux");
  }
  OSString *newSerialNumberString() const override
  {
    if (fKind == Kind::trackpad)
      return OSString::withCString("xnulinux-trackpad");
    if (fKind == Kind::actuator)
      return OSString::withCString("xnulinux-actuator");
    if (fKind == Kind::touchscreen)
      return OSString::withCString("xnulinux-touchscreen");
    return nullptr;
  }
  OSNumber *newVendorIDNumber() const override
  {
    return OSNumber::withNumber((fKind == Kind::trackpad || fKind == Kind::actuator) ? 0x05AC : 0x1209, 32);
  }
  OSNumber *newProductIDNumber() const override
  {
    if (fKind == Kind::trackpad || fKind == Kind::actuator)
      return OSNumber::withNumber(0x0281, 32);   // MacBookAir10,1 built-in SPI trackpad (AppleTopCaseDriverV2)
    if (fKind == Kind::consumer)
      return OSNumber::withNumber(0x5803, 32);
    if (fKind == Kind::backlight)
      return OSNumber::withNumber(0x5804, 32);
    if (fKind == Kind::touchscreen)
      return OSNumber::withNumber(0x5805, 32);
    return OSNumber::withNumber(fKind == Kind::keyboard ? 0x5801 : 0x5802, 32);
  }
  OSNumber *newVersionNumber() const override
  {
    return OSNumber::withNumber((fKind == Kind::trackpad || fKind == Kind::actuator) ? 0x0804 : 0x0100, 32);
  }
  OSNumber *newLocationIDNumber() const override
  {
    if (fKind == Kind::trackpad || fKind == Kind::actuator)
      return OSNumber::withNumber(0x14400000, 32);
    if (fKind == Kind::consumer)
      return OSNumber::withNumber(0x58550003, 32);
    if (fKind == Kind::backlight)
      return OSNumber::withNumber(0x58550004, 32);
    if (fKind == Kind::touchscreen)
      return OSNumber::withNumber(0x58550005, 32);
    return OSNumber::withNumber(fKind == Kind::keyboard ? 0x58550001 : 0x58550002, 32);
  }
  OSNumber *newPrimaryUsagePageNumber() const override
  {
    if (fKind == Kind::actuator)
      return OSNumber::withNumber(0xFF00, 32);
    if (fKind == Kind::consumer)
      return OSNumber::withNumber(kHIDPage_Consumer, 32);
    if (fKind == Kind::backlight)
      return OSNumber::withNumber(0x0080, 32);   // Monitor
    if (fKind == Kind::touchscreen)
      return OSNumber::withNumber(0x000D, 32);   // Digitizer
    return OSNumber::withNumber(kHIDPage_GenericDesktop, 32);
  }
  OSNumber *newPrimaryUsageNumber() const override
  {
    if (fKind == Kind::actuator)
      return OSNumber::withNumber(0x000D, 32);
    if (fKind == Kind::consumer)
      return OSNumber::withNumber(kHIDUsage_Csmr_ConsumerControl, 32);
    if (fKind == Kind::backlight)
      return OSNumber::withNumber(0x0001, 32);   // Monitor Control
    if (fKind == Kind::touchscreen)
      return OSNumber::withNumber(0x0004, 32);   // Touch Screen
    return OSNumber::withNumber(fKind == Kind::keyboard ? kHIDUsage_GD_Keyboard : kHIDUsage_GD_Mouse, 32);
  }
};

OSDefineMetaClassAndStructors(XnuHIDDevice, IOHIDDevice)

bool XnuHIDDevice::start(IOService *provider)
{
  if (!fReportLock)
    fReportLock = IOLockAlloc();
  if (fKind == Kind::backlight) {
    setProperty("kUSBContainerID", kDisplayContainerUUID);
    setProperty("BacklightNits", fBacklightNits, 32);
    setProperty("BacklightSeq", fBacklightSeq, 64);
  }
  if (fKind == Kind::touchscreen) {
    setProperty("kUSBContainerID", kDisplayContainerUUID);   // the same container as the display and its backlight
  }
  return IOHIDDevice::start(provider);
}

void XnuHIDDevice::free()
{
  if (fReportLock) {
    IOLockFree(fReportLock);
    fReportLock = nullptr;
  }
  IOHIDDevice::free();
}

IOReturn XnuHIDDevice::newReportDescriptor(IOMemoryDescriptor **descriptor) const
{
  const uint8_t *bytes = keyboardDescriptor;
  size_t length = sizeof(keyboardDescriptor);
  if (fKind == Kind::tablet) {
    bytes = tabletDescriptor;
    length = sizeof(tabletDescriptor);
  } else if (fKind == Kind::trackpad) {
    bytes = trackpadDescriptor;
    length = sizeof(trackpadDescriptor);
  } else if (fKind == Kind::actuator) {
    bytes = actuatorDescriptor;
    length = sizeof(actuatorDescriptor);
  } else if (fKind == Kind::consumer) {
    bytes = consumerDescriptor;
    length = sizeof(consumerDescriptor);
  } else if (fKind == Kind::backlight) {
    bytes = backlightDescriptor;
    length = sizeof(backlightDescriptor);
  } else if (fKind == Kind::touchscreen) {
    bytes = touchscreenDescriptor;
    length = sizeof(touchscreenDescriptor);
  }
  *descriptor = IOBufferMemoryDescriptor::withBytes(bytes, length, kIODirectionNone);
  return *descriptor ? kIOReturnSuccess : kIOReturnNoMemory;
}

IOReturn XnuHIDDevice::setReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options)
{
  if (fKind == Kind::actuator)
    return kIOReturnSuccess;
  if (fKind == Kind::backlight) {
    if (!report)
      return kIOReturnBadArgument;
    uint32_t reportId = options & 0xFFu;
    if (reportType != kIOHIDReportTypeFeature || (reportId != 0x01 && reportId != 0x00))
      return kIOReturnUnsupported;
    uint8_t req[8] = {};
    IOByteCount rlen = report->getLength();
    if (rlen > sizeof(req))
      rlen = sizeof(req);
    report->prepare();
    report->readBytes(0, req, rlen);
    report->complete();
    const uint8_t *p = nullptr;
    if (rlen >= 5 && req[0] == 0x01)
      p = req + 1;
    else if (rlen >= 4)
      p = req;
    else
      return kIOReturnBadArgument;
    uint32_t val = static_cast<uint32_t>(p[0]) |
                   (static_cast<uint32_t>(p[1]) << 8) |
                   (static_cast<uint32_t>(p[2]) << 16) |
                   (static_cast<uint32_t>(p[3]) << 24);
    if (val < kBacklightMinNits)
      val = kBacklightMinNits;
    if (val > kBacklightMaxNits)
      val = kBacklightMaxNits;
    uint64_t seq = 0;
    if (fReportLock)
      IOLockLock(fReportLock);
    fBacklightNits = val;
    seq = ++fBacklightSeq;
    if (fReportLock)
      IOLockUnlock(fReportLock);
    setProperty("BacklightNits", val, 32);
    setProperty("BacklightSeq", seq, 64);
    messageClients(kIOMessageServicePropertyChange);
    return kIOReturnSuccess;
  }
  if (fKind != Kind::trackpad)
    return IOHIDDevice::setReport(report, reportType, options);
  if (!report)
    return kIOReturnBadArgument;

  uint32_t reportId = options & 0xFFu;
  if (reportId == 0x01) {
    uint8_t req[8] = {};
    IOByteCount rlen = report->getLength();
    if (rlen > sizeof(req))
      rlen = sizeof(req);
    report->prepare();
    report->readBytes(0, req, rlen);
    report->complete();

    uint8_t sub = rlen >= 2 ? req[1] : 0;
    uint8_t resp[24] = {};
    size_t respLen = 0;
    uint8_t wLo = static_cast<uint8_t>(kMt2PhysWidth & 0xFFu);
    uint8_t wHi = static_cast<uint8_t>((kMt2PhysWidth >> 8) & 0xFFu);
    uint8_t hLo = static_cast<uint8_t>(kMt2PhysHeight & 0xFFu);
    uint8_t hHi = static_cast<uint8_t>((kMt2PhysHeight >> 8) & 0xFFu);

    switch (sub) {
      case 0xDB: { const uint8_t b[] = {0x01, 0xDB, 0x00, 0x49, 0x00}; memcpy(resp, b, sizeof(b)); respLen = sizeof(b); break; }
      case 0xD1: { const uint8_t b[] = {0x01, 0xD1, 0x00, 0x01, 0x00}; memcpy(resp, b, sizeof(b)); respLen = sizeof(b); break; }
      case 0xD3: { const uint8_t b[] = {0x01, 0xD3, 0x00, 0x0C, 0x00}; memcpy(resp, b, sizeof(b)); respLen = sizeof(b); break; }
      case 0xD0: { const uint8_t b[] = {0x01, 0xD0, 0x00, 0x0F, 0x00}; memcpy(resp, b, sizeof(b)); respLen = sizeof(b); break; }
      case 0xA1: { const uint8_t b[] = {0x01, 0xA1, 0x00, 0x06, 0x00}; memcpy(resp, b, sizeof(b)); respLen = sizeof(b); break; }
      case 0x7F: { const uint8_t b[] = {0x01, 0x7F, 0x00, 0x04, 0x00}; memcpy(resp, b, sizeof(b)); respLen = sizeof(b); break; }
      case 0xC8: { const uint8_t b[] = {0x01, 0xC8, 0x00, 0x01, 0x00}; memcpy(resp, b, sizeof(b)); respLen = sizeof(b); break; }
      case 0xD9: {
        const uint8_t b[] = {0xD9, wLo, wHi, 0x00, 0x00, hLo, hHi, 0x00, 0x00,
                             MT2_SENSOR_REGION};
        memcpy(resp, b, sizeof(b));
        respLen = sizeof(b);
        break;
      }
      default: break;
    }
    if (fReportLock)
      IOLockLock(fReportLock);
    memcpy(fPending, resp, respLen);
    fPendingLen = respLen;
    if (fReportLock)
      IOLockUnlock(fReportLock);
  }
  return kIOReturnSuccess;
}

IOReturn XnuHIDDevice::getReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options)
{
  if (fKind == Kind::backlight) {
    if (!report)
      return kIOReturnBadArgument;
    uint32_t reportId = options & 0xFFu;
    if (reportType != kIOHIDReportTypeFeature || (reportId != 0x01 && reportId != 0x00))
      return kIOReturnUnsupported;
    uint32_t val = kBacklightDefaultNits;
    if (fReportLock)
      IOLockLock(fReportLock);
    val = fBacklightNits;
    if (fReportLock)
      IOLockUnlock(fReportLock);
    uint8_t buf[5] = {
      0x01,
      static_cast<uint8_t>(val & 0xffu),
      static_cast<uint8_t>((val >> 8) & 0xffu),
      static_cast<uint8_t>((val >> 16) & 0xffu),
      static_cast<uint8_t>((val >> 24) & 0xffu),
    };
    IOByteCount dstLen = report->getLength();
    size_t len = dstLen < sizeof(buf) ? dstLen : sizeof(buf);
    report->prepare();
    report->writeBytes(0, buf, len);
    report->complete();
    return kIOReturnSuccess;
  }
  if (fKind == Kind::touchscreen) {
    if (!report)
      return kIOReturnBadArgument;
    if (reportType != kIOHIDReportTypeFeature || (options & 0xFFu) != 0x02)
      return kIOReturnUnsupported;
    uint8_t buf[2] = {0x02, kTsMaxContacts};
    IOByteCount dstLen = report->getLength();
    report->prepare();
    report->writeBytes(0, buf, dstLen < sizeof(buf) ? dstLen : sizeof(buf));
    report->complete();
    return kIOReturnSuccess;
  }
  if (fKind != Kind::trackpad)
    return IOHIDDevice::getReport(report, reportType, options);
  if (!report)
    return kIOReturnBadArgument;

  uint32_t reportId = options & 0xFFu;
  uint8_t buf[96] = {};
  size_t len = 0;

  uint8_t wLo = static_cast<uint8_t>(kMt2PhysWidth & 0xFFu);
  uint8_t wHi = static_cast<uint8_t>((kMt2PhysWidth >> 8) & 0xFFu);
  uint8_t hLo = static_cast<uint8_t>(kMt2PhysHeight & 0xFFu);
  uint8_t hHi = static_cast<uint8_t>((kMt2PhysHeight >> 8) & 0xFFu);

  switch (reportId) {
    case 0x00: { const uint8_t b[] = {0x00, 0x01}; memcpy(buf, b, sizeof(b)); len = sizeof(b); break; }
    case 0x01: {
      if (fReportLock)
        IOLockLock(fReportLock);
      len = fPendingLen;
      if (len > sizeof(buf))
        len = sizeof(buf);
      if (len)
        memcpy(buf, fPending, len);
      if (fReportLock)
        IOLockUnlock(fReportLock);
      if (!len)
        return kIOReturnNoResources;
      break;
    }
    case 0x02: { const uint8_t b[] = {0x02, 0x01}; memcpy(buf, b, sizeof(b)); len = sizeof(b); break; }
    case 0xD1: { const uint8_t b[] = {0xD1, 0x81}; memcpy(buf, b, sizeof(b)); len = sizeof(b); break; }
    case 0xD3: {
      const uint8_t b[] = {0xD3, 0x01, 0x16, 0x1E, 0x03, 0x95, 0x00, 0x14, 0x1E, 0x62, 0x05, 0x00, 0x00};
      memcpy(buf, b, sizeof(b));
      len = sizeof(b);
      break;
    }
    case 0xD0: {
      const uint8_t b[] = {0xD0, 0x02, 0x01, 0x00, 0x14, 0x01, 0x00, 0x1E, 0x00, 0x02, 0x14, 0x02, 0x01, 0x0E, 0x02, 0x00};
      memcpy(buf, b, sizeof(b));
      len = sizeof(b);
      break;
    }
    case 0xA1: {
      const uint8_t b[] = {0xA1, 0x00, 0x00, 0x05, 0x00, 0xFC, 0x01};
      memcpy(buf, b, sizeof(b));
      len = sizeof(b);
      break;
    }
    case 0xD9: {
      const uint8_t b[] = {0xD9, wLo, wHi, 0x00, 0x00, hLo, hHi, 0x00, 0x00,
                           MT2_SENSOR_REGION};
      memcpy(buf, b, sizeof(b));
      len = sizeof(b);
      break;
    }
    case 0x7F: { const uint8_t b[] = {0x7F, 0x00, 0x00, 0x00, 0x00}; memcpy(buf, b, sizeof(b)); len = sizeof(b); break; }
    case 0xC8: { const uint8_t b[] = {0xC8, 0x08}; memcpy(buf, b, sizeof(b)); len = sizeof(b); break; }
    case 0xDB: {
      const uint8_t b[] = {
        0xDB, 0x01, 0x02, 0x00,
        0xD1, 0x81,
        0x0D, 0x00,
        0xD3, 0x01, 0x16, 0x1E, 0x03, 0x95, 0x00, 0x14, 0x1E, 0x62, 0x05, 0x00, 0x00,
        0x10, 0x00,
        0xD0, 0x02, 0x01, 0x00, 0x14, 0x01, 0x00, 0x1E, 0x00, 0x02, 0x14, 0x02, 0x01, 0x0E, 0x02, 0x00,
        0x07, 0x00,
        0xA1, 0x00, 0x00, 0x05, 0x00, 0xFC, 0x01,
        0x11, 0x00,
        0xD9, wLo, wHi, 0x00, 0x00, hLo, hHi, 0x00, 0x00,
        MT2_SENSOR_REGION,
        0x7F, 0x00, 0x00, 0x00, 0x00,
      };
      memcpy(buf, b, sizeof(b));
      len = sizeof(b);
      break;
    }
    default:
      break;
  }

  if (len) {
    IOByteCount dstLen = report->getLength();
    if (len > dstLen)
      len = dstLen;
    report->prepare();
    report->writeBytes(0, buf, len);
    report->complete();
  }
  return kIOReturnSuccess;
}

IOReturn XnuHIDDevice::setProperties(OSObject *properties)
{
  if (fKind == Kind::backlight) {
    if (OSDictionary *dict = OSDynamicCast(OSDictionary, properties)) {
      if (OSNumber *num = OSDynamicCast(OSNumber, dict->getObject("HostBacklightNits"))) {
        uint32_t val = num->unsigned32BitValue();
        if (val < kBacklightMinNits)
          val = kBacklightMinNits;
        if (val > kBacklightMaxNits)
          val = kBacklightMaxNits;
        if (fReportLock)
          IOLockLock(fReportLock);
        fBacklightNits = val;
        if (fReportLock)
          IOLockUnlock(fReportLock);
        setProperty("BacklightNits", val, 32);
        return kIOReturnSuccess;
      }
    }
  }
  return IOHIDDevice::setProperties(properties);
}

// Pixel-precise scrolling as a trackpad gives it (used when host sends REL_WHEEL_HI_RES without raw touchpad grab).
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
    IOFixed fy = clampFixed(static_cast<int64_t>(y) * 65536 / 30);
    IOFixed fx = clampFixed(static_cast<int64_t>(x) * 65536 / 30);
    dispatchScrollWheelEventWithFixed(now, fy, fx, 0, options | kHIDDispatchOptionScrollNoAcceleration);
  }
};

OSDefineMetaClassAndStructors(XnuScroll, IOHIDEventService)

// The touchscreen's event driver (XnuInput.json's XnuTouchscreenEventDriver): IOHIDEventDriver with the digitizer
// collection it dispatches for each report marked as a hand. IOHIDEventDriver makes the collection a finger (its line
// meant to make a multi-finger one a hand only reads the field), and Dock's direct touch decoder takes nothing but a
// hand, so a touch on the Dock or in Mission Control did nothing; BackBoard and the apps take either.
class XnuTouchscreenDriver : public IOHIDEventDriver {
  OSDeclareDefaultStructors(XnuTouchscreenDriver)

  static constexpr IOHIDEventType kDigitizerEvent = 11;            // kIOHIDEventTypeDigitizer
  static constexpr uint32_t kDigitizerTypeField = (11u << 16) | 4;  // kIOHIDEventFieldDigitizerType
  static constexpr SInt32 kTransducerHand = 3;                      // kIOHIDDigitizerTransducerTypeHand

public:
  void dispatchEvent(IOHIDEvent *event, IOOptionBits options = 0) override
  {
    if (event && event->getType() == kDigitizerEvent)
      event->setIntegerValue(kDigitizerTypeField, kTransducerHand);
    IOHIDEventDriver::dispatchEvent(event, options);
  }
};

OSDefineMetaClassAndStructors(XnuTouchscreenDriver, IOHIDEventDriver)

struct MtSlot {
  int32_t trackingId = -1;
  int32_t x = 0, y = 0;
  uint8_t major = 0, minor = 0, pressure = 0;
  uint8_t finger = kMt2FingerIndex;   // Mt2Finger's type, kept from landing to lift
  bool active = false;
  bool wasActive = false;
  bool released = false;
};

class XnuInput : public IOService {
  OSDeclareDefaultStructors(XnuInput)

  XnuHIDDevice *fKeyboard = nullptr, *fTablet = nullptr, *fConsumer = nullptr, *fBacklight = nullptr;
  XnuHIDDevice *fTrackpad = nullptr, *fActuator = nullptr;
  uint8_t fModifiers = 0, fKeys[6] = {}, fLastKeyboard[8] = {};
  uint8_t fConsumerBits = 0, fLastConsumerBits = 0;
  XnuScroll *fScroll = nullptr;
  int32_t fScrollX = 0, fScrollY = 0;
  bool fTouchDown = false, fTouchUp = false, fGesture = false, fGestureBegan = false;
  int32_t fX = 0, fY = 0, fWheel = 0, fPan = 0;
  uint8_t fButtons = 0, fLastTablet[7] = {};
  bool fFirstTablet = true;

  // Multi-touch trackpad state (Linux MT Protocol B -> Apple MT2 HID reports)
  MtSlot fMtSlots[kMt2MaxFingers] = {};
  unsigned fCurSlot = 0;
  bool fTpButton = false;
  bool fTpDirty = false;
  bool fTpWasAnyActive = false;
  uint64_t fTpStartNs = 0;

  // Touchscreen contacts (evTouchscreen ABS_MT_* -> touchscreen report 1)
  XnuHIDDevice *fTouchscreen = nullptr;
  IOService *fDisplay = nullptr;   // XnuDisplay, for the desktop's share of the timing
  uint32_t fTsScaleX = 0x10000, fTsScaleY = 0x10000;   // 16.16
  struct TsSlot { int32_t x = 0, y = 0; bool active = false; uint8_t id = 0; } fTsSlots[kTsMaxContacts];
  unsigned fTsCurSlot = 0;
  bool fTsReported[kTsMaxContacts] = {};   // in the last report
  bool fTsDirty = false;

  Event fEvents[64];
  IOLock *fWakeLock = nullptr;
  bool fWakePending = false;
  bool fEventDriven = false;

  XnuHIDDevice *makeDevice(Kind kind);
  XnuScroll *makeScroll();
  void event(const Event &e);
  void report();
  void scrollReport();
  void trackpadReport();
  void touchscreenEvent(const Event &e);
  void touchscreenReport();
  void sendTouchscreen(const TsReport &rep);
  void touchscreenGeometry();
  uint8_t freeMt2Finger(unsigned slot) const;
  void typeThumbPair();
  void sendMt2Bytes(const void *data, size_t len);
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

  AbsoluteTime now;
  clock_get_uptime(&now);
  absolutetime_to_nanoseconds(now, &fTpStartNs);

  fKeyboard = makeDevice(Kind::keyboard);
  fTablet = makeDevice(Kind::tablet);
  fScroll = makeScroll();
  if (!fKeyboard || !fTablet || !fScroll) {
    IOLog("XnuInput: cannot start the HID devices (keyboard %p, tablet %p, scroll %p)\n", fKeyboard, fTablet, fScroll);
    return false;
  }
  fActuator = makeDevice(Kind::actuator);
  fTrackpad = makeDevice(Kind::trackpad);
  fConsumer = makeDevice(Kind::consumer);
  fBacklight = makeDevice(Kind::backlight);
  fTouchscreen = makeDevice(Kind::touchscreen);
  if (!fTouchscreen)
    IOLog("XnuInput: warning: no touchscreen device\n");
  if (!fTrackpad || !fActuator)
    IOLog("XnuInput: warning: trackpad devices incomplete (trackpad %p, actuator %p)\n", fTrackpad, fActuator);

  fWakeLock = IOLockAlloc();
  if (fWakeLock && linux64_event_register(kEventInputMask, onHostInputEvent, this) == 0)
    fEventDriven = true;
  registerService();
  thread_t thread;
  if (kernel_thread_start(pollThread, this, &thread) != KERN_SUCCESS)
    return false;
  thread_deallocate(thread);
  IOLog("XnuInput: keyboard, tablet, trackpad (MT2) and touchscreen, events from /dev/xnu-input (%s)\n",
        fEventDriven ? "event-driven" : "polling");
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
  if (e.type == evTouchscreen) {
    touchscreenEvent(e);
    return;
  }
  if (e.type == evSyn) {
    if (e.code == synReport)
      report();
    return;
  }
  if (e.type == evKey && e.code < 0x100) {
    if (e.value == 2)   // autorepeat: the event system repeats on its own
      return;
    uint8_t cbit = 0;
    if (e.code == keyPlayPause) cbit = 1u << 0;
    else if (e.code == keyNextSong) cbit = 1u << 1;
    else if (e.code == keyPreviousSong) cbit = 1u << 2;
    else if (e.code == keyStopCd) cbit = 1u << 3;
    if (cbit) {
      fConsumerBits = e.value ? (fConsumerBits | cbit) : (fConsumerBits & ~cbit);
      return;
    }
    uint8_t usage = linuxToHid[e.code];
    if (usage >= 0xe0 && usage <= 0xe7) {
      uint8_t mask = static_cast<uint8_t>(1 << (usage - 0xe0));
      fModifiers = e.value ? fModifiers | mask : fModifiers & ~mask;
    } else if (usage && usage < 0xe0) {
      for (auto &key : fKeys)
        if (key == usage)
          key = 0;
      for (auto &key : fKeys)
        if (e.value && !key) {
          key = usage;
          break;
        }
    }
  } else if (e.type == evKey && e.code == btnTrackpad) {
    fTpButton = (e.value != 0);
    fTpDirty = true;
  } else if (e.type == evKey && e.code == btnTouch) {
    (e.value ? fTouchDown : fTouchUp) = true;
  } else if (e.type == evKey) {
    uint8_t mask = e.code == btnLeft ? 1 : e.code == btnRight ? 2 : e.code == btnMiddle ? 4 : 0;
    fButtons = e.value ? fButtons | mask : fButtons & ~mask;
  } else if (e.type == evAbs) {
    switch (e.code) {
      case absX: fX = e.value; break;
      case absY: fY = e.value; break;
      case absMtSlot:
        if (e.value >= 0 && static_cast<unsigned>(e.value) < kMt2MaxFingers)
          fCurSlot = static_cast<unsigned>(e.value);
        fTpDirty = true;
        break;
      case absMtTrackingId: {
        MtSlot &s = fMtSlots[fCurSlot];
        if (e.value >= 0) {
          if (!s.active)
            s.finger = freeMt2Finger(fCurSlot);
          s.trackingId = e.value;
          s.active = true;
          s.released = false;
        } else {
          if (s.active)
            s.released = true;
          s.active = false;
          s.trackingId = -1;
        }
        fTpDirty = true;
        break;
      }
      case absMtPositionX:
        fMtSlots[fCurSlot].x = e.value;
        fTpDirty = true;
        break;
      case absMtPositionY:
        fMtSlots[fCurSlot].y = e.value;
        fTpDirty = true;
        break;
      case absMtTouchMajor:
        fMtSlots[fCurSlot].major = clampU8(e.value);
        fTpDirty = true;
        break;
      case absMtTouchMinor:
        fMtSlots[fCurSlot].minor = clampU8(e.value);
        fTpDirty = true;
        break;
      case absMtPressure:
        fMtSlots[fCurSlot].pressure = clampU8(e.value);
        fTpDirty = true;
        break;
      default:
        break;
    }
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

void XnuInput::touchscreenEvent(const Event &e)
{
  switch (e.code) {
    case absMtSlot:
      if (e.value >= 0 && static_cast<unsigned>(e.value) < kTsMaxContacts)
        fTsCurSlot = static_cast<unsigned>(e.value);
      break;
    case absMtTrackingId: {
      TsSlot &s = fTsSlots[fTsCurSlot];
      // The contact id is the slot plus one, like a slot-based touch controller: BackBoard indexes its paths by the
      // id and drops ids >= 30, so ids must be reused; never 0, which the report's unused contact entries carry.
      if (e.value >= 0 && !s.active)
        s.id = static_cast<uint8_t>(fTsCurSlot + 1);
      s.active = e.value >= 0;
      fTsDirty = true;
      break;
    }
    case absMtPositionX:
      fTsSlots[fTsCurSlot].x = clampRange(e.value, 0, 0x7fff);
      fTsDirty = true;
      break;
    case absMtPositionY:
      fTsSlots[fTsCurSlot].y = clampRange(e.value, 0, 0x7fff);
      fTsDirty = true;
      break;
    default:
      break;
  }
}

// One report with every contact still down and those lifted since the last one (tip switch and in range clear).
void XnuInput::touchscreenReport()
{
  if (!fTsDirty || !fTouchscreen)
    return;
  fTsDirty = false;
  bool down = false;
  for (unsigned i = 0; i < kTsMaxContacts; i++)
    down = down || (fTsSlots[i].active && !fTsReported[i]);
  if (down)
    touchscreenGeometry();
  TsReport rep = {};
  rep.reportId = 0x01;
  unsigned n = 0;
  for (unsigned i = 0; i < kTsMaxContacts; i++) {
    TsSlot &s = fTsSlots[i];
    if (!s.active && !fTsReported[i])
      continue;
    TsContact &c = rep.contacts[n++];
    c.flags = s.active ? 0x07 : 0x04;
    c.id = s.id;
    c.x = static_cast<uint16_t>(s.x * fTsScaleX / 0x10000);
    c.y = static_cast<uint16_t>(s.y * fTsScaleY / 0x10000);
    fTsReported[i] = s.active;
  }
  rep.count = static_cast<uint8_t>(n);
  sendTouchscreen(rep);
  // The last finger lifted: an empty frame after the one with its tip up, so the digitizer leaves touch and range
  // (without it the event system kept the left button down after a tap).
  bool any = false;
  for (unsigned i = 0; i < kTsMaxContacts; i++)
    any = any || fTsSlots[i].active;
  if (n && !any) {
    TsReport empty = {};
    empty.reportId = 0x01;
    sendTouchscreen(empty);
  }
}

// The desktop's share of the display's native format (XnuDisplay's "XnuDesktopGeometry"), read when a finger comes down:
// WindowServer maps the touchscreen onto the whole native format, and the host's 0..32767 spans the desktop.
void XnuInput::touchscreenGeometry()
{
  fTsScaleX = fTsScaleY = 0x10000;
  if (!fDisplay) {
    if (OSDictionary *match = IOService::serviceMatching("AppleParavirtDisplay")) {
      fDisplay = IOService::copyMatchingService(match);
      match->release();
    }
    if (!fDisplay)
      return;
  }
  OSObject *prop = fDisplay->copyProperty("XnuDesktopGeometry");
  OSData *data = OSDynamicCast(OSData, prop);
  if (data && data->getLength() == 4 * sizeof(uint32_t)) {
    const auto *g = static_cast<const uint32_t *>(data->getBytesNoCopy());
    if (g[0] && g[1] && g[2] && g[3] && g[0] < g[2] && g[1] < g[3]) {
      fTsScaleX = static_cast<uint32_t>((static_cast<uint64_t>(g[0]) << 16) / g[2]);
      fTsScaleY = static_cast<uint32_t>((static_cast<uint64_t>(g[1]) << 16) / g[3]);
    }
  }
  OSSafeReleaseNULL(prop);
}

void XnuInput::sendTouchscreen(const TsReport &rep)
{
  if (IOBufferMemoryDescriptor *r = IOBufferMemoryDescriptor::withBytes(&rep, sizeof(rep), kIODirectionNone)) {
    fTouchscreen->handleReport(r, kIOHIDReportTypeInput);
    r->release();
  }
}

void XnuInput::sendMt2Bytes(const void *data, size_t len)
{
  if (!fTrackpad)
    return;
  if (IOBufferMemoryDescriptor *r = IOBufferMemoryDescriptor::withBytes(data, len, kIODirectionNone)) {
    fTrackpad->handleReport(r, kIOHIDReportTypeInput);
    r->release();
  }
}

// A finger type no other contact has, for the contact landing in slot. macOS does not pinch with two contacts of the
// same type more than about 44 mm apart: closing them moves the pointer. The host's touchpad does not tell fingers
// apart, so the types go by landing order.
uint8_t XnuInput::freeMt2Finger(unsigned slot) const
{
  unsigned used = 0;
  for (unsigned i = 0; i < kMt2MaxFingers; i++)
    if (i != slot && (fMtSlots[i].active || fMtSlots[i].released))
      used |= 1u << fMtSlots[i].finger;
  static const uint8_t order[] = {kMt2FingerIndex, kMt2FingerMiddle, kMt2FingerThumb, kMt2FingerRing,
                                  kMt2FingerLittle};
  for (uint8_t type : order)
    if (!(used & (1u << type)))
      return type;
  return kMt2FingerIndex;   // a sixth contact
}

// When the second of two contacts lands well above or below the first, the lower one is the thumb and the upper one the
// index finger. With index and middle finger macOS drops a pinch whose lower finger moves less than the upper one. It
// takes the change of the first contact's type.
void XnuInput::typeThumbPair()
{
  MtSlot *pair[2] = {};
  unsigned n = 0;
  for (unsigned i = 0; i < kMt2MaxFingers; i++) {
    if (!fMtSlots[i].active)
      continue;
    if (n == 2)
      return;
    pair[n++] = &fMtSlots[i];
  }
  if (n != 2 || (pair[0]->wasActive && pair[1]->wasActive))
    return;
  MtSlot *low = pair[0]->y > pair[1]->y ? pair[0] : pair[1], *high = low == pair[0] ? pair[1] : pair[0];
  int32_t dx = (low->x > high->x ? low->x - high->x : high->x - low->x) * kMt2HalfW / kMt2MaxX;
  int32_t dy = (low->y - high->y) * kMt2HalfH / kMt2MaxY;
  if (low->y - high->y < kMt2ThumbMinDy || dy < dx)
    return;
  low->finger = kMt2FingerThumb;
  high->finger = kMt2FingerIndex;
}

void XnuInput::trackpadReport()
{
  if (!fTpDirty || !fTrackpad)
    return;
  fTpDirty = false;
  typeThumbPair();

  AbsoluteTime now;
  uint64_t nowNs = 0;
  clock_get_uptime(&now);
  absolutetime_to_nanoseconds(now, &nowNs);
  uint64_t ms = (nowNs >= fTpStartNs) ? ((nowNs - fTpStartNs) / 1000000ULL) : 0;

  Mt2Report rep = {};
  rep.hdr.reportId = 0x02;
  rep.hdr.button = fTpButton ? 1 : 0;
  rep.hdr.multitouchReportId = 0x31;
  encodeMt2Timestamp(ms, rep.hdr.timestamp);

  unsigned count = 0;
  bool inputActive = fTpButton;

  for (unsigned i = 0; i < kMt2MaxFingers; i++) {
    MtSlot &s = fMtSlots[i];
    if (!s.active && !s.released)
      continue;
    Mt2Finger &f = rep.fingers[count++];
    int32_t sx = clampRange(s.x, 0, kMt2MaxX);
    int32_t sy = clampRange(s.y, 0, kMt2MaxY);

    f.x = static_cast<int16_t>(sx * kMt2HalfW / kMt2MaxX - kMt2HalfW / 2);
    f.y = static_cast<int16_t>(kMt2HalfH / 2 - sy * kMt2HalfH / kMt2MaxY);
    f.finger = s.finger;
    f.angle = 0x4;   // pi/2
    f.identifier = static_cast<uint8_t>((i % 15) + 1);

    if (s.active || fTpButton) {
      inputActive = true;
      f.state = s.wasActive ? kTouchStateActive : kTouchStateStart;
      f.touchMajor = s.major ? s.major : 20;
      f.touchMinor = s.minor ? s.minor : 20;
      f.size = 10;
      f.pressure = fTpButton ? 120 : (s.pressure ? s.pressure : 5);
    } else {
      f.state = kTouchStateStop;
      f.touchMajor = 0;
      f.touchMinor = 0;
      f.size = 0;
      f.pressure = 0;
    }

    s.wasActive = s.active || fTpButton;
    s.released = false;
  }

  rep.hdr.touchActive = inputActive ? 0x03 : 0x02;
  size_t totalLen = sizeof(Mt2ReportHeader) + count * sizeof(Mt2Finger);

  if (count > 0 || fTpWasAnyActive || fTpButton)
    sendMt2Bytes(&rep, totalLen);

  if (!inputActive && fTpWasAnyActive) {
    for (unsigned i = 0; i < kMt2MaxFingers; i++)
      fMtSlots[i].wasActive = false;
    if (count > 0) {
      for (unsigned i = 0; i < count; i++) {
        rep.fingers[i].size = 0;
        rep.fingers[i].pressure = 0;
        rep.fingers[i].touchMajor = 0;
        rep.fingers[i].touchMinor = 0;
      }
      ms += 10;
      encodeMt2Timestamp(ms, rep.hdr.timestamp);
      sendMt2Bytes(&rep, totalLen);

      for (unsigned i = 0; i < count; i++) {
        rep.fingers[i].finger = kMt2FingerUndefined;
        rep.fingers[i].state = kTouchStateInactive;
      }
      sendMt2Bytes(&rep, totalLen);
    }
    ms += 10;
    encodeMt2Timestamp(ms, rep.hdr.timestamp);
    sendMt2Bytes(&rep, sizeof(Mt2ReportHeader));
  }

  fTpWasAnyActive = inputActive;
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
  if (fConsumer && fConsumerBits != fLastConsumerBits) {
    fLastConsumerBits = fConsumerBits;
    if (IOBufferMemoryDescriptor *r = IOBufferMemoryDescriptor::withBytes(&fConsumerBits, 1, kIODirectionNone)) {
      fConsumer->handleReport(r);
      r->release();
    }
  }
  scrollReport();
  trackpadReport();
  touchscreenReport();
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
      IOLog("XnuInput: the host has no input source: polling stops\n");
      break;
    }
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
