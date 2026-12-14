// SPDX-License-Identifier: BSD-2-Clause-Patent
// XnuBattery: exposes the Linux host's laptop battery and AC/USB-C PD adapter to macOS as an
// AppleSmartBattery (IOPMPowerSource) so powerd, Menu Bar Battery, Control Center, System Settings,
// pmset, and System Information reflect live host power state.
//
// Telemetry arrives from Linux's power_supply subsystem via linux64_power_read() (fki_power.c),
// woken immediately on AC plug/unplug or charge changes via LINUX64_EVENT_POWER (bit 11) with a
// lightweight 15-second fallback timer for wattage/time-remaining updates. On desktop hosts without
// a system battery, XnuBatteryManager::start() declines cleanly without publishing a battery.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>

namespace {

constexpr uint32_t kPowerPresent     = (1U << 0);
constexpr uint32_t kPowerAcOnline    = (1U << 1);
constexpr uint32_t kPowerCharging    = (1U << 2);
constexpr uint32_t kPowerDischarging = (1U << 3);
constexpr uint32_t kPowerFull        = (1U << 4);
constexpr uint32_t kPowerAdapterPd   = (1U << 5);

constexpr unsigned kEventPowerMask   = (1U << 11);  // LINUX64_EVENT_POWER
constexpr uint32_t kPollIntervalSec  = 15;
constexpr int32_t  kTempUnknown      = (-2147483647 - 1);

struct HostPowerInfo {
    uint32_t flags;
    uint32_t capacity_pct;
    uint32_t current_mah;
    uint32_t max_mah;
    uint32_t design_mah;
    uint32_t voltage_mv;
    int32_t  amperage_ma;
    int32_t  time_remaining_min;
    uint32_t cycle_count;
    int32_t  temp_deci_c;
    uint32_t adapter_watts;
    uint32_t adapter_mv;
    uint32_t adapter_ma;
    uint32_t seq;
    char     manufacturer[32];
    char     model[32];
    char     serial[32];
    int64_t  result;
};

} // namespace

extern "C" long linux64_power_read(HostPowerInfo *out);
extern "C" int linux64_event_register(unsigned int event_mask, void (*handler)(void *), void *arg);

// Child bank node matched under AppleSmartBatteryPack by macOS 27+ powerd's
// _readPackAndBankBatteryData() / _findBankEntryByIndex().
class AppleSmartBatteryBank : public IOService {
    OSDeclareDefaultStructors(AppleSmartBatteryBank)

public:
    bool start(IOService *provider) override;
};

OSDefineMetaClassAndStructors(AppleSmartBatteryBank, IOService)

bool AppleSmartBatteryBank::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    setProperty("ID", static_cast<uint64_t>(0), 32);
    return true;
}

// Child pack node matched by macOS 27+ powerd via IOServiceMatching("AppleSmartBatteryPack")
// with ID = 0, BankCount = 1, top-level capacity keys, and a BatteryData dictionary for
// Battery Health & Maximum Capacity calculation.
class AppleSmartBatteryPack : public IOService {
    OSDeclareDefaultStructors(AppleSmartBatteryPack)

public:
    bool start(IOService *provider) override;
};

OSDefineMetaClassAndStructors(AppleSmartBatteryPack, IOService)

bool AppleSmartBatteryPack::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    setProperty("ID", static_cast<uint64_t>(0), 32);
    setProperty("BankCount", static_cast<uint64_t>(1), 32);
    return true;
}

// Named AppleSmartBattery (subclass of IOPMPowerSource) so both IOPMPowerSource and
// AppleSmartBattery IORegistry matchers in powerd / System Settings / system_profiler find it.
class AppleSmartBattery : public IOPMPowerSource {
    OSDeclareDefaultStructors(AppleSmartBattery)

public:
    bool init(void) override;
    void free(void) override;
    void setPack(AppleSmartBatteryPack *pack, AppleSmartBatteryBank *bank)
    {
        fPack = pack;
        fBank = bank;
    }
    void applyState(const HostPowerInfo &st);

private:
    void setNumberProp(const OSSymbol *key, uint64_t val, unsigned bits = 32);
    void setBoolProp(const OSSymbol *key, bool val);
    void setStringProp(const OSSymbol *key, const char *s);

