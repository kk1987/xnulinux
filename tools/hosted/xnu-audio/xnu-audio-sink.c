// SPDX-License-Identifier: GPL-2.0-only
// xnu-audio-sink: plays the hosted macOS's sound (XnuAudio.driver) through PipeWire.
//
// The plug-in sends s16le stereo 48 kHz frames in UDP datagrams to 192.168.77.1:47130 (the host's end of the hosted
// Ethernet link; the address is bound with IP_FREEBIND, so the sink can start before the link is up). Each datagram
// is numbered and says which sample its first frame is. Datagrams that follow each other carry sound that does, whatever
// their sample times say: the HAL moves an IO cycle's sample time on when coreaudiod's IO thread wakes late (by tens to
// hundreds of frames), with nothing missing from what the applications play, and silence put there would be a click.
// Where datagrams are lost, the frames they had (the gap in the sample times, up to MAX_GAP) are played as silence.
// The plug-in sends each frame when it is due on its device's clock, so the
// stream comes steadily and the queue here can be short.
//
// The hosted system's clock is the CPU counter and PipeWire's is the sound card's crystal: they drift apart by tens of
// ppm. The sink keeps its queue near TARGET by trimming PipeWire's adaptive resampler (pw_stream_set_rate) with a DLL,
// as PipeWire's RTP receiver does, at its low bandwidth and within MAX_CORR (a faster loop turns the queue's jitter into
// audible pitch swings). A stall of the graph piles up frames: past TOO_MUCH they are dropped back to the target at
// once, so the sound stays where the plug-in's reported latency puts it. An empty queue means the hosted system stopped
// sending: the sink plays silence, waits for TARGET frames to start again, and after IDLE_MS without any deactivates the
// stream, so the sound card can suspend.
//
// Threads: datagrams are read in the main loop into a single-producer, single-consumer ring; the process callback runs
// in PipeWire's data thread (PW_STREAM_FLAG_RT_PROCESS), which needs realtime scheduling (rtkit) to keep its deadline
// while the hosted system keeps the CPUs busy. With -v: a line for each second with a stall, a gap, an underrun or a drop,
// and a summary every 10 s.
//
// Build: cc -O2 -Wall -o xnu-audio-sink xnu-audio-sink.c $(pkg-config --cflags --libs libpipewire-0.3) -lm
// Run as the user whose PipeWire session is to play it (xnu-audio-sink.service, a user unit).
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
#define MAGIC		0x31554158u		/* "XAU1" */
#define MAX_PACKET_FRAMES 4096
#define RING_FRAMES	RATE			/* 1 s */
#define TARGET		(RATE * 3 / 100)	/* 30 ms queued here, on top of PipeWire's quantum */
#define TOO_MUCH	(TARGET + RATE * 15 / 1000)	/* past 15 ms over the target (a stall of the graph): back to it */
#define MAX_ERROR	(RATE / 100)		/* the error the DLL sees, clamped to 10 ms */
#define MAX_CORR	0.0005			/* the rate it sets, within 500 ppm (under a cent) */
#define MAX_GAP		(RATE / 2)		/* a gap in the sample times filled with silence, at most */
#define IDLE_MS		3000
#define LATENCY		"480/48000"

struct packet_header { uint32_t magic, frames, seq, reserved; uint64_t sample; };

