// SPDX-License-Identifier: GPL-2.0-only
// XnuAudio: the hosted macOS's speakers, an AudioServerPlugIn whose sound plays on the Linux host.
//
// One output device ("xnulinux Speakers"): stereo, 48 kHz, with a volume and a mute control. coreaudiod mixes what the
// applications play into it; each IO cycle's mix is converted to s16 (volume and mute applied) and queued with its
// sample time, and a sender thread sends every frame to the host when it is due, in UDP datagrams to xnu-audio-sink
// (192.168.77.1:47130, the host's end of the hosted Ethernet link).
//
// Why a sender thread: an application's IO cycle can be far ahead of time and large (Safari's are 4096 frames, 85 ms),
// and sent as they come the frames reach the host in bursts, which a short queue there turns into gaps. The device's
// clock is the host time (mach_absolute_time) at the nominal rate, from the anchor taken at StartIO, so sample time s
// is due at anchor + s * ticks per frame; the sender wakes every few milliseconds and sends what has come due, and the
// host receives a steady stream it can keep a short queue of.
//
// The device's latency (LATENCY_FRAMES) is what the host adds: its queue, PipeWire's quantum and the sound card. The
// plug-in runs in coreaudiod's sandboxed driver service: AudioServerPlugIn_Network in Info.plist lets it use a socket.
#include <CoreAudio/AudioServerPlugIn.h>
#include <mach/mach_time.h>
#include <arpa/inet.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define RATE		48000
#define CHANNELS	2
#define FRAME		(CHANNELS * sizeof(int16_t))
#define SINK_ADDR	"192.168.77.1"
#define SINK_PORT	47130
#define MAGIC		0x31554158u	/* "XAU1" */
#define PACKET_FRAMES	960		/* frames in one datagram, at most: 20 ms, 3840 bytes */
#define TICK_MS		5		/* how often the sender looks for frames that have come due */
#define PERIOD		16384		/* the zero time stamp period, in frames */
#define LATENCY_FRAMES	2400		/* 50 ms: the host's queue (30 ms), PipeWire's quantum and the sound card */
#define SLOT_FRAMES	4096		/* the queue between the IO thread and the sender: slots of up to this many frames */
#define SLOTS		64		/* 5 s of 4096-frame cycles */
#define MIN_DB		-64.0

/* the datagram: this header, then frames s16le stereo interleaved. seq counts datagrams (a gap in it is datagrams lost);
 * sample is the sample time of the first frame */
struct packet_header { uint32_t magic, frames, seq, reserved; uint64_t sample; };

enum { OBJ_PLUGIN = kAudioObjectPlugInObject, OBJ_DEVICE, OBJ_STREAM, OBJ_VOLUME, OBJ_MUTE };

static AudioServerPlugInHostRef host;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;	/* the state below that is not atomic */
static UInt32 io_clients;
static Float64 volume = 1.0;	/* scalar 0..1 */
static bool muted;
static _Atomic float gain = 1.0f;	/* what the IO thread multiplies by: volume and mute */
static uint64_t anchor;		/* host time of sample 0 */
static Float64 ticks_per_frame;
static UInt64 timestamp_seed = 1;

/* single-producer (the IO thread), single-consumer (the sender) slots */
struct slot { uint64_t sample; uint32_t frames; int16_t pcm[SLOT_FRAMES * CHANNELS]; };
static struct slot slots[SLOTS];
static _Atomic uint32_t slot_head, slot_tail;
static pthread_t sender;
static _Atomic bool sender_stop;
static bool sender_running;

static Float64 db_of(Float64 scalar) { return scalar <= 0 ? MIN_DB : fmax(MIN_DB, 20.0 * log10(scalar * scalar)); }
static Float64 scalar_of(Float64 db) { return db <= MIN_DB ? 0 : sqrt(pow(10.0, db / 20.0)); }	/* a squared taper */