    AppleSmartBatteryPack *fPack;
    AppleSmartBatteryBank *fBank;
    const OSSymbol *fSymFullyCharged;
    const OSSymbol *fSymRawExtConnected;
    const OSSymbol *fSymRawCurCap;
    const OSSymbol *fSymRawMaxCap;
    const OSSymbol *fSymNominalCap;
    const OSSymbol *fSymDesignCap;
    const OSSymbol *fSymInstantAmp;
    const OSSymbol *fSymAvgTimeEmpty;
    const OSSymbol *fSymInstTimeEmpty;
    const OSSymbol *fSymAvgTimeFull;
    const OSSymbol *fSymTemperature;
    const OSSymbol *fSymDeviceName;
    const OSSymbol *fSymDesignCycles;
    const OSSymbol *fSymDesignCycles70;
    const OSSymbol *fSymDesignCyclesTop;
    const OSSymbol *fSymPermFailure;
    const OSSymbol *fSymAdapterDetails;
    const OSSymbol *fSymUpdateTime;
    const OSSymbol *fSymBuiltIn;
    const OSSymbol *fSymBatteryData;
    const OSSymbol *fSymChargerData;
    const OSSymbol *fSymBatteryHealth;
    const OSSymbol *fSymCellDisconnect;
    const OSSymbol *fSymChargerCount;
    const OSSymbol *fSymPackID;
    const OSSymbol *fSymNotCharging;
    const OSSymbol *fSymCellVoltage;
};

OSDefineMetaClassAndStructors(AppleSmartBattery, IOPMPowerSource)

bool AppleSmartBattery::init(void)
{
    if (!IOPMPowerSource::init())
        return false;

    fPack              = nullptr;
    fBank              = nullptr;
    fSymFullyCharged   = OSSymbol::withCString("FullyCharged");
    fSymRawExtConnected = OSSymbol::withCString("AppleRawExternalConnected");
    fSymRawCurCap      = OSSymbol::withCString("AppleRawCurrentCapacity");
    fSymRawMaxCap      = OSSymbol::withCString("AppleRawMaxCapacity");
    fSymNominalCap     = OSSymbol::withCString("NominalChargeCapacity");
    fSymDesignCap      = OSSymbol::withCString("DesignCapacity");
    fSymInstantAmp     = OSSymbol::withCString("InstantAmperage");
    fSymAvgTimeEmpty   = OSSymbol::withCString("AvgTimeToEmpty");
    fSymInstTimeEmpty  = OSSymbol::withCString("InstantTimeToEmpty");
    fSymAvgTimeFull    = OSSymbol::withCString("AvgTimeToFull");
    fSymTemperature    = OSSymbol::withCString("Temperature");
    fSymDeviceName     = OSSymbol::withCString("DeviceName");
    fSymDesignCycles   = OSSymbol::withCString("DesignCycleCount9C");
    fSymDesignCycles70 = OSSymbol::withCString("DesignCycleCount70");
    fSymDesignCyclesTop = OSSymbol::withCString("DesignCycleCount");
    fSymPermFailure    = OSSymbol::withCString("PermanentFailureStatus");
    fSymAdapterDetails = OSSymbol::withCString("AdapterDetails");
    fSymUpdateTime     = OSSymbol::withCString("UpdateTime");
    fSymBuiltIn        = OSSymbol::withCString("BuiltIn");
    fSymBatteryData    = OSSymbol::withCString("BatteryData");
    fSymChargerData    = OSSymbol::withCString("ChargerData");
    fSymBatteryHealth  = OSSymbol::withCString("BatteryHealth");
    fSymCellDisconnect = OSSymbol::withCString("BatteryCellDisconnectCount");
    fSymChargerCount   = OSSymbol::withCString("ChargerCount");
    fSymPackID         = OSSymbol::withCString("PackID");
    fSymNotCharging    = OSSymbol::withCString("NotChargingReason");
    fSymCellVoltage    = OSSymbol::withCString("CellVoltage");
    return true;
}

