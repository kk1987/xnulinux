/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * What the hosted system's sound devices (XnuAudio.c) and the host's processes (xnu-sound-sink.c, xnu-sound-play.c)
 * keep in the memory kexts/XnuShm shares. Both ends are little-endian arm64.
 *
 * The first page is the header, then the ring of frames the hosted system plays, then the ring of frames it records.
 * The fields up to `runs` and the playback ring's start are where they were in version 1; what follows them in the
 * header is only looked at by programs that see XNU_SOUND_VERSION 2 or later in `version`.
 *
 * The device writes what is mixed as soon as it is mixed, which can be well ahead of its time (Safari mixes 85 ms at
 * once); `lead` says by how much, so a player can keep its queue behind the frame that is due rather than behind the
 * last one written. The two sides share no clock: the player counts from when it saw the write.
 *
 * Each field has one writer. Counters (`beat`, `mic_beat`, the count in a level) only go up: the other side looks for
 * a change, not a value, so neither side needs the other's clock.
 */
#include <stdatomic.h>
#include <stdint.h>

#define XNU_SOUND_BYTES 65536           /* what XnuShm shares */
#define XNU_SOUND_MAGIC 0x31444e53u     /* "SND1", written by the device once it has the memory */
#define XNU_SOUND_VERSION 2             /* the header past `runs`, and the microphone */
#define XNU_SOUND_RATE 48000
#define XNU_SOUND_FRAMES 12288          /* playback, stereo s16: 256 ms (two of Safari's cycles, and the queue) */
#define XNU_SOUND_MIC_FRAMES 3072       /* recording, stereo s16: 64 ms */
#define XNU_SOUND_MIC_COPY_FRAMES 32768	/* the device's copy of the recording ring: mic_read can be this far behind */

/*
 * A volume and mute setting, in one word so it is never seen half written: bits 0-15 the volume as a fraction of
 * 65535 (the cubic slider position that PipeWire's tools, KDE and macOS show), bit 16 mute, bit 17 set while the
 * writer has a setting to report at all (the host: a default device), bits 32-63 a count of the writer's changes.
 */
#define XNU_SOUND_LEVEL_MUTE (1ull << 16)
#define XNU_SOUND_LEVEL_VALID (1ull << 17)

static inline uint64_t xnu_sound_level(uint32_t count, double volume, int mute)
{
	double v = volume > 1 ? 1 : volume > 0 ? volume : 0;	/* NaN: 0 */
	return (uint64_t)count << 32 | XNU_SOUND_LEVEL_VALID | (mute ? XNU_SOUND_LEVEL_MUTE : 0) |
	       (uint64_t)(v * 65535 + 0.5);
}
static inline double xnu_sound_level_volume(uint64_t l) { return (double)(l & 0xffff) / 65535; }
static inline int xnu_sound_level_mute(uint64_t l) { return (l & XNU_SOUND_LEVEL_MUTE) != 0; }
static inline uint32_t xnu_sound_level_count(uint64_t l) { return (uint32_t)(l >> 32); }

struct xnu_sound {
	_Atomic uint32_t magic;
	_Atomic uint32_t version;       /* XNU_SOUND_VERSION of the device (0: one with only what is above runs) */
	_Atomic uint64_t written;       /* frames the device has put in the playback ring, never reset */
	_Atomic uint64_t runs;          /* goes up each time the device starts: the player drops what it had not taken */

	/* the device's (the hosted system) */
	_Atomic uint64_t guest_out;     /* the speakers' level as set in the hosted system (xnu_sound_level) */
	_Atomic uint64_t guest_in;      /* the microphone's */
	_Atomic uint32_t mic_on;        /* something records: the host fills the recording ring */
	_Atomic uint32_t mic_beat;      /* goes up every 100 ms while mic_on, so a device that died is not waited for */
	_Atomic uint64_t mic_read;      /* recorded frames the device has taken, never reset */
	_Atomic uint32_t lead;          /* of the frames up to `written`, how many were not due yet when written */
	uint32_t reserved1;

	/* the host's (xnu-sound-sink) */
	_Atomic uint32_t beat;          /* goes up every 50 ms while the sink runs */
	_Atomic uint32_t out_latency;   /* frames from the playback ring to the host's speaker (0: not known) */
	_Atomic uint32_t in_latency;    /* frames from the host's microphone to the recording ring (0: not known) */
	uint32_t reserved2;
	_Atomic uint64_t host_out;      /* the level of the host's default output (xnu_sound_level) */
	_Atomic uint64_t host_in;       /* of its default input */
	_Atomic uint64_t mic_written;   /* frames the host has put in the recording ring, never reset */
	_Atomic uint64_t mic_runs;      /* goes up each time the host starts recording */

	uint8_t pad[4096 - 112];
	int16_t ring[XNU_SOUND_FRAMES * 2];
	int16_t mic_ring[XNU_SOUND_MIC_FRAMES * 2];
};
_Static_assert(__builtin_offsetof(struct xnu_sound, ring) == 4096, "the playback ring is where it always was");
_Static_assert(sizeof(struct xnu_sound) <= XNU_SOUND_BYTES, "the rings fit in what XnuShm shares");
