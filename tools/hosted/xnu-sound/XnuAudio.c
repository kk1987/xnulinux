// SPDX-License-Identifier: GPL-2.0-only
// XnuAudio: the hosted macOS's speakers and microphone, an AudioServerPlugIn (coreaudiod's user-space driver
// interface) whose frames go through the memory kexts/XnuShm shares with the Linux host (xnu-sound.h).
//
// Two devices, both stereo 48 kHz float, each with a volume and a mute control:
// 1. "xnulinux Speakers": what coreaudiod mixes goes as s16 frames into the playback ring, where the host's
//    xnu-sound-sink (or the plain xnu-sound-play) takes it.
// 2. "xnulinux Microphone": while something records, mic_on asks the host for its microphone, which the sink writes
//    into the recording ring; ReadInput takes it from there, 20 ms behind the host.
//
// The control thread (10 times a second) keeps the rest in step with the sink:
// - volume and mute both ways with the host's default output and input (guest_out/guest_in, host_out/host_in). While
//   the sink reports a level, the device passes its frames at unity gain (0 when muted), so the host applies the
//   volume once; without one, the device attenuates itself with the same cubic curve.
// - kAudioDevicePropertyLatency from what the sink measures (out_latency, in_latency), so players keep picture and
//   sound together on the host's speakers, headphones or Bluetooth.
// The devices' clock is the host's counter (mach_absolute_time); the sink matches its sound card to it.
#include <CoreAudio/AudioServerPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <os/log.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "xnu-sound.h"

#define RATE			XNU_SOUND_RATE
#define CHANNELS		2
#define PERIOD			16384		/* the zero time stamp period, in frames */
#define LATENCY_FRAMES		2400		/* output latency until the sink says (50 ms) */
#define MIC_LATENCY_FRAMES	1440		/* input latency until the sink says (30 ms) */
#define LAT_HYSTERESIS_FRAMES	240		/* a change of less than 5 ms is not announced */
#define MIC_TARGET_FRAMES	960		/* recording: this far behind the host's last frame, */
#define MIC_MARGIN_FRAMES	480		/* or a read's worth and this, if more */
#define MIC_TOO_MUCH_FRAMES	1440		/* further behind than that and this: back to it */
#define MIC_LOCAL_FRAMES	XNU_SOUND_MIC_COPY_FRAMES	/* the copy of the recording ring the IO thread reads */
#define MIC_COPY_US		2000		/* how often the copy is brought up to date */
#define MIN_DB			-96.0
#define TICK_S			0.1		/* the control thread's period */
#define HOST_GONE_S		1.0		/* the sink's beat stopped this long ago: it is gone */
#define ECHO_GUARD_S		0.5		/* the host's level for a field this side just set may predate it */
#define STARTUP_GUARD_S		1.5		/* coreaudiod sets the levels it saved, which the host's replace */

enum {
	OBJ_PLUGIN = kAudioObjectPlugInObject,
	OBJ_DEVICE,
	OBJ_STREAM,
	OBJ_VOLUME,
	OBJ_MUTE,
	OBJ_MIC_DEVICE,
	OBJ_MIC_STREAM,
	OBJ_MIC_VOLUME,
	OBJ_MIC_MUTE,
};

static AudioServerPlugInHostRef host;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;	/* state below that is not atomic */
static Float64 ticks_per_frame;
static struct xnu_sound *shared;	/* XnuShm's memory, once mapped (set once, by the control thread) */
static _Atomic bool attached;

/* the speakers */
static UInt32 io_clients;
static Float64 volume = 1.0;
static bool muted;
static _Atomic float gain = 1.0f;
static uint64_t anchor;
static UInt64 timestamp_seed = 1;
static _Atomic uint32_t out_latency_frames = LATENCY_FRAMES;

/* the microphone */
static UInt32 mic_io_clients;
static Float64 mic_volume = 1.0;
static bool mic_muted;
static _Atomic float mic_gain = 1.0f;
static uint64_t mic_anchor;
static UInt64 mic_timestamp_seed = 1;
static _Atomic uint32_t in_latency_frames = MIC_LATENCY_FRAMES;
static uint64_t mic_pos, mic_runs_seen;	/* the IO thread's: where it reads the recording ring */
/*
 * The recording ring holds XNU_SOUND_MIC_FRAMES (64 ms), less than a client's IO cycle can be (4096 frames, 85 ms, read
 * at once): while something records, a thread copies it every 2 ms into mic_local, which the IO thread reads instead.
 */