void AppleSmartBattery::free(void)
{
    fPack = nullptr;
    fBank = nullptr;
    OSSafeReleaseNULL(fSymFullyCharged);
    OSSafeReleaseNULL(fSymRawExtConnected);
    OSSafeReleaseNULL(fSymRawCurCap);
    OSSafeReleaseNULL(fSymRawMaxCap);
    OSSafeReleaseNULL(fSymNominalCap);
    OSSafeReleaseNULL(fSymDesignCap);
    OSSafeReleaseNULL(fSymInstantAmp);
    OSSafeReleaseNULL(fSymAvgTimeEmpty);
    OSSafeReleaseNULL(fSymInstTimeEmpty);
    OSSafeReleaseNULL(fSymAvgTimeFull);
    OSSafeReleaseNULL(fSymTemperature);
    OSSafeReleaseNULL(fSymDeviceName);
    OSSafeReleaseNULL(fSymDesignCycles);
    OSSafeReleaseNULL(fSymDesignCycles70);
    OSSafeReleaseNULL(fSymDesignCyclesTop);
    OSSafeReleaseNULL(fSymPermFailure);
    OSSafeReleaseNULL(fSymAdapterDetails);
    OSSafeReleaseNULL(fSymUpdateTime);
    OSSafeReleaseNULL(fSymBuiltIn);
    OSSafeReleaseNULL(fSymBatteryData);
    OSSafeReleaseNULL(fSymChargerData);
    OSSafeReleaseNULL(fSymBatteryHealth);
    OSSafeReleaseNULL(fSymCellDisconnect);
    OSSafeReleaseNULL(fSymChargerCount);
    OSSafeReleaseNULL(fSymPackID);
    OSSafeReleaseNULL(fSymNotCharging);
    OSSafeReleaseNULL(fSymCellVoltage);
    IOPMPowerSource::free();
}

void AppleSmartBattery::setNumberProp(const OSSymbol *key, uint64_t val, unsigned bits)
{
    if (!key)
        return;
    OSNumber *n = OSNumber::withNumber(val, bits);
    if (n) {
        setPSProperty(key, n);
        n->release();
    }
}

void AppleSmartBattery::setBoolProp(const OSSymbol *key, bool val)
{
    if (key)
        setPSProperty(key, val ? kOSBooleanTrue : kOSBooleanFalse);
}

void AppleSmartBattery::setStringProp(const OSSymbol *key, const char *s)
{
    if (!key || !s || !s[0])
        return;
    OSString *str = OSString::withCString(s);
    if (str) {
        setPSProperty(key, str);
        str->release();
    }
}

static void dictSetNum(OSDictionary *d, const char *key, uint64_t val, unsigned bits = 32)
{
    OSNumber *n = OSNumber::withNumber(val, bits);
    if (n) {
        d->setObject(key, n);
        n->release();
    }
}

static void dictSetStr(OSDictionary *d, const char *key, const char *s)
{
    OSString *str = OSString::withCString(s);
    if (str) {
        d->setObject(key, str);
        str->release();
    }
}

static OSArray *makeNumArray4(uint32_t v)
{
    OSArray *arr = OSArray::withCapacity(4);
    if (!arr)
        return nullptr;
    for (int i = 0; i < 4; i++) {
        OSNumber *n = OSNumber::withNumber(v, 32);
        if (n) {
            arr->setObject(n);
            n->release();
        }
    }
    return arr;
}

