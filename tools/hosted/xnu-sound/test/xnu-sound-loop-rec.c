// SPDX-License-Identifier: GPL-2.0-only
// XnuSoundLoop.app: in the hosted macOS, plays a test signal on one sound device and records another at the same time,
// and writes what came back, with the devices' time stamps, to a file for xnu-sound-loop (xnu-sound-loop.c) to analyze.
// It is an app because macOS lets an app record once allowed (it asks on the screen) and never a program started over
// ssh; it is apart from the analysis so that changing that does not make macOS ask again. loopback.py runs both.
//
//   XnuSoundLoop.app [-o output] [-i input] [-t seconds] [-b io-frames] [-a amplitude] [-f file]
#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <mach/mach_time.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "xnu-sound-loop.h"

#define MAXCB	(1 << 20)

static float amp = 0.1f;
static float *rec;			/* the recording, stereo */
static long rec_max;
static _Atomic long rec_n, play_n;
static struct stamp *out_st, *in_st;
static _Atomic long out_cbs, in_cbs;
static AudioUnit out_unit, in_unit;
static double ns_per_tick;
static float sine[RATE / TONE];

static OSStatus render(void *ref, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *ts, UInt32 bus, UInt32 frames,
		       AudioBufferList *io)
{
	long n = atomic_load_explicit(&play_n, memory_order_relaxed);
	long k = atomic_load_explicit(&out_cbs, memory_order_relaxed);
	if (k < MAXCB && (ts->mFlags & kAudioTimeStampHostTimeValid)) {
		out_st[k] = (struct stamp){ ts->mSampleTime, ts->mHostTime, n };
		atomic_store_explicit(&out_cbs, k + 1, memory_order_release);
	}
	float *p = io->mBuffers[0].mData;
	for (UInt32 i = 0; i < frames; i++) {
		long t = n + i;
		p[2 * i] = amp * sine[t % (RATE / TONE)];
		p[2 * i + 1] = amp * noise(t);
	}
	atomic_store_explicit(&play_n, n + frames, memory_order_relaxed);
	return 0;
}

static OSStatus capture(void *ref, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *ts, UInt32 bus, UInt32 frames,
			AudioBufferList *unused)
{
	long m = atomic_load_explicit(&rec_n, memory_order_relaxed);
	static float scratch[2 * 16384];
	float *dst = m + (long)frames <= rec_max ? rec + 2 * m : scratch;
	if (frames > 16384) return 0;
	AudioBufferList abl = { 1, { { 2, frames * 8, dst } } };
	OSStatus e = AudioUnitRender(in_unit, flags, ts, bus, frames, &abl);
	if (e || dst == scratch) return e;
	long k = atomic_load_explicit(&in_cbs, memory_order_relaxed);
	if (k < MAXCB && (ts->mFlags & kAudioTimeStampHostTimeValid)) {
		in_st[k] = (struct stamp){ ts->mSampleTime, ts->mHostTime, m };
		atomic_store_explicit(&in_cbs, k + 1, memory_order_release);
	}
	atomic_store_explicit(&rec_n, m + frames, memory_order_release);
	return 0;
}

static AudioObjectID device(const char *name, int input)
{
	AudioObjectPropertyAddress a = { kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal,
					 kAudioObjectPropertyElementMain };
	UInt32 sz = 0;
	AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &a, 0, NULL, &sz);
	AudioObjectID ids[128];
	if (sz > sizeof ids) sz = sizeof ids;
	AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &sz, ids);
	for (UInt32 i = 0; i < sz / sizeof *ids; i++) {
		CFStringRef n = NULL;
		UInt32 s = sizeof n;
		AudioObjectPropertyAddress na = { kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal,
						  kAudioObjectPropertyElementMain };
		if (AudioObjectGetPropertyData(ids[i], &na, 0, NULL, &s, &n) || !n) continue;
		char b[256] = "";
		CFStringGetCString(n, b, sizeof b, kCFStringEncodingUTF8);
		CFRelease(n);
		AudioObjectPropertyAddress sa = { kAudioDevicePropertyStreams,
						  input ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput,
						  kAudioObjectPropertyElementMain };
		UInt32 ss = 0;
		if (!strcmp(b, name) && !AudioObjectGetPropertyDataSize(ids[i], &sa, 0, NULL, &ss) && ss) return ids[i];
	}
	fprintf(stderr, "xnu-sound-loop: no %s device \"%s\"\n", input ? "input" : "output", name);
	exit(2);
}