static void set_gain(void) { atomic_store(&gain, muted ? 0.0f : (float)(volume * volume)); }

/* ---- the sender ---- */

static void *send_loop(void *arg)
{
	(void)arg;
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in to = { .sin_len = sizeof to, .sin_family = AF_INET, .sin_port = htons(SINK_PORT) };
	inet_pton(AF_INET, SINK_ADDR, &to.sin_addr);
	static unsigned char buf[sizeof(struct packet_header) + PACKET_FRAMES * FRAME];
	uint32_t done = 0;	/* frames of the tail slot already sent */
	uint32_t seq = 0;
	uint64_t tick = (uint64_t)(TICK_MS * 1e-3 * RATE * ticks_per_frame);
	for (;;) {
		uint32_t tail = atomic_load_explicit(&slot_tail, memory_order_relaxed);
		if (tail == atomic_load_explicit(&slot_head, memory_order_acquire)) {
			if (atomic_load(&sender_stop)) break;	/* stopped, and everything queued is sent */
			mach_wait_until(mach_absolute_time() + tick);
			continue;
		}
		struct slot *s = &slots[tail % SLOTS];
		uint64_t now = mach_absolute_time();
		uint64_t first = s->sample + done;
		uint64_t due = anchor + (uint64_t)((double)first * ticks_per_frame);
		if (due > now && !atomic_load(&sender_stop)) {	/* not due yet (a stopped device's tail goes at once) */
			mach_wait_until(now + tick);	/* a tick, not until it is due: datagrams of a tick's frames */
			continue;
		}
		/* everything of this slot that is due now, in datagrams of up to PACKET_FRAMES */
		uint32_t n = s->frames - done;
		if (!atomic_load(&sender_stop)) {
			uint32_t ready = (uint32_t)((double)(now - due) / ticks_per_frame) + 1;
			if (ready < n) n = ready;
		}
		while (n) {
			uint32_t k = n < PACKET_FRAMES ? n : PACKET_FRAMES;
			struct packet_header h = { MAGIC, k, seq++, 0, s->sample + done };
			memcpy(buf, &h, sizeof h);
			memcpy(buf + sizeof h, s->pcm + done * CHANNELS, k * FRAME);
			if (fd >= 0) sendto(fd, buf, sizeof h + k * FRAME, 0, (struct sockaddr *)&to, sizeof to);	/* no host: lost */
			done += k, n -= k;
		}
		if (done == s->frames) {
			atomic_store_explicit(&slot_tail, tail + 1, memory_order_release);
			done = 0;
		}
	}
	if (fd >= 0) close(fd);
	return NULL;
}

/* the IO thread: one cycle's mix, float32 stereo, at sample time `sample` */
static void queue_mix(const float *mix, uint32_t frames, uint64_t sample)
{
	float g = atomic_load_explicit(&gain, memory_order_relaxed);
	while (frames) {
		uint32_t head = atomic_load_explicit(&slot_head, memory_order_relaxed);
		if (head - atomic_load_explicit(&slot_tail, memory_order_acquire) >= SLOTS) return;	/* sender stuck: drop */
		struct slot *s = &slots[head % SLOTS];
		uint32_t k = frames < SLOT_FRAMES ? frames : SLOT_FRAMES;
		for (uint32_t i = 0; i < k * CHANNELS; i++) {
			float v = mix[i] * g * 32767.0f;
			s->pcm[i] = (int16_t)(v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : lrintf(v));
		}
		s->sample = sample, s->frames = k;
		atomic_store_explicit(&slot_head, head + 1, memory_order_release);
		mix += k * CHANNELS, frames -= k, sample += k;
	}
}

/* ---- properties ---- */

static const AudioStreamBasicDescription format = {
	.mSampleRate = RATE, .mFormatID = kAudioFormatLinearPCM,
	.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked,
	.mBytesPerPacket = CHANNELS * sizeof(float), .mFramesPerPacket = 1, .mBytesPerFrame = CHANNELS * sizeof(float),
	.mChannelsPerFrame = CHANNELS, .mBitsPerChannel = 32,
};

