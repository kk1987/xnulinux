// SPDX-License-Identifier: BSD-2-Clause-Patent
// XnuSensors: the Linux host's hardware-monitoring sensors (hwmon temperatures, voltages and currents, fki_sensors.c)
// as the HID sensor services an Apple silicon Mac has, so what reads a Mac's sensors reads the host's.
//
// On an Apple silicon Mac, AppleSMCKeysEndpoint publishes the SMC's sensors as IOHIDEventServices that hidd lists to
// IOHIDEventSystemClient: temperatures on the Apple vendor page (0xff00, usage 5, temperature events) and the PMU's
// currents and voltages on page 0xff08 (usages 2 and 3, power events of power type 1 and 2). Apps find them by those
// usage pairs; with none at all, IOHIDEventSystemClientCopyServices() returns NULL, which some (3DMark's launcher)
// do not expect. Each host sensor here is one such service, named after the host's sensor ("nvme Composite"), and
// answers copyEvent() with its latest reading, read through linux64_sensors_read() at most twice a second.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/hid/IOHIDEvent.h>
#include <IOKit/hid/IOHIDEventServiceKeys.h>
#include <IOKit/hidevent/IOHIDEventService.h>
#include <kern/clock.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSString.h>

namespace {

constexpr uint32_t kSensorTemp = 1, kSensorVoltage = 2, kSensorCurrent = 3;	// linux64_abi.h's LINUX64_SENSOR_*
constexpr int32_t kSensorNone = INT32_MIN;
constexpr unsigned kSensorsMax = 24;
constexpr uint64_t kRefreshNs = 500000000ULL;

constexpr uint32_t kPageAppleVendor = 0xff00, kUsageTemperatureSensor = 5;
constexpr uint32_t kPagePowerSensor = 0xff08, kUsageCurrentSensor = 2, kUsageVoltageSensor = 3;
constexpr IOHIDEventType kEventTypeTemperature = 15, kEventTypePower = 25;
constexpr uint32_t kPowerTypeCurrent = 1, kPowerTypeVoltage = 2;	// what a Mac's PMU sensors' events carry

struct HostSensor {
  uint32_t kind;
  int32_t value;
  char name[40];
};

struct HostSensors {
  uint32_t count;
  uint32_t reserved;
  HostSensor s[kSensorsMax];
  int64_t result;
};
static_assert(sizeof(HostSensors) == 8 + kSensorsMax * 48 + 8, "struct linux64_sensors_info");

IOFixed milliToFixed(int32_t v) { return static_cast<IOFixed>(static_cast<int64_t>(v) * 65536 / 1000); }

}  // namespace

extern "C" long linux64_sensors_read(HostSensors *out);

class XnuSensors;

class XnuSensorService : public IOHIDEventService {
  OSDeclareDefaultStructors(XnuSensorService)

  XnuSensors *fOwner = nullptr;
  unsigned fIndex = 0;
  uint32_t fKind = 0;
  OSString *fTransport = nullptr, *fManufacturer = nullptr, *fProduct = nullptr;
  OSArray *fElements = nullptr;

public:
  bool initWith(XnuSensors *owner, unsigned index, uint32_t kind, const char *name);
  void free() override;
  OSString *getTransport() override { return fTransport; }
  OSString *getManufacturer() override { return fManufacturer; }
  OSString *getProduct() override { return fProduct; }
  UInt32 getVendorID() override { return 0; }
  UInt32 getProductID() override { return 0; }
  UInt32 getLocationID() override { return 0x58530000 | fIndex; }	// 'XS' and the host's sensor index
  UInt32 getPrimaryUsagePage() override { return fKind == kSensorTemp ? kPageAppleVendor : kPagePowerSensor; }
  UInt32 getPrimaryUsage() override
  {
    return fKind == kSensorTemp ? kUsageTemperatureSensor : fKind == kSensorVoltage ? kUsageVoltageSensor
                                                                                     : kUsageCurrentSensor;
  }
  OSArray *getReportElements() override { return fElements; }
  IOHIDEvent *copyEvent(IOHIDEventType type, IOHIDEvent *matching, IOOptionBits options) override;
};

OSDefineMetaClassAndStructors(XnuSensorService, IOHIDEventService)

class XnuSensors : public IOService {
  OSDeclareDefaultStructors(XnuSensors)

  IOLock *fLock = nullptr;
  HostSensors fHost = {};
  uint64_t fReadNs = 0;
  XnuSensorService *fServices[kSensorsMax] = {};
  unsigned fCount = 0;

public:
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  void free() override;
  bool reading(unsigned index, int32_t *value);
};

