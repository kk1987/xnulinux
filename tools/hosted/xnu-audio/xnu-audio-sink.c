// SPDX-License-Identifier: GPL-2.0-only
// xnu-audio-sink: bridges the hosted macOS's audio (XnuAudio.driver) to Linux PipeWire.
//
// Bidirectional UDP on 192.168.77.1:47130 (bound with IP_FREEBIND so the service can start before xnu0 is up):
// - XAU1 (guest -> host): s16le stereo 48 kHz playback frames paced by the guest clock. Kept near TARGET (30 ms) via
//   PipeWire's adaptive resampler (pw_stream_set_rate + low-bandwidth SPA DLL within +-500 ppm), dropping excess past
//   TOO_MUCH and deactivating the playback stream after IDLE_MS without data so the sound card can suspend.
// - XAC1 (guest -> host): on-demand microphone control (cmd=1 start/keepalive, cmd=0 stop). PipeWire's capture stream
//   stays inactive (PW_STREAM_FLAG_INACTIVE: no mic icon, no DSP wakeup) until a macOS app opens input, and deactivates
//   immediately on stop or after MIC_IDLE_MS without a keepalive.
// - XAM1 (host -> guest): s16le stereo 48 kHz microphone capture frames (up to 240 frames / 5 ms per datagram, single
//   MTU 1500 frame). Captured in PipeWire's RT thread into a lock-free SPSC ring and sent from the main loop.
// - XAL1 (host -> guest): real-time output and input latency telemetry (48 kHz frames) read from pw_stream_get_time_n()
//   plus the host ring occupancy, so XnuAudio.driver updates kAudioDevicePropertyLatency dynamically for A/V sync
//   (adapting automatically across internal speakers, wired headphones, and Bluetooth A2DP).
//
// Build: cc -O2 -Wall -Wextra -o xnu-audio-sink xnu-audio-sink.c $(pkg-config --cflags --libs libpipewire-0.3) -lm
// Run as the user whose PipeWire session is to play/record it (xnu-audio-sink.service, a user unit).
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/utils/dll.h>

#define RATE		48000
#define CHANNELS	2
#define FRAME		(CHANNELS * 2)
#define ADDR		"192.168.77.1"		/* the host's end of the hosted Ethernet link (scripts/vm-net-up.sh) */
#define PORT		47130
#define MAGIC_PLAY	0x31554158u		/* "XAU1": guest -> host playback PCM */
#define MAGIC_MIC	0x314d4158u		/* "XAM1": host -> guest capture PCM */
#define MAGIC_CTRL	0x31434158u		/* "XAC1": guest -> host mic start/keepalive/stop */
#define MAGIC_LAT	0x314c4158u		/* "XAL1": host -> guest latency telemetry */
#define MAX_PACKET_FRAMES 4096
#define CAP_PACKET_FRAMES 240			/* 5 ms, 960 B PCM + 24 B hdr = 984 B (single MTU 1500 frame) */
#define RING_FRAMES	RATE			/* 1 s playback ring */
#define CAP_RING_FRAMES	(RATE / 2)		/* 0.5 s capture ring */
#define TARGET		(RATE * 3 / 100)	/* 30 ms queued here, on top of PipeWire's quantum */
#define TOO_MUCH	(TARGET + RATE * 15 / 1000)	/* past 15 ms over the target (a stall of the graph): back to it */
#define MAX_ERROR	(RATE / 100)		/* the error the DLL sees, clamped to 10 ms */
#define MAX_CORR	0.0005			/* the rate it sets, within 500 ppm (under a cent) */
#define MAX_GAP		(RATE / 2)		/* a gap in the sample times filled with silence, at most */
#define IDLE_MS		3000
#define MIC_IDLE_MS	2500
#define LATENCY		"480/48000"

struct packet_header { uint32_t magic, frames, seq, reserved; uint64_t sample; };
struct ctrl_packet { uint32_t magic, cmd, seq, reserved; };
struct latency_packet { uint32_t magic, out_latency_frames, in_latency_frames, flags; };

