// SPDX-License-Identifier: BSD-2-Clause-Patent
// XnuSMC: an SMC for the tools that read a Mac's sensors through its SMC keys (Stats, iStat Menus, smcFanControl), with
// the Linux host's readings behind the keys.
//
// On an Apple silicon Mac those tools find the SMC by IOServiceMatching("AppleSMC") (AppleSMCKeysEndpoint, which talks
// to the SMC coprocessor over RTKit), open it, and call its user client's method 2 with an SMCParamStruct: read a key,
// read a key's type and size, or name the key at an index (how they list the keys, up to "#KEY"). XnuSMC derives from
// Apple's AppleSMC class (AppleSMCABI.h) only so that this matching finds it: none of AppleSMC's or AppleSMCFamily's
// own code runs on it (their start would look for the coprocessor), and it answers the key calls itself, from the host's
// hwmon sensors (linux64_sensors_read(), fki_sensors.c) and battery and adapter telemetry (linux64_power_read()). It
// writes no keys: the host's fans are the host's to drive.
//
// Its user client is Apple's own AppleSMCClient (IOUserClientClass in XnuSMC.json). System daemons' sandbox profiles
// allow (iokit-user-client-class "AppleSMCClient"), which matches a client of that class or a subclass, and nothing
// else: with a client of its own (XnuSMCClient until 2026-12) PerfPowerServices, WindowServer and others were denied
// and PerfPowerServices spun on the failed open. AppleSMCClient (26C62) uses its provider only through IOService's
// open/close/isOpen (methods 0 and 1) and smcHandleYPCEvent (method 2, after its key entitlement checks), and checks it
// is an AppleSMC: XnuSMC answers all of those.
//
// The keys are those of a Mac that mean the same thing (Stats knows them on every platform): ACPI thermal zones TZnC,
// NVMe disks THnA, the Wi-Fi card TW0P, the battery TB1T, fans FNum and FnAc, battery power PPBR and the adapter's
// voltage VD0R. An N1X or GB10 host's SoC power page (fki_sensors.c) adds the SoC's hottest junction as CPU core
// TC0C and its GPU as Tg05 (Stats' "Hottest CPU" and "Hottest GPU" come from keys of those kinds), the SoC's power as
// the CPU package's PCPC and the system's as PSTR. Other host sensors are left out. Values are little-endian floats
// ("flt "), as on Apple silicon.
#include "AppleSMCABI.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <libkern/OSByteOrder.h>

namespace {

constexpr uint32_t kSensorTemp = 1, kSensorFan = 4, kSensorPower = 5;	// linux64_abi.h's LINUX64_SENSOR_*
constexpr int32_t kSensorNone = INT32_MIN;
constexpr unsigned kSensorsMax = 24;
constexpr uint64_t kRefreshNs = 1000000000ULL;

struct HostSensor {
  uint32_t kind;
  int32_t value;
  char name[48];
};

struct HostSensors {
  uint32_t count;
  uint32_t reserved;
  HostSensor s[kSensorsMax];
  int64_t result;
};
static_assert(sizeof(HostSensors) == 8 + kSensorsMax * 56 + 8, "struct linux64_sensors_info");

constexpr uint32_t kPowerPresent = 1u << 0, kPowerACOnline = 1u << 1;	// linux64_abi.h's LINUX64_POWER_*

struct HostPower {
  uint32_t flags, capacity_pct, current_mah, max_mah, design_mah, voltage_mv;
  int32_t amperage_ma, time_remaining_min;
  uint32_t cycle_count;
  int32_t temp_deci_c;
  uint32_t adapter_watts, adapter_mv, adapter_ma, seq;
  char manufacturer[32], model[32], serial[32];
  int64_t result;
};
static_assert(sizeof(HostPower) == 56 + 96 + 8, "struct linux64_power_info");

constexpr uint32_t fourcc(const char (&s)[5])
{
  return (uint32_t)(uint8_t)s[0] << 24 | (uint32_t)(uint8_t)s[1] << 16 | (uint32_t)(uint8_t)s[2] << 8 | (uint8_t)s[3];
}

// SMC result codes in SMCParamStruct.result
// kSMCKeyIndexRangeError ends a key listing: libSMC's SMCGetKeyFromIndex (PerfPowerServices) stops on it, as on a Mac
constexpr uint8_t kSMCSuccess = 0, kSMCKeyNotFound = 0x84, kSMCKeyNotWritable = 0x86, kSMCKeyIndexRangeError = 0xb8;
// SMCParamStruct.data8 commands
constexpr uint8_t kSMCReadKey = 5, kSMCWriteKey = 6, kSMCGetKeyFromIndex = 8, kSMCGetKeyInfo = 9;
// key attributes as a Mac's SMC reports them for its readable keys (0x80 read; 0x04 a function key)
constexpr uint8_t kAttrRead = 0x80, kAttrReadFunc = 0x84;

enum class Source : uint8_t {
  KeyCount,	// #KEY
  FanCount,	// FNum
  FanMode,	// FnMd: 0, automatic
  Sensor,	// a host hwmon reading, scaled by 1/1000 (milli-units) or 1 (fans)
  BatteryPower,	// PPBR: the battery's |voltage * current|
  BatteryTemp,	// TB1T
  AdapterVolts,	// VD0R
};

struct Key {
  uint32_t key;
  uint32_t type;	// "flt ", "ui8 " or "ui32"
  uint8_t size;
  uint8_t attr;
  Source source;
  uint8_t sensor;	// host sensor index, for Source::Sensor
  bool milli;
};

constexpr unsigned kKeysMax = 40;
const uint32_t kFlt = fourcc("flt "), kUi8 = fourcc("ui8 "), kUi32 = fourcc("ui32");

}  // namespace