#define DEVICE_UID	"org.xnulinux.audio.speakers"
#define MODEL_UID	"org.xnulinux.audio.model"

static bool output_scope(AudioObjectPropertyScope s) { return s == kAudioObjectPropertyScopeGlobal || s == kAudioObjectPropertyScopeOutput; }

static Boolean has_property(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a)
{
	(void)d, (void)pid;
	switch (obj) {
	case OBJ_PLUGIN:
		switch (a->mSelector) {
		case kAudioObjectPropertyBaseClass: case kAudioObjectPropertyClass: case kAudioObjectPropertyOwner:
		case kAudioObjectPropertyManufacturer: case kAudioObjectPropertyOwnedObjects: case kAudioPlugInPropertyDeviceList:
		case kAudioPlugInPropertyTranslateUIDToDevice: case kAudioPlugInPropertyResourceBundle:
			return true;
		}
		return false;
	case OBJ_DEVICE:
		switch (a->mSelector) {
		case kAudioObjectPropertyBaseClass: case kAudioObjectPropertyClass: case kAudioObjectPropertyOwner:
		case kAudioObjectPropertyName: case kAudioObjectPropertyManufacturer: case kAudioObjectPropertyOwnedObjects:
		case kAudioDevicePropertyDeviceUID: case kAudioDevicePropertyModelUID: case kAudioDevicePropertyTransportType:
		case kAudioDevicePropertyRelatedDevices: case kAudioDevicePropertyClockDomain: case kAudioDevicePropertyDeviceIsAlive:
		case kAudioDevicePropertyDeviceIsRunning: case kAudioDevicePropertyDeviceCanBeDefaultDevice:
		case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: case kAudioDevicePropertyLatency:
		case kAudioDevicePropertyStreams: case kAudioObjectPropertyControlList: case kAudioDevicePropertySafetyOffset:
		case kAudioDevicePropertyNominalSampleRate: case kAudioDevicePropertyAvailableNominalSampleRates:
		case kAudioDevicePropertyIsHidden: case kAudioDevicePropertyZeroTimeStampPeriod:
		case kAudioDevicePropertyPreferredChannelsForStereo:
			return true;
		}
		return false;
	case OBJ_STREAM:
		switch (a->mSelector) {
		case kAudioObjectPropertyBaseClass: case kAudioObjectPropertyClass: case kAudioObjectPropertyOwner:
		case kAudioStreamPropertyIsActive: case kAudioStreamPropertyDirection: case kAudioStreamPropertyTerminalType:
		case kAudioStreamPropertyStartingChannel: case kAudioStreamPropertyLatency: case kAudioStreamPropertyVirtualFormat:
		case kAudioStreamPropertyPhysicalFormat: case kAudioStreamPropertyAvailableVirtualFormats:
		case kAudioStreamPropertyAvailablePhysicalFormats:
			return true;
		}
		return false;
	case OBJ_VOLUME:
		switch (a->mSelector) {
		case kAudioObjectPropertyBaseClass: case kAudioObjectPropertyClass: case kAudioObjectPropertyOwner:
		case kAudioControlPropertyScope: case kAudioControlPropertyElement: case kAudioLevelControlPropertyScalarValue:
		case kAudioLevelControlPropertyDecibelValue: case kAudioLevelControlPropertyDecibelRange:
		case kAudioLevelControlPropertyConvertScalarToDecibels: case kAudioLevelControlPropertyConvertDecibelsToScalar:
			return true;
		}
		return false;
	case OBJ_MUTE:
		switch (a->mSelector) {
		case kAudioObjectPropertyBaseClass: case kAudioObjectPropertyClass: case kAudioObjectPropertyOwner:
		case kAudioControlPropertyScope: case kAudioControlPropertyElement: case kAudioBooleanControlPropertyValue:
			return true;
		}
		return false;
	}
	return false;
}