static int16_t mic_local[MIC_LOCAL_FRAMES * CHANNELS];
static _Atomic uint64_t mic_local_head;	/* the frames copied, in the ring's numbering */
static _Atomic uint64_t mic_local_runs;	/* the ring's mic_runs they are of */
static _Atomic bool mic_copying;
static pthread_t mic_copier;
static bool mic_copier_running;		/* under lock */
static bool mic_buffering = true;
static _Atomic bool mic_reset;			/* StartIO: the IO thread starts over */

/* volume sync */
static _Atomic bool host_out_synced, host_in_synced;	/* the host applies the speakers' / microphone's level itself */
static uint32_t level_count;				/* this side's changes, both directions (under lock) */
static _Atomic uint64_t guest_wrote[4];			/* when this side last set out vol, out mute, in vol, in mute */
static uint64_t init_time;

enum { F_OUT_VOL, F_OUT_MUTE, F_IN_VOL, F_IN_MUTE };

static uint64_t ticks_of(double seconds) { return (uint64_t)(seconds * RATE * ticks_per_frame); }

static bool in_startup_guard(void)
{
	uint64_t now = mach_absolute_time();
	return init_time && now >= init_time && now - init_time < ticks_of(STARTUP_GUARD_S);
}

/* Cubic taper, as PipeWire's tools and KDE show volume (linear = scalar^3, dB = 60 * log10(scalar)) */
static Float64 db_of(Float64 scalar) { return scalar <= 0 ? MIN_DB : fmax(MIN_DB, 60.0 * log10(scalar)); }
static Float64 scalar_of(Float64 db) { return db <= MIN_DB ? 0 : cbrt(pow(10.0, db / 20.0)); }

/* Unity while the host applies the level (0 when muted), else attenuated here. Called with `lock` held. */
static void set_gain(void)
{
	bool synced = atomic_load_explicit(&host_out_synced, memory_order_relaxed);
	atomic_store(&gain, muted ? 0.0f : (synced ? 1.0f : (float)(volume * volume * volume)));
}

static void set_mic_gain(void)
{
	bool synced = atomic_load_explicit(&host_in_synced, memory_order_relaxed);
	atomic_store(&mic_gain, mic_muted ? 0.0f : (synced ? 1.0f : (float)(mic_volume * mic_volume * mic_volume)));
}

/* A level set in the hosted system, for the host: the field that changed is marked as just written here. */
static void publish_level(bool input, int field)
{
	if (!atomic_load(&attached) || in_startup_guard()) return;
	atomic_store_explicit(&guest_wrote[field], mach_absolute_time(), memory_order_relaxed);
	pthread_mutex_lock(&lock);
	uint64_t l = input ? xnu_sound_level(++level_count, mic_volume, mic_muted) :
			     xnu_sound_level(++level_count, volume, muted);
	atomic_store_explicit(input ? &shared->guest_in : &shared->guest_out, l, memory_order_release);
	pthread_mutex_unlock(&lock);
}

static bool recently_written(int field, uint64_t now)
{
	uint64_t last = atomic_load_explicit(&guest_wrote[field], memory_order_relaxed);
	return last && now >= last && now - last < ticks_of(ECHO_GUARD_S);
}