extern "C" long linux64_sensors_read(HostSensors *out);
extern "C" long linux64_power_read(HostPower *out);

class XnuSMC : public AppleSMC {
  OSDeclareDefaultStructors(XnuSMC)

  IOLock *fLock = nullptr;
  OSSet *fOpeners = nullptr;	// IOService's open and close run under its own lock
  HostSensors fHost = {};
  HostPower fPower = {};
  uint64_t fReadNs = 0;
  Key fKeys[kKeysMax] = {};
  unsigned fKeyCount = 0;

  bool addKey(const char (&name)[5], uint32_t type, uint8_t size, uint8_t attr, Source source, uint8_t sensor = 0,
              bool milli = false);
  void addKeyIndexed(const char *pattern, unsigned n, uint32_t type, uint8_t size, Source source, uint8_t sensor,
                     bool milli);
  void refreshLocked();
  const Key *find(uint32_t key) const;
  bool value(const Key &k, uint8_t *out);

public:
  bool init(OSDictionary *dictionary) override;
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  void free() override;
  IOReturn setProperties(OSObject *properties) override { return IOService::setProperties(properties); }
  IOWorkLoop *getWorkLoop() const override { return IOService::getWorkLoop(); }
  IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
                                void *param3, void *param4) override
  {
    return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
  }
  // Any number of clients at once, as on a Mac (IOService's own open is exclusive): AppleSMCClient's method 0 opens it.
  bool handleOpen(IOService *forClient, IOOptionBits, void *) override
  {
    return fOpeners && forClient && fOpeners->setObject(forClient);
  }
  void handleClose(IOService *forClient, IOOptionBits) override
  {
    if (fOpeners)
      fOpeners->removeObject(forClient);
  }
  bool handleIsOpen(const IOService *forClient) const override
  {
    if (!fOpeners)
      return false;
    return forClient ? fOpeners->containsObject(forClient) : fOpeners->getCount() != 0;
  }
  IOReturn setPowerState(unsigned long, IOService *) override { return kIOPMAckImplied; }

  // The SMC key protocol of method 2: SMCParamStruct in, SMCParamStruct out.
  void handle(const SMCParamStruct &in, SMCParamStruct *out);

  // AppleSMCFamily's and AppleSMC's key interface, for kernel callers: the same keys, read-only.
  IOReturn smcReadKey(uint32_t key, uint64_t size, void *buf) override;
  IOReturn smcReadPKey(uint32_t, uint64_t, void *, uint64_t, void *) override { return kIOReturnUnsupported; }
  IOReturn smcReadKeyHostEndian(uint32_t key, uint64_t size, void *buf) override;
  IOReturn smcWriteKey(uint32_t, uint64_t, void *) override { return kIOReturnNotWritable; }
  IOReturn smcWriteKeyHostEndian(uint32_t, uint64_t, void *) override { return kIOReturnNotWritable; }
  IOReturn smcReadKeyWithSMC(uint32_t key, uint8_t, uint64_t size, void *buf) override { return smcReadKey(key, size, buf); }
  IOReturn smcReadPKeyWithSMC(uint32_t, uint8_t, uint64_t, void *, uint64_t, void *) override
  {
    return kIOReturnUnsupported;
  }
  IOReturn smcWriteKeyWithSMC(uint32_t, uint8_t, uint64_t, void *) override { return kIOReturnNotWritable; }
  IOReturn smcGetKeyCount(uint32_t *count) override;
  IOReturn smcGetKeyFromIndex(uint32_t index, uint32_t *key) override;
  IOReturn smcGetKeyInfo(uint32_t key, SMCKeyInfoData *info) override;
  IOReturn smcRegisterNotificationController(const OSSymbol *,
                                             int (*)(OSObject *, const OSSymbol *, OSObject *, unsigned long),
                                             OSObject *, unsigned long, OSObject **) override
  {
    return kIOReturnUnsupported;
  }
  IOReturn smcUnregisterNotificationController(OSObject *) override { return kIOReturnUnsupported; }
  IOReturn smcGetVers(SMCVersion *) override { return kIOReturnUnsupported; }
  IOReturn smcGetVersWithSMC(uint8_t, SMCVersion *) override { return kIOReturnUnsupported; }
  // size is the struct's: SMCParamStruct (0x50 bytes, Stats and powerd) or, from macOS 27.3's libSMC (SMCKextCall),
  // the same struct with 120 bytes of data in place of 32 (0xa8). Its first 0x50 bytes are read and the rest of the
  // answer is zero.
  IOReturn smcHandleYPCEvent(SMCParamStruct *in, SMCParamStruct *out, uint32_t size, uint64_t *) override
  {
    if (!in || !out || (size != sizeof(SMCParamStruct) && size != 0xa8))
      return kIOReturnBadArgument;
    SMCParamStruct req, ans;
    memcpy(&req, in, sizeof(req));
    handle(req, &ans);
    bzero(out, size);
    memcpy(out, &ans, sizeof(ans));
    return kIOReturnSuccess;
  }
  OSObject *copyProperty(const char *key) override { return IOService::copyProperty(key); }
  IOReturn changePowerState(unsigned long, void *) override { return kIOReturnSuccess; }
  void _RESERVEDAppleSMCFamily10() override {}
  IOReturn sensorHubDirectWriteSensorExchKey(uint32_t, void *) override { return kIOReturnUnsupported; }
  void smcPublishVersion() override {}
  IOReturn smcHandleYPCEventAction(OSObject *, SMCParamStruct *, SMCParamStruct *, void *) override
  {
    return kIOReturnUnsupported;
  }
  IOReturn smcTryReadKeyWithSMC(uint32_t key, uint8_t, uint64_t size, void *buf) override
  {
    return smcReadKey(key, size, buf);
  }
  IOReturn smcTryReadPKeyWithSMC(uint32_t, uint8_t, uint64_t, void *, uint64_t, void *) override
  {
    return kIOReturnUnsupported;
  }
  IOReturn smcTryWriteKeyWithSMC(uint32_t, uint8_t, uint64_t, void *) override { return kIOReturnNotWritable; }
  IOReturn smcTryGetKeyInfo(uint32_t key, SMCKeyInfoData *info) override { return smcGetKeyInfo(key, info); }
  void _RESERVEDAppleSMCFamily4() override {}
  void _RESERVEDAppleSMCFamily5() override {}
  void _RESERVEDAppleSMCFamily6() override {}
  void _RESERVEDAppleSMCFamily7() override {}
  void _RESERVEDAppleSMCFamily8() override {}
  void _RESERVEDAppleSMCFamily9() override {}
  IOReturn smcReadKeyWithSMCAfterPanic(uint32_t key, uint8_t, uint64_t size, void *buf) override
  {
    return smcReadKey(key, size, buf);
  }
  IOReturn smcWriteKeyWithSMCAfterPanic(uint32_t, uint8_t, uint64_t, void *) override { return kIOReturnNotWritable; }
  IOReturn smcGetKeyInfoAfterPanic(uint32_t key, SMCKeyInfoData *info) override { return smcGetKeyInfo(key, info); }
  IOReturn _sendNotify(uint8_t, uint8_t, uint8_t, uint8_t) override { return kIOReturnUnsupported; }
  IOReturn _sendNotifyDirect(uint8_t, uint8_t, uint8_t, uint8_t) override { return kIOReturnUnsupported; }
  IOReturn _initKeyEndpoint() override { return kIOReturnSuccess; }
  IOReturn smcInitKeyInterface() override { return kIOReturnSuccess; }
};