struct sink {
	struct pw_main_loop *loop;
	struct pw_stream *stream;
	int fd;
	unsigned char ring[RING_FRAMES * FRAME];
	_Atomic uint32_t head, tail;	/* bytes written (main loop) and read (process), free-running */
	uint64_t next;			/* the sample the next datagram should start at */
	uint32_t next_seq;
	int have_next;
	int buffering;			/* waiting for TARGET frames before playing */
	int active;
	struct timespec last_data, last_cycle, last_packet;
	struct spa_dll dll;
	uint32_t dll_period;
	double corr;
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

static double ms_since(const struct timespec *t)
{
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (now.tv_sec - t->tv_sec) * 1e3 + (now.tv_nsec - t->tv_nsec) / 1e6;
}

static void set_active(struct sink *s, int on)
{
	if (s->active == on) return;
	s->active = on;
	pw_stream_set_active(s->stream, on);
	if (s->verbose) fprintf(stderr, "xnu-audio-sink: %s\n", on ? "active" : "idle");
}

/* frames into the ring (NULL: silence); what does not fit is dropped (nothing drains it: PipeWire is stuck) */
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
		ssize_t n = recv(fd, buf, sizeof buf, 0);
		if (n < 0) {
			if (errno == EINTR) continue;
			return;	/* EAGAIN */
		}
		struct packet_header h;
		if ((size_t)n < sizeof h) continue;
		memcpy(&h, buf, sizeof h);
		if (h.magic != MAGIC || h.frames > MAX_PACKET_FRAMES || (size_t)n != sizeof h + (size_t)h.frames * FRAME) continue;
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

static const struct pw_stream_events stream_events = {
	PW_VERSION_STREAM_EVENTS,
	.process = on_process,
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
	if (s->verbose && s->active && (s->cycle_gap > 15 || s->packet_gap > 45 || s->underruns != s->ev_underruns ||
					s->drops != s->ev_drops || s->gaps != s->ev_gaps))
		fprintf(stderr, "xnu-audio-sink: event: queue %u-%u frames, cycle gap %.1f ms, datagram gap %.1f ms, "
			"underruns +%lu, drops +%lu, gaps +%lu\n", s->qmin == UINT32_MAX ? 0 : s->qmin, s->qmax, s->cycle_gap,
			s->packet_gap, s->underruns - s->ev_underruns, s->drops - s->ev_drops, s->gaps - s->ev_gaps);
	s->qmin = UINT32_MAX, s->qmax = 0, s->cycle_gap = s->packet_gap = 0;
	s->ev_underruns = s->underruns, s->ev_drops = s->drops, s->ev_gaps = s->gaps;
	if (s->verbose && s->active && ++s->ticks % 10 == 0)
		fprintf(stderr, "xnu-audio-sink: queued %u frames, corr %.6f; underruns %lu, drops %lu, gaps %lu, small jumps %lu, "
			"overflows %lu\n", queued(s), s->corr, s->underruns, s->drops, s->gaps, s->jumps, s->overflows);
}

int main(int argc, char **argv)
{
	static struct sink s = { .fd = -1, .buffering = 1, .active = 1, .corr = 1.0, .qmin = UINT32_MAX };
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
	if (s.fd < 0 || inet_pton(AF_INET, ADDR, &sa.sin_addr) != 1 || bind(s.fd, (struct sockaddr *)&sa, sizeof sa) < 0) {
		fprintf(stderr, "xnu-audio-sink: bind %s:%d: %s\n", ADDR, PORT, strerror(errno));
		return 1;
	}

	pw_init(&argc, &argv);
	s.loop = pw_main_loop_new(NULL);
	struct pw_loop *l = pw_main_loop_get_loop(s.loop);
	pw_loop_add_signal(l, SIGINT, on_signal, &s);
	pw_loop_add_signal(l, SIGTERM, on_signal, &s);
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
		fprintf(stderr, "xnu-audio-sink: cannot connect to PipeWire\n");
		return 1;
	}
	clock_gettime(CLOCK_MONOTONIC, &s.last_data);
	pw_loop_add_io(l, s.fd, SPA_IO_IN, false, on_packet, &s);
	struct spa_source *timer = pw_loop_add_timer(l, on_timer, &s);
	struct timespec every = { 1, 0 };
	pw_loop_update_timer(l, timer, &every, &every, false);
	if (s.verbose) fprintf(stderr, "xnu-audio-sink: listening on %s:%d\n", ADDR, PORT);

	pw_main_loop_run(s.loop);
	pw_stream_destroy(s.stream);
	pw_main_loop_destroy(s.loop);
	pw_deinit();
	return 0;
}
