// SPDX-License-Identifier: BSD-2-Clause-Patent
// The classes of com.apple.driver.AppleSMC (macOS 27.3, 26C62) that XnuSMC derives from, as that kext's vtables and
// symbols show them: AppleSMCFamily (an IOService) and AppleSMC. On a Mac, AppleSMCKeysEndpoint (final) derives from
// AppleSMC and talks to the SMC coprocessor over RTKit; apps find it by IOServiceMatching("AppleSMC").
//
// Only the slots matter, and the names and parameter types: a virtual call's pointer authentication discriminates by
// the mangled name of the method where it was first declared (the comment's diversity), so these must be spelled as
// Apple's are. Return types are not in the mangled names; IOReturn where the symbol says nothing. Slots and diversities
// are the 26C62 kernelcache's.
#pragma once
#include <IOKit/IOService.h>
#include <stdint.h>

struct SMCKeyInfoData {
  uint32_t dataSize;
  uint32_t dataType;	// a four-character code, its first character in the high byte
  uint8_t dataAttributes;
};

struct SMCVersion {
  uint8_t major, minor, build, reserved;
  uint16_t release;
};

struct SMCPLimitData {
  uint16_t version, length;
  uint32_t cpuPLimit, gpuPLimit, memPLimit;
};

// The structure of the user client's method 2 (kSMCHandleYPCEvent), in and out: what tools such as Stats send.
struct SMCParamStruct {
  uint32_t key;
  SMCVersion vers;
  SMCPLimitData pLimitData;
  SMCKeyInfoData keyInfo;
  uint8_t result;
  uint8_t status;
  uint8_t data8;	// the command: kSMCReadKey and so on
  uint32_t data32;
  uint8_t bytes[32];
};
static_assert(sizeof(SMCParamStruct) == 80, "SMCParamStruct");
static_assert(__builtin_offsetof(SMCParamStruct, keyInfo) == 28 && __builtin_offsetof(SMCParamStruct, result) == 40 &&
              __builtin_offsetof(SMCParamStruct, data8) == 42 && __builtin_offsetof(SMCParamStruct, data32) == 44 &&
              __builtin_offsetof(SMCParamStruct, bytes) == 48, "SMCParamStruct layout");