void AppleSmartBattery::applyState(const HostPowerInfo &st)
{
    const bool present     = (st.flags & kPowerPresent) != 0;
    const bool ac          = (st.flags & kPowerAcOnline) != 0;
    const bool charging    = (st.flags & kPowerCharging) != 0;
    const bool discharging = (st.flags & kPowerDischarging) != 0;
    const bool full        = (st.flags & kPowerFull) != 0 || (ac && !charging && st.capacity_pct >= 100);
    const uint32_t pct     = st.capacity_pct > 100 ? 100 : st.capacity_pct;
    const int timeRem      = st.time_remaining_min >= 0 ? st.time_remaining_min : 65535;
    const uint32_t rawMax  = st.max_mah ? st.max_mah : 5000;
    const uint32_t rawCur  = st.max_mah ? st.current_mah : (rawMax * pct / 100);
    const uint32_t rawDes  = st.design_mah ? st.design_mah : rawMax;
    const uint32_t voltMv  = st.voltage_mv ? st.voltage_mv : 15600;
    // AppleSmartBattery's Temperature is in hundredths of a degree Celsius (3046 = 30.46 C); Linux gives tenths.
    const uint32_t tempCentiC  = (st.temp_deci_c != kTempUnknown && st.temp_deci_c >= 0 && st.temp_deci_c < 1000)
                                 ? static_cast<uint32_t>(st.temp_deci_c * 10)
                                 : 2980u;  // 29.8 C when the host doesn't report a temperature

    // Core IOPMPowerSource properties (Apple Silicon normalizes CurrentCapacity/MaxCapacity to 0..100).
    setExternalConnected(ac);
    setExternalChargeCapable(ac);
    setBatteryInstalled(present);
    setIsCharging(charging);
    setAtWarnLevel(present && !ac && pct <= 10);
    setAtCriticalLevel(false);  // Let the Linux host manage critical-battery shutdown cleanly.
    setCurrentCapacity(pct);
    setMaxCapacity(100);
    setTimeRemaining(timeRem);
    setAmperage(st.amperage_ma);
    setVoltage(voltMv);
    setCycleCount(st.cycle_count);
    setAdapterInfo(ac ? static_cast<int>(st.adapter_watts) : 0);
    setLocation(0);

    const char *mfr = st.manufacturer[0] ? st.manufacturer : "Host";
    const char *mdl = st.model[0] ? st.model : "Primary";
    const char *rawSer = st.serial[0] ? st.serial : "XNUBAT0";
    // macOS 27+ powerd validates battery serial length == 17 or 18 bytes in BatteryData.
    char serBuf[24];
    size_t rawSerLen = strlen(rawSer);
    const char *ser = rawSer;
    if (rawSerLen != 17 && rawSerLen != 18) {
        // Deterministically pad/truncate into a 17-char identifier while preserving host serial.
        static const char kPad[] = "XNUBAT00000000001";
        size_t copyLen = rawSerLen < 17 ? rawSerLen : 17;
        memcpy(serBuf, rawSer, copyLen);
        if (copyLen < 17)
            memcpy(serBuf + copyLen, kPad + copyLen, 17 - copyLen);
        serBuf[17] = '\0';
        ser = serBuf;
    }

    if (const OSSymbol *sym = OSSymbol::withCString(mfr)) {
        setManufacturer(const_cast<OSSymbol *>(sym));
        sym->release();
    }
    if (const OSSymbol *sym = OSSymbol::withCString(mdl)) {
        setModel(const_cast<OSSymbol *>(sym));
        sym->release();
    }
    if (const OSSymbol *sym = OSSymbol::withCString(ser)) {
        setSerial(const_cast<OSSymbol *>(sym));
        sym->release();
    }

    // AppleSmartBattery / powerd extended properties.
    setBoolProp(fSymFullyCharged, full);
    setBoolProp(fSymRawExtConnected, ac);
    setBoolProp(fSymBuiltIn, true);
    setNumberProp(fSymRawCurCap, rawCur);
    setNumberProp(fSymRawMaxCap, rawMax);
    setNumberProp(fSymNominalCap, rawMax);
    setNumberProp(fSymDesignCap, rawDes);
    setNumberProp(fSymInstantAmp, static_cast<uint64_t>(static_cast<int64_t>(st.amperage_ma)), 64);
    setNumberProp(fSymAvgTimeEmpty, discharging ? static_cast<uint32_t>(timeRem) : 65535u);
    setNumberProp(fSymInstTimeEmpty, discharging ? static_cast<uint32_t>(timeRem) : 65535u);
    setNumberProp(fSymAvgTimeFull, charging ? static_cast<uint32_t>(timeRem) : 65535u);
    setNumberProp(fSymTemperature, tempCentiC);
    setStringProp(fSymDeviceName, mdl);
    setNumberProp(fSymDesignCycles, 1000);
    setNumberProp(fSymDesignCycles70, 1000);
    setNumberProp(fSymDesignCyclesTop, 1000);
    setNumberProp(fSymPermFailure, 0);
    setNumberProp(fSymCellDisconnect, 0);
    setNumberProp(fSymChargerCount, 1);
    setNumberProp(fSymPackID, 0);
    setNumberProp(fSymNotCharging, 0);
    const bool healthGood = (rawDes == 0) || (static_cast<uint64_t>(rawMax) * 100ULL >= static_cast<uint64_t>(rawDes) * 80ULL);
    setStringProp(fSymBatteryHealth, healthGood ? "Good" : "Check Battery");

    OSArray *cells = makeNumArray4(voltMv / 4);
    if (cells) {
        setPSProperty(fSymCellVoltage, cells);
    }

    // ChargerData: powerd's BatteryChargingStateManager reads ChargerData["NotChargingReason"]
    // for System Settings -> Battery charging iconography & status.
    if (OSDictionary *cd = OSDictionary::withCapacity(4)) {
        dictSetNum(cd, "NotChargingReason", 0);
        dictSetNum(cd, "ChargingCurrent", charging ? (st.adapter_ma ? st.adapter_ma : 3000u) : 0u);
        dictSetNum(cd, "ChargingVoltage", charging ? voltMv : 0u);
        dictSetNum(cd, "VacVoltageLimit", ac ? (st.adapter_mv ? st.adapter_mv : 20000u) : 0u);
        setPSProperty(fSymChargerData, cd);
        cd->release();
    }

    // BatteryData: used by powerd's BatteryHealthSingleton (both on AppleSmartBattery and on
    // the AppleSmartBatteryPack child node) to compute Condition & Maximum Capacity %.
    if (OSDictionary *bd = OSDictionary::withCapacity(24)) {
        dictSetStr(bd, "Serial", ser);
        dictSetNum(bd, "RemainingCapacity", rawCur);
        dictSetNum(bd, "MaxCapacity", rawMax);
        dictSetNum(bd, "AppleRawCurrentCapacity", rawCur);
        dictSetNum(bd, "AppleRawMaxCapacity", rawMax);
        dictSetNum(bd, "DesignCapacity", rawDes);
        dictSetNum(bd, "Voltage", voltMv);
        dictSetNum(bd, "AverageCurrent", static_cast<uint64_t>(static_cast<int64_t>(st.amperage_ma)), 32);
        dictSetNum(bd, "CycleCount", st.cycle_count);
        dictSetNum(bd, "NominalChargeCapacity", rawMax);
        bd->setObject("FullyCharged", full ? kOSBooleanTrue : kOSBooleanFalse);
        dictSetNum(bd, "StateOfCharge", pct);
        dictSetNum(bd, "DesignCycleCount70", 1000);
        dictSetNum(bd, "DesignCycleCount9C", 1000);
        dictSetNum(bd, "BatteryCellDisconnectCount", 0);
        dictSetNum(bd, "PermanentFailureStatus", 0);
        dictSetNum(bd, "Flags", 0);
        if (OSArray *qmax = makeNumArray4(rawMax)) {
            bd->setObject("Qmax", qmax);
            qmax->release();
        }
        if (OSArray *wra = makeNumArray4(50)) {
            bd->setObject("WeightedRa", wra);
            wra->release();
        }
        if (cells)
            bd->setObject("CellVoltage", cells);
        if (OSDictionary *ld = OSDictionary::withCapacity(2)) {
            dictSetNum(ld, "TotalOperatingTime", 100);
            dictSetNum(ld, "CycleCountLastQmax", st.cycle_count);
            bd->setObject("LifetimeData", ld);
            ld->release();
        }
        setPSProperty(fSymBatteryData, bd);
        if (fPack) {
            fPack->setProperty("BatteryData", bd);
            fPack->setProperty("AppleRawMaxCapacity", rawMax, 32);
            fPack->setProperty("AppleRawCurrentCapacity", rawCur, 32);
            fPack->setProperty("NominalChargeCapacity", rawMax, 32);
            fPack->setProperty("DesignCapacity", rawDes, 32);
            fPack->setProperty("CycleCount", st.cycle_count, 32);
            fPack->setProperty("MaxCapacity", static_cast<uint64_t>(100), 32);
            fPack->setProperty("CurrentCapacity", pct, 32);
            fPack->setProperty("Voltage", voltMv, 32);
            fPack->setProperty("Serial", ser);
            fPack->setProperty("DesignCycleCount", static_cast<uint64_t>(1000), 32);
            fPack->setProperty("DesignCycleCount70", static_cast<uint64_t>(1000), 32);
            fPack->setProperty("DesignCycleCount9C", static_cast<uint64_t>(1000), 32);
            fPack->setProperty("PermanentFailureStatus", static_cast<uint64_t>(0), 32);
        }
        if (fBank)
            fBank->setProperty("BatteryData", bd);
        bd->release();
    }
    OSSafeReleaseNULL(cells);

    if (ac) {
        if (OSDictionary *ad = OSDictionary::withCapacity(8)) {
            const uint32_t watts = st.adapter_watts ? st.adapter_watts : 65;
            dictSetNum(ad, "Watts", watts);
            if (st.adapter_ma)
                dictSetNum(ad, "Current", st.adapter_ma);
            if (st.adapter_mv)
                dictSetNum(ad, "AdapterVoltage", st.adapter_mv);
            dictSetStr(ad, "Description", (st.flags & kPowerAdapterPd) ? "pd charger" : "ac adapter");
            dictSetNum(ad, "FamilyCode", (st.flags & kPowerAdapterPd) ? 0xe000400aULL : 0ULL);
            ad->setObject("IsWireless", kOSBooleanFalse);
            setPSProperty(fSymAdapterDetails, ad);
            ad->release();
        }
    } else if (fSymAdapterDetails && properties && properties->getObject(fSymAdapterDetails)) {
        properties->removeObject(fSymAdapterDetails);
        removeProperty(fSymAdapterDetails);
        settingsChangedSinceUpdate = true;
    }

    if (OSDictionary *legacy = OSDictionary::withCapacity(6)) {
        uint32_t lflags = (ac ? 1u : 0u) | (charging ? 2u : 0u) | (present ? 4u : 0u);
        dictSetNum(legacy, "Capacity", rawMax);
        dictSetNum(legacy, "Current", rawCur);
        dictSetNum(legacy, "Cycle Count", st.cycle_count);
        dictSetNum(legacy, "Amperage", static_cast<uint64_t>(static_cast<int64_t>(st.amperage_ma)), 64);
        dictSetNum(legacy, "Voltage", voltMv);
        dictSetNum(legacy, "Flags", lflags);
        setLegacyIOBatteryInfo(legacy);
        legacy->release();
    }

    if (settingsChangedSinceUpdate) {
        clock_sec_t secs = 0;
        clock_usec_t usecs = 0;
        clock_get_calendar_microtime(&secs, &usecs);
        setNumberProp(fSymUpdateTime, static_cast<uint64_t>(secs), 64);
        updateStatus();
    }
}