static void announce(AudioObjectID obj, bool level)
{
	if (!host) return;
	AudioObjectPropertyAddress pa[2] = {
		{ level ? kAudioLevelControlPropertyScalarValue : kAudioBooleanControlPropertyValue,
		  kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
		{ kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
	};
	host->PropertiesChanged(host, obj, level ? 2 : 1, pa);
}

/*
 * The host's level of one direction: taken when it is new (or `force`), except for a field this side set a moment
 * ago, whose new value the host may not have applied yet. A level the host no longer reports (no sink, or no default
 * device) ends the sync: the device attenuates itself again.
 */
static void take_host_level(bool input, uint64_t l, bool alive, bool force, uint64_t *seen)
{
	_Atomic bool *synced = input ? &host_in_synced : &host_out_synced;
	bool valid = alive && (l & XNU_SOUND_LEVEL_VALID);
	bool was = atomic_load_explicit(synced, memory_order_relaxed);
	bool fresh = valid && (force || xnu_sound_level_count(l) != xnu_sound_level_count(*seen));
	if (valid) *seen = l;
	if (valid == was && !fresh) return;

	uint64_t now = mach_absolute_time();
	bool ch_vol = false, ch_mute = false;
	pthread_mutex_lock(&lock);
	atomic_store_explicit(synced, valid, memory_order_relaxed);
	Float64 *vol = input ? &mic_volume : &volume;
	bool *mute = input ? &mic_muted : &muted;
	if (fresh && !recently_written(input ? F_IN_VOL : F_OUT_VOL, now)) {
		Float64 v = xnu_sound_level_volume(l);
		if (fabs(v - *vol) > 0.002) *vol = v, ch_vol = true;
	}
	if (fresh && !recently_written(input ? F_IN_MUTE : F_OUT_MUTE, now)) {
		bool m = xnu_sound_level_mute(l);
		if (m != *mute) *mute = m, ch_mute = true;
	}
	if (input) set_mic_gain(); else set_gain();
	pthread_mutex_unlock(&lock);
	if (ch_vol) announce(input ? OBJ_MIC_VOLUME : OBJ_VOLUME, true);
	if (ch_mute) announce(input ? OBJ_MIC_MUTE : OBJ_MUTE, false);
	if (valid != was)
		os_log_info(OS_LOG_DEFAULT, "XnuAudio: the host %s the %s level", valid ? "applies" : "no longer applies",
			    input ? "microphone's" : "speakers'");
}

static void take_latency(bool input, uint32_t host_frames)
{
	if (!host_frames) return;
	uint32_t want = host_frames + (input ? MIC_TARGET_FRAMES : 0);	/* the microphone: and this side's lag */
	if (want < 480) want = 480;
	if (want > 24000) want = 24000;
	_Atomic uint32_t *cur = input ? &in_latency_frames : &out_latency_frames;
	if (abs((int)want - (int)atomic_load_explicit(cur, memory_order_relaxed)) < LAT_HYSTERESIS_FRAMES) return;
	atomic_store_explicit(cur, want, memory_order_relaxed);
	if (!host) return;
	AudioObjectPropertyAddress pa = {
		kAudioDevicePropertyLatency, input ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput,
		kAudioObjectPropertyElementMain,
	};
	host->PropertiesChanged(host, input ? OBJ_MIC_DEVICE : OBJ_DEVICE, 1, &pa);
}

/* XnuShm's memory, which the host's processes map too; the connection stays open, the mapping lives with it */
static bool attach(void)
{
	io_service_t sv = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("XnuShm"));
	io_connect_t c = IO_OBJECT_NULL;
	mach_vm_address_t at = 0;
	mach_vm_size_t size = 0;
	kern_return_t r = sv ? IOServiceOpen(sv, mach_task_self(), 0, &c) : kIOReturnNotFound;
	if (sv) IOObjectRelease(sv);
	if (!r) r = IOConnectMapMemory64(c, 0, mach_task_self(), &at, &size, kIOMapAnywhere);
	if (!r && size < sizeof(struct xnu_sound)) r = kIOReturnNoSpace;
	if (r) {
		if (c) IOServiceClose(c);
		static bool said;
		if (!said) os_log_error(OS_LOG_DEFAULT, "XnuAudio: no shared memory (%#x): the devices are silent", r);
		said = true;
		return false;
	}
	shared = (struct xnu_sound *)at;
	/* what an earlier instance of this plug-in counted, so the host sees the next change as one */
	uint32_t a = xnu_sound_level_count(atomic_load(&shared->guest_out)), b = xnu_sound_level_count(atomic_load(&shared->guest_in));
	pthread_mutex_lock(&lock);
	level_count = a > b ? a : b;
	pthread_mutex_unlock(&lock);
	atomic_store(&shared->version, XNU_SOUND_VERSION);
	atomic_store(&shared->magic, XNU_SOUND_MAGIC);
	atomic_store(&attached, true);
	os_log_info(OS_LOG_DEFAULT, "XnuAudio: shared memory at %#llx, %llu bytes", at, size);
	return true;
}

static void *ctrl_loop(void *arg)
{
	(void)arg;
	uint64_t next_attach = 0, beat_at = 0, seen_out = 0, seen_in = 0;
	uint32_t beat = 0;
	bool after_startup = false;
	for (;; mach_wait_until(mach_absolute_time() + ticks_of(TICK_S))) {
		uint64_t now = mach_absolute_time();
		if (!atomic_load(&attached)) {
			if (now < next_attach || !attach()) { if (now >= next_attach) next_attach = now + ticks_of(5); continue; }
		}
		uint32_t b = atomic_load_explicit(&shared->beat, memory_order_acquire);
		if (b != beat || !beat_at) beat = b, beat_at = now;
		bool alive = b && now - beat_at < ticks_of(HOST_GONE_S);
		bool force = false;
		if (!after_startup && !in_startup_guard()) after_startup = force = true;	/* the host's over what was saved */
		if (after_startup) {
			take_host_level(false, atomic_load_explicit(&shared->host_out, memory_order_acquire), alive, force, &seen_out);
			take_host_level(true, atomic_load_explicit(&shared->host_in, memory_order_acquire), alive, force, &seen_in);
		}
		if (alive) {
			take_latency(false, atomic_load_explicit(&shared->out_latency, memory_order_relaxed));
			take_latency(true, atomic_load_explicit(&shared->in_latency, memory_order_relaxed));
		}
		pthread_mutex_lock(&lock);
		bool recording = mic_io_clients > 0;
		pthread_mutex_unlock(&lock);
		atomic_store_explicit(&shared->mic_on, recording, memory_order_release);
		if (recording) atomic_fetch_add_explicit(&shared->mic_beat, 1, memory_order_release);
	}
	return NULL;
}

/* the speakers' IO thread: one cycle's mix into the playback ring, and how far ahead of its time it is */
static void play(const float *mix, uint32_t frames, const AudioServerPlugInIOCycleInfo *cycle)
{
	if (!atomic_load_explicit(&attached, memory_order_acquire)) return;
	double lead = 0;
	if ((cycle->mOutputTime.mFlags & kAudioTimeStampSampleTimeValid) &&
	    (cycle->mCurrentTime.mFlags & kAudioTimeStampSampleTimeValid))
		lead = cycle->mOutputTime.mSampleTime + frames - cycle->mCurrentTime.mSampleTime;
	atomic_store_explicit(&shared->lead, lead < 0 ? 0 : lead > 2 * XNU_SOUND_FRAMES ? 2 * XNU_SOUND_FRAMES : (uint32_t)lead,
			      memory_order_relaxed);	/* published with `written` below */
	float g = atomic_load_explicit(&gain, memory_order_relaxed) * 32767.0f;
	uint64_t w = atomic_load_explicit(&shared->written, memory_order_relaxed);
	for (uint32_t i = 0; i < frames; i++) {
		int16_t *to = &shared->ring[((w + i) % XNU_SOUND_FRAMES) * 2];
		for (int ch = 0; ch < CHANNELS; ch++) {
			float v = mix[i * CHANNELS + ch] * g;
			to[ch] = (int16_t)(v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : lrintf(v));
		}
	}
	atomic_store_explicit(&shared->written, w + frames, memory_order_release);
}

/* the copy of the recording ring (mic_local), at real-time priority: the host overwrites what it misses after 64 ms */
static void *copy_loop(void *arg)
{
	(void)arg;
	thread_time_constraint_policy_data_t p = {
		.period = (uint32_t)ticks_of(MIC_COPY_US / 1e6), .computation = (uint32_t)ticks_of(100e-6),
		.constraint = (uint32_t)ticks_of(MIC_COPY_US / 2e6), .preemptible = 1,
	};
	thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&p,
			  THREAD_TIME_CONSTRAINT_POLICY_COUNT);
	uint64_t pos = 0, runs = UINT64_MAX;
	while (atomic_load_explicit(&mic_copying, memory_order_relaxed)) {
		if (atomic_load_explicit(&attached, memory_order_acquire)) {
			uint64_t r = atomic_load_explicit(&shared->mic_runs, memory_order_acquire);
			uint64_t head = atomic_load_explicit(&shared->mic_written, memory_order_acquire);
			if (r != runs || head < pos || head - pos > XNU_SOUND_MIC_FRAMES) {	/* a new run, or overwritten */
				pos = head, runs = r;
				atomic_store_explicit(&mic_local_runs, r, memory_order_release);
			}
			for (; pos < head; pos++)
				memcpy(&mic_local[(pos % MIC_LOCAL_FRAMES) * 2], &shared->mic_ring[(pos % XNU_SOUND_MIC_FRAMES) * 2],
				       CHANNELS * sizeof(int16_t));
			atomic_store_explicit(&mic_local_head, pos, memory_order_release);
		}
		usleep(MIC_COPY_US);
	}
	return NULL;
}