class AppleSMCFamily : public IOService {
  OSDeclareAbstractStructors(AppleSMCFamily)
public:
  using IOService::copyProperty;
  virtual IOReturn smcReadKey(uint32_t, uint64_t, void *);                                    // 272 0x741a
  virtual IOReturn smcReadPKey(uint32_t, uint64_t, void *, uint64_t, void *);                 // 273 0x3a9d
  virtual IOReturn smcReadKeyHostEndian(uint32_t, uint64_t, void *);                          // 274 0xf4b8
  virtual IOReturn smcWriteKey(uint32_t, uint64_t, void *);                                   // 275 0xa687
  virtual IOReturn smcWriteKeyHostEndian(uint32_t, uint64_t, void *);                         // 276 0x7768
  virtual IOReturn smcReadKeyWithSMC(uint32_t, uint8_t, uint64_t, void *) = 0;                // 277 0xd638
  virtual IOReturn smcReadPKeyWithSMC(uint32_t, uint8_t, uint64_t, void *, uint64_t, void *); // 278 0x5fca
  virtual IOReturn smcWriteKeyWithSMC(uint32_t, uint8_t, uint64_t, void *) = 0;               // 279 0xfeb5
  virtual IOReturn smcGetKeyCount(uint32_t *);                                                // 280 0x6709
  virtual IOReturn smcGetKeyFromIndex(uint32_t, uint32_t *) = 0;                              // 281 0xbdb9
  virtual IOReturn smcGetKeyInfo(uint32_t, SMCKeyInfoData *) = 0;                             // 282 0x245a
  virtual IOReturn smcRegisterNotificationController(const OSSymbol *,
                                                     int (*)(OSObject *, const OSSymbol *, OSObject *, unsigned long),
                                                     OSObject *, unsigned long, OSObject **) = 0;  // 283 0xce89
  virtual IOReturn smcUnregisterNotificationController(OSObject *) = 0;                       // 284 0xb90b
  virtual IOReturn smcGetVers(SMCVersion *);                                                  // 285 0x656b
  virtual IOReturn smcGetVersWithSMC(uint8_t, SMCVersion *);                                  // 286 0x4333
  virtual IOReturn smcHandleYPCEvent(SMCParamStruct *, SMCParamStruct *, uint32_t, uint64_t *); // 287 0x9d4c
  virtual OSObject *copyProperty(const char *);                                               // 288 0x68b4
  virtual IOReturn changePowerState(unsigned long, void *);                                   // 289 0x103e
  virtual void _RESERVEDAppleSMCFamily10();                                                   // 290 0xafa9
  virtual IOReturn sensorHubDirectWriteSensorExchKey(uint32_t, void *);                       // 291 0x86ca
  virtual void smcPublishVersion();                                                           // 292 0xc57d
  virtual IOReturn smcHandleYPCEventAction(OSObject *, SMCParamStruct *, SMCParamStruct *, void *) = 0; // 293 0x4b92
  virtual IOReturn smcTryReadKeyWithSMC(uint32_t, uint8_t, uint64_t, void *);                 // 294 0xd93c
  virtual IOReturn smcTryReadPKeyWithSMC(uint32_t, uint8_t, uint64_t, void *, uint64_t, void *); // 295 0xd037
  virtual IOReturn smcTryWriteKeyWithSMC(uint32_t, uint8_t, uint64_t, void *);                // 296 0xbb63
  virtual IOReturn smcTryGetKeyInfo(uint32_t, SMCKeyInfoData *);                              // 297 0x110e
  virtual void _RESERVEDAppleSMCFamily4();                                                    // 298 0x638d
  virtual void _RESERVEDAppleSMCFamily5();                                                    // 299 0x2554
  virtual void _RESERVEDAppleSMCFamily6();                                                    // 300 0x72b8
  virtual void _RESERVEDAppleSMCFamily7();                                                    // 301 0x5c26
  virtual void _RESERVEDAppleSMCFamily8();                                                    // 302 0xf56e
  virtual void _RESERVEDAppleSMCFamily9();                                                    // 303 0xc512

  uint8_t familyState[0xc0 - sizeof(IOService)];	// the instance size of its MetaClass
};
static_assert(sizeof(AppleSMCFamily) == 0xc0, "AppleSMCFamily instance size");

class AppleSMC : public AppleSMCFamily {
  OSDeclareAbstractStructors(AppleSMC)
public:
  virtual IOReturn smcReadKeyWithSMCAfterPanic(uint32_t, uint8_t, uint64_t, void *) = 0;      // 304 0x9ddb
  virtual IOReturn smcWriteKeyWithSMCAfterPanic(uint32_t, uint8_t, uint64_t, void *) = 0;     // 305 0x6849
  virtual IOReturn smcGetKeyInfoAfterPanic(uint32_t, SMCKeyInfoData *) = 0;                   // 306 0x64aa
  virtual IOReturn _sendNotify(uint8_t, uint8_t, uint8_t, uint8_t) = 0;                       // 307 0x6523
  virtual IOReturn _sendNotifyDirect(uint8_t, uint8_t, uint8_t, uint8_t) = 0;                 // 308 0xe2b5
  virtual IOReturn _initKeyEndpoint() = 0;                                                    // 309 0xef3c
  virtual IOReturn smcInitKeyInterface() = 0;                                                 // 310 0x88bd

  uint8_t smcState[0x600 - sizeof(AppleSMCFamily)];	// the instance size of its MetaClass
};
static_assert(sizeof(AppleSMC) == 0x600, "AppleSMC instance size");
