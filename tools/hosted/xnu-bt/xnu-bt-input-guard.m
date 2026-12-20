// xnu-bt-input-guard: keeps the default input device off Bluetooth headsets.
//
// Opening a Bluetooth headset's microphone switches it to HFP, and the MT7925 that xnu-bt-usbip bridges into macOS
// doesn't transmit HFP voice: the headset goes silent for as long as the microphone is open (README.md, Limits).
// macOS makes a headset the default input when it connects, and System Settings > Sound > Input opens the default
// input for its level meter, so just looking at that pane silences the headset. This agent watches the default input
// and, when it becomes a Bluetooth device, puts back the last other input (or the first non-Bluetooth one). The
// headset keeps playing over A2DP; its microphone stays usable only by an app that opens it by name.
//
// Build: clang -O2 -fobjc-arc -framework Foundation -framework CoreAudio -o xnu-bt-input-guard xnu-bt-input-guard.m
#import <CoreAudio/CoreAudio.h>
#import <Foundation/Foundation.h>
#include <os/log.h>

static AudioDeviceID gLastOther = kAudioObjectUnknown;

static AudioObjectPropertyAddress addr(AudioObjectPropertySelector sel, AudioObjectPropertyScope scope)
{
	return (AudioObjectPropertyAddress){sel, scope, kAudioObjectPropertyElementMain};
}

static AudioDeviceID defaultInput(void)
{
	AudioObjectPropertyAddress a = addr(kAudioHardwarePropertyDefaultInputDevice, kAudioObjectPropertyScopeGlobal);
	AudioDeviceID dev = kAudioObjectUnknown;
	UInt32 sz = sizeof(dev);
	AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &sz, &dev);
	return dev;
}

static BOOL isBluetooth(AudioDeviceID dev)
{
	AudioObjectPropertyAddress a = addr(kAudioDevicePropertyTransportType, kAudioObjectPropertyScopeGlobal);
	UInt32 t = 0, sz = sizeof(t);
	if (AudioObjectGetPropertyData(dev, &a, 0, NULL, &sz, &t) != noErr)
		return NO;
	return t == kAudioDeviceTransportTypeBluetooth || t == kAudioDeviceTransportTypeBluetoothLE;
}

static BOOL hasInput(AudioDeviceID dev)
{
	AudioObjectPropertyAddress a = addr(kAudioDevicePropertyStreams, kAudioObjectPropertyScopeInput);
	UInt32 sz = 0;
	return AudioObjectGetPropertyDataSize(dev, &a, 0, NULL, &sz) == noErr && sz > 0;
}

static BOOL isAlive(AudioDeviceID dev)
{
	AudioObjectPropertyAddress a = addr(kAudioDevicePropertyDeviceIsAlive, kAudioObjectPropertyScopeGlobal);
	UInt32 alive = 0, sz = sizeof(alive);
	return dev != kAudioObjectUnknown && AudioObjectGetPropertyData(dev, &a, 0, NULL, &sz, &alive) == noErr && alive;
}

static AudioDeviceID fallbackInput(void)
{
	if (isAlive(gLastOther) && hasInput(gLastOther) && !isBluetooth(gLastOther))
		return gLastOther;
	AudioObjectPropertyAddress a = addr(kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal);
	UInt32 sz = 0;
	if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &a, 0, NULL, &sz) != noErr)
		return kAudioObjectUnknown;
	NSMutableData *buf = [NSMutableData dataWithLength:sz];
	AudioDeviceID *ids = buf.mutableBytes;
	if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &sz, ids) != noErr)
		return kAudioObjectUnknown;
	for (UInt32 i = 0; i < sz / sizeof(AudioDeviceID); i++)
		if (hasInput(ids[i]) && !isBluetooth(ids[i]))
			return ids[i];
	return kAudioObjectUnknown;
}

static void check(void)
{
	AudioDeviceID cur = defaultInput();
	if (cur == kAudioObjectUnknown)
		return;
	if (!isBluetooth(cur)) {
		gLastOther = cur;
		return;
	}
	AudioDeviceID to = fallbackInput();
	if (to == kAudioObjectUnknown) {
		os_log(OS_LOG_DEFAULT, "default input %u is Bluetooth, and there is no other input", cur);
		return;
	}
	AudioObjectPropertyAddress a = addr(kAudioHardwarePropertyDefaultInputDevice, kAudioObjectPropertyScopeGlobal);
	OSStatus st = AudioObjectSetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, sizeof(to), &to);
	os_log(OS_LOG_DEFAULT, "default input %u is Bluetooth; set back to %u: %d", cur, to, (int)st);
}

int main(void)
{
	@autoreleasepool {
		dispatch_queue_t q = dispatch_get_main_queue();
		AudioObjectPropertyAddress d = addr(kAudioHardwarePropertyDefaultInputDevice, kAudioObjectPropertyScopeGlobal);
		AudioObjectPropertyAddress l = addr(kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal);
		AudioObjectPropertyListenerBlock cb = ^(UInt32 n, const AudioObjectPropertyAddress *as) {
			check();
		};
		if (AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &d, q, cb) != noErr ||
		    AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &l, q, cb) != noErr) {
			fprintf(stderr, "xnu-bt-input-guard: can't watch the default input\n");
			return 1;
		}
		dispatch_async(q, ^{
			check();
		});
		dispatch_main();
	}
}