OSDefineMetaClassAndStructors(XnuSMC, AppleSMC)


bool XnuSMC::init(OSDictionary *dictionary)
{
  // IOService's, not AppleSMC's: AppleSMC's state is for the coprocessor and stays untouched
  return IOService::init(dictionary);
}

bool XnuSMC::addKey(const char (&name)[5], uint32_t type, uint8_t size, uint8_t attr, Source source, uint8_t sensor,
                    bool milli)
{
  if (fKeyCount == kKeysMax) {
    IOLog("XnuSMC: more than %u keys: %s left out\n", kKeysMax, name);
    return false;
  }
  fKeys[fKeyCount++] = Key{fourcc(name), type, size, attr, source, sensor, milli};
  return true;
}

// pattern: four characters with one '%' for the digit n (0-9)
void XnuSMC::addKeyIndexed(const char *pattern, unsigned n, uint32_t type, uint8_t size, Source source, uint8_t sensor,
                           bool milli)
{
  char name[5];
  for (int i = 0; i < 4; i++)
    name[i] = pattern[i] == '%' ? (char)('0' + n) : pattern[i];
  name[4] = 0;
  if (n > 9) {
    IOLog("XnuSMC: no key %s for index %u: left out\n", pattern, n);
    return;
  }
  addKey(*reinterpret_cast<const char(*)[5]>(name), type, size, kAttrRead, source, sensor, milli);
}

