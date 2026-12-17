// SPDX-License-Identifier: GPL-2.0-only
// XnuAudioUDP: the hosted macOS's speakers and microphone, an AudioServerPlugIn bridged to the Linux host's PipeWire
// over UDP. It is installed next to XnuAudio.driver (tools/hosted/xnu-sound, the shared-memory one) to compare the
// two: its devices are the ones named "(UDP)", and choosing a device in macOS switches between them.
//
// Two virtual CoreAudio devices (both stereo, 48 kHz float32, independent volume and mute controls):
// 1. "xnulinux Speakers (UDP)" (output): coreaudiod mixes playback into an SPSC slot queue; a sender thread paces frames by
//    the device clock (mach_absolute_time) in XAU1 UDP datagrams to xnu-audio-sink (192.168.77.1:47130).
// 2. "xnulinux Microphone (UDP)" (input): on-demand capture. When a macOS app starts input IO, a receiver thread sends XAC1
//    start/keepalive datagrams to 192.168.77.1:47130 so the host activates its PipeWire capture stream only while
//    recording, and receives XAM1 s16le capture datagrams into a bounded-latency SPSC ring read by ReadInput.
//
// Real-time A/V sync calibration: xnu-audio-sink sends XAL1 telemetry packets carrying live PipeWire + hardware + ring
// latency (in 48 kHz frames). Both devices update kAudioDevicePropertyLatency dynamically (with 5 ms hysteresis) and
// notify coreaudiod via PropertiesChanged so AVFoundation/WebKit/QuickTime stay in sync across speakers, wired
// headphones, and Bluetooth outputs.
//
// Bidirectional volume & mute sync (XAV1): a persistent idle-sleeping control thread synchronizes speaker volume/mute
// and microphone volume/mute with the Linux host's default PipeWire sink/source. While host sync is active, playback
// and capture run at unity gain (0 on mute) so PipeWire applies the synchronized volume once without double attenuation.
//
// The plug-in runs in coreaudiod's sandboxed driver service: AudioServerPlugIn_Network in Info.plist lets it use UDP.
#include <CoreAudio/AudioServerPlugIn.h>
#include <mach/mach_time.h>
#include <os/log.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define RATE			48000
#define CHANNELS		2
#define FRAME			(CHANNELS * sizeof(int16_t))
#define SINK_ADDR		"192.168.77.1"
#define SINK_PORT		47130
#define MAGIC_PLAY		0x31554158u	/* "XAU1": guest -> host playback PCM */
#define MAGIC_MIC		0x314d4158u	/* "XAM1": host -> guest capture PCM */
#define MAGIC_CTRL		0x31434158u	/* "XAC1": guest -> host mic start/keepalive/stop */
#define MAGIC_LAT		0x314c4158u	/* "XAL1": host -> guest latency telemetry */
#define MAGIC_VOL		0x31564158u	/* "XAV1": bidirectional volume & mute sync */
#define VOL_FLAG_QUERY		(1u << 0)
#define VOL_FLAG_OUT_VOL	(1u << 1)
#define VOL_FLAG_OUT_MUTE	(1u << 2)
#define VOL_FLAG_IN_VOL		(1u << 3)
#define VOL_FLAG_IN_MUTE	(1u << 4)
#define VOL_FLAG_REPLY		(1u << 5)
#define PACKET_FRAMES		960		/* frames in one playback datagram, at most: 20 ms, 3840 bytes */
#define MAX_MIC_PACKET_FRAMES	2048
#define TICK_MS			5		/* how often the sender looks for frames that have come due */
#define PERIOD			16384		/* the zero time stamp period, in frames */
#define LATENCY_FRAMES		2400		/* initial 50 ms output latency before first XAL1 telemetry */
#define MIC_LATENCY_FRAMES	1440		/* initial 30 ms input latency before first XAL1 telemetry */
#define LAT_HYSTERESIS_FRAMES	240		/* 5 ms deadband before firing PropertiesChanged */
#define SLOT_FRAMES		4096		/* the queue between the IO thread and the sender: slots of up to this many frames */
#define SLOTS			64		/* 5 s of 4096-frame cycles */
#define MIC_RING_FRAMES		RATE		/* 1 s capture ring */
#define MIC_TARGET_FRAMES	960		/* 20 ms jitter buffer on guest input */
#define MIC_TOO_MUCH_FRAMES	2400		/* 50 ms cap: trim excess back to MIC_TARGET_FRAMES to bound drift */
#define MIN_DB			-96.0