class XnuBatteryManager : public IOService {
    OSDeclareDefaultStructors(XnuBatteryManager)

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;

private:
    static void onHostPowerEvent(void *arg);
    static void pollThreadMain(void *arg, wait_result_t);
    void pollLoop();

    AppleSmartBattery *fBattery;
    AppleSmartBatteryPack *fPack;
    AppleSmartBatteryBank *fBank;
    IOLock *fWakeLock;
    bool fWakePending;
    bool fStop;
    bool fThreadDone;
    bool fEventRegistered;
};

OSDefineMetaClassAndStructors(XnuBatteryManager, IOService)

bool XnuBatteryManager::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;

    HostPowerInfo info = {};
    long ret = linux64_power_read(&info);
    if (ret != 0 || !(info.flags & kPowerPresent)) {
        IOLog("XnuBattery: no host battery present (ret=%ld, flags=%#x); staying inactive\n", ret, info.flags);
        return false;
    }

    fBattery = new AppleSmartBattery;
    if (!fBattery || !fBattery->init()) {
        OSSafeReleaseNULL(fBattery);
        return false;
    }
    if (!fBattery->attach(this)) {
        OSSafeReleaseNULL(fBattery);
        return false;
    }
    if (!fBattery->start(this)) {
        fBattery->detach(this);
        OSSafeReleaseNULL(fBattery);
        return false;
    }
    fBattery->setName("AppleSmartBattery");

    fPack = new AppleSmartBatteryPack;
    if (fPack && fPack->init(nullptr)) {
        if (fPack->attach(fBattery) && fPack->start(fBattery)) {
            fPack->setName("AppleSmartBatteryPack");
            fBank = new AppleSmartBatteryBank;
            if (fBank && fBank->init(nullptr)) {
                if (fBank->attach(fPack) && fBank->start(fPack)) {
                    fBank->setName("AppleSmartBatteryBank");
                } else {
                    fBank->detach(fPack);
                    OSSafeReleaseNULL(fBank);
                }
            } else {
                OSSafeReleaseNULL(fBank);
            }
            fBattery->setPack(fPack, fBank);
        } else {
            fPack->detach(fBattery);
            OSSafeReleaseNULL(fPack);
        }
    } else {
        OSSafeReleaseNULL(fPack);
    }

    fBattery->applyState(info);
    if (fBank)
        fBank->registerService();
    if (fPack)
        fPack->registerService();
    fBattery->registerService();

    fWakeLock = IOLockAlloc();
    if (fWakeLock) {
        if (linux64_event_register(kEventPowerMask, onHostPowerEvent, this) == 0)
            fEventRegistered = true;
        thread_t thread = THREAD_NULL;
        if (kernel_thread_start(pollThreadMain, this, &thread) == KERN_SUCCESS) {
            thread_deallocate(thread);
        } else {
            fThreadDone = true;
        }
    } else {
        fThreadDone = true;
    }

    registerService();
    IOLog("XnuBattery: started (%u%%, AC %s %u W, %u/%u mAh, %s)\n",
          info.capacity_pct, (info.flags & kPowerAcOnline) ? "online" : "offline",
          info.adapter_watts, info.current_mah, info.max_mah,
          fEventRegistered ? "event-driven" : "polling");
    return true;
}