struct sink {
	struct pw_main_loop *loop;
	struct pw_loop *pwl;
	struct pw_stream *stream;
	struct pw_stream *cap_stream;
	struct spa_source *cap_event;
	int fd;

	/* playback SPSC ring: main loop writes head, RT process callback reads tail */
	unsigned char ring[RING_FRAMES * FRAME];
	_Atomic uint32_t head, tail;
	uint64_t next;
	uint32_t next_seq;
	int have_next;
	int buffering;
	int active;
	struct sockaddr_in play_peer;
	int have_play_peer;
	struct timespec last_data, last_cycle, last_packet;
	struct spa_dll dll;
	uint32_t dll_period;
	double corr;
	double ring_ema;
	_Atomic uint32_t pw_out_delay;

	/* capture SPSC ring: RT process callback writes cap_head, main loop reads cap_tail */
	unsigned char cap_ring[CAP_RING_FRAMES * FRAME];
	_Atomic uint32_t cap_head, cap_tail;
	int mic_active;
	struct sockaddr_in mic_peer;
	int have_mic_peer;
	struct timespec last_mic_ctrl;
	uint32_t cap_seq;
	uint64_t cap_sample;
	_Atomic uint32_t pw_in_delay;
	_Atomic unsigned long cap_overflows;
	unsigned long cap_packets;

	/* -v: totals, and this second's */
	unsigned long underruns, drops, overflows, gaps, jumps, ev_underruns, ev_drops, ev_gaps;
	uint32_t qmin, qmax;
	double cycle_gap, packet_gap;
	unsigned ticks;
	int verbose;
};

static uint32_t queued(struct sink *s)
{
	return (atomic_load_explicit(&s->head, memory_order_acquire) - atomic_load_explicit(&s->tail, memory_order_acquire)) / FRAME;
}

static uint32_t cap_queued(struct sink *s)
{
	return (atomic_load_explicit(&s->cap_head, memory_order_acquire) - atomic_load_explicit(&s->cap_tail, memory_order_acquire)) / FRAME;
}

static double ms_since(const struct timespec *t)
{
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (now.tv_sec - t->tv_sec) * 1e3 + (now.tv_nsec - t->tv_nsec) / 1e6;
}

static uint32_t total_out_latency(struct sink *s)
{
	uint32_t pw_d = atomic_load_explicit(&s->pw_out_delay, memory_order_relaxed);
	double q = s->active && !s->buffering ? s->ring_ema : (double)TARGET;
	double tot = q + (double)pw_d;
	if (tot < 480.0) tot = 480.0;
	if (tot > 24000.0) tot = 24000.0;
	return (uint32_t)(tot + 0.5);
}

static uint32_t total_in_latency(struct sink *s)
{
	uint32_t pw_d = atomic_load_explicit(&s->pw_in_delay, memory_order_relaxed);
	uint32_t tot = pw_d + cap_queued(s);
	if (tot < 240) tot = 240;
	if (tot > 24000) tot = 24000;
	return tot;
}

static void send_latency_to(struct sink *s, const struct sockaddr_in *peer)
{
	struct latency_packet lp = {
		.magic = MAGIC_LAT,
		.out_latency_frames = total_out_latency(s),
		.in_latency_frames = total_in_latency(s),
		.flags = (s->active ? 1u : 0u) | (s->mic_active ? 2u : 0u),
	};
	(void)sendto(s->fd, &lp, sizeof lp, 0, (const struct sockaddr *)peer, sizeof *peer);
}

static void set_active(struct sink *s, int on)
{
	if (s->active == on) return;
	s->active = on;
	pw_stream_set_active(s->stream, on);
	if (on) {
		s->ring_ema = TARGET;
		if (s->have_play_peer) send_latency_to(s, &s->play_peer);
	}
	if (s->verbose) fprintf(stderr, "xnu-audio-sink: playback %s\n", on ? "active" : "idle");
}