static OSStatus is_settable(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a,
			    Boolean *out)
{
	if (!has_property(d, obj, pid, a)) return kAudioHardwareUnknownPropertyError;
	switch (a->mSelector) {
	case kAudioDevicePropertyNominalSampleRate: case kAudioStreamPropertyVirtualFormat:
	case kAudioStreamPropertyPhysicalFormat: case kAudioLevelControlPropertyScalarValue:
	case kAudioLevelControlPropertyDecibelValue: case kAudioBooleanControlPropertyValue:
		*out = true;
		break;
	default:
		*out = false;
	}
	return 0;
}

/* the size of each property's value; 0: an object list sized by count (below) */
static UInt32 value_size(AudioObjectID obj, const AudioObjectPropertyAddress *a)
{
	switch (a->mSelector) {
	case kAudioObjectPropertyBaseClass: case kAudioObjectPropertyClass: return sizeof(AudioClassID);
	case kAudioObjectPropertyOwner: case kAudioPlugInPropertyTranslateUIDToDevice: return sizeof(AudioObjectID);
	case kAudioObjectPropertyName: case kAudioObjectPropertyManufacturer: case kAudioDevicePropertyDeviceUID:
	case kAudioDevicePropertyModelUID: case kAudioPlugInPropertyResourceBundle: return sizeof(CFStringRef);
	case kAudioDevicePropertyNominalSampleRate: return sizeof(Float64);
	case kAudioLevelControlPropertyScalarValue: case kAudioLevelControlPropertyDecibelValue:
	case kAudioLevelControlPropertyConvertScalarToDecibels: case kAudioLevelControlPropertyConvertDecibelsToScalar:
		return sizeof(Float32);
	case kAudioDevicePropertyAvailableNominalSampleRates: case kAudioLevelControlPropertyDecibelRange: return sizeof(AudioValueRange);
	case kAudioStreamPropertyVirtualFormat: case kAudioStreamPropertyPhysicalFormat: return sizeof(AudioStreamBasicDescription);
	case kAudioStreamPropertyAvailableVirtualFormats: case kAudioStreamPropertyAvailablePhysicalFormats:
		return sizeof(AudioStreamRangedDescription);
	case kAudioDevicePropertyPreferredChannelsForStereo: return 2 * sizeof(UInt32);
	case kAudioObjectPropertyOwnedObjects: case kAudioPlugInPropertyDeviceList: case kAudioDevicePropertyRelatedDevices:
	case kAudioDevicePropertyStreams: case kAudioObjectPropertyControlList: return 0;
	}
	(void)obj;
	return sizeof(UInt32);
}

/* the objects of a list property, for the scope asked */
static UInt32 object_list(AudioObjectID obj, const AudioObjectPropertyAddress *a, AudioObjectID out[3])
{
	switch (a->mSelector) {
	case kAudioObjectPropertyOwnedObjects:
		if (obj == OBJ_PLUGIN) return out[0] = OBJ_DEVICE, 1;
		if (obj == OBJ_DEVICE) {
			if (a->mScope == kAudioObjectPropertyScopeInput) return 0;
			return out[0] = OBJ_STREAM, out[1] = OBJ_VOLUME, out[2] = OBJ_MUTE, 3;
		}
		return 0;
	case kAudioPlugInPropertyDeviceList: case kAudioDevicePropertyRelatedDevices:
		return out[0] = OBJ_DEVICE, 1;
	case kAudioDevicePropertyStreams:
		return output_scope(a->mScope) ? (out[0] = OBJ_STREAM, 1) : 0;
	case kAudioObjectPropertyControlList:
		return output_scope(a->mScope) ? (out[0] = OBJ_VOLUME, out[1] = OBJ_MUTE, 2) : 0;
	}
	return 0;
}