static UInt32 prop(AudioObjectID d, AudioObjectPropertySelector sel, int input)
{
	AudioObjectPropertyAddress a = { sel, input ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput,
					 kAudioObjectPropertyElementMain };
	UInt32 v = 0, s = sizeof v;
	AudioObjectGetPropertyData(d, &a, 0, NULL, &s, &v);
	return v;
}

static UInt32 stream_latency(AudioObjectID d, int input)
{
	AudioObjectPropertyAddress a = { kAudioDevicePropertyStreams,
					 input ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput,
					 kAudioObjectPropertyElementMain };
	AudioStreamID st[8];
	UInt32 s = sizeof st;
	if (AudioObjectGetPropertyData(d, &a, 0, NULL, &s, st) || !s) return 0;
	AudioObjectPropertyAddress la = { kAudioStreamPropertyLatency, kAudioObjectPropertyScopeGlobal,
					  kAudioObjectPropertyElementMain };
	UInt32 v = 0, vs = sizeof v;
	AudioObjectGetPropertyData(st[0], &la, 0, NULL, &vs, &v);
	return v;
}

static void check(OSStatus e, const char *what)
{
	if (e) {
		fprintf(stderr, "xnu-sound-loop: %s: %d\n", what, (int)e);
		exit(2);
	}
}

static AudioUnit hal_unit(AudioObjectID dev, int input, UInt32 io_frames)
{
	AudioComponentDescription d = { kAudioUnitType_Output, kAudioUnitSubType_HALOutput, kAudioUnitManufacturer_Apple, 0, 0 };
	AudioComponent c = AudioComponentFindNext(NULL, &d);
	AudioUnit u;
	check(AudioComponentInstanceNew(c, &u), "AUHAL");
	if (input) {
		UInt32 on = 1, off = 0;
		check(AudioUnitSetProperty(u, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, 1, &on, sizeof on),
		      "enable input");
		check(AudioUnitSetProperty(u, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Output, 0, &off, sizeof off),
		      "disable output");
	}
	check(AudioUnitSetProperty(u, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0, &dev, sizeof dev),
	      "device");
	if (io_frames) {
		AudioObjectPropertyAddress a = { kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal,
						 kAudioObjectPropertyElementMain };
		check(AudioObjectSetPropertyData(dev, &a, 0, NULL, sizeof io_frames, &io_frames), "io frames");
	}
	AudioStreamBasicDescription f = { RATE, kAudioFormatLinearPCM, kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked,
					  8, 1, 8, 2, 32, 0 };
	check(AudioUnitSetProperty(u, kAudioUnitProperty_StreamFormat, input ? kAudioUnitScope_Output : kAudioUnitScope_Input,
				   input ? 1 : 0, &f, sizeof f), "format");
	AURenderCallbackStruct cb = { input ? capture : render, NULL };
	check(AudioUnitSetProperty(u, input ? kAudioOutputUnitProperty_SetInputCallback : kAudioUnitProperty_SetRenderCallback,
				   input ? kAudioUnitScope_Global : kAudioUnitScope_Input, 0, &cb, sizeof cb), "callback");
	check(AudioUnitInitialize(u), "initialize");
	return u;
}