static void set_mic_active(struct sink *s, int on)
{
	if (!s->cap_stream || s->mic_active == on) return;
	if (on) {
		atomic_store_explicit(&s->cap_head, 0, memory_order_relaxed);
		atomic_store_explicit(&s->cap_tail, 0, memory_order_release);
		s->cap_seq = 0;
		s->cap_sample = 0;
	}
	s->mic_active = on;
	pw_stream_set_active(s->cap_stream, on);
	if (on && s->have_mic_peer) send_latency_to(s, &s->mic_peer);
	if (s->verbose) {
		if (on)
			fprintf(stderr, "xnu-audio-sink: capture active\n");
		else
			fprintf(stderr, "xnu-audio-sink: capture idle (total cap pkts %lu, ovf %lu)\n",
				s->cap_packets, atomic_load_explicit(&s->cap_overflows, memory_order_relaxed));
	}
}

/* frames into the playback ring (NULL: silence); what does not fit is dropped */
static void put(struct sink *s, const unsigned char *p, uint32_t frames)
{
	uint32_t head = atomic_load_explicit(&s->head, memory_order_relaxed);
	uint32_t room = RING_FRAMES - queued(s);
	if (frames > room) {
		s->overflows++;
		frames = room;
	}
	for (uint32_t done = 0; done < frames * FRAME;) {
		uint32_t off = (head + done) % sizeof s->ring;
		uint32_t k = SPA_MIN(frames * FRAME - done, (uint32_t)sizeof s->ring - off);
		if (p) memcpy(s->ring + off, p + done, k);
		else memset(s->ring + off, 0, k);
		done += k;
	}
	atomic_store_explicit(&s->head, head + frames * FRAME, memory_order_release);
}

static void on_packet(void *data, int fd, uint32_t mask)
{
	struct sink *s = data;
	static unsigned char buf[sizeof(struct packet_header) + MAX_PACKET_FRAMES * FRAME];
	(void)mask;
	for (;;) {
		struct sockaddr_in peer;
		socklen_t peerlen = sizeof peer;
		ssize_t n = recvfrom(fd, buf, sizeof buf, 0, (struct sockaddr *)&peer, &peerlen);
		if (n < 0) {
			if (errno == EINTR) continue;
			return;	/* EAGAIN */
		}
		if ((size_t)n < sizeof(uint32_t)) continue;
		uint32_t magic;
		memcpy(&magic, buf, sizeof magic);

		if (magic == MAGIC_CTRL && (size_t)n == sizeof(struct ctrl_packet)) {
			struct ctrl_packet cp;
			memcpy(&cp, buf, sizeof cp);
			if (cp.cmd == 1) {
				s->mic_peer = peer;
				s->have_mic_peer = 1;
				clock_gettime(CLOCK_MONOTONIC, &s->last_mic_ctrl);
				set_mic_active(s, 1);
			} else if (cp.cmd == 0) {
				set_mic_active(s, 0);
				s->have_mic_peer = 0;
			}
			continue;
		}

		struct packet_header h;
		if ((size_t)n < sizeof h) continue;
		memcpy(&h, buf, sizeof h);
		if (h.magic != MAGIC_PLAY || h.frames > MAX_PACKET_FRAMES || (size_t)n != sizeof h + (size_t)h.frames * FRAME) continue;
		s->play_peer = peer;
		s->have_play_peer = 1;
		const unsigned char *pcm = buf + sizeof h;
		uint64_t first = h.sample;
		uint32_t frames = h.frames;
		if (s->have_next && h.seq != s->next_seq) {	/* datagrams lost (or the sender started again) */
			uint32_t lost = h.seq - s->next_seq;
			if (lost < 64 && first > s->next && first - s->next <= MAX_GAP) {
				put(s, NULL, (uint32_t)(first - s->next));
				s->gaps++;
				if (s->verbose) fprintf(stderr, "xnu-audio-sink: %u datagrams lost: %llu frames of silence\n", lost,
							(unsigned long long)(first - s->next));
			}
		} else if (s->have_next && first != s->next) {
			s->jumps++;
		}
		put(s, pcm, frames);
		s->next = first + frames, s->next_seq = h.seq + 1, s->have_next = 1;
		if (s->last_packet.tv_sec) { double g = ms_since(&s->last_packet); if (g > s->packet_gap) s->packet_gap = g; }
		clock_gettime(CLOCK_MONOTONIC, &s->last_packet);
		s->last_data = s->last_packet;
		set_active(s, 1);
	}
}