static OSStatus get_size(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a,
			 UInt32 qsize, const void *q, UInt32 *out)
{
	(void)qsize, (void)q;
	if (!has_property(d, obj, pid, a)) return kAudioHardwareUnknownPropertyError;
	UInt32 n = value_size(obj, a);
	if (!n) {
		AudioObjectID list[3];
		n = object_list(obj, a, list) * sizeof(AudioObjectID);
	}
	*out = n;
	return 0;
}

static OSStatus get_data(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a,
			 UInt32 qsize, const void *q, UInt32 size, UInt32 *out_size, void *out)
{
	if (!has_property(d, obj, pid, a)) return kAudioHardwareUnknownPropertyError;
	UInt32 need = value_size(obj, a);
	if (!need) {	/* object lists: as many as fit */
		AudioObjectID list[3];
		UInt32 n = object_list(obj, a, list);
		if (n > size / sizeof(AudioObjectID)) n = size / sizeof(AudioObjectID);
		memcpy(out, list, n * sizeof(AudioObjectID));
		*out_size = n * sizeof(AudioObjectID);
		return 0;
	}
	if (size < need) return kAudioHardwareBadPropertySizeError;
	*out_size = need;
#define U32(v)	(*(UInt32 *)out = (v))
#define F64(v)	(*(Float64 *)out = (v))
#define STR(v)	(*(CFStringRef *)out = CFSTR(v))
	switch (a->mSelector) {
	case kAudioObjectPropertyBaseClass:
		U32(obj == OBJ_VOLUME ? kAudioLevelControlClassID : obj == OBJ_MUTE ? kAudioBooleanControlClassID : kAudioObjectClassID);
		return 0;
	case kAudioObjectPropertyClass:
		U32(obj == OBJ_PLUGIN ? kAudioPlugInClassID : obj == OBJ_DEVICE ? kAudioDeviceClassID : obj == OBJ_STREAM ?
		    kAudioStreamClassID : obj == OBJ_VOLUME ? kAudioVolumeControlClassID : kAudioMuteControlClassID);
		return 0;
	case kAudioObjectPropertyOwner:
		U32(obj == OBJ_PLUGIN ? kAudioObjectUnknown : obj == OBJ_DEVICE ? OBJ_PLUGIN : OBJ_DEVICE);
		return 0;
	case kAudioObjectPropertyName: STR("xnulinux Speakers"); return 0;
	case kAudioObjectPropertyManufacturer: STR("xnulinux"); return 0;
	case kAudioPlugInPropertyResourceBundle: STR(""); return 0;
	case kAudioDevicePropertyDeviceUID: STR(DEVICE_UID); return 0;
	case kAudioDevicePropertyModelUID: STR(MODEL_UID); return 0;
	case kAudioPlugInPropertyTranslateUIDToDevice: {
		CFStringRef uid = qsize == sizeof(CFStringRef) && q ? *(const CFStringRef *)q : NULL;
		U32(uid && CFStringCompare(uid, CFSTR(DEVICE_UID), 0) == kCFCompareEqualTo ? OBJ_DEVICE : kAudioObjectUnknown);
		return 0;
	}
	case kAudioDevicePropertyTransportType: U32(kAudioDeviceTransportTypeVirtual); return 0;
	case kAudioDevicePropertyClockDomain: U32(0); return 0;
	case kAudioDevicePropertyDeviceIsAlive: U32(1); return 0;
	case kAudioDevicePropertyDeviceIsRunning:
		pthread_mutex_lock(&lock);
		U32(io_clients > 0);
		pthread_mutex_unlock(&lock);
		return 0;
	case kAudioDevicePropertyDeviceCanBeDefaultDevice: case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
		U32(output_scope(a->mScope));
		return 0;
	case kAudioDevicePropertyLatency:	/* the same selector as kAudioStreamPropertyLatency: the stream adds none */
		U32(obj == OBJ_DEVICE && output_scope(a->mScope) ? LATENCY_FRAMES : 0);
		return 0;
	case kAudioDevicePropertySafetyOffset: U32(0); return 0;
	case kAudioDevicePropertyIsHidden: U32(0); return 0;
	case kAudioDevicePropertyZeroTimeStampPeriod: U32(PERIOD); return 0;
	case kAudioDevicePropertyNominalSampleRate: F64(RATE); return 0;
	case kAudioDevicePropertyAvailableNominalSampleRates:
		*(AudioValueRange *)out = (AudioValueRange){ RATE, RATE };
		return 0;
	case kAudioDevicePropertyPreferredChannelsForStereo:
		((UInt32 *)out)[0] = 1, ((UInt32 *)out)[1] = 2;
		return 0;
	case kAudioStreamPropertyIsActive: U32(1); return 0;
	case kAudioStreamPropertyDirection: U32(0); return 0;	/* output */
	case kAudioStreamPropertyTerminalType: U32(kAudioStreamTerminalTypeSpeaker); return 0;
	case kAudioStreamPropertyStartingChannel: U32(1); return 0;
	case kAudioStreamPropertyVirtualFormat: case kAudioStreamPropertyPhysicalFormat:
		*(AudioStreamBasicDescription *)out = format;
		return 0;
	case kAudioStreamPropertyAvailableVirtualFormats: case kAudioStreamPropertyAvailablePhysicalFormats:
		*(AudioStreamRangedDescription *)out = (AudioStreamRangedDescription){ format, { RATE, RATE } };
		return 0;
	case kAudioControlPropertyScope: U32(kAudioObjectPropertyScopeOutput); return 0;
	case kAudioControlPropertyElement: U32(kAudioObjectPropertyElementMain); return 0;
	case kAudioLevelControlPropertyScalarValue:
		pthread_mutex_lock(&lock);
		*(Float32 *)out = (Float32)volume;
		pthread_mutex_unlock(&lock);
		return 0;
	case kAudioLevelControlPropertyDecibelValue:
		pthread_mutex_lock(&lock);
		*(Float32 *)out = (Float32)db_of(volume);
		pthread_mutex_unlock(&lock);
		return 0;
	case kAudioLevelControlPropertyDecibelRange:
		*(AudioValueRange *)out = (AudioValueRange){ MIN_DB, 0 };
		return 0;
	case kAudioLevelControlPropertyConvertScalarToDecibels: {
		Float32 v = *(Float32 *)out;
		*(Float32 *)out = (Float32)db_of(fmin(1, fmax(0, v)));
		return 0;
	}
	case kAudioLevelControlPropertyConvertDecibelsToScalar: {
		Float32 v = *(Float32 *)out;
		*(Float32 *)out = (Float32)scalar_of(fmin(0, fmax(MIN_DB, v)));
		return 0;
	}
	case kAudioBooleanControlPropertyValue:
		pthread_mutex_lock(&lock);
		U32(muted);
		pthread_mutex_unlock(&lock);
		return 0;
	}
	return kAudioHardwareUnknownPropertyError;
#undef U32
#undef F64
#undef STR
}