struct packet_header { uint32_t magic, frames, seq, reserved; uint64_t sample; };
struct ctrl_packet { uint32_t magic, cmd, seq, reserved; };
struct latency_packet { uint32_t magic, out_latency_frames, in_latency_frames, flags; };
struct vol_packet {
	uint32_t magic, flags, seq, reserved;
	float out_vol;
	uint32_t out_mute;
	float in_vol;
	uint32_t in_mute;
};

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

/* Output device ("xnulinux Speakers") state */
static UInt32 io_clients;
static Float64 volume = 1.0;
static bool muted;
static _Atomic float gain = 1.0f;
static uint64_t anchor;
static UInt64 timestamp_seed = 1;
static _Atomic uint32_t out_latency_frames = LATENCY_FRAMES;
static _Atomic bool out_lat_calibrated;

struct slot { uint64_t sample; uint32_t frames; int16_t pcm[SLOT_FRAMES * CHANNELS]; };
static struct slot slots[SLOTS];
static _Atomic uint32_t slot_head, slot_tail;
static pthread_t sender;
static _Atomic bool sender_stop;
static bool sender_running;

/* Input device ("xnulinux Microphone") state */
static UInt32 mic_io_clients;
static Float64 mic_volume = 1.0;
static bool mic_muted;
static _Atomic float mic_gain = 1.0f;
static uint64_t mic_anchor;
static UInt64 mic_timestamp_seed = 1;
static _Atomic uint32_t in_latency_frames = MIC_LATENCY_FRAMES;
static _Atomic bool in_lat_calibrated;

static int16_t mic_ring[MIC_RING_FRAMES * CHANNELS];
static _Atomic uint32_t mic_head, mic_tail;	/* frames, free-running */
static _Atomic bool mic_buffering = true;
static _Atomic uint64_t mic_rx_pkts, mic_rx_frames, mic_read_frames;
static pthread_t mic_thread;
static _Atomic bool mic_stop;
static bool mic_running;

/* Persistent host volume/mute bidirectional sync state */
static int ctrl_fd = -1;
static struct sockaddr_in ctrl_to;
static pthread_t ctrl_thread;
static _Atomic bool host_out_synced, host_in_synced;	/* the host applies speaker / mic volume itself */
static _Atomic uint64_t host_out_seen, host_in_seen;	/* when the host last reported each direction */
static _Atomic uint32_t vol_seq;
static _Atomic uint64_t guest_wrote[4];	/* when this side last sent out vol, out mute, in vol, in mute */
static uint64_t init_time;

#define SYNC_TIMEOUT_S	15.0	/* three missed 5 s queries: the host no longer applies it, attenuate here again */
#define ECHO_GUARD_S	0.5	/* the host's state for a field this side just sent may predate it */

static uint64_t ticks_of(double seconds) { return (uint64_t)(seconds * RATE * ticks_per_frame); }

static bool in_startup_guard(void)
{
	uint64_t now = mach_absolute_time();
	return init_time && now >= init_time && (now - init_time) < ticks_of(1.5);
}

/* Cubic taper matches PipeWire / wpctl / KDE Plasma UI volume curve (linear = scalar^3, dB = 60 * log10(scalar)) */
static Float64 db_of(Float64 scalar) { return scalar <= 0 ? MIN_DB : fmax(MIN_DB, 60.0 * log10(scalar)); }
static Float64 scalar_of(Float64 db) { return db <= MIN_DB ? 0 : cbrt(pow(10.0, db / 20.0)); }