/*
 * The microphone's IO thread: frames from the copy of the recording ring, MIC_TARGET_FRAMES behind the host's last
 * one, or the read's frames and MIC_MARGIN_FRAMES if more (a cycle of 4096 frames reads them all at once). Waiting for
 * that much at the start and after running dry, and skipping back to it when MIC_TOO_MUCH_FRAMES further behind (the
 * sink keeps the distance steady, so only a stall gets there).
 */
static void record(float *dst, uint32_t frames)
{
	uint32_t n = 0;
	if (atomic_load_explicit(&attached, memory_order_acquire) && frames <= MIC_LOCAL_FRAMES / 2) {
		uint64_t head = atomic_load_explicit(&mic_local_head, memory_order_acquire);
		uint64_t runs = atomic_load_explicit(&mic_local_runs, memory_order_relaxed);
		if (atomic_exchange_explicit(&mic_reset, false, memory_order_relaxed) || runs != mic_runs_seen || head < mic_pos)
			mic_pos = head, mic_runs_seen = runs, mic_buffering = true;
		uint64_t have = head - mic_pos;
		uint64_t target = frames + MIC_MARGIN_FRAMES > MIC_TARGET_FRAMES ? frames + MIC_MARGIN_FRAMES : MIC_TARGET_FRAMES;
		if ((mic_buffering && have >= target) || have > target + MIC_TOO_MUCH_FRAMES) {
			mic_pos = head - target;
			have = target;
			mic_buffering = false;
		}
		n = mic_buffering ? 0 : (uint32_t)(frames < have ? frames : have);
		float g = atomic_load_explicit(&mic_gain, memory_order_relaxed) * (1.0f / 32768.0f);
		for (uint32_t i = 0; i < n; i++) {
			const int16_t *src = &mic_local[((mic_pos + i) % MIC_LOCAL_FRAMES) * 2];
			for (int ch = 0; ch < CHANNELS; ch++) dst[i * CHANNELS + ch] = (float)src[ch] * g;
		}
		mic_pos += n;
		atomic_store_explicit(&shared->mic_read, mic_pos, memory_order_release);
		if (n < frames) mic_buffering = true;
	}
	if (n < frames) memset(dst + n * CHANNELS, 0, (frames - n) * CHANNELS * sizeof(float));
}