void XnuBatteryManager::stop(IOService *provider)
{
    if (fEventRegistered) {
        linux64_event_register(kEventPowerMask, nullptr, nullptr);
        fEventRegistered = false;
    }
    if (fWakeLock) {
        IOLockLock(fWakeLock);
        fStop = true;
        fWakePending = true;
        IOLockWakeup(fWakeLock, &fWakePending, true);
        while (!fThreadDone)
            IOLockSleep(fWakeLock, &fThreadDone, THREAD_UNINT);
        IOLockUnlock(fWakeLock);
        IOLockFree(fWakeLock);
        fWakeLock = nullptr;
    }
    if (fBattery)
        fBattery->setPack(nullptr, nullptr);
    if (fBank) {
        fBank->stop(fPack);
        fBank->detach(fPack);
        OSSafeReleaseNULL(fBank);
    }
    if (fPack) {
        fPack->stop(fBattery);
        fPack->detach(fBattery);
        OSSafeReleaseNULL(fPack);
    }
    if (fBattery) {
        fBattery->stop(this);
        fBattery->detach(this);
        OSSafeReleaseNULL(fBattery);
    }
    IOService::stop(provider);
}

void XnuBatteryManager::onHostPowerEvent(void *arg)
{
    auto *self = static_cast<XnuBatteryManager *>(arg);
    if (!self || !self->fWakeLock)
        return;
    IOLockLock(self->fWakeLock);
    self->fWakePending = true;
    IOLockWakeup(self->fWakeLock, &self->fWakePending, true);
    IOLockUnlock(self->fWakeLock);
}

void XnuBatteryManager::pollThreadMain(void *arg, wait_result_t)
{
    static_cast<XnuBatteryManager *>(arg)->pollLoop();
    thread_terminate(current_thread());
}

void XnuBatteryManager::pollLoop()
{
    IOLockLock(fWakeLock);
    while (!fStop) {
        if (!fWakePending) {
            AbsoluteTime deadline;
            clock_interval_to_deadline(kPollIntervalSec, kSecondScale, &deadline);
            IOLockSleepDeadline(fWakeLock, &fWakePending, deadline, THREAD_UNINT);
        }
        fWakePending = false;
        if (fStop)
            break;
        IOLockUnlock(fWakeLock);

        HostPowerInfo info = {};
        if (linux64_power_read(&info) == 0 && (info.flags & kPowerPresent) && fBattery)
            fBattery->applyState(info);

        IOLockLock(fWakeLock);
    }
    fThreadDone = true;
    IOLockWakeup(fWakeLock, &fThreadDone, false);
    IOLockUnlock(fWakeLock);
}

// Module start/stop for the collection's kext entry; the driver starts through IOKit matching.
#include <mach/kmod.h>
extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