/*
 * When host PipeWire volume sync is active, PipeWire's default sink/source applies the synchronized volume once.
 * Keeping guest gain at unity (0.0 on mute) avoids double attenuation and preserves full 16-bit PCM dynamic range.
 * Each direction counts as synced only while the host reports it (an old sink, no default sink or source, or a sink
 * that went away for SYNC_TIMEOUT_S): otherwise the plug-in attenuates locally with the same cubic taper.
 * Called with `lock` held (or before any other thread runs).
 */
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

static int field_of(uint32_t flag) { return __builtin_ctz(flag) - 1; }	/* VOL_FLAG_OUT_VOL .. VOL_FLAG_IN_MUTE: 0..3 */

static void send_vol_packet(uint32_t flags, Float64 ov, bool om, Float64 iv, bool im)
{
	if (ctrl_fd < 0) return;
	struct vol_packet vp = {
		.magic = MAGIC_VOL,
		.flags = flags,
		.seq = atomic_fetch_add_explicit(&vol_seq, 1, memory_order_relaxed) + 1,
		.reserved = 0,
		.out_vol = (float)fmin(1.0, fmax(0.0, ov)),
		.out_mute = om ? 1u : 0u,
		.in_vol = (float)fmin(1.0, fmax(0.0, iv)),
		.in_mute = im ? 1u : 0u,
	};
	uint64_t now = mach_absolute_time();
	for (uint32_t f = VOL_FLAG_OUT_VOL; f <= VOL_FLAG_IN_MUTE; f <<= 1)
		if (flags & f) atomic_store_explicit(&guest_wrote[field_of(f)], now, memory_order_relaxed);
	(void)sendto(ctrl_fd, &vp, sizeof vp, 0, (const struct sockaddr *)&ctrl_to, sizeof ctrl_to);
}

static bool recently_written(uint32_t flag, uint64_t now)
{
	uint64_t last = atomic_load_explicit(&guest_wrote[field_of(flag)], memory_order_relaxed);
	return last && now >= last && now - last < ticks_of(ECHO_GUARD_S);
}