/* ---- properties ---- */

static const AudioStreamBasicDescription format = {
	.mSampleRate = RATE, .mFormatID = kAudioFormatLinearPCM,
	.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked,
	.mBytesPerPacket = CHANNELS * sizeof(float), .mFramesPerPacket = 1, .mBytesPerFrame = CHANNELS * sizeof(float),
	.mChannelsPerFrame = CHANNELS, .mBitsPerChannel = 32,
};

#define DEVICE_UID	"XnuAudio:0"
#define MODEL_UID	"XnuAudio"
#define MIC_DEVICE_UID	"XnuAudio:1"
#define MIC_MODEL_UID	"XnuAudio"

static bool output_scope(AudioObjectPropertyScope s) { return s == kAudioObjectPropertyScopeGlobal || s == kAudioObjectPropertyScopeOutput; }
static bool input_scope(AudioObjectPropertyScope s) { return s == kAudioObjectPropertyScopeGlobal || s == kAudioObjectPropertyScopeInput; }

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
	case OBJ_MIC_DEVICE:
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
	case OBJ_MIC_STREAM:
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
	case OBJ_MIC_VOLUME:
		switch (a->mSelector) {
		case kAudioObjectPropertyBaseClass: case kAudioObjectPropertyClass: case kAudioObjectPropertyOwner:
		case kAudioControlPropertyScope: case kAudioControlPropertyElement: case kAudioLevelControlPropertyScalarValue:
		case kAudioLevelControlPropertyDecibelValue: case kAudioLevelControlPropertyDecibelRange:
		case kAudioLevelControlPropertyConvertScalarToDecibels: case kAudioLevelControlPropertyConvertDecibelsToScalar:
			return true;
		}
		return false;
	case OBJ_MUTE:
	case OBJ_MIC_MUTE:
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
static UInt32 object_list(AudioObjectID obj, const AudioObjectPropertyAddress *a, AudioObjectID out[4])
{
	switch (a->mSelector) {
	case kAudioObjectPropertyOwnedObjects:
		if (obj == OBJ_PLUGIN) return out[0] = OBJ_DEVICE, out[1] = OBJ_MIC_DEVICE, 2;
		if (obj == OBJ_DEVICE) {
			if (a->mScope == kAudioObjectPropertyScopeInput) return 0;
			return out[0] = OBJ_STREAM, out[1] = OBJ_VOLUME, out[2] = OBJ_MUTE, 3;
		}
		if (obj == OBJ_MIC_DEVICE) {
			if (a->mScope == kAudioObjectPropertyScopeOutput) return 0;
			return out[0] = OBJ_MIC_STREAM, out[1] = OBJ_MIC_VOLUME, out[2] = OBJ_MIC_MUTE, 3;
		}
		return 0;
	case kAudioPlugInPropertyDeviceList:
		return out[0] = OBJ_DEVICE, out[1] = OBJ_MIC_DEVICE, 2;
	case kAudioDevicePropertyRelatedDevices:
		return out[0] = obj, 1;
	case kAudioDevicePropertyStreams:
		if (obj == OBJ_DEVICE) return output_scope(a->mScope) ? (out[0] = OBJ_STREAM, 1) : 0;
		if (obj == OBJ_MIC_DEVICE) return input_scope(a->mScope) ? (out[0] = OBJ_MIC_STREAM, 1) : 0;
		return 0;
	case kAudioObjectPropertyControlList:
		if (obj == OBJ_DEVICE) return output_scope(a->mScope) ? (out[0] = OBJ_VOLUME, out[1] = OBJ_MUTE, 2) : 0;
		if (obj == OBJ_MIC_DEVICE) return input_scope(a->mScope) ? (out[0] = OBJ_MIC_VOLUME, out[1] = OBJ_MIC_MUTE, 2) : 0;
		return 0;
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
		AudioObjectID list[4];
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
		AudioObjectID list[4];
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
		U32((obj == OBJ_VOLUME || obj == OBJ_MIC_VOLUME) ? kAudioLevelControlClassID :
		    (obj == OBJ_MUTE || obj == OBJ_MIC_MUTE) ? kAudioBooleanControlClassID : kAudioObjectClassID);
		return 0;
	case kAudioObjectPropertyClass:
		U32(obj == OBJ_PLUGIN ? kAudioPlugInClassID :
		    (obj == OBJ_DEVICE || obj == OBJ_MIC_DEVICE) ? kAudioDeviceClassID :
		    (obj == OBJ_STREAM || obj == OBJ_MIC_STREAM) ? kAudioStreamClassID :
		    (obj == OBJ_VOLUME || obj == OBJ_MIC_VOLUME) ? kAudioVolumeControlClassID : kAudioMuteControlClassID);
		return 0;
	case kAudioObjectPropertyOwner:
		U32(obj == OBJ_PLUGIN ? kAudioObjectUnknown :
		    (obj == OBJ_DEVICE || obj == OBJ_MIC_DEVICE) ? OBJ_PLUGIN :
		    (obj == OBJ_MIC_STREAM || obj == OBJ_MIC_VOLUME || obj == OBJ_MIC_MUTE) ? OBJ_MIC_DEVICE : OBJ_DEVICE);
		return 0;
	case kAudioObjectPropertyName:
		*(CFStringRef *)out = (obj == OBJ_MIC_DEVICE) ? CFSTR("xnulinux Microphone") : CFSTR("xnulinux Speakers");
		return 0;
	case kAudioObjectPropertyManufacturer: STR("xnulinux"); return 0;
	case kAudioPlugInPropertyResourceBundle: STR(""); return 0;
	case kAudioDevicePropertyDeviceUID:
		*(CFStringRef *)out = (obj == OBJ_MIC_DEVICE) ? CFSTR(MIC_DEVICE_UID) : CFSTR(DEVICE_UID);
		return 0;
	case kAudioDevicePropertyModelUID:
		*(CFStringRef *)out = (obj == OBJ_MIC_DEVICE) ? CFSTR(MIC_MODEL_UID) : CFSTR(MODEL_UID);
		return 0;
	case kAudioPlugInPropertyTranslateUIDToDevice: {
		CFStringRef uid = qsize == sizeof(CFStringRef) && q ? *(const CFStringRef *)q : NULL;
		if (uid && CFStringCompare(uid, CFSTR(DEVICE_UID), 0) == kCFCompareEqualTo)
			U32(OBJ_DEVICE);
		else if (uid && CFStringCompare(uid, CFSTR(MIC_DEVICE_UID), 0) == kCFCompareEqualTo)
			U32(OBJ_MIC_DEVICE);
		else
			U32(kAudioObjectUnknown);
		return 0;
	}
	case kAudioDevicePropertyTransportType: U32(kAudioDeviceTransportTypeVirtual); return 0;
	case kAudioDevicePropertyClockDomain: U32(0); return 0;
	case kAudioDevicePropertyDeviceIsAlive: U32(1); return 0;
	case kAudioDevicePropertyDeviceIsRunning:
		pthread_mutex_lock(&lock);
		U32(obj == OBJ_MIC_DEVICE ? (mic_io_clients > 0) : (io_clients > 0));
		pthread_mutex_unlock(&lock);
		return 0;
	case kAudioDevicePropertyDeviceCanBeDefaultDevice:
		U32(obj == OBJ_MIC_DEVICE ? input_scope(a->mScope) : output_scope(a->mScope));
		return 0;
	case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
		U32(obj == OBJ_DEVICE && output_scope(a->mScope));
		return 0;
	case kAudioDevicePropertyLatency:	/* same selector as kAudioStreamPropertyLatency: the stream adds none */
		if (obj == OBJ_DEVICE && output_scope(a->mScope))
			U32(atomic_load_explicit(&out_latency_frames, memory_order_relaxed));
		else if (obj == OBJ_MIC_DEVICE && input_scope(a->mScope))
			U32(atomic_load_explicit(&in_latency_frames, memory_order_relaxed));
		else
			U32(0);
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
	case kAudioStreamPropertyDirection:
		U32(obj == OBJ_MIC_STREAM ? 1 : 0);	/* 0 = output, 1 = input */
		return 0;
	case kAudioStreamPropertyTerminalType:
		U32(obj == OBJ_MIC_STREAM ? kAudioStreamTerminalTypeMicrophone : kAudioStreamTerminalTypeSpeaker);
		return 0;
	case kAudioStreamPropertyStartingChannel: U32(1); return 0;
	case kAudioStreamPropertyVirtualFormat: case kAudioStreamPropertyPhysicalFormat:
		*(AudioStreamBasicDescription *)out = format;
		return 0;
	case kAudioStreamPropertyAvailableVirtualFormats: case kAudioStreamPropertyAvailablePhysicalFormats:
		*(AudioStreamRangedDescription *)out = (AudioStreamRangedDescription){ format, { RATE, RATE } };
		return 0;
	case kAudioControlPropertyScope:
		U32((obj == OBJ_MIC_VOLUME || obj == OBJ_MIC_MUTE) ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput);
		return 0;
	case kAudioControlPropertyElement: U32(kAudioObjectPropertyElementMain); return 0;
	case kAudioLevelControlPropertyScalarValue:
		pthread_mutex_lock(&lock);
		*(Float32 *)out = (Float32)(obj == OBJ_MIC_VOLUME ? mic_volume : volume);
		pthread_mutex_unlock(&lock);
		return 0;
	case kAudioLevelControlPropertyDecibelValue:
		pthread_mutex_lock(&lock);
		*(Float32 *)out = (Float32)db_of(obj == OBJ_MIC_VOLUME ? mic_volume : volume);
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
		U32(obj == OBJ_MIC_MUTE ? mic_muted : muted);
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
		bool publish = false;
		pthread_mutex_lock(&lock);
		Float64 *target = obj == OBJ_MIC_VOLUME ? &mic_volume : &volume;
		if (fabs(s - *target) > 1e-6) {
			*target = s;
			if (obj == OBJ_MIC_VOLUME) set_mic_gain(); else set_gain();
			changed[nchanged++] = (AudioObjectPropertyAddress){ kAudioLevelControlPropertyScalarValue, a->mScope, a->mElement };
			changed[nchanged++] = (AudioObjectPropertyAddress){ kAudioLevelControlPropertyDecibelValue, a->mScope, a->mElement };
			publish = true;
		}
		pthread_mutex_unlock(&lock);
		if (publish) publish_level(obj == OBJ_MIC_VOLUME, obj == OBJ_MIC_VOLUME ? F_IN_VOL : F_OUT_VOL);
		break;
	}
	case kAudioBooleanControlPropertyValue: {
		if (size < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
		bool m = *(const UInt32 *)data != 0;
		bool publish = false;
		pthread_mutex_lock(&lock);
		bool *target = obj == OBJ_MIC_MUTE ? &mic_muted : &muted;
		if (m != *target) {
			*target = m;
			if (obj == OBJ_MIC_MUTE) set_mic_gain(); else set_gain();
			changed[nchanged++] = (AudioObjectPropertyAddress){ kAudioBooleanControlPropertyValue, a->mScope, a->mElement };
			publish = true;
		}
		pthread_mutex_unlock(&lock);
		if (publish) publish_level(obj == OBJ_MIC_MUTE, obj == OBJ_MIC_MUTE ? F_IN_MUTE : F_OUT_MUTE);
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
	if (dev != OBJ_DEVICE && dev != OBJ_MIC_DEVICE) return kAudioHardwareBadObjectError;
	pthread_mutex_lock(&lock);
	if (dev == OBJ_DEVICE && io_clients++ == 0) {
		anchor = mach_absolute_time();
		timestamp_seed++;
		if (atomic_load(&attached)) atomic_fetch_add(&shared->runs, 1);	/* the host drops what it had not taken */
	}
	if (dev == OBJ_MIC_DEVICE && mic_io_clients++ == 0) {
		mic_anchor = mach_absolute_time();
		mic_timestamp_seed++;
		atomic_store(&mic_reset, true);
		atomic_store(&mic_copying, true);
		if (!mic_copier_running && pthread_create(&mic_copier, NULL, copy_loop, NULL) == 0) mic_copier_running = true;
		if (atomic_load(&attached)) {	/* ask at once, not at the control thread's next tick */
			atomic_store_explicit(&shared->mic_on, 1, memory_order_release);
			atomic_fetch_add_explicit(&shared->mic_beat, 1, memory_order_release);
		}
	}
	pthread_mutex_unlock(&lock);
	return 0;
}

static OSStatus stop_io(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client)
{
	(void)d, (void)client;
	if (dev != OBJ_DEVICE && dev != OBJ_MIC_DEVICE) return kAudioHardwareBadObjectError;
	pthread_mutex_lock(&lock);
	if (dev == OBJ_DEVICE && io_clients) io_clients--;
	if (dev == OBJ_MIC_DEVICE && mic_io_clients && --mic_io_clients == 0) {
		if (atomic_load(&attached))
			atomic_store_explicit(&shared->mic_on, 0, memory_order_release);	/* the host's microphone off at once */
		atomic_store(&mic_copying, false);
		if (mic_copier_running) pthread_join(mic_copier, NULL), mic_copier_running = false;
	}
	pthread_mutex_unlock(&lock);
	return 0;
}

static OSStatus get_zero_timestamp(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client, Float64 *sample,
				   UInt64 *host_time, UInt64 *seed)
{
	(void)d, (void)client;
	uint64_t a;
	UInt64 s;
	if (dev == OBJ_DEVICE) {
		a = anchor;
		s = timestamp_seed;
	} else if (dev == OBJ_MIC_DEVICE) {
		a = mic_anchor;
		s = mic_timestamp_seed;
	} else {
		return kAudioHardwareBadObjectError;
	}
	uint64_t now = mach_absolute_time();
	Float64 ticks_per_period = ticks_per_frame * PERIOD;
	UInt64 periods = (UInt64)((Float64)(now - a) / ticks_per_period);
	*sample = (Float64)(periods * PERIOD);
	*host_time = a + (UInt64)((Float64)periods * ticks_per_period);
	*seed = s;
	return 0;
}

static OSStatus will_do_io(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client, UInt32 op, Boolean *will,
			   Boolean *in_place)
{
	(void)d, (void)client;
	if (dev == OBJ_DEVICE)
		*will = op == kAudioServerPlugInIOOperationWriteMix;
	else if (dev == OBJ_MIC_DEVICE)
		*will = op == kAudioServerPlugInIOOperationReadInput;
	else
		return kAudioHardwareBadObjectError;
	*in_place = true;
	return 0;
}

static OSStatus do_io(AudioServerPlugInDriverRef d, AudioObjectID dev, AudioObjectID stream, UInt32 client, UInt32 op,
		      UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle, void *main_buf, void *secondary)
{
	(void)d, (void)client, (void)secondary;
	if (dev == OBJ_DEVICE && stream == OBJ_STREAM) {
		if (op == kAudioServerPlugInIOOperationWriteMix) play(main_buf, frames, cycle);
		return 0;
	}
	if (dev == OBJ_MIC_DEVICE && stream == OBJ_MIC_STREAM) {
		if (op == kAudioServerPlugInIOOperationReadInput) record(main_buf, frames);
		return 0;
	}
	return kAudioHardwareBadObjectError;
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
	init_time = mach_absolute_time();
	set_gain();
	set_mic_gain();
	attach();
	pthread_t t;
	if (pthread_create(&t, NULL, ctrl_loop, NULL) == 0) pthread_detach(t);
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