/* Playback RT callback: drains playback SPSC ring into PipeWire and samples live downstream delay */
static void on_process(void *data)
{
	struct sink *s = data;
	if (s->last_cycle.tv_sec) { double g = ms_since(&s->last_cycle); if (g > s->cycle_gap) s->cycle_gap = g; }
	clock_gettime(CLOCK_MONOTONIC, &s->last_cycle);
	struct pw_buffer *b = pw_stream_dequeue_buffer(s->stream);
	if (!b) return;
	struct spa_buffer *buf = b->buffer;
	unsigned char *dst = buf->datas[0].data;
	if (!dst) return;
	uint32_t want = buf->datas[0].maxsize / FRAME;
	if (b->requested && b->requested < want) want = b->requested;

	struct pw_time pt;
	if (pw_stream_get_time_n(s->stream, &pt, sizeof pt) == 0 && pt.rate.denom > 0) {
		double d = (double)pt.delay * RATE * (double)pt.rate.num / (double)pt.rate.denom;
		if (d < 0) d = 0;
		double total = d + (double)pt.buffered + (double)(pt.queued / FRAME);
		if (total > 24000.0) total = 24000.0;
		atomic_store_explicit(&s->pw_out_delay, (uint32_t)(total + 0.5), memory_order_relaxed);
	}

	uint32_t have = queued(s);
	if (!s->buffering) {
		if (have < s->qmin) s->qmin = have;
		if (have > s->qmax) s->qmax = have;
	}
	/* what is queued beyond the target when playing starts, or past TOO_MUCH, is behind its time: skip it */
	if ((s->buffering && have >= TARGET) || (!s->buffering && have > TOO_MUCH)) {
		if (!s->buffering) s->drops++;
		atomic_fetch_add_explicit(&s->tail, (have - TARGET) * FRAME, memory_order_release);
		have = TARGET;
		s->buffering = 0;
		spa_dll_init(&s->dll);
		s->dll_period = 0;
	}
	uint32_t n = s->buffering ? 0 : SPA_MIN(want, have);
	uint32_t tail = atomic_load_explicit(&s->tail, memory_order_relaxed);
	for (uint32_t done = 0; done < n * FRAME;) {
		uint32_t off = (tail + done) % sizeof s->ring;
		uint32_t k = SPA_MIN(n * FRAME - done, (uint32_t)sizeof s->ring - off);
		memcpy(dst + done, s->ring + off, k);
		done += k;
	}
	atomic_store_explicit(&s->tail, tail + n * FRAME, memory_order_release);
	if (n < want) {	/* ran out: silence until TARGET frames are back */
		memset(dst + n * FRAME, 0, (want - n) * FRAME);
		if (!s->buffering) {
			s->buffering = 1;
			s->underruns++;
			pw_stream_set_rate(s->stream, 1.0);
		}
	} else {
		if (s->dll_period != want) {
			spa_dll_set_bw(&s->dll, SPA_DLL_BW_MIN, want, RATE);
			s->dll_period = want;
		}
		double err = SPA_CLAMPD((double)TARGET - (double)queued(s), -MAX_ERROR, MAX_ERROR);
		s->corr = SPA_CLAMPD(spa_dll_update(&s->dll, err), 1.0 - MAX_CORR, 1.0 + MAX_CORR);
		pw_stream_set_rate(s->stream, 1.0 / s->corr);	/* corr rises while the queue is over the target */
	}
	buf->datas[0].chunk->offset = 0;
	buf->datas[0].chunk->stride = FRAME;
	buf->datas[0].chunk->size = want * FRAME;
	pw_stream_queue_buffer(s->stream, b);
}