int main(int argc, char **argv)
{
	const char *out_name = "xnulinux Speakers", *in_name = "xnulinux Microphone";
	double secs = 60;
	const char *path = "/tmp/xnu-sound-loop.dat";
	UInt32 io_frames = 0;
	int o;
	while ((o = getopt(argc, argv, "o:i:t:b:a:f:")) != -1) {
		switch (o) {
		case 'o': out_name = optarg; break;
		case 'i': in_name = optarg; break;
		case 't': secs = atof(optarg); break;
		case 'b': io_frames = (UInt32)atoi(optarg); break;
		case 'a': amp = (float)atof(optarg); break;
		case 'f': path = optarg; break;
		default:
			fprintf(stderr, "usage: %s [-o output] [-i input] [-t seconds] [-b io-frames] [-a amplitude] "
				"[-f file]\n", argv[0]);
			return 2;
		}
	}
	if (amp <= 0 || amp > 0.5f || secs < 5) {
		fprintf(stderr, "xnu-sound-loop: amplitude in (0, 0.5], at least 5 s\n");
		return 2;
	}
	mach_timebase_info_data_t tb;
	mach_timebase_info(&tb);
	ns_per_tick = (double)tb.numer / tb.denom;
	for (int i = 0; i < RATE / TONE; i++) sine[i] = (float)sin(2 * M_PI * i / (RATE / TONE));
	rec_max = (long)((secs + 3) * RATE);
	rec = calloc(2 * rec_max, sizeof *rec);
	out_st = calloc(MAXCB, sizeof *out_st);
	in_st = calloc(MAXCB, sizeof *in_st);

	AudioObjectID od = device(out_name, 0), id = device(in_name, 1);
	in_unit = hal_unit(id, 1, io_frames);
	out_unit = hal_unit(od, 0, io_frames);
	struct loop_file f = { .magic = { 'X', 'S', 'L', '1' } };
	snprintf(f.out_info, sizeof f.out_info, "output \"%s\": io %u frames, latency %u + safety %u + stream %u frames", out_name,
	       prop(od, kAudioDevicePropertyBufferFrameSize, 0), prop(od, kAudioDevicePropertyLatency, 0),
	       prop(od, kAudioDevicePropertySafetyOffset, 0), stream_latency(od, 0));
	snprintf(f.in_info, sizeof f.in_info, "input  \"%s\": io %u frames, latency %u + safety %u + stream %u frames", in_name,
	       prop(id, kAudioDevicePropertyBufferFrameSize, 1), prop(id, kAudioDevicePropertyLatency, 1),
	       prop(id, kAudioDevicePropertySafetyOffset, 1), stream_latency(id, 1));
	printf("%s\n%s\n", f.out_info, f.in_info);
	fflush(stdout);
	/* the first run waits for the microphone permission, which macOS asks on the screen: recording fails to start
	 * until it is answered */
	OSStatus e;
	for (int i = 0; (e = AudioOutputUnitStart(in_unit)) && i < 300; i++) {
		if (i == 0) fprintf(stderr, "xnu-sound-loop: recording does not start (%d): allow the microphone?\n", (int)e);
		usleep(500000);
	}
	check(e, "start input");
	check(AudioOutputUnitStart(out_unit), "start output");
	usleep((useconds_t)(secs * 1e6));
	AudioOutputUnitStop(out_unit);
	usleep(500000);
	AudioOutputUnitStop(in_unit);
	usleep(100000);

	f.amp = amp, f.secs = secs, f.ns_per_tick = ns_per_tick;
	f.played = atomic_load(&play_n), f.recorded = atomic_load(&rec_n);
	f.out_cycles = atomic_load(&out_cbs), f.in_cycles = atomic_load(&in_cbs);
	FILE *out = fopen(path, "wb");
	if (!out || fwrite(&f, sizeof f, 1, out) != 1 || fwrite(out_st, sizeof *out_st, f.out_cycles, out) != (size_t)f.out_cycles ||
	    fwrite(in_st, sizeof *in_st, f.in_cycles, out) != (size_t)f.in_cycles ||
	    fwrite(rec, 2 * sizeof *rec, f.recorded, out) != (size_t)f.recorded || fclose(out)) {
		perror(path);
		return 1;
	}
	printf("recorded %lld frames, played %lld, to %s\n", (long long)f.recorded, (long long)f.played, path);
	return 0;
}