static void apply_vol_packet(const struct vol_packet *vp)
{
	if (vp->magic != MAGIC_VOL || (vp->flags & VOL_FLAG_QUERY)) return;
	uint64_t now = mach_absolute_time();
	bool has_out = vp->flags & (VOL_FLAG_OUT_VOL | VOL_FLAG_OUT_MUTE);
	bool has_in = vp->flags & (VOL_FLAG_IN_VOL | VOL_FLAG_IN_MUTE);
	if (has_out) atomic_store_explicit(&host_out_seen, now, memory_order_relaxed);
	if (has_in) atomic_store_explicit(&host_in_seen, now, memory_order_relaxed);
	/*
	 * A field this side sent a moment ago may cross the host's older state on the wire (a reply, or a host change
	 * made at the same time): keep ours, which the host applies. Should both have changed, the next reply settles it.
	 */
	uint32_t flags = vp->flags;
	for (uint32_t f = VOL_FLAG_OUT_VOL; f <= VOL_FLAG_IN_MUTE; f <<= 1)
		if ((flags & f) && recently_written(f, now)) flags &= ~f;

	bool ch_ov = false, ch_om = false, ch_iv = false, ch_im = false;
	pthread_mutex_lock(&lock);
	bool out_became = has_out && !atomic_exchange_explicit(&host_out_synced, true, memory_order_relaxed);
	bool in_became = has_in && !atomic_exchange_explicit(&host_in_synced, true, memory_order_relaxed);
	if (flags & VOL_FLAG_OUT_VOL) {
		Float64 v = fmin(1.0, fmax(0.0, (Float64)vp->out_vol));
		if (fabs(v - volume) > 0.002) { volume = v; ch_ov = true; }
	}
	if (flags & VOL_FLAG_OUT_MUTE) {
		bool m = vp->out_mute != 0;
		if (m != muted) { muted = m; ch_om = true; }
	}
	if (flags & VOL_FLAG_IN_VOL) {
		Float64 v = fmin(1.0, fmax(0.0, (Float64)vp->in_vol));
		if (fabs(v - mic_volume) > 0.002) { mic_volume = v; ch_iv = true; }
	}
	if (flags & VOL_FLAG_IN_MUTE) {
		bool m = vp->in_mute != 0;
		if (m != mic_muted) { mic_muted = m; ch_im = true; }
	}
	if (out_became || ch_ov || ch_om) set_gain();
	if (in_became || ch_iv || ch_im) set_mic_gain();
	pthread_mutex_unlock(&lock);

	if (!host) return;
	if (ch_ov) {
		AudioObjectPropertyAddress pa[2] = {
			{ kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
			{ kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
		};
		host->PropertiesChanged(host, OBJ_VOLUME, 2, pa);
	}
	if (ch_om) {
		AudioObjectPropertyAddress pa = {
			kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain,
		};
		host->PropertiesChanged(host, OBJ_MUTE, 1, &pa);
	}
	if (ch_iv) {
		AudioObjectPropertyAddress pa[2] = {
			{ kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
			{ kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
		};
		host->PropertiesChanged(host, OBJ_MIC_VOLUME, 2, pa);
	}
	if (ch_im) {
		AudioObjectPropertyAddress pa = {
			kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain,
		};
		host->PropertiesChanged(host, OBJ_MIC_MUTE, 1, &pa);
	}
}

/* the host stopped reporting a direction (its sink exited, or has no default sink or source): attenuate here again */
static void expire_sync(_Atomic bool *synced, _Atomic uint64_t *seen, bool out, uint64_t now)
{
	if (!atomic_load_explicit(synced, memory_order_relaxed)) return;
	uint64_t last = atomic_load_explicit(seen, memory_order_relaxed);
	if (last && now > last && now - last < ticks_of(SYNC_TIMEOUT_S)) return;
	pthread_mutex_lock(&lock);
	atomic_store_explicit(synced, false, memory_order_relaxed);
	if (out) set_gain(); else set_mic_gain();
	pthread_mutex_unlock(&lock);
	os_log_info(OS_LOG_DEFAULT, "XnuAudio: host %s volume sync lost, attenuating locally", out ? "speaker" : "mic");
}

static void *ctrl_loop(void *arg)
{
	(void)arg;
	uint64_t next_query = 0;
	bool post_startup_synced = false;
	for (;;) {
		uint64_t now = mach_absolute_time();
		if (!post_startup_synced && !in_startup_guard()) {
			post_startup_synced = true;
			next_query = 0;	/* override any stale DeviceSettings.plist values coreaudiod restored at launch */
		}
		expire_sync(&host_out_synced, &host_out_seen, true, now);
		expire_sync(&host_in_synced, &host_in_seen, false, now);
		bool synced = atomic_load_explicit(&host_out_synced, memory_order_relaxed) ||
			      atomic_load_explicit(&host_in_synced, memory_order_relaxed);
		if (now >= next_query) {
			send_vol_packet(VOL_FLAG_QUERY, 0, false, 0, false);
			next_query = now + ticks_of(synced ? 5.0 : 0.5);
		}
		struct pollfd pfd = { .fd = ctrl_fd, .events = POLLIN };
		int r = poll(&pfd, 1, synced && post_startup_synced ? 1000 : 250);
		if (r <= 0 || !(pfd.revents & POLLIN)) continue;
		for (;;) {
			union { struct vol_packet vp; unsigned char raw[64]; } u;	/* larger: a longer datagram is not ours */
			ssize_t n = recv(ctrl_fd, &u, sizeof u, MSG_DONTWAIT);
			if (n < 0) break;
			if (n == (ssize_t)sizeof u.vp && u.vp.magic == MAGIC_VOL)
				apply_vol_packet(&u.vp);
		}
	}
	return NULL;
}

static void apply_latency_packet(const struct latency_packet *lp, bool update_out, bool update_in)
{
	if (lp->magic != MAGIC_LAT) return;
	if (update_out && (lp->flags & 1u) && lp->out_latency_frames > 0) {
		uint32_t want = lp->out_latency_frames + (TICK_MS * RATE / 2000);	/* host + half guest pacing tick */
		if (want < 480) want = 480;
		if (want > 24000) want = 24000;
		uint32_t cur = atomic_load_explicit(&out_latency_frames, memory_order_relaxed);
		bool first = !atomic_exchange_explicit(&out_lat_calibrated, true, memory_order_relaxed);
		if ((first && want != cur) || abs((int)want - (int)cur) >= LAT_HYSTERESIS_FRAMES) {
			atomic_store_explicit(&out_latency_frames, want, memory_order_relaxed);
			if (host) {
				AudioObjectPropertyAddress pa = {
					kAudioDevicePropertyLatency, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain,
				};
				host->PropertiesChanged(host, OBJ_DEVICE, 1, &pa);
			}
		}
	}
	if (update_in && (lp->flags & 2u) && lp->in_latency_frames > 0) {
		uint32_t want = lp->in_latency_frames + MIC_TARGET_FRAMES;	/* host capture + guest jitter buffer */
		if (want < 480) want = 480;
		if (want > 24000) want = 24000;
		uint32_t cur = atomic_load_explicit(&in_latency_frames, memory_order_relaxed);
		bool first = !atomic_exchange_explicit(&in_lat_calibrated, true, memory_order_relaxed);
		if ((first && want != cur) || abs((int)want - (int)cur) >= LAT_HYSTERESIS_FRAMES) {
			atomic_store_explicit(&in_latency_frames, want, memory_order_relaxed);
			if (host) {
				AudioObjectPropertyAddress pa = {
					kAudioDevicePropertyLatency, kAudioObjectPropertyScopeInput, kAudioObjectPropertyElementMain,
				};
				host->PropertiesChanged(host, OBJ_MIC_DEVICE, 1, &pa);
			}
		}
	}
}

/* ---- output sender thread ---- */

static void drain_play_telemetry(int fd)
{
	if (fd < 0) return;
	struct latency_packet lp;
	for (;;) {
		ssize_t n = recv(fd, &lp, sizeof lp, MSG_DONTWAIT);
		if (n != (ssize_t)sizeof lp) break;
		apply_latency_packet(&lp, true, false);
	}
}

static void *send_loop(void *arg)
{
	(void)arg;
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd >= 0) {
		int fl = fcntl(fd, F_GETFL, 0);
		if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
	}
	struct sockaddr_in to = { .sin_len = sizeof to, .sin_family = AF_INET, .sin_port = htons(SINK_PORT) };
	inet_pton(AF_INET, SINK_ADDR, &to.sin_addr);
	static unsigned char buf[sizeof(struct packet_header) + PACKET_FRAMES * FRAME];
	uint32_t done = 0;	/* frames of the tail slot already sent */
	uint32_t seq = 0;
	uint64_t tick = (uint64_t)(TICK_MS * 1e-3 * RATE * ticks_per_frame);
	for (;;) {
		drain_play_telemetry(fd);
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
			struct packet_header h = { MAGIC_PLAY, k, seq++, 0, s->sample + done };
			memcpy(buf, &h, sizeof h);
			memcpy(buf + sizeof h, s->pcm + done * CHANNELS, k * FRAME);
			if (fd >= 0) sendto(fd, buf, sizeof h + k * FRAME, 0, (struct sockaddr *)&to, sizeof to);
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

/* the output IO thread: one cycle's mix, float32 stereo, at sample time `sample` */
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

/* ---- input receiver thread (host PipeWire mic -> guest CoreAudio ReadInput) ---- */

static void mic_ring_put(const int16_t *pcm, uint32_t frames)
{
	uint32_t head = atomic_load_explicit(&mic_head, memory_order_relaxed);
	uint32_t tail = atomic_load_explicit(&mic_tail, memory_order_acquire);
	uint32_t used = head - tail;
	if (used >= MIC_RING_FRAMES) return;
	uint32_t room = MIC_RING_FRAMES - used;
	if (frames > room) frames = room;
	for (uint32_t done = 0; done < frames;) {
		uint32_t off = (head + done) % MIC_RING_FRAMES;
		uint32_t k = frames - done;
		if (k > MIC_RING_FRAMES - off) k = MIC_RING_FRAMES - off;
		memcpy(mic_ring + off * CHANNELS, pcm + done * CHANNELS, k * FRAME);
		done += k;
	}
	atomic_store_explicit(&mic_head, head + frames, memory_order_release);
}

static void read_mic_input(float *dst, uint32_t frames)
{
	uint32_t head = atomic_load_explicit(&mic_head, memory_order_acquire);
	uint32_t tail = atomic_load_explicit(&mic_tail, memory_order_relaxed);
	uint32_t have = head - tail;
	bool buf = atomic_load_explicit(&mic_buffering, memory_order_relaxed);

	if ((buf && have >= MIC_TARGET_FRAMES) || (!buf && have > MIC_TOO_MUCH_FRAMES)) {
		uint32_t skip = have - MIC_TARGET_FRAMES;
		tail += skip;
		atomic_store_explicit(&mic_tail, tail, memory_order_release);
		have = MIC_TARGET_FRAMES;
		buf = false;
		atomic_store_explicit(&mic_buffering, false, memory_order_relaxed);
	}
	uint32_t n = buf ? 0 : (frames < have ? frames : have);
	float g = atomic_load_explicit(&mic_gain, memory_order_relaxed) * (1.0f / 32768.0f);
	for (uint32_t done = 0; done < n;) {
		uint32_t off = (tail + done) % MIC_RING_FRAMES;
		uint32_t k = n - done;
		if (k > MIC_RING_FRAMES - off) k = MIC_RING_FRAMES - off;
		const int16_t *src = mic_ring + off * CHANNELS;
		float *out = dst + done * CHANNELS;
		for (uint32_t i = 0; i < k * CHANNELS; i++)
			out[i] = (float)src[i] * g;
		done += k;
	}
	if (n > 0) {
		atomic_store_explicit(&mic_tail, tail + n, memory_order_release);
		atomic_fetch_add_explicit(&mic_read_frames, n, memory_order_relaxed);
	}
	if (n < frames) {
		memset(dst + n * CHANNELS, 0, (frames - n) * CHANNELS * sizeof(float));
		if (!buf) atomic_store_explicit(&mic_buffering, true, memory_order_relaxed);
	}
}

static void *mic_loop(void *arg)
{
	(void)arg;
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) return NULL;
	int rcv = 256 * 1024;
	setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof rcv);
	struct timeval tv = { .tv_sec = 0, .tv_usec = 100000 };	/* 100 ms poll timeout for stop & keepalive */
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

	struct sockaddr_in to = { .sin_len = sizeof to, .sin_family = AF_INET, .sin_port = htons(SINK_PORT) };
	inet_pton(AF_INET, SINK_ADDR, &to.sin_addr);

	uint32_t ctrl_seq = 0;
	uint64_t keepalive_ticks = (uint64_t)(0.5 * RATE * ticks_per_frame);	/* 500 ms */
	uint64_t next_ka = 0;
	static unsigned char buf[sizeof(struct packet_header) + MAX_MIC_PACKET_FRAMES * FRAME];

	while (!atomic_load_explicit(&mic_stop, memory_order_acquire)) {
		uint64_t now = mach_absolute_time();
		if (now >= next_ka) {
			struct ctrl_packet cp = { MAGIC_CTRL, 1, ctrl_seq++, 0 };
			(void)sendto(fd, &cp, sizeof cp, 0, (struct sockaddr *)&to, sizeof to);
			next_ka = now + keepalive_ticks;
		}
		ssize_t n = recv(fd, buf, sizeof buf, 0);
		if (n < (ssize_t)sizeof(uint32_t)) continue;
		uint32_t magic;
		memcpy(&magic, buf, sizeof magic);
		if (magic == MAGIC_LAT && n == (ssize_t)sizeof(struct latency_packet)) {
			struct latency_packet lp;
			memcpy(&lp, buf, sizeof lp);
			apply_latency_packet(&lp, false, true);
			continue;
		}
		if (magic == MAGIC_MIC && n >= (ssize_t)sizeof(struct packet_header)) {
			struct packet_header h;
			memcpy(&h, buf, sizeof h);
			if (h.frames <= MAX_MIC_PACKET_FRAMES && (size_t)n == sizeof h + (size_t)h.frames * FRAME) {
				atomic_fetch_add_explicit(&mic_rx_pkts, 1, memory_order_relaxed);
				atomic_fetch_add_explicit(&mic_rx_frames, h.frames, memory_order_relaxed);
				mic_ring_put((const int16_t *)(buf + sizeof h), h.frames);
			}
		}
	}
	/* Tell the host immediately so the PipeWire capture stream and mic indicator turn off without waiting for timeout. */
	for (int i = 0; i < 2; i++) {
		struct ctrl_packet cp = { MAGIC_CTRL, 0, ctrl_seq++, 0 };
		(void)sendto(fd, &cp, sizeof cp, 0, (struct sockaddr *)&to, sizeof to);
		if (i == 0) usleep(2000);
	}
	os_log_info(OS_LOG_DEFAULT, "XnuAudio mic session: rx_pkts=%llu rx_frames=%llu read_frames=%llu in_lat=%u",
		    atomic_load_explicit(&mic_rx_pkts, memory_order_relaxed),
		    atomic_load_explicit(&mic_rx_frames, memory_order_relaxed),
		    atomic_load_explicit(&mic_read_frames, memory_order_relaxed),
		    atomic_load_explicit(&in_latency_frames, memory_order_relaxed));
	close(fd);
	return NULL;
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
#define MIC_DEVICE_UID	"org.xnulinux.audio.microphone"
#define MIC_MODEL_UID	"org.xnulinux.audio.mic.model"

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
		*(CFStringRef *)out = (obj == OBJ_MIC_DEVICE) ? CFSTR("xnulinux Microphone (UDP)") : CFSTR("xnulinux Speakers (UDP)");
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
		Float64 ov, iv;
		bool om, im;
		uint32_t send_flag = 0;
		pthread_mutex_lock(&lock);
		Float64 *target = obj == OBJ_MIC_VOLUME ? &mic_volume : &volume;
		if (fabs(s - *target) > 1e-6) {
			*target = s;
			if (obj == OBJ_MIC_VOLUME) set_mic_gain(); else set_gain();
			changed[nchanged++] = (AudioObjectPropertyAddress){ kAudioLevelControlPropertyScalarValue, a->mScope, a->mElement };
			changed[nchanged++] = (AudioObjectPropertyAddress){ kAudioLevelControlPropertyDecibelValue, a->mScope, a->mElement };
			send_flag = obj == OBJ_MIC_VOLUME ? VOL_FLAG_IN_VOL : VOL_FLAG_OUT_VOL;
		}
		ov = volume, om = muted, iv = mic_volume, im = mic_muted;
		pthread_mutex_unlock(&lock);
		if (send_flag && !in_startup_guard()) send_vol_packet(send_flag, ov, om, iv, im);
		break;
	}
	case kAudioBooleanControlPropertyValue: {
		if (size < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
		bool m = *(const UInt32 *)data != 0;
		Float64 ov, iv;
		bool om, im;
		uint32_t send_flag = 0;
		pthread_mutex_lock(&lock);
		bool *target = obj == OBJ_MIC_MUTE ? &mic_muted : &muted;
		if (m != *target) {
			*target = m;
			if (obj == OBJ_MIC_MUTE) set_mic_gain(); else set_gain();
			changed[nchanged++] = (AudioObjectPropertyAddress){ kAudioBooleanControlPropertyValue, a->mScope, a->mElement };
			send_flag = obj == OBJ_MIC_MUTE ? VOL_FLAG_IN_MUTE : VOL_FLAG_OUT_MUTE;
		}
		ov = volume, om = muted, iv = mic_volume, im = mic_muted;
		pthread_mutex_unlock(&lock);
		if (send_flag && !in_startup_guard()) send_vol_packet(send_flag, ov, om, iv, im);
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
	if (dev == OBJ_DEVICE) {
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
	if (dev == OBJ_MIC_DEVICE) {
		pthread_mutex_lock(&lock);
		if (mic_io_clients++ == 0) {
			if (mic_running) {
				pthread_join(mic_thread, NULL);
				mic_running = false;
			}
			mic_anchor = mach_absolute_time();
			mic_timestamp_seed++;
			atomic_store(&mic_head, 0);
			atomic_store(&mic_tail, 0);
			atomic_store(&mic_buffering, true);
			atomic_store(&mic_rx_pkts, 0);
			atomic_store(&mic_rx_frames, 0);
			atomic_store(&mic_read_frames, 0);
			atomic_store(&mic_stop, false);
			if (pthread_create(&mic_thread, NULL, mic_loop, NULL) == 0) mic_running = true;
		}
		pthread_mutex_unlock(&lock);
		return 0;
	}
	return kAudioHardwareBadObjectError;
}

static OSStatus stop_io(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client)
{
	(void)d, (void)client;
	if (dev == OBJ_DEVICE) {
		pthread_mutex_lock(&lock);
		if (io_clients && --io_clients == 0) atomic_store(&sender_stop, true);	/* exits once queue is sent */
		pthread_mutex_unlock(&lock);
		return 0;
	}
	if (dev == OBJ_MIC_DEVICE) {
		pthread_mutex_lock(&lock);
		if (mic_io_clients && --mic_io_clients == 0) atomic_store(&mic_stop, true);
		pthread_mutex_unlock(&lock);
		return 0;
	}
	return kAudioHardwareBadObjectError;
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
		if (op == kAudioServerPlugInIOOperationWriteMix && cycle->mOutputTime.mSampleTime >= 0)
			queue_mix(main_buf, frames, (uint64_t)llround(cycle->mOutputTime.mSampleTime));
		return 0;
	}
	if (dev == OBJ_MIC_DEVICE && stream == OBJ_MIC_STREAM) {
		if (op == kAudioServerPlugInIOOperationReadInput)
			read_mic_input(main_buf, frames);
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
	ctrl_fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (ctrl_fd >= 0) {
		int fl = fcntl(ctrl_fd, F_GETFL, 0);
		if (fl >= 0) fcntl(ctrl_fd, F_SETFL, fl | O_NONBLOCK);
		ctrl_to = (struct sockaddr_in){
			.sin_len = sizeof ctrl_to, .sin_family = AF_INET, .sin_port = htons(SINK_PORT),
		};
		inet_pton(AF_INET, SINK_ADDR, &ctrl_to.sin_addr);
		if (pthread_create(&ctrl_thread, NULL, ctrl_loop, NULL) == 0)
			pthread_detach(ctrl_thread);
	}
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