/* Capture RT callback: pushes microphone PCM into lock-free SPSC cap_ring and wakes main loop */
static void on_cap_process(void *data)
{
	struct sink *s = data;
	struct pw_buffer *b = pw_stream_dequeue_buffer(s->cap_stream);
	if (!b) return;
	struct spa_buffer *buf = b->buffer;
	const unsigned char *src = buf->datas[0].data;
	if (src && buf->datas[0].chunk) {
		uint32_t off0 = buf->datas[0].chunk->offset;
		uint32_t sz = buf->datas[0].chunk->size;
		if (off0 < buf->datas[0].maxsize && sz > 0) {
			if (sz > buf->datas[0].maxsize - off0) sz = buf->datas[0].maxsize - off0;
			uint32_t frames = sz / FRAME;
			struct pw_time pt;
			if (pw_stream_get_time_n(s->cap_stream, &pt, sizeof pt) == 0 && pt.rate.denom > 0) {
				double d = (double)pt.delay * RATE * (double)pt.rate.num / (double)pt.rate.denom;
				if (d < 0) d = 0;
				double total = d + (double)pt.buffered;
				if (total > 24000.0) total = 24000.0;
				atomic_store_explicit(&s->pw_in_delay, (uint32_t)(total + 0.5), memory_order_relaxed);
			}
			uint32_t head = atomic_load_explicit(&s->cap_head, memory_order_relaxed);
			uint32_t room = CAP_RING_FRAMES - cap_queued(s);
			if (frames > room) {
				atomic_fetch_add_explicit(&s->cap_overflows, 1, memory_order_relaxed);
				frames = room;
			}
			const unsigned char *p = src + off0;
			for (uint32_t done = 0; done < frames * FRAME;) {
				uint32_t roff = (head + done) % sizeof s->cap_ring;
				uint32_t k = SPA_MIN(frames * FRAME - done, (uint32_t)sizeof s->cap_ring - roff);
				memcpy(s->cap_ring + roff, p + done, k);
				done += k;
			}
			atomic_store_explicit(&s->cap_head, head + frames * FRAME, memory_order_release);
			if (frames > 0)
				pw_loop_signal_event(s->pwl, s->cap_event);
		}
	}
	pw_stream_queue_buffer(s->cap_stream, b);
}

/* Main loop: drains cap_ring and sends XAM1 UDP datagrams to the guest microphone client */
static void on_cap_ready(void *data, uint64_t count)
{
	struct sink *s = data;
	static unsigned char pkt[sizeof(struct packet_header) + CAP_PACKET_FRAMES * FRAME];
	(void)count;
	if (!s->mic_active || !s->have_mic_peer) {
		uint32_t h = atomic_load_explicit(&s->cap_head, memory_order_acquire);
		atomic_store_explicit(&s->cap_tail, h, memory_order_release);
		return;
	}
	for (;;) {
		uint32_t have = cap_queued(s);
		if (have == 0) break;
		uint32_t k = have < CAP_PACKET_FRAMES ? have : CAP_PACKET_FRAMES;
		struct packet_header hdr = { MAGIC_MIC, k, s->cap_seq++, 0, s->cap_sample };
		memcpy(pkt, &hdr, sizeof hdr);
		uint32_t tail = atomic_load_explicit(&s->cap_tail, memory_order_relaxed);
		for (uint32_t done = 0; done < k * FRAME;) {
			uint32_t roff = (tail + done) % sizeof s->cap_ring;
			uint32_t c = SPA_MIN(k * FRAME - done, (uint32_t)sizeof s->cap_ring - roff);
			memcpy(pkt + sizeof hdr + done, s->cap_ring + roff, c);
			done += c;
		}
		atomic_store_explicit(&s->cap_tail, tail + k * FRAME, memory_order_release);
		s->cap_sample += k;
		if (sendto(s->fd, pkt, sizeof hdr + k * FRAME, 0, (struct sockaddr *)&s->mic_peer, sizeof s->mic_peer) > 0)
			s->cap_packets++;
	}
}