static bool startsWith(const char *s, const char *prefix) { return strncmp(s, prefix, strlen(prefix)) == 0; }

static bool contains(const char *s, const char *part)
{
  for (; *s; s++)
    if (startsWith(s, part))
      return true;
  return false;
}

bool XnuSMC::start(IOService *provider)
{
  // IOService's start, not AppleSMC's, which would look for the coprocessor
  if (!IOService::start(provider))
    return false;
  fLock = IOLockAlloc();
  fOpeners = OSSet::withCapacity(4);
  if (!fLock || !fOpeners)
    return false;
  long rs = linux64_sensors_read(&fHost);
  if (rs != 0) {
    IOLog("XnuSMC: the host's sensors cannot be read (%ld): none behind the keys\n", rs);
    fHost.count = 0;
  }
  long rp = linux64_power_read(&fPower);
  if (rp != 0) {
    IOLog("XnuSMC: the host's battery and adapter cannot be read (%ld): none behind the keys\n", rp);
    fPower = {};
  }
  absolutetime_to_nanoseconds(mach_absolute_time(), &fReadNs);

  addKey("#KEY", kUi32, 4, kAttrRead, Source::KeyCount);
  unsigned fans = 0, zones = 0, disks = 0, wifi = 0;
  for (unsigned i = 0; i < fHost.count && i < kSensorsMax; i++)
    fans += fHost.s[i].kind == kSensorFan;
  if (fans)
    addKey("FNum", kUi8, 1, kAttrRead, Source::FanCount);
  fans = 0;
  for (unsigned i = 0; i < fHost.count && i < kSensorsMax; i++) {
    HostSensor &h = fHost.s[i];
    h.name[sizeof(h.name) - 1] = 0;
    if (h.kind == kSensorFan) {
      addKeyIndexed("F%Ac", fans, kFlt, 4, Source::Sensor, (uint8_t)i, false);
      addKeyIndexed("F%Md", fans, kUi8, 1, Source::FanMode, 0, false);
      fans++;
    } else if (h.kind == kSensorTemp && !strcmp(h.name, "spbm PTJK")) {
      addKey("TC0C", kFlt, 4, kAttrRead, Source::Sensor, (uint8_t)i, true);
    } else if (h.kind == kSensorTemp && !strcmp(h.name, "spbm PGPU")) {
      addKey("Tg05", kFlt, 4, kAttrRead, Source::Sensor, (uint8_t)i, true);
    } else if (h.kind == kSensorPower && !strcmp(h.name, "spbm EPL1")) {
      addKey("PCPC", kFlt, 4, kAttrReadFunc, Source::Sensor, (uint8_t)i, true);
    } else if (h.kind == kSensorPower && !strcmp(h.name, "spbm ESP1")) {
      addKey("PSTR", kFlt, 4, kAttrReadFunc, Source::Sensor, (uint8_t)i, true);
    } else if (h.kind == kSensorTemp && startsWith(h.name, "acpitz ")) {
      addKeyIndexed("TZ%C", zones++, kFlt, 4, Source::Sensor, (uint8_t)i, true);
    } else if (h.kind == kSensorTemp && startsWith(h.name, "nvme ")) {
      addKeyIndexed("TH%A", disks++, kFlt, 4, Source::Sensor, (uint8_t)i, true);
    } else if (h.kind == kSensorTemp && !wifi && (contains(h.name, "_phy") || startsWith(h.name, "iwlwifi"))) {
      addKey("TW0P", kFlt, 4, kAttrRead, Source::Sensor, (uint8_t)i, true);
      wifi++;
    } else if (h.kind == kSensorTemp || h.kind == kSensorPower) {
      IOLog("XnuSMC: host sensor %u (%s): no SMC key of that meaning, left out\n", i, h.name);
    }
  }
  if (fPower.flags & kPowerPresent) {
    addKey("PPBR", kFlt, 4, kAttrReadFunc, Source::BatteryPower);
    if (fPower.temp_deci_c != kSensorNone)
      addKey("TB1T", kFlt, 4, kAttrRead, Source::BatteryTemp);
  }
  // the keys are fixed here, and an adapter can be plugged in later: a host with a battery has the key, 0 V off AC
  if ((fPower.flags & kPowerPresent) || fPower.adapter_mv)
    addKey("VD0R", kFlt, 4, kAttrReadFunc, Source::AdapterVolts);

  registerService();
  IOLog("XnuSMC: %u keys (%u fans, %u thermal zones, %u disks, %u Wi-Fi)\n", fKeyCount, fans, zones, disks, wifi);
  return true;
}

