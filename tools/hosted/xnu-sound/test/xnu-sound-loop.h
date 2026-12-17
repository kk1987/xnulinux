// SPDX-License-Identifier: GPL-2.0-only
// xnu-sound-loop: what XnuSoundLoop.app records (xnu-sound-loop-rec.c) and xnu-sound-loop analyzes (xnu-sound-loop.c).
#pragma once
#include <stdint.h>

#define RATE	48000
#define TONE	1000		/* left: a sine, 48 frames a period */

struct stamp {
	double sample;		/* the cycle's mSampleTime */
	uint64_t host;		/* its mHostTime */
	long n;			/* our frame count at its first frame */
};

/* the file: this, the output cycles' stamps, the input cycles', then the recording (stereo float) */
struct loop_file {
	char magic[4];		/* "XSL1" */
	float amp;		/* the test signal's level */
	double secs;		/* how long it played */
	double ns_per_tick;	/* mach_absolute_time's */
	int64_t played, recorded;	/* frames */
	int64_t out_cycles, in_cycles;
	char out_info[160], in_info[160];	/* the devices, as the recorder printed them */
};

static inline float noise(long t)	/* white, in [-1, 1), the same for a frame number every time */
{
	uint64_t z = (uint64_t)t + 0x9e3779b97f4a7c15ull;
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
	z ^= z >> 31;
	return (float)((double)(z >> 40) / (double)(1ull << 23) - 1.0);
}