static const struct pw_stream_events stream_events = {
	PW_VERSION_STREAM_EVENTS,
	.process = on_process,
};

static const struct pw_stream_events cap_stream_events = {
	PW_VERSION_STREAM_EVENTS,
	.process = on_cap_process,
};

static void on_signal(void *data, int sig) { (void)sig; pw_main_loop_quit(((struct sink *)data)->loop); }

static void on_timer(void *data, uint64_t expirations)
{
	struct sink *s = data;
	(void)expirations;
	if (s->active && s->buffering && queued(s) == 0 && ms_since(&s->last_data) > IDLE_MS) {
		set_active(s, 0);
		s->have_next = 0;
	}
	if (s->mic_active && ms_since(&s->last_mic_ctrl) > MIC_IDLE_MS) {
		set_mic_active(s, 0);
		s->have_mic_peer = 0;
	}
	if (s->active && !s->buffering) {
		double q = (double)queued(s);
		s->ring_ema = s->ring_ema * 0.7 + q * 0.3;
	}
	/* Periodic 1 Hz real-time latency telemetry back to the guest HAL plug-in */
	if (s->active && s->have_play_peer)
		send_latency_to(s, &s->play_peer);
	if (s->mic_active && s->have_mic_peer)
		send_latency_to(s, &s->mic_peer);

	if (s->verbose && s->active && (s->cycle_gap > 15 || s->packet_gap > 45 || s->underruns != s->ev_underruns ||
					s->drops != s->ev_drops || s->gaps != s->ev_gaps))
		fprintf(stderr, "xnu-audio-sink: event: queue %u-%u frames, cycle gap %.1f ms, datagram gap %.1f ms, "
			"underruns +%lu, drops +%lu, gaps +%lu\n", s->qmin == UINT32_MAX ? 0 : s->qmin, s->qmax, s->cycle_gap,
			s->packet_gap, s->underruns - s->ev_underruns, s->drops - s->ev_drops, s->gaps - s->ev_gaps);
	s->qmin = UINT32_MAX, s->qmax = 0, s->cycle_gap = s->packet_gap = 0;
	s->ev_underruns = s->underruns, s->ev_drops = s->drops, s->ev_gaps = s->gaps;
	if (s->verbose && (s->active || s->mic_active) && ++s->ticks % 10 == 0)
		fprintf(stderr, "xnu-audio-sink: queued %u frames, corr %.6f, lat out/in %.1f/%.1f ms; underruns %lu, drops %lu, "
			"gaps %lu, jumps %lu, overflows %lu, cap pkts %lu (ovf %lu)\n",
			queued(s), s->corr, total_out_latency(s) * 1000.0 / RATE, total_in_latency(s) * 1000.0 / RATE,
			s->underruns, s->drops, s->gaps, s->jumps, s->overflows, s->cap_packets,
			atomic_load_explicit(&s->cap_overflows, memory_order_relaxed));
}

