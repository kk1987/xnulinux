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
// - XAV1 (bidirectional): real-time volume and mute sync between macOS ("xnulinux Speakers" / "xnulinux Microphone")
//   and PipeWire's default audio sink/source (tracking WirePlumber's "default" metadata and Device Route / Node Props).
//
// Build: cc -O2 -Wall -Wextra -o xnu-audio-sink xnu-audio-sink.c $(pkg-config --cflags --libs libpipewire-0.3) -lm
// Run as the user whose PipeWire session is to play/record it (xnu-audio-sink.service, a user unit).
#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <pipewire/extensions/metadata.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/props.h>
#include <spa/param/route.h>
#include <spa/pod/builder.h>
#include <spa/pod/parser.h>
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
#define MAGIC_VOL	0x31564158u		/* "XAV1": bidirectional volume & mute sync */
#define VOL_FLAG_QUERY	(1u << 0)		/* guest -> host: hello/keepalive, ask for host state */
#define VOL_FLAG_OUT_VOL  (1u << 1)
#define VOL_FLAG_OUT_MUTE (1u << 2)
#define VOL_FLAG_IN_VOL   (1u << 3)
#define VOL_FLAG_IN_MUTE  (1u << 4)
#define VOL_FLAG_REPLY	(1u << 5)		/* host -> guest: reply to periodic query (not spontaneous change) */
#define MAX_NODES	64
#define MAX_DEVICES	32
#define MAX_CH		16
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
struct vol_packet {
	uint32_t magic, flags, seq, reserved;
	float out_vol;
	uint32_t out_mute;
	float in_vol;
	uint32_t in_mute;
};

struct pw_node_rec {
	uint32_t id;
	uint32_t device_id;
	int card_profile_device;
	uint32_t channels;
	int is_source;
	char name[256];
};

struct sink;

struct pw_target {
	struct sink *s;
	int is_source;
	char want_name[256];
	uint32_t node_id;
	uint32_t device_id;
	int card_profile_device;
	uint32_t channels;
	struct pw_proxy *node_proxy;
	struct spa_hook node_listener;
	struct pw_proxy *dev_proxy;
	struct spa_hook dev_listener;
	int has_route;
	int32_t route_index;
	int valid;
	float ui_vol;		/* [0.0, 1.0] cubic UI scalar (matches wpctl / KDE) */
	int mute;		/* 0 or 1 */
	/* what the guest was last told or told us, to push only real changes (and catch up after a guest write) */
	float guest_vol;
	int guest_mute;
	int guest_vol_known, guest_mute_known;
	int has_wrote_vol, has_wrote_mute;
	struct timespec wrote_vol_ts, wrote_mute_ts;	/* the last guest write of each, applied to PipeWire */
};