OSDefineMetaClassAndStructors(XnuSensors, IOService)

bool XnuSensorService::initWith(XnuSensors *owner, unsigned index, uint32_t kind, const char *name)
{
  if (!init(nullptr))
    return false;
  fOwner = owner;
  fIndex = index;
  fKind = kind;
  fTransport = OSString::withCString("Virtual");
  fManufacturer = OSString::withCString("xnulinux");
  fProduct = OSString::withCString(name);
  fElements = OSArray::withCapacity(1);
  return fTransport && fManufacturer && fProduct && fElements;
}

void XnuSensorService::free()
{
  OSSafeReleaseNULL(fTransport);
  OSSafeReleaseNULL(fManufacturer);
  OSSafeReleaseNULL(fProduct);
  OSSafeReleaseNULL(fElements);
  IOHIDEventService::free();
}

IOHIDEvent *XnuSensorService::copyEvent(IOHIDEventType type, IOHIDEvent *matching, IOOptionBits options)
{
  (void)matching;
  int32_t value;
  if (type != (fKind == kSensorTemp ? kEventTypeTemperature : kEventTypePower) || !fOwner->reading(fIndex, &value))
    return nullptr;
  uint64_t now = mach_absolute_time();
  if (fKind == kSensorTemp)
    return IOHIDEvent::temperatureEvent(now, milliToFixed(value), options);
  return IOHIDEvent::powerEvent(now, milliToFixed(value), fKind == kSensorVoltage ? kPowerTypeVoltage : kPowerTypeCurrent,
                                0, options);
}

// The host's latest reading of sensor index, read again when older than kRefreshNs: false while it has none.
bool XnuSensors::reading(unsigned index, int32_t *value)
{
  uint64_t now;
  absolutetime_to_nanoseconds(mach_absolute_time(), &now);
  IOLockLock(fLock);
  if (now - fReadNs >= kRefreshNs) {
    long r = linux64_sensors_read(&fHost);
    if (r != 0) {
      IOLog("XnuSensors: the host's sensors cannot be read (%ld)\n", r);
      fHost.count = 0;
    }
    fReadNs = now;
  }
  bool ok = index < fHost.count && fHost.s[index].value != kSensorNone;
  if (ok)
    *value = fHost.s[index].value;
  IOLockUnlock(fLock);
  return ok;
}

bool XnuSensors::start(IOService *provider)
{
  if (!IOService::start(provider))
    return false;
  fLock = IOLockAlloc();
  if (!fLock)
    return false;
  long r = linux64_sensors_read(&fHost);
  if (r != 0 || fHost.count == 0) {
    IOLog("XnuSensors: no host sensors (read %ld, %u sensors): none published\n", r, fHost.count);
    return false;
  }
  absolutetime_to_nanoseconds(mach_absolute_time(), &fReadNs);
  unsigned t = 0, v = 0, c = 0;
  for (unsigned i = 0; i < fHost.count && i < kSensorsMax; i++) {
    const HostSensor &h = fHost.s[i];
    if (h.kind != kSensorTemp && h.kind != kSensorVoltage && h.kind != kSensorCurrent) {
      IOLog("XnuSensors: host sensor %u (%s) of unknown kind %u: left out\n", i, h.name, h.kind);
      continue;
    }
    char name[sizeof(h.name)];
    memcpy(name, h.name, sizeof(name));
    name[sizeof(name) - 1] = 0;
    XnuSensorService *s = OSTypeAlloc(XnuSensorService);
    if (!s || !s->initWith(this, i, h.kind, name) || !s->attach(this)) {
      IOLog("XnuSensors: cannot make the service of host sensor %u (%s)\n", i, name);
      OSSafeReleaseNULL(s);
      continue;
    }
    if (!s->start(this)) {
      IOLog("XnuSensors: cannot start the service of host sensor %u (%s)\n", i, name);
      s->detach(this);
      s->release();
      continue;
    }
    fServices[fCount++] = s;
    t += h.kind == kSensorTemp;
    v += h.kind == kSensorVoltage;
    c += h.kind == kSensorCurrent;
  }
  registerService();
  IOLog("XnuSensors: %u host sensors as HID services (%u temperatures, %u voltages, %u currents)\n", fCount, t, v, c);
  return true;
}

void XnuSensors::stop(IOService *provider)
{
  for (unsigned i = 0; i < fCount; i++) {
    fServices[i]->terminate();
    OSSafeReleaseNULL(fServices[i]);
  }
  fCount = 0;
  IOService::stop(provider);
}

void XnuSensors::free()
{
  if (fLock)
    IOLockFree(fLock);
  IOService::free();
}

extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