int main(int argc, char **argv)
{
	static struct sink s = { .fd = -1, .buffering = 1, .active = 1, .corr = 1.0, .ring_ema = TARGET, .qmin = UINT32_MAX };
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-v")) s.verbose = 1;
		else {
			fprintf(stderr, "usage: xnu-audio-sink [-v]\n");
			return 2;
		}
	}
	s.fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons(PORT) };
	int one = 1, size = 1 << 20;
	setsockopt(s.fd, IPPROTO_IP, IP_FREEBIND, &one, sizeof one);	/* the link may not be up yet */
	setsockopt(s.fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof size);
	setsockopt(s.fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof size);
	if (s.fd < 0 || inet_pton(AF_INET, ADDR, &sa.sin_addr) != 1 || bind(s.fd, (struct sockaddr *)&sa, sizeof sa) < 0) {
		fprintf(stderr, "xnu-audio-sink: bind %s:%d: %s\n", ADDR, PORT, strerror(errno));
		return 1;
	}

	pw_init(&argc, &argv);
	s.loop = pw_main_loop_new(NULL);
	struct pw_loop *l = pw_main_loop_get_loop(s.loop);
	s.pwl = l;
	pw_loop_add_signal(l, SIGINT, on_signal, &s);
	pw_loop_add_signal(l, SIGTERM, on_signal, &s);

	/* 1. Playback stream (guest -> host speakers) */
	s.stream = pw_stream_new_simple(l, "xnulinux",
		pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Playback",
				  PW_KEY_MEDIA_ROLE, "Music", PW_KEY_APP_NAME, "macOS (xnulinux)",
				  PW_KEY_NODE_NAME, "xnulinux", PW_KEY_NODE_DESCRIPTION, "macOS (xnulinux)",
				  PW_KEY_NODE_LATENCY, LATENCY, NULL),
		&stream_events, &s);
	uint8_t pod[1024];
	struct spa_pod_builder bld = SPA_POD_BUILDER_INIT(pod, sizeof pod);
	const struct spa_pod *params[1];
	params[0] = spa_format_audio_raw_build(&bld, SPA_PARAM_EnumFormat,
		&SPA_AUDIO_INFO_RAW_INIT(.format = SPA_AUDIO_FORMAT_S16_LE, .channels = CHANNELS, .rate = RATE,
					 .position = { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR }));
	if (pw_stream_connect(s.stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
			      PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS, params, 1) < 0) {
		fprintf(stderr, "xnu-audio-sink: cannot connect playback stream to PipeWire\n");
		return 1;
	}

	/* 2. Capture stream (host microphone -> guest), starts INACTIVE until macOS opens input */
	s.cap_event = pw_loop_add_event(l, on_cap_ready, &s);
	s.cap_stream = pw_stream_new_simple(l, "xnulinux-mic",
		pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture",
				  PW_KEY_MEDIA_ROLE, "Communication", PW_KEY_APP_NAME, "macOS (xnulinux)",
				  PW_KEY_NODE_NAME, "xnulinux-mic", PW_KEY_NODE_DESCRIPTION, "macOS (xnulinux) Mic",
				  PW_KEY_NODE_LATENCY, LATENCY, NULL),
		&cap_stream_events, &s);
	uint8_t cpod[1024];
	struct spa_pod_builder cbld = SPA_POD_BUILDER_INIT(cpod, sizeof cpod);
	const struct spa_pod *cparams[1];
	cparams[0] = spa_format_audio_raw_build(&cbld, SPA_PARAM_EnumFormat,
		&SPA_AUDIO_INFO_RAW_INIT(.format = SPA_AUDIO_FORMAT_S16_LE, .channels = CHANNELS, .rate = RATE,
					 .position = { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR }));
	if (!s.cap_stream ||
	    pw_stream_connect(s.cap_stream, PW_DIRECTION_INPUT, PW_ID_ANY,
			      PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
			      PW_STREAM_FLAG_RT_PROCESS | PW_STREAM_FLAG_INACTIVE, cparams, 1) < 0) {
		fprintf(stderr, "xnu-audio-sink: warning: capture stream unavailable; playback only\n");
		if (s.cap_stream) { pw_stream_destroy(s.cap_stream); s.cap_stream = NULL; }
	}

	clock_gettime(CLOCK_MONOTONIC, &s.last_data);
	pw_loop_add_io(l, s.fd, SPA_IO_IN, false, on_packet, &s);
	struct spa_source *timer = pw_loop_add_timer(l, on_timer, &s);
	struct timespec every = { 1, 0 };
	pw_loop_update_timer(l, timer, &every, &every, false);
	if (s.verbose) fprintf(stderr, "xnu-audio-sink: listening on %s:%d (playback + on-demand mic + latency)\n", ADDR, PORT);

	pw_main_loop_run(s.loop);
	if (s.cap_stream) pw_stream_destroy(s.cap_stream);
	pw_stream_destroy(s.stream);
	pw_main_loop_destroy(s.loop);
	pw_deinit();
	return 0;
}