struct sink {
	struct pw_main_loop *loop;
	struct pw_loop *pwl;
	struct pw_context *ctx;
	struct pw_core *core;
	struct spa_hook core_listener;
	struct pw_registry *registry;
	struct spa_hook reg_listener;
	struct pw_metadata *meta;
	struct spa_hook meta_listener;
	uint32_t meta_id;
	struct pw_node_rec nodes[MAX_NODES];
	int n_nodes;
	uint32_t devices[MAX_DEVICES];
	int n_devices;
	struct pw_target out_target;
	struct pw_target in_target;
	struct sockaddr_in ctrl_peer;
	int have_ctrl_peer;
	uint32_t vol_seq;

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

/* ---- PipeWire default sink/source volume & mute bidirectional sync (XAV1) ---- */

static float clamp01(float v) { return !(v > 0.0f) ? 0.0f : v > 1.0f ? 1.0f : v; }	/* NaN: 0 */

static void send_vol_to(struct sink *s, const struct sockaddr_in *peer, uint32_t flags)
{
	if (!peer) return;
	uint32_t valid_flags = 0;
	if (s->out_target.valid) valid_flags |= (flags & (VOL_FLAG_OUT_VOL | VOL_FLAG_OUT_MUTE));
	if (s->in_target.valid) valid_flags |= (flags & (VOL_FLAG_IN_VOL | VOL_FLAG_IN_MUTE));
	if (!valid_flags) return;
	valid_flags |= (flags & VOL_FLAG_REPLY);
	struct vol_packet vp = {
		.magic = MAGIC_VOL,
		.flags = valid_flags,
		.seq = ++s->vol_seq,
		.reserved = 0,
		.out_vol = s->out_target.ui_vol,
		.out_mute = (uint32_t)(s->out_target.mute ? 1 : 0),
		.in_vol = s->in_target.ui_vol,
		.in_mute = (uint32_t)(s->in_target.mute ? 1 : 0),
	};
	(void)sendto(s->fd, &vp, sizeof vp, 0, (const struct sockaddr *)peer, sizeof *peer);
	if (valid_flags & VOL_FLAG_OUT_VOL) s->out_target.guest_vol = vp.out_vol, s->out_target.guest_vol_known = 1;
	if (valid_flags & VOL_FLAG_OUT_MUTE) s->out_target.guest_mute = (int)vp.out_mute, s->out_target.guest_mute_known = 1;
	if (valid_flags & VOL_FLAG_IN_VOL) s->in_target.guest_vol = vp.in_vol, s->in_target.guest_vol_known = 1;
	if (valid_flags & VOL_FLAG_IN_MUTE) s->in_target.guest_mute = (int)vp.in_mute, s->in_target.guest_mute_known = 1;
}

static int parse_json_name(const char *json, char *out, size_t outsz)
{
	if (!json || !outsz) return 0;
	const char *p = strstr(json, "\"name\"");
	if (!p) return 0;
	p += 6;
	while (*p == ' ' || *p == '\t' || *p == ':' || *p == '\r' || *p == '\n') p++;
	if (*p != '"') return 0;
	p++;
	size_t n = 0;
	while (*p && *p != '"' && n + 1 < outsz) {
		if (*p == '\\' && p[1]) p++;
		out[n++] = *p++;
	}
	out[n] = '\0';
	return n > 0;
}

static void parse_props_pod(const struct spa_pod *pod, int *got_mute, int *mute,
			    int *got_vol, float *linear_vol, uint32_t *n_ch)
{
	if (!pod || !spa_pod_is_object(pod)) return;
	const struct spa_pod_object *obj = (const struct spa_pod_object *)pod;
	const struct spa_pod_prop *prop;
	int have_ch_vol = 0;
	float fallback_vol = 1.0f;
	int have_fallback = 0;

	SPA_POD_OBJECT_FOREACH(obj, prop) {
		if (prop->key == SPA_PROP_mute) {
			bool b = false;
			if (spa_pod_get_bool(&prop->value, &b) == 0) {
				*got_mute = 1;
				*mute = b ? 1 : 0;
			}
		} else if (prop->key == SPA_PROP_channelVolumes) {
			uint32_t n = 0;
			const float *vals = spa_pod_get_array(&prop->value, &n);
			if (vals && n > 0 && SPA_POD_ARRAY_VALUE_TYPE(&prop->value) == SPA_TYPE_Float) {
				float mx = 0.0f;
				for (uint32_t i = 0; i < n; i++)
					if (vals[i] > mx) mx = vals[i];
				have_ch_vol = 1;
				*got_vol = 1;
				*linear_vol = mx;
				if (n_ch) *n_ch = n;
			}
		} else if (prop->key == SPA_PROP_volume) {
			float v = 1.0f;
			if (spa_pod_get_float(&prop->value, &v) == 0) {
				have_fallback = 1;
				fallback_vol = v;
			}
		}
	}
	if (!have_ch_vol && have_fallback) {
		*got_vol = 1;
		*linear_vol = fallback_vol;
	}
}

#define GUEST_WRITE_MS	400.0	/* after a guest write, PipeWire reports the drag's older steps for a while */

/*
 * Tell the guest what it does not have yet. Within GUEST_WRITE_MS of a guest write of a field, PipeWire's events
 * for it are the guest's own earlier steps on their way back (a slider drag sends many): they are not pushed, and
 * the 1 Hz timer pushes whatever then still differs from what the guest last sent.
 */
static void target_push(struct pw_target *t)
{
	struct sink *s = t->s;
	if (!t->valid || !s->have_ctrl_peer) return;
	uint32_t flags = 0;
	if (!(t->has_wrote_vol && ms_since(&t->wrote_vol_ts) < GUEST_WRITE_MS) &&
	    (!t->guest_vol_known || fabsf(t->ui_vol - t->guest_vol) > 0.002f))
		flags |= t->is_source ? VOL_FLAG_IN_VOL : VOL_FLAG_OUT_VOL;
	if (!(t->has_wrote_mute && ms_since(&t->wrote_mute_ts) < GUEST_WRITE_MS) &&
	    (!t->guest_mute_known || t->mute != t->guest_mute))
		flags |= t->is_source ? VOL_FLAG_IN_MUTE : VOL_FLAG_OUT_MUTE;
	if (!flags) return;
	send_vol_to(s, &s->ctrl_peer, flags);
	if (s->verbose)
		fprintf(stderr, "xnu-audio-sink: sync host->guest %s vol=%.2f mute=%d\n",
			t->is_source ? "mic" : "spk", t->ui_vol, t->mute);
}

static void target_apply_observed(struct pw_target *t, int got_mute, int mute, int got_vol, float linear_vol, uint32_t n_ch)
{
	if (n_ch > 0 && n_ch <= MAX_CH) t->channels = n_ch;
	if (got_vol) t->ui_vol = clamp01(cbrtf(clamp01(linear_vol)));
	if (got_mute) t->mute = mute ? 1 : 0;
	if (got_vol || got_mute) t->valid = 1;
	target_push(t);
}

static void on_node_param(void *data, int seq, uint32_t id, uint32_t index, uint32_t next, const struct spa_pod *param)
{
	struct pw_target *t = data;
	(void)seq, (void)index, (void)next;
	if (id != SPA_PARAM_Props || !param) return;
	int got_mute = 0, mute = 0, got_vol = 0;
	float lin = 1.0f;
	uint32_t n_ch = 0;
	parse_props_pod(param, &got_mute, &mute, &got_vol, &lin, &n_ch);
	target_apply_observed(t, got_mute, mute, got_vol, lin, n_ch);
}

static void on_dev_param(void *data, int seq, uint32_t id, uint32_t index, uint32_t next, const struct spa_pod *param);
static const struct pw_device_events target_dev_events;
static int has_device_id(struct sink *s, uint32_t id);

static void target_bind_device(struct pw_target *t)
{
	struct sink *s = t->s;
	if (t->dev_proxy || t->device_id == PW_ID_ANY || t->card_profile_device < 0) return;
	if (!s->registry || !has_device_id(s, t->device_id)) return;
	t->dev_proxy = pw_registry_bind(s->registry, t->device_id, PW_TYPE_INTERFACE_Device, PW_VERSION_DEVICE, 0);
	if (t->dev_proxy) {
		uint32_t rid = SPA_PARAM_Route;
		pw_proxy_add_object_listener(t->dev_proxy, &t->dev_listener, &target_dev_events, t);
		pw_device_subscribe_params((struct pw_device *)t->dev_proxy, &rid, 1);
		pw_device_enum_params((struct pw_device *)t->dev_proxy, 0, SPA_PARAM_Route, 0, UINT32_MAX, NULL);
		if (s->verbose)
			fprintf(stderr, "xnu-audio-sink: bound device route for %s: dev %u card.profile.device %d\n",
				t->is_source ? "source" : "sink", t->device_id, t->card_profile_device);
	}
}

static void on_node_info(void *data, const struct pw_node_info *info)
{
	struct pw_target *t = data;
	if (!info) return;
	if (info->props) {
		const char *did = spa_dict_lookup(info->props, PW_KEY_DEVICE_ID);
		const char *cpd = spa_dict_lookup(info->props, "card.profile.device");
		const char *ch = spa_dict_lookup(info->props, PW_KEY_AUDIO_CHANNELS);
		if (did) t->device_id = (uint32_t)strtoul(did, NULL, 10);
		if (cpd) t->card_profile_device = atoi(cpd);
		if (ch) {
			uint32_t n = (uint32_t)atoi(ch);
			if (n > 0 && n <= MAX_CH) t->channels = n;
		}
		target_bind_device(t);
	}
	if ((info->change_mask & PW_NODE_CHANGE_MASK_PARAMS) && t->node_proxy) {
		for (uint32_t i = 0; i < info->n_params; i++) {
			if (info->params[i].id == SPA_PARAM_Props && (info->params[i].flags & SPA_PARAM_INFO_READ))
				pw_node_enum_params((struct pw_node *)t->node_proxy, 0, SPA_PARAM_Props, 0, UINT32_MAX, NULL);
		}
	}
}

static const struct pw_node_events target_node_events = {
	PW_VERSION_NODE_EVENTS,
	.info = on_node_info,
	.param = on_node_param,
};

static void on_dev_param(void *data, int seq, uint32_t id, uint32_t index, uint32_t next, const struct spa_pod *param)
{
	struct pw_target *t = data;
	(void)seq, (void)index, (void)next;
	if (id != SPA_PARAM_Route || !param) return;
	int32_t r_idx = -1, r_dev = -1;
	const struct spa_pod *props = NULL;
	if (spa_pod_parse_object(param, SPA_TYPE_OBJECT_ParamRoute, NULL,
				 SPA_PARAM_ROUTE_index, SPA_POD_OPT_Int(&r_idx),
				 SPA_PARAM_ROUTE_device, SPA_POD_OPT_Int(&r_dev),
				 SPA_PARAM_ROUTE_props, SPA_POD_OPT_Pod(&props)) < 0)
		return;
	if (r_idx < 0 || r_dev != t->card_profile_device) return;
	t->has_route = 1;
	t->route_index = r_idx;
	if (!props) return;
	int got_mute = 0, mute = 0, got_vol = 0;
	float lin = 1.0f;
	uint32_t n_ch = 0;
	parse_props_pod(props, &got_mute, &mute, &got_vol, &lin, &n_ch);
	target_apply_observed(t, got_mute, mute, got_vol, lin, n_ch);
}

static void on_dev_info(void *data, const struct pw_device_info *info)
{
	struct pw_target *t = data;
	if (!info || !t->dev_proxy) return;
	if (info->change_mask & PW_DEVICE_CHANGE_MASK_PARAMS) {
		for (uint32_t i = 0; i < info->n_params; i++) {
			if (info->params[i].id == SPA_PARAM_Route && (info->params[i].flags & SPA_PARAM_INFO_READ))
				pw_device_enum_params((struct pw_device *)t->dev_proxy, 0, SPA_PARAM_Route, 0, UINT32_MAX, NULL);
		}
	}
}

static const struct pw_device_events target_dev_events = {
	PW_VERSION_DEVICE_EVENTS,
	.info = on_dev_info,
	.param = on_dev_param,
};

static void target_unbind(struct pw_target *t)
{
	if (t->node_proxy) {
		spa_hook_remove(&t->node_listener);
		pw_proxy_destroy(t->node_proxy);
		t->node_proxy = NULL;
	}
	if (t->dev_proxy) {
		spa_hook_remove(&t->dev_listener);
		pw_proxy_destroy(t->dev_proxy);
		t->dev_proxy = NULL;
	}
	t->node_id = PW_ID_ANY;
	t->device_id = PW_ID_ANY;
	t->card_profile_device = -1;
	t->has_route = 0;
	t->route_index = -1;
	t->valid = 0;
}

/* the device went away before (or without) its node: stop writing Routes to a dead proxy, use node Props */
static void target_drop_device(struct pw_target *t)
{
	if (t->dev_proxy) {
		spa_hook_remove(&t->dev_listener);
		pw_proxy_destroy(t->dev_proxy);
		t->dev_proxy = NULL;
	}
	t->has_route = 0;
	t->route_index = -1;
}

static int has_device_id(struct sink *s, uint32_t id)
{
	for (int i = 0; i < s->n_devices; i++)
		if (s->devices[i] == id) return 1;
	return 0;
}

static void target_rebind(struct pw_target *t)
{
	struct sink *s = t->s;
	if (!s->registry || !t->want_name[0]) return;
	struct pw_node_rec *rec = NULL;
	for (int i = 0; i < s->n_nodes; i++) {
		if (s->nodes[i].is_source == t->is_source && !strcmp(s->nodes[i].name, t->want_name)) {
			rec = &s->nodes[i];
			break;
		}
	}
	if (!rec) {
		if (t->node_proxy) target_unbind(t);
		return;
	}
	if (t->node_proxy && t->node_id == rec->id) {
		target_bind_device(t);
		return;
	}

	target_unbind(t);
	t->node_id = rec->id;
	t->device_id = rec->device_id;
	t->card_profile_device = rec->card_profile_device;
	t->channels = rec->channels ? rec->channels : CHANNELS;
	if (t->channels > MAX_CH) t->channels = MAX_CH;

	t->node_proxy = pw_registry_bind(s->registry, rec->id, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0);
	if (t->node_proxy) {
		uint32_t pid = SPA_PARAM_Props;
		pw_proxy_add_object_listener(t->node_proxy, &t->node_listener, &target_node_events, t);
		pw_node_subscribe_params((struct pw_node *)t->node_proxy, &pid, 1);
		pw_node_enum_params((struct pw_node *)t->node_proxy, 0, SPA_PARAM_Props, 0, UINT32_MAX, NULL);
	}
	target_bind_device(t);
	if (s->verbose)
		fprintf(stderr, "xnu-audio-sink: tracking default %s: %s (node %u, dev %u/%d)\n",
			t->is_source ? "source" : "sink", rec->name, rec->id, rec->device_id, rec->card_profile_device);
}

static void target_set_from_guest(struct pw_target *t, int set_vol, float ui_vol, int set_mute, int mute)
{
	if (!set_vol && !set_mute) return;
	if (!t->node_proxy && !t->dev_proxy) return;

	uint32_t nch = t->channels ? t->channels : CHANNELS;
	if (nch > MAX_CH) nch = MAX_CH;
	float vols[MAX_CH];
	if (set_vol) {
		ui_vol = clamp01(ui_vol);
		float lin = ui_vol * ui_vol * ui_vol;
		for (uint32_t i = 0; i < nch; i++) vols[i] = lin;
		t->ui_vol = ui_vol;
		t->guest_vol = ui_vol;
		t->guest_vol_known = 1;
		t->has_wrote_vol = 1;
		clock_gettime(CLOCK_MONOTONIC, &t->wrote_vol_ts);
	}
	if (set_mute) {
		mute = mute ? 1 : 0;
		t->mute = mute;
		t->guest_mute = mute;
		t->guest_mute_known = 1;
		t->has_wrote_mute = 1;
		clock_gettime(CLOCK_MONOTONIC, &t->wrote_mute_ts);
	}
	t->valid = 1;

	uint8_t buf[512];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
	if (t->has_route && t->dev_proxy) {
		struct spa_pod_frame f[2];
		spa_pod_builder_push_object(&b, &f[0], SPA_TYPE_OBJECT_ParamRoute, SPA_PARAM_Route);
		spa_pod_builder_add(&b,
			SPA_PARAM_ROUTE_index, SPA_POD_Int(t->route_index),
			SPA_PARAM_ROUTE_device, SPA_POD_Int(t->card_profile_device),
			SPA_PARAM_ROUTE_save, SPA_POD_Bool(true), 0);
		spa_pod_builder_prop(&b, SPA_PARAM_ROUTE_props, 0);
		spa_pod_builder_push_object(&b, &f[1], SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
		if (set_mute)
			spa_pod_builder_add(&b, SPA_PROP_mute, SPA_POD_Bool(mute != 0), 0);
		if (set_vol)
			spa_pod_builder_add(&b, SPA_PROP_channelVolumes,
					    SPA_POD_Array(sizeof(float), SPA_TYPE_Float, nch, vols), 0);
		spa_pod_builder_pop(&b, &f[1]);
		const struct spa_pod *pod = spa_pod_builder_pop(&b, &f[0]);
		pw_device_set_param((struct pw_device *)t->dev_proxy, SPA_PARAM_Route, 0, pod);
	} else if (t->node_proxy) {
		struct spa_pod_frame f;
		spa_pod_builder_push_object(&b, &f, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
		if (set_mute)
			spa_pod_builder_add(&b, SPA_PROP_mute, SPA_POD_Bool(mute != 0), 0);
		if (set_vol)
			spa_pod_builder_add(&b, SPA_PROP_channelVolumes,
					    SPA_POD_Array(sizeof(float), SPA_TYPE_Float, nch, vols), 0);
		const struct spa_pod *pod = spa_pod_builder_pop(&b, &f);
		pw_node_set_param((struct pw_node *)t->node_proxy, SPA_PARAM_Props, 0, pod);
	}
	if (t->s->verbose)
		fprintf(stderr, "xnu-audio-sink: sync guest->host %s%s%s (vol=%.2f mute=%d via %s)\n",
			t->is_source ? "mic" : "spk", set_vol ? " vol" : "", set_mute ? " mute" : "",
			t->ui_vol, t->mute, (t->has_route && t->dev_proxy) ? "route" : "node");
}

static int on_meta_property(void *data, uint32_t subject, const char *key, const char *type, const char *value)
{
	struct sink *s = data;
	(void)subject, (void)type;
	if (!key || !value) return 0;
	char name[256];
	if (!strcmp(key, "default.audio.sink") && parse_json_name(value, name, sizeof name)) {
		if (strcmp(s->out_target.want_name, name) != 0) {
			snprintf(s->out_target.want_name, sizeof s->out_target.want_name, "%s", name);
			target_rebind(&s->out_target);
		}
	} else if (!strcmp(key, "default.audio.source") && parse_json_name(value, name, sizeof name)) {
		if (strcmp(s->in_target.want_name, name) != 0) {
			snprintf(s->in_target.want_name, sizeof s->in_target.want_name, "%s", name);
			target_rebind(&s->in_target);
		}
	}
	return 0;
}

static const struct pw_metadata_events meta_events = {
	PW_VERSION_METADATA_EVENTS,
	.property = on_meta_property,
};

static void on_reg_global(void *data, uint32_t id, uint32_t permissions, const char *type, uint32_t version,
			  const struct spa_dict *props)
{
	struct sink *s = data;
	(void)permissions, (void)version;
	if (!props) return;
	if (!strcmp(type, PW_TYPE_INTERFACE_Metadata)) {
		const char *mname = spa_dict_lookup(props, PW_KEY_METADATA_NAME);
		if (mname && !strcmp(mname, "default") && !s->meta) {
			s->meta = pw_registry_bind(s->registry, id, PW_TYPE_INTERFACE_Metadata, PW_VERSION_METADATA, 0);
			if (s->meta) {
				s->meta_id = id;
				pw_metadata_add_listener(s->meta, &s->meta_listener, &meta_events, s);
			}
		}
		return;
	}
	if (!strcmp(type, PW_TYPE_INTERFACE_Device)) {
		if (s->n_devices < MAX_DEVICES) {
			s->devices[s->n_devices++] = id;
			target_rebind(&s->out_target);
			target_rebind(&s->in_target);
		}
		return;
	}
	if (!strcmp(type, PW_TYPE_INTERFACE_Node)) {
		const char *mc = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
		const char *name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
		if (!mc || !name) return;
		int is_source = -1;
		if (!strcmp(mc, "Audio/Sink")) is_source = 0;
		else if (!strcmp(mc, "Audio/Source")) is_source = 1;
		else return;
		if (s->n_nodes >= MAX_NODES) return;
		struct pw_node_rec *r = &s->nodes[s->n_nodes++];
		memset(r, 0, sizeof *r);
		r->id = id;
		r->is_source = is_source;
		snprintf(r->name, sizeof r->name, "%s", name);
		const char *did = spa_dict_lookup(props, PW_KEY_DEVICE_ID);
		r->device_id = did ? (uint32_t)strtoul(did, NULL, 10) : PW_ID_ANY;
		const char *cpd = spa_dict_lookup(props, "card.profile.device");
		r->card_profile_device = cpd ? atoi(cpd) : -1;
		const char *ch = spa_dict_lookup(props, PW_KEY_AUDIO_CHANNELS);
		r->channels = ch ? (uint32_t)atoi(ch) : CHANNELS;
		if (!r->channels || r->channels > MAX_CH) r->channels = CHANNELS;
		target_rebind(is_source ? &s->in_target : &s->out_target);
	}
}

static void on_reg_global_remove(void *data, uint32_t id)
{
	struct sink *s = data;
	if (s->meta && id == s->meta_id) {
		spa_hook_remove(&s->meta_listener);
		pw_proxy_destroy((struct pw_proxy *)s->meta);
		s->meta = NULL;
		s->meta_id = PW_ID_ANY;
		return;
	}
	for (int i = 0; i < s->n_devices; i++) {
		if (s->devices[i] == id) {
			s->devices[i] = s->devices[--s->n_devices];
			if (s->out_target.device_id == id) target_drop_device(&s->out_target);
			if (s->in_target.device_id == id) target_drop_device(&s->in_target);
			return;
		}
	}
	for (int i = 0; i < s->n_nodes; i++) {
		if (s->nodes[i].id == id) {
			int is_src = s->nodes[i].is_source;
			s->nodes[i] = s->nodes[--s->n_nodes];
			if (!is_src && s->out_target.node_id == id) target_rebind(&s->out_target);
			if (is_src && s->in_target.node_id == id) target_rebind(&s->in_target);
			return;
		}
	}
}

static const struct pw_registry_events reg_events = {
	PW_VERSION_REGISTRY_EVENTS,
	.global = on_reg_global,
	.global_remove = on_reg_global_remove,
};

static void on_core_error(void *data, uint32_t id, int seq, int res, const char *message)
{
	struct sink *s = data;
	(void)seq;
	if (id == PW_ID_CORE && res == -EPIPE) {
		fprintf(stderr, "xnu-audio-sink: PipeWire disconnected: %s\n", message ? message : "");
		pw_main_loop_quit(s->loop);
	}
}

static const struct pw_core_events core_events = {
	PW_VERSION_CORE_EVENTS,
	.error = on_core_error,
};

static void set_active(struct sink *s, int on)
{
	if (s->active == on) return;
	s->active = on;
	pw_stream_set_active(s->stream, on);
	if (on) {
		s->ring_ema = TARGET;
		if (s->have_play_peer) send_latency_to(s, &s->play_peer);
	}
	if (s->verbose)	/* the totals so far: what a run did is the difference between its two lines (tests/sound) */
		fprintf(stderr, "xnu-audio-sink: playback %s (totals: underruns %lu, drops %lu, gaps %lu, jumps %lu, "
			"overflows %lu)\n", on ? "active" : "idle", s->underruns, s->drops, s->gaps, s->jumps, s->overflows);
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

		if (magic == MAGIC_VOL && (size_t)n == sizeof(struct vol_packet)) {
			struct vol_packet vp;
			memcpy(&vp, buf, sizeof vp);
			if (!s->have_ctrl_peer || s->ctrl_peer.sin_addr.s_addr != peer.sin_addr.s_addr ||
			    s->ctrl_peer.sin_port != peer.sin_port) {	/* a new plug-in instance: it has its own values */
				s->out_target.guest_vol_known = s->out_target.guest_mute_known = 0;
				s->in_target.guest_vol_known = s->in_target.guest_mute_known = 0;
			}
			s->ctrl_peer = peer;
			s->have_ctrl_peer = 1;
			if (vp.flags & (VOL_FLAG_OUT_VOL | VOL_FLAG_OUT_MUTE))
				target_set_from_guest(&s->out_target,
						      (vp.flags & VOL_FLAG_OUT_VOL) != 0, vp.out_vol,
						      (vp.flags & VOL_FLAG_OUT_MUTE) != 0, vp.out_mute != 0);
			if (vp.flags & (VOL_FLAG_IN_VOL | VOL_FLAG_IN_MUTE))
				target_set_from_guest(&s->in_target,
						      (vp.flags & VOL_FLAG_IN_VOL) != 0, vp.in_vol,
						      (vp.flags & VOL_FLAG_IN_MUTE) != 0, vp.in_mute != 0);
			if (vp.flags & VOL_FLAG_QUERY)
				send_vol_to(s, &s->ctrl_peer,
					    VOL_FLAG_OUT_VOL | VOL_FLAG_OUT_MUTE | VOL_FLAG_IN_VOL | VOL_FLAG_IN_MUTE | VOL_FLAG_REPLY);
			continue;
		}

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
	/* volume/mute the guest missed while its own writes were coming back from PipeWire */
	target_push(&s->out_target);
	target_push(&s->in_target);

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
	static struct sink s = {
		.fd = -1, .meta_id = PW_ID_ANY, .buffering = 1, .active = 1,
		.corr = 1.0, .ring_ema = TARGET, .qmin = UINT32_MAX,
	};
	s.out_target.s = &s;
	s.out_target.is_source = 0;
	s.out_target.node_id = PW_ID_ANY;
	s.out_target.device_id = PW_ID_ANY;
	s.out_target.card_profile_device = -1;
	s.out_target.ui_vol = 1.0f;
	s.in_target.s = &s;
	s.in_target.is_source = 1;
	s.in_target.node_id = PW_ID_ANY;
	s.in_target.device_id = PW_ID_ANY;
	s.in_target.card_profile_device = -1;
	s.in_target.ui_vol = 1.0f;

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

	s.ctx = pw_context_new(l, NULL, 0);
	s.core = s.ctx ? pw_context_connect(s.ctx, NULL, 0) : NULL;
	if (!s.core) {
		fprintf(stderr, "xnu-audio-sink: cannot connect to PipeWire\n");
		return 1;
	}
	pw_core_add_listener(s.core, &s.core_listener, &core_events, &s);
	s.registry = pw_core_get_registry(s.core, PW_VERSION_REGISTRY, 0);
	if (s.registry)
		pw_registry_add_listener(s.registry, &s.reg_listener, &reg_events, &s);

	/* 1. Playback stream (guest -> host speakers) */
	s.stream = pw_stream_new(s.core, "xnulinux",
		pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Playback",
				  PW_KEY_MEDIA_ROLE, "Music", PW_KEY_APP_NAME, "macOS (xnulinux)",
				  PW_KEY_NODE_NAME, "xnulinux-udp", PW_KEY_NODE_DESCRIPTION, "macOS (xnulinux, UDP)",
				  PW_KEY_NODE_LATENCY, LATENCY, NULL));
	if (s.stream) {
		static struct spa_hook stream_listener;
		pw_stream_add_listener(s.stream, &stream_listener, &stream_events, &s);
	}
	uint8_t pod[1024];
	struct spa_pod_builder bld = SPA_POD_BUILDER_INIT(pod, sizeof pod);
	const struct spa_pod *params[1];
	params[0] = spa_format_audio_raw_build(&bld, SPA_PARAM_EnumFormat,
		&SPA_AUDIO_INFO_RAW_INIT(.format = SPA_AUDIO_FORMAT_S16_LE, .channels = CHANNELS, .rate = RATE,
					 .position = { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR }));
	if (!s.stream ||
	    pw_stream_connect(s.stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
			      PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS, params, 1) < 0) {
		fprintf(stderr, "xnu-audio-sink: cannot connect playback stream to PipeWire\n");
		return 1;
	}

	/* 2. Capture stream (host microphone -> guest), starts INACTIVE until macOS opens input */
	s.cap_event = pw_loop_add_event(l, on_cap_ready, &s);
	s.cap_stream = pw_stream_new(s.core, "xnulinux-mic",
		pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture",
				  PW_KEY_MEDIA_ROLE, "Communication", PW_KEY_APP_NAME, "macOS (xnulinux)",
				  PW_KEY_NODE_NAME, "xnulinux-udp-mic", PW_KEY_NODE_DESCRIPTION, "macOS (xnulinux, UDP) Mic",
				  PW_KEY_NODE_LATENCY, LATENCY, NULL));
	if (s.cap_stream) {
		static struct spa_hook cap_stream_listener;
		pw_stream_add_listener(s.cap_stream, &cap_stream_listener, &cap_stream_events, &s);
	}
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
	if (s.verbose)
		fprintf(stderr, "xnu-audio-sink: listening on %s:%d (playback + on-demand mic + latency + volume sync)\n",
			ADDR, PORT);

	pw_main_loop_run(s.loop);
	target_unbind(&s.out_target);
	target_unbind(&s.in_target);
	if (s.meta) {
		spa_hook_remove(&s.meta_listener);
		pw_proxy_destroy((struct pw_proxy *)s.meta);
	}
	if (s.registry) {
		spa_hook_remove(&s.reg_listener);
		pw_proxy_destroy((struct pw_proxy *)s.registry);
	}
	if (s.cap_stream) pw_stream_destroy(s.cap_stream);
	pw_stream_destroy(s.stream);
	spa_hook_remove(&s.core_listener);
	pw_core_disconnect(s.core);
	pw_context_destroy(s.ctx);
	pw_main_loop_destroy(s.loop);
	pw_deinit();
	return 0;
}