void XnuSMC::stop(IOService *provider) { IOService::stop(provider); }

void XnuSMC::free()
{
  if (fLock)
    IOLockFree(fLock);
  OSSafeReleaseNULL(fOpeners);
  // IOService's free, as the instance was IOService's init's
  IOService::free();
}

void XnuSMC::refreshLocked()
{
  uint64_t now;
  absolutetime_to_nanoseconds(mach_absolute_time(), &now);
  if (now - fReadNs < kRefreshNs)
    return;
  fReadNs = now;
  HostSensors s;
  long r = linux64_sensors_read(&s);
  if (r != 0) {
    IOLog("XnuSMC: the host's sensors cannot be read (%ld)\n", r);
    for (unsigned i = 0; i < kSensorsMax; i++)
      fHost.s[i].value = kSensorNone;
  } else {
    for (unsigned i = 0; i < fHost.count && i < s.count; i++)
      fHost.s[i].value = s.s[i].value;
  }
  HostPower p;
  r = linux64_power_read(&p);
  if (r != 0) {
    IOLog("XnuSMC: the host's battery and adapter cannot be read (%ld)\n", r);
    fPower.flags = 0;
  } else {
    fPower = p;
  }
}

const Key *XnuSMC::find(uint32_t key) const
{
  for (unsigned i = 0; i < fKeyCount; i++)
    if (fKeys[i].key == key)
      return &fKeys[i];
  return nullptr;
}

// k's current value, in the SMC's byte order, into out (k.size bytes): false while the host has no reading
bool XnuSMC::value(const Key &k, uint8_t *out)
{
  float f = 0;
  switch (k.source) {
  case Source::KeyCount:
    OSWriteBigInt32(out, 0, fKeyCount);
    return true;
  case Source::FanCount: {
    unsigned n = 0;
    for (unsigned i = 0; i < fKeyCount; i++)
      n += fKeys[i].source == Source::Sensor && fKeys[i].type == kFlt && (fKeys[i].key >> 24) == 'F';
    out[0] = (uint8_t)n;
    return true;
  }
  case Source::FanMode:
    out[0] = 0;
    return true;
  case Source::Sensor: {
    int32_t v = fHost.s[k.sensor].value;
    if (v == kSensorNone)
      return false;
    f = k.milli ? (float)v / 1000.0f : (float)v;
    break;
  }
  case Source::BatteryPower: {
    if (!(fPower.flags & kPowerPresent))
      return false;
    int32_t ma = fPower.amperage_ma < 0 ? -fPower.amperage_ma : fPower.amperage_ma;
    f = (float)fPower.voltage_mv * (float)ma / 1e6f;
    break;
  }
  case Source::BatteryTemp:
    if (!(fPower.flags & kPowerPresent) || fPower.temp_deci_c == kSensorNone)
      return false;
    f = (float)fPower.temp_deci_c / 10.0f;
    break;
  case Source::AdapterVolts:
    f = (fPower.flags & kPowerACOnline) ? (float)fPower.adapter_mv / 1000.0f : 0.0f;
    break;
  }
  uint32_t bits;
  memcpy(&bits, &f, 4);
  OSWriteLittleInt32(out, 0, bits);
  return true;
}

