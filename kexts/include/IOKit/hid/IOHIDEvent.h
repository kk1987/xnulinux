// SPDX-License-Identifier: APSL-2.0
// IOHIDFamily's IOKit/hid/IOHIDEvent.h is not in the SDK's Kernel.framework, and IOKit/hidevent/IOHIDEventService.h
// includes it when KERNEL_PRIVATE is defined. The kexts here pass events on by pointer, and XnuSensors makes the two
// kinds it answers copyEvent() with: IOHIDFamily's exported factories (IOHIDFamily's IOHIDEvent.h, open source),
// declared here with the same signatures. XnuInput's touchscreen driver reads an event's type and sets one field:
// IOHIDFamily's virtual getType() and setIntegerValue(), declared non-virtual so the calls go to the exported symbols
// (IOHIDEvent has no subclasses).
#ifndef XNULINUX_IOHIDEVENT_STUB_H
#define XNULINUX_IOHIDEVENT_STUB_H
#include <IOKit/IOTypes.h>
#include <libkern/c++/OSObject.h>
typedef uint32_t IOHIDEventType;
class IOHIDEvent : public OSObject {
public:
  static IOHIDEvent *temperatureEvent(UInt64 timeStamp, IOFixed temperature, IOOptionBits options = 0);
  static IOHIDEvent *powerEvent(UInt64 timeStamp, int64_t measurement, uint32_t powerType, uint32_t powerSubType = 0,
                                IOOptionBits options = 0);
  IOHIDEventType getType();
  void setIntegerValue(uint32_t key, SInt32 value, IOOptionBits options = 0);
};
#endif