static OSStatus set_data(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a,
			 UInt32 qsize, const void *q, UInt32 size, const void *data)
{
	(void)qsize, (void)q;
	Boolean settable;
	OSStatus e = is_settable(d, obj, pid, a, &settable);
	if (e) return e;
	if (!settable) return kAudioHardwareIllegalOperationError;
	AudioObjectPropertyAddress changed[2];
	UInt32 nchanged = 0;
	switch (a->mSelector) {
	case kAudioDevicePropertyNominalSampleRate:	/* the one rate there is */
		if (size < sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
		return *(const Float64 *)data == RATE ? 0 : kAudioHardwareIllegalOperationError;
	case kAudioStreamPropertyVirtualFormat: case kAudioStreamPropertyPhysicalFormat: {
		if (size < sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
		const AudioStreamBasicDescription *f = data;
		return f->mSampleRate == RATE && f->mFormatID == format.mFormatID && f->mFormatFlags == format.mFormatFlags &&
			f->mChannelsPerFrame == CHANNELS && f->mBitsPerChannel == 32 ? 0 : kAudioDeviceUnsupportedFormatError;
	}
	case kAudioLevelControlPropertyScalarValue: case kAudioLevelControlPropertyDecibelValue: {
		if (size < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
		Float32 v = *(const Float32 *)data;
		Float64 s = a->mSelector == kAudioLevelControlPropertyScalarValue ? fmin(1, fmax(0, v)) :
			scalar_of(fmin(0, fmax(MIN_DB, v)));
		pthread_mutex_lock(&lock);
		if (s != volume) {
			volume = s;
			set_gain();
			changed[nchanged++] = (AudioObjectPropertyAddress){ kAudioLevelControlPropertyScalarValue, a->mScope, a->mElement };
			changed[nchanged++] = (AudioObjectPropertyAddress){ kAudioLevelControlPropertyDecibelValue, a->mScope, a->mElement };
		}
		pthread_mutex_unlock(&lock);
		break;
	}
	case kAudioBooleanControlPropertyValue: {
		if (size < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
		bool m = *(const UInt32 *)data != 0;
		pthread_mutex_lock(&lock);
		if (m != muted) {
			muted = m;
			set_gain();
			changed[nchanged++] = (AudioObjectPropertyAddress){ kAudioBooleanControlPropertyValue, a->mScope, a->mElement };
		}
		pthread_mutex_unlock(&lock);
		break;
	}
	}
	if (nchanged) host->PropertiesChanged(host, obj, nchanged, changed);
	return 0;
}

/* ---- IO ---- */

static OSStatus start_io(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client)
{
	(void)d, (void)client;
	if (dev != OBJ_DEVICE) return kAudioHardwareBadObjectError;
	pthread_mutex_lock(&lock);
	if (io_clients++ == 0) {
		if (sender_running) {	/* the last stop's tail: let it go out first */
			pthread_join(sender, NULL);
			sender_running = false;
		}
		anchor = mach_absolute_time();
		timestamp_seed++;
		atomic_store(&slot_head, 0), atomic_store(&slot_tail, 0), atomic_store(&sender_stop, false);
		if (pthread_create(&sender, NULL, send_loop, NULL) == 0) sender_running = true;
	}
	pthread_mutex_unlock(&lock);
	return 0;
}

static OSStatus stop_io(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client)
{
	(void)d, (void)client;
	if (dev != OBJ_DEVICE) return kAudioHardwareBadObjectError;
	pthread_mutex_lock(&lock);
	if (io_clients && --io_clients == 0) atomic_store(&sender_stop, true);	/* it exits once the queue is sent */
	pthread_mutex_unlock(&lock);
	return 0;
}

static OSStatus get_zero_timestamp(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client, Float64 *sample,
				   UInt64 *host_time, UInt64 *seed)
{
	(void)d, (void)client;
	if (dev != OBJ_DEVICE) return kAudioHardwareBadObjectError;
	uint64_t now = mach_absolute_time();
	Float64 ticks_per_period = ticks_per_frame * PERIOD;
	UInt64 periods = (UInt64)((Float64)(now - anchor) / ticks_per_period);
	*sample = (Float64)(periods * PERIOD);
	*host_time = anchor + (UInt64)((Float64)periods * ticks_per_period);
	*seed = timestamp_seed;
	return 0;
}

static OSStatus will_do_io(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client, UInt32 op, Boolean *will,
			   Boolean *in_place)
{
	(void)d, (void)dev, (void)client;
	*will = op == kAudioServerPlugInIOOperationWriteMix;
	*in_place = true;
	return 0;
}

static OSStatus do_io(AudioServerPlugInDriverRef d, AudioObjectID dev, AudioObjectID stream, UInt32 client, UInt32 op,
		      UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle, void *main_buf, void *secondary)
{
	(void)d, (void)client, (void)secondary;
	if (dev != OBJ_DEVICE || stream != OBJ_STREAM) return kAudioHardwareBadObjectError;
	if (op == kAudioServerPlugInIOOperationWriteMix && cycle->mOutputTime.mSampleTime >= 0)
		queue_mix(main_buf, frames, (uint64_t)llround(cycle->mOutputTime.mSampleTime));
	return 0;
}

static OSStatus begin_io(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client, UInt32 op, UInt32 frames,
			 const AudioServerPlugInIOCycleInfo *cycle)
{
	(void)d, (void)dev, (void)client, (void)op, (void)frames, (void)cycle;
	return 0;
}

static OSStatus end_io(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client, UInt32 op, UInt32 frames,
		       const AudioServerPlugInIOCycleInfo *cycle)
{
	(void)d, (void)dev, (void)client, (void)op, (void)frames, (void)cycle;
	return 0;
}

/* ---- the driver interface ---- */

static ULONG refs = 1;
static AudioServerPlugInDriverInterface iface;
static AudioServerPlugInDriverInterface *iface_ptr = &iface;

static HRESULT query_interface(void *d, REFIID iid, LPVOID *out)
{
	CFUUIDRef asked = CFUUIDCreateFromUUIDBytes(NULL, iid);
	bool ours = CFEqual(asked, IUnknownUUID) || CFEqual(asked, kAudioServerPlugInDriverInterfaceUUID);
	CFRelease(asked);
	if (!ours) return E_NOINTERFACE;
	__atomic_add_fetch(&refs, 1, __ATOMIC_RELAXED);
	*out = d;
	return S_OK;
}

static ULONG add_ref(void *d) { (void)d; return __atomic_add_fetch(&refs, 1, __ATOMIC_RELAXED); }
static ULONG release(void *d) { (void)d; return refs > 1 ? __atomic_sub_fetch(&refs, 1, __ATOMIC_RELAXED) : refs; }

static OSStatus initialize(AudioServerPlugInDriverRef d, AudioServerPlugInHostRef h)
{
	(void)d;
	host = h;
	mach_timebase_info_data_t tb;
	mach_timebase_info(&tb);
	ticks_per_frame = 1e9 / RATE * tb.denom / tb.numer;
	set_gain();
	return 0;
}

static OSStatus create_device(AudioServerPlugInDriverRef d, CFDictionaryRef desc, const AudioServerPlugInClientInfo *c,
			      AudioObjectID *out)
{
	(void)d, (void)desc, (void)c, (void)out;
	return kAudioHardwareUnsupportedOperationError;
}

static OSStatus destroy_device(AudioServerPlugInDriverRef d, AudioObjectID dev)
{
	(void)d, (void)dev;
	return kAudioHardwareUnsupportedOperationError;
}

static OSStatus client_noop(AudioServerPlugInDriverRef d, AudioObjectID dev, const AudioServerPlugInClientInfo *c)
{
	(void)d, (void)dev, (void)c;
	return 0;
}

static OSStatus config_noop(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt64 action, void *info)
{
	(void)d, (void)dev, (void)action, (void)info;
	return 0;
}

static AudioServerPlugInDriverInterface iface = {
	NULL, query_interface, add_ref, release, initialize, create_device, destroy_device, client_noop, client_noop,
	config_noop, config_noop, has_property, is_settable, get_size, get_data, set_data, start_io, stop_io,
	get_zero_timestamp, will_do_io, begin_io, do_io, end_io,
};

/* the factory in Info.plist (CFPlugInFactories) */
void *XnuAudio_Create(CFAllocatorRef allocator, CFUUIDRef type);
void *XnuAudio_Create(CFAllocatorRef allocator, CFUUIDRef type)
{
	(void)allocator;
	return CFEqual(type, kAudioServerPlugInTypeUUID) ? &iface_ptr : NULL;
}