void XnuSMC::handle(const SMCParamStruct &in, SMCParamStruct *out)
{
  bzero(out, sizeof(*out));
  out->key = in.key;
  IOLockLock(fLock);
  switch (in.data8) {
  case kSMCReadKey: {
    const Key *k = find(in.key);
    if (!k) {
      out->result = kSMCKeyNotFound;
      break;
    }
    refreshLocked();
    uint8_t buf[4] = {};
    if (!value(*k, buf)) {
      out->result = kSMCKeyNotFound;	// the host has no reading now
      break;
    }
    memcpy(out->bytes, buf, k->size);
    out->keyInfo.dataSize = k->size;
    out->keyInfo.dataType = k->type;
    out->keyInfo.dataAttributes = k->attr;
    out->result = kSMCSuccess;
    break;
  }
  case kSMCWriteKey:
    out->result = find(in.key) ? kSMCKeyNotWritable : kSMCKeyNotFound;
    break;
  case kSMCGetKeyFromIndex:
    if (in.data32 < fKeyCount) {
      out->key = fKeys[in.data32].key;
      out->result = kSMCSuccess;
    } else {
      out->result = kSMCKeyIndexRangeError;
    }
    break;
  case kSMCGetKeyInfo: {
    const Key *k = find(in.key);
    if (!k) {
      out->result = kSMCKeyNotFound;
      break;
    }
    out->keyInfo.dataSize = k->size;
    out->keyInfo.dataType = k->type;
    out->keyInfo.dataAttributes = k->attr;
    out->result = kSMCSuccess;
    break;
  }
  default:
    out->result = kSMCKeyNotFound;
    break;
  }
  IOLockUnlock(fLock);
}

IOReturn XnuSMC::smcReadKey(uint32_t key, uint64_t size, void *buf)
{
  if (!buf)
    return kIOReturnBadArgument;
  IOLockLock(fLock);
  const Key *k = find(key);
  IOReturn ret = kIOReturnNotFound;
  uint8_t v[4] = {};
  if (k && size != k->size) {
    ret = kIOReturnBadArgument;
  } else if (k) {
    refreshLocked();
    if (value(*k, v)) {
      memcpy(buf, v, k->size);
      ret = kIOReturnSuccess;
    }
  }
  IOLockUnlock(fLock);
  return ret;
}

IOReturn XnuSMC::smcReadKeyHostEndian(uint32_t key, uint64_t size, void *buf)
{
  IOReturn ret = smcReadKey(key, size, buf);
  const Key *k = ret == kIOReturnSuccess ? find(key) : nullptr;
  if (k && k->type == kUi32)
    *(uint32_t *)buf = OSSwapBigToHostInt32(*(uint32_t *)buf);
  return ret;
}

IOReturn XnuSMC::smcGetKeyCount(uint32_t *count)
{
  if (!count)
    return kIOReturnBadArgument;
  *count = fKeyCount;
  return kIOReturnSuccess;
}

IOReturn XnuSMC::smcGetKeyFromIndex(uint32_t index, uint32_t *key)
{
  if (!key)
    return kIOReturnBadArgument;
  if (index >= fKeyCount)
    return kIOReturnNotFound;
  *key = fKeys[index].key;
  return kIOReturnSuccess;
}

IOReturn XnuSMC::smcGetKeyInfo(uint32_t key, SMCKeyInfoData *info)
{
  if (!info)
    return kIOReturnBadArgument;
  const Key *k = find(key);
  if (!k)
    return kIOReturnNotFound;
  info->dataSize = k->size;
  info->dataType = k->type;
  info->dataAttributes = k->attr;
  return kIOReturnSuccess;
}

extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
