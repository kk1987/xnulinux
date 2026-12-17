// SPDX-License-Identifier: GPL-2.0-only
// xnu-sound-sink: the hosted macOS's speakers and microphone (XnuAudio.driver) through this user's PipeWire.
//
// It maps the memory kexts/XnuShm shares (fki's /dev/xnu-shm, xnu-sound.h) and, in PipeWire's real-time callbacks:
// - plays the playback ring, kept TARGET (30 ms) behind the device by trimming PipeWire's resampler with a DLL
//   (within 500 ppm), so the sound card's clock follows the device's (the host's counter) without a skip;
// - while the hosted system records (mic_on, mic_beat), writes the default source's frames into the recording ring,
//   trimming the capture resampler the same way so the device's distance behind them stays where it started.
// Its main loop, every 50 ms:
// - beats (`beat`), so the device knows a sink is there;
// - keeps volume and mute in step both ways between the hosted system's devices and the default sink and source
//   (WirePlumber's "default" metadata, and the active device's Route or the node's Props);
// - reports what it measures of the latency both ways (pw_stream_get_time_n() and its own queue), once a second.
// The playback stream goes inactive IDLE_MS after the device stops writing, so the sound card can suspend; the capture
// stream is inactive (PW_STREAM_FLAG_INACTIVE: no microphone in use) except while something in macOS records.
//
// Build: make -C tools/hosted/xnu-sound xnu-sound-sink (libpipewire-0.3). Run as the user whose PipeWire plays it
// (xnu-sound-sink.service, a user unit); /dev/xnu-shm needs to be theirs (70-xnu-shm.rules).
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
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

#include "xnu-sound.h"

#define RATE		XNU_SOUND_RATE
#define CHANNELS	2
#define FRAME		(CHANNELS * 2)
#define DEV		"/dev/xnu-shm"
#define MAX_NODES	64
#define MAX_DEVICES	32
#define MAX_CH		16
#define TARGET		(RATE * 3 / 100)	/* playback: 30 ms queued in the ring, on top of PipeWire's quantum */
#define TOO_MUCH	(TARGET + RATE * 15 / 1000)	/* past 15 ms over the target (a stall of the graph): back to it */
#define MAX_ERROR	(RATE / 100)		/* the error a DLL sees, clamped to 10 ms */
#define MAX_CORR	0.0005			/* the rate it sets, within 500 ppm (under a cent) */
#define IDLE_MS		3000
#define MIC_IDLE_MS	2500			/* no mic_beat for this long: the device that asked is gone */
#define MIC_SETTLE	RATE			/* recording: what the device reads in its first second is not kept, */
#define MIC_LEARN	RATE			/* the distance averaged over the next second is */
#define TICK_MS		50
#define LATENCY		"480/48000"
#define TRACK_DECAY	20e-6		/* a track's line comes down this fast (20 ppm), to follow what it misses */
#define GUEST_WRITE_MS	400.0	/* after a guest write, PipeWire reports the drag's older steps for a while */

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


struct track {			/* see track_see() */
	double off, t;
	int ok;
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

	/* the shared memory: m while mapped and the device has written its magic (the RT callbacks read it) */
	const char *dev;			/* DEV, or a file of XNU_SOUND_BYTES to test with (-f) */
	int fd;
	struct spa_source *fd_source, *timer;
	struct xnu_sound *map;			/* mapped, maybe not yet the device's */
	struct xnu_sound *_Atomic m;
	struct xnu_sound *old_map;		/* a withdrawn mapping, unmapped once the RT callbacks are surely past it */
	struct timespec old_map_ts;
	uint32_t level_count;			/* host_out/host_in changes */
	uint64_t seen_guest_out, seen_guest_in;
	uint32_t mic_beat;
	struct timespec mic_beat_ts;
	uint64_t last_written;

	struct pw_stream *stream;
	struct pw_stream *cap_stream;

	/* playback (RT callback) */
	uint64_t taken, runs_seen, seen_written;
	struct track due;			/* the frame due, from the device's writes */
	int buffering;
	int active;
	struct timespec last_data, last_cycle;
	struct spa_dll dll;
	uint32_t dll_period;
	double corr;
	_Atomic uint32_t queue_now;
	double ring_ema;
	_Atomic uint32_t pw_out_delay;

	/* recording (RT callback, while mic_active) */
	int mic_active;
	_Atomic int cap_restart;
	uint64_t cap_read0;			/* mic_read when the run started: the device reads once it moves */
	uint64_t cap_read_seen;			/* mic_read when last seen */
	double cap_sum;
	uint32_t cap_n;
	double cap_setpoint;			/* the distance kept, 0 until learnt */
	struct spa_dll cap_dll;
	struct track mic_read;			/* where the device reads the recording ring */
	uint32_t cap_dll_period;
	double cap_corr;
	_Atomic uint32_t cap_fill;
	_Atomic uint32_t pw_in_delay;

	/* -v: totals, and this second's */
	unsigned long underruns, drops, resets, ev_underruns, ev_drops;
	uint32_t qmin, qmax;
	double cycle_gap;
	unsigned ticks;
	int verbose;
};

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

/* the host's part: PipeWire and the sound card (the device adds its own distance behind the ring's head) */
static uint32_t total_in_latency(struct sink *s)
{
	uint32_t tot = atomic_load_explicit(&s->pw_in_delay, memory_order_relaxed);
	if (tot < 240) tot = 240;
	if (tot > 24000) tot = 24000;
	return tot;
}

static float clamp01(float v) { return !(v > 0.0f) ? 0.0f : v > 1.0f ? 1.0f : v; }	/* NaN: 0 */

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
/*
 * Tell the device what it does not have yet, or `force` (a new mapping, or the default device changed). Within
 * GUEST_WRITE_MS of a guest write of a field, PipeWire's events for it are the guest's own earlier steps on their way
 * back (a slider drag sends many): the guest's value stands for that field, and the timer pushes whatever then still
 * differs from what the guest last set.
 */
static void target_push_force(struct pw_target *t, int force)
{
	struct sink *s = t->s;
	struct xnu_sound *m = atomic_load_explicit(&s->m, memory_order_relaxed);
	if (!m) return;
	_Atomic uint64_t *word = t->is_source ? &m->host_in : &m->host_out;
	if (!t->valid) {	/* nothing to report: no default device */
		uint64_t l = atomic_load_explicit(word, memory_order_relaxed);
		if (l & XNU_SOUND_LEVEL_VALID || force)
			atomic_store_explicit(word, (uint64_t)++s->level_count << 32, memory_order_release);
		t->guest_vol_known = t->guest_mute_known = 0;
		return;
	}
	int hold_vol = t->has_wrote_vol && ms_since(&t->wrote_vol_ts) < GUEST_WRITE_MS && t->guest_vol_known;
	int hold_mute = t->has_wrote_mute && ms_since(&t->wrote_mute_ts) < GUEST_WRITE_MS && t->guest_mute_known;
	float vol = hold_vol ? t->guest_vol : t->ui_vol;
	int mute = hold_mute ? t->guest_mute : t->mute;
	if (!force && t->guest_vol_known && t->guest_mute_known && fabsf(vol - t->guest_vol) <= 0.002f && mute == t->guest_mute)
		return;
	atomic_store_explicit(word, xnu_sound_level(++s->level_count, vol, mute), memory_order_release);
	t->guest_vol = vol, t->guest_mute = mute;
	t->guest_vol_known = t->guest_mute_known = 1;
	if (s->verbose)
		fprintf(stderr, "xnu-sound-sink: sync host->guest %s vol=%.2f mute=%d\n", t->is_source ? "mic" : "spk", vol, mute);
}

static void target_push(struct pw_target *t) { target_push_force(t, 0); }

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
			fprintf(stderr, "xnu-sound-sink: bound device route for %s: dev %u card.profile.device %d\n",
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
		fprintf(stderr, "xnu-sound-sink: tracking default %s: %s (node %u, dev %u/%d)\n",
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
		fprintf(stderr, "xnu-sound-sink: sync guest->host %s%s%s (vol=%.2f mute=%d via %s)\n",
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
		fprintf(stderr, "xnu-sound-sink: PipeWire disconnected: %s\n", message ? message : "");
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
	if (on) s->ring_ema = TARGET;
	if (s->verbose)	/* the totals so far: what a run did is the difference between its two lines (tests/sound) */
		fprintf(stderr, "xnu-sound-sink: playback %s (totals: underruns %lu, drops %lu, resets %lu)\n",
			on ? "active" : "idle", s->underruns, s->drops, s->resets);
}

static void set_mic_active(struct sink *s, int on)
{
	if (!s->cap_stream || s->mic_active == on) return;
	struct xnu_sound *m = atomic_load_explicit(&s->m, memory_order_relaxed);
	if (on && m) atomic_fetch_add_explicit(&m->mic_runs, 1, memory_order_release);	/* the device starts over */
	atomic_store_explicit(&s->cap_restart, 1, memory_order_release);
	s->mic_active = on;
	pw_stream_set_active(s->cap_stream, on);
	if (s->verbose)
		fprintf(stderr, "xnu-sound-sink: capture %s (totals: setpoint %.0f, corr %.6f)\n", on ? "active" : "idle",
			s->cap_setpoint, s->cap_corr);
}

/*
 * The playback ring into PipeWire, TARGET frames behind the frame that is due now. The device writes ahead of time
 * by `lead` frames: when this side sees `written` move, the frame due then is written - lead, and from there one more
 * is due every 1/RATE s of this side's clock (never past `written`).
 */
/*
 * A frame position of the device's that moves at RATE, from what this side sees of it: its write or read counter,
 * stepping once an IO cycle of the device's, seen at this side's next process call, up to a quantum (10 ms) late. Seen
 * late, the position looks behind: the line through the latest-looking sightings is where it is. Its clock and
 * CLOCK_MONOTONIC_RAW are the same counter, so the line holds; it comes down by TRACK_DECAY to follow anything else.
 * Without it the DLLs' error steps by up to a quantum each call, which at their gain (3 ppm a frame) swings their rate
 * from one limit to the other.
 */
static double now_raw(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC_RAW, &t);
	return (double)t.tv_sec + t.tv_nsec / 1e9;
}

static void track_see(struct track *k, double pos, double t)
{
	double o = pos - t * RATE;
	if (k->ok) k->off -= TRACK_DECAY * (t - k->t) * RATE;
	if (!k->ok || o > k->off) k->off = o;
	k->t = t, k->ok = 1;
}

static double track_at(const struct track *k, double t)
{
	return k->off + t * RATE;
}

/*
 * One step of a DLL, its rate within MAX_CORR. At the limit its integral stays where it was: going on, it would hold
 * the rate at the limit long after the error turned (as the recording did, 3 ms off and 90 s back).
 */
static double dll_step(struct spa_dll *d, double err)
{
	double z3 = d->z3, r = spa_dll_update(d, err);
	if (r < 1.0 - MAX_CORR || r > 1.0 + MAX_CORR) {
		d->z3 = z3;
		r = SPA_CLAMPD(r, 1.0 - MAX_CORR, 1.0 + MAX_CORR);
	}
	return r;
}

static void on_process(void *data)
{
	struct sink *s = data;
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	if (s->last_cycle.tv_sec) { double g = ms_since(&s->last_cycle); if (g > s->cycle_gap) s->cycle_gap = g; }
	s->last_cycle = now;
	struct pw_buffer *b = pw_stream_dequeue_buffer(s->stream);
	if (!b) return;
	struct spa_buffer *buf = b->buffer;
	int16_t *dst = buf->datas[0].data;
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

	struct xnu_sound *m = atomic_load_explicit(&s->m, memory_order_acquire);
	uint64_t written = m ? atomic_load_explicit(&m->written, memory_order_acquire) : s->taken;
	uint64_t runs = m ? atomic_load_explicit(&m->runs, memory_order_relaxed) : s->runs_seen;
	if (runs != s->runs_seen || written < s->taken || written - s->taken > XNU_SOUND_FRAMES) {
		/* the device started over, or this side lapped (a stall): from the device's last frame */
		if (written - s->taken > XNU_SOUND_FRAMES && runs == s->runs_seen) s->resets++;
		s->taken = s->seen_written = written, s->runs_seen = runs, s->buffering = 1;
		s->due.ok = 0;
	}
	double t = now_raw();
	if (written != s->seen_written) {
		uint32_t lead = m ? atomic_load_explicit(&m->lead, memory_order_relaxed) : 0;
		s->seen_written = written;
		track_see(&s->due, (double)written - (double)lead, t);
	}
	double due = s->due.ok ? track_at(&s->due, t) : (double)written;
	if (due > (double)written) due = (double)written;
	uint32_t have = (uint32_t)(written - s->taken);			/* there to play */
	double q = due - (double)s->taken;			/* of which due (less than 0: this side is early) */
	if (!s->buffering) {
		if (q < s->qmin) s->qmin = q < 0 ? 0 : (uint32_t)q;
		if (q > s->qmax) s->qmax = (uint32_t)q;
	}
	/* more than the target due when playing starts, or past TOO_MUCH, is behind its time: skip it */
	if ((s->buffering && q >= TARGET) || (!s->buffering && q > TOO_MUCH)) {
		if (!s->buffering) s->drops++;
		uint32_t skip = (uint32_t)(q - TARGET);
		s->taken += skip, have -= skip, q -= skip;
		s->buffering = 0;
		spa_dll_init(&s->dll);
		s->dll_period = 0;
	}
	uint32_t n = s->buffering ? 0 : SPA_MIN(want, have);
	for (uint32_t i = 0; i < n; i++) memcpy(&dst[i * 2], &m->ring[((s->taken + i) % XNU_SOUND_FRAMES) * 2], FRAME);
	s->taken += n;
	q -= n;
	atomic_store_explicit(&s->queue_now, q > 0 ? (uint32_t)q : 0, memory_order_relaxed);
	if (n < want) {	/* ran out: silence until TARGET frames are back */
		memset(dst + n * CHANNELS, 0, (want - n) * FRAME);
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
		double err = SPA_CLAMPD((double)TARGET - q, -MAX_ERROR, MAX_ERROR);
		s->corr = dll_step(&s->dll, err);
		pw_stream_set_rate(s->stream, 1.0 / s->corr);	/* corr rises while the queue is over the target */
	}
	buf->datas[0].chunk->offset = 0;
	buf->datas[0].chunk->stride = FRAME;
	buf->datas[0].chunk->size = want * FRAME;
	pw_stream_queue_buffer(s->stream, b);
}

/*
 * The default source into the recording ring. The device reads MIC_TARGET_FRAMES behind the ring's head; how far
 * behind it is on average over a second, once it has read for one (its start is not steady), is kept from then on, by
 * trimming the capture resampler, so the sound card's clock follows the device's and the device never has to skip or
 * wait.
 */
static void on_cap_process(void *data)
{
	struct sink *s = data;
	struct pw_buffer *b = pw_stream_dequeue_buffer(s->cap_stream);
	if (!b) return;
	struct spa_buffer *buf = b->buffer;
	struct xnu_sound *m = atomic_load_explicit(&s->m, memory_order_acquire);
	const uint8_t *src = buf->datas[0].data;
	uint32_t frames = 0;
	if (src && buf->datas[0].chunk) {
		uint32_t off = buf->datas[0].chunk->offset, size = buf->datas[0].chunk->size;
		if (off < buf->datas[0].maxsize) frames = SPA_MIN(size, buf->datas[0].maxsize - off) / FRAME;
		src += off;
	}
	struct pw_time pt;
	if (pw_stream_get_time_n(s->cap_stream, &pt, sizeof pt) == 0 && pt.rate.denom > 0) {
		double d = (double)pt.delay * RATE * (double)pt.rate.num / (double)pt.rate.denom;
		if (d < 0) d = 0;
		double total = d + (double)pt.buffered;
		if (total > 24000.0) total = 24000.0;
		atomic_store_explicit(&s->pw_in_delay, (uint32_t)(total + 0.5), memory_order_relaxed);
	}
	if (atomic_exchange_explicit(&s->cap_restart, 0, memory_order_acquire)) {
		s->cap_sum = 0, s->cap_n = 0, s->cap_setpoint = 0;
		s->cap_read0 = m ? atomic_load_explicit(&m->mic_read, memory_order_acquire) : 0;
		s->cap_read_seen = s->cap_read0;
		s->mic_read.ok = 0;
		spa_dll_init(&s->cap_dll);
		s->cap_dll_period = 0;
		s->cap_corr = 1.0;
		pw_stream_set_rate(s->cap_stream, 1.0);
	}
	if (m && frames) {
		uint64_t head = atomic_load_explicit(&m->mic_written, memory_order_relaxed);
		for (uint32_t i = 0; i < frames; i++)
			memcpy(&m->mic_ring[((head + i) % XNU_SOUND_MIC_FRAMES) * 2], src + i * FRAME, FRAME);
		head += frames;
		atomic_store_explicit(&m->mic_written, head, memory_order_release);

		uint64_t read = atomic_load_explicit(&m->mic_read, memory_order_acquire);
		double t = now_raw();
		if (read != s->cap_read_seen) {
			s->cap_read_seen = read;
			track_see(&s->mic_read, (double)read, t);
		}
		uint64_t fill = head - read;
		/* how far ahead of the device's reading this side is, from the track (the counter steps a cycle at once) */
		double fill_t = s->mic_read.ok ? (double)head - track_at(&s->mic_read, t) : (double)fill;
		atomic_store_explicit(&s->cap_fill, fill > UINT32_MAX ? UINT32_MAX : (uint32_t)fill, memory_order_relaxed);
		if (read == s->cap_read0 || fill > XNU_SOUND_MIC_COPY_FRAMES) {
			/* the device is not reading (yet), or stalled: nothing to follow */
		} else if (!s->cap_setpoint) {
			s->cap_n += frames;
			if (s->cap_n > MIC_SETTLE) s->cap_sum += fill_t * frames;
			if (s->cap_n >= MIC_SETTLE + MIC_LEARN) s->cap_setpoint = s->cap_sum / (s->cap_n - MIC_SETTLE);
		} else {
			if (s->cap_dll_period != frames) {
				spa_dll_set_bw(&s->cap_dll, SPA_DLL_BW_MIN, frames, RATE);
				s->cap_dll_period = frames;
			}
			double err = SPA_CLAMPD(s->cap_setpoint - fill_t, -MAX_ERROR, MAX_ERROR);
			s->cap_corr = dll_step(&s->cap_dll, err);
			pw_stream_set_rate(s->cap_stream, 1.0 / s->cap_corr);	/* more frames while it is emptier than kept */
		}
	}
	pw_stream_queue_buffer(s->cap_stream, b);
}

static const struct pw_stream_events stream_events = {
	PW_VERSION_STREAM_EVENTS,
	.process = on_process,
};

static const struct pw_stream_events cap_stream_events = {
	PW_VERSION_STREAM_EVENTS,
	.process = on_cap_process,
};

/* ---- the shared memory ---- */

static void set_tick(struct sink *s, int ms)
{
	struct timespec every = { ms / 1000, (ms % 1000) * 1000000L };
	pw_loop_update_timer(s->pwl, s->timer, &every, &every, false);
}

/* the hosted system stopped (or this side gives up the mapping): back to waiting for the next */
static void detach(struct sink *s)
{
	atomic_store_explicit(&s->m, NULL, memory_order_release);
	if (s->map) {	/* the RT callbacks may be reading it: unmapped a second from now */
		if (s->old_map) munmap(s->old_map, XNU_SOUND_BYTES);
		s->old_map = s->map;
		clock_gettime(CLOCK_MONOTONIC, &s->old_map_ts);
		s->map = NULL;
	}
	if (s->fd_source) { pw_loop_destroy_source(s->pwl, s->fd_source); s->fd_source = NULL; }
	if (s->fd >= 0) { close(s->fd); s->fd = -1; }
	set_mic_active(s, 0);
	set_tick(s, 1000);
}

static void on_shm(void *data, int fd, uint32_t mask);

/* /dev/xnu-shm open, waiting (poll) for the hosted system to publish its memory */
static void try_open(struct sink *s)
{
	static int said;
	s->fd = open(s->dev, O_RDWR | O_CLOEXEC | O_NONBLOCK);	/* the device maps shared only, which takes O_RDWR */
	if (s->fd < 0) {
		if (s->verbose && !said) fprintf(stderr, "xnu-sound-sink: %s: %s (waiting)\n", s->dev, strerror(errno));
		said = 1;
		return;
	}
	said = 0;
	struct stat st;
	if (!fstat(s->fd, &st) && S_ISREG(st.st_mode)) on_shm(s, s->fd, SPA_IO_IN);	/* a plain file (-f): it is there */
	else s->fd_source = pw_loop_add_io(s->pwl, s->fd, SPA_IO_IN | SPA_IO_HUP | SPA_IO_ERR, false, on_shm, s);
}

static void on_shm(void *data, int fd, uint32_t mask)
{
	struct sink *s = data;
	if (mask & (SPA_IO_HUP | SPA_IO_ERR)) {
		if (s->verbose) fprintf(stderr, "xnu-sound-sink: the hosted system stopped\n");
		detach(s);
		return;
	}
	if (s->map || !(mask & SPA_IO_IN)) return;
	off_t size = lseek(fd, 0, SEEK_END);
	void *p = size == XNU_SOUND_BYTES ? mmap(NULL, XNU_SOUND_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
	if (p == MAP_FAILED) {
		fprintf(stderr, "xnu-sound-sink: %s: %lld bytes, not XnuShm's %d, or no mapping (%s)\n", s->dev, (long long)size,
			XNU_SOUND_BYTES, strerror(errno));
		detach(s);
		return;
	}
	s->map = p;
	if (s->fd_source) pw_loop_update_io(s->pwl, s->fd_source, SPA_IO_HUP | SPA_IO_ERR);	/* only the end wakes it now */
	set_tick(s, TICK_MS);
	if (s->verbose) fprintf(stderr, "xnu-sound-sink: %s mapped\n", s->dev);
}

/* the device's magic is there: this side's levels and counts take over from whatever the last sink left */
static void take(struct sink *s)
{
	struct xnu_sound *m = s->map;
	uint32_t a = xnu_sound_level_count(atomic_load(&m->host_out)), b = xnu_sound_level_count(atomic_load(&m->host_in));
	s->level_count = a > b ? a : b;
	s->seen_guest_out = atomic_load(&m->guest_out);
	s->seen_guest_in = atomic_load(&m->guest_in);
	s->mic_beat = atomic_load(&m->mic_beat);
	clock_gettime(CLOCK_MONOTONIC, &s->mic_beat_ts);
	s->last_written = atomic_load(&m->written);
	atomic_store_explicit(&s->m, m, memory_order_release);
	target_push_force(&s->out_target, 1);
	target_push_force(&s->in_target, 1);
	if (s->verbose) fprintf(stderr, "xnu-sound-sink: the hosted system's sound device is there (version %u)\n",
				atomic_load(&m->version));
}

/* a level the guest set: the fields that differ from what it had before go to PipeWire */
static void take_guest_level(struct pw_target *t, _Atomic uint64_t *word, uint64_t *seen)
{
	uint64_t l = atomic_load_explicit(word, memory_order_acquire);
	if (l == *seen) return;
	uint64_t was = *seen;
	*seen = l;
	if (!(l & XNU_SOUND_LEVEL_VALID)) return;
	int vol = !(was & XNU_SOUND_LEVEL_VALID) || (l & 0xffff) != (was & 0xffff);
	int mute = !(was & XNU_SOUND_LEVEL_VALID) || xnu_sound_level_mute(l) != xnu_sound_level_mute(was);
	target_set_from_guest(t, vol, (float)xnu_sound_level_volume(l), mute, xnu_sound_level_mute(l));
}

static void on_signal(void *data, int sig) { (void)sig; pw_main_loop_quit(((struct sink *)data)->loop); }

static void on_timer(void *data, uint64_t expirations)
{
	struct sink *s = data;
	(void)expirations;
	if (s->old_map && ms_since(&s->old_map_ts) > 1000) { munmap(s->old_map, XNU_SOUND_BYTES); s->old_map = NULL; }
	if (s->fd < 0) try_open(s);
	if (!s->map) return;
	struct xnu_sound *m = s->map;
	if (!atomic_load_explicit(&s->m, memory_order_relaxed)) {
		if (atomic_load_explicit(&m->magic, memory_order_acquire) != XNU_SOUND_MAGIC) return;	/* not started yet */
		take(s);
	}
	atomic_fetch_add_explicit(&m->beat, 1, memory_order_release);
	int v2 = atomic_load_explicit(&m->version, memory_order_relaxed) >= 2;

	/* playback: active while the device writes, idle IDLE_MS after it stopped */
	uint64_t written = atomic_load_explicit(&m->written, memory_order_acquire);
	if (written != s->last_written) {
		s->last_written = written;
		clock_gettime(CLOCK_MONOTONIC, &s->last_data);
		set_active(s, 1);
	} else if (s->active && ms_since(&s->last_data) > IDLE_MS) {
		set_active(s, 0);
	}
	if (s->active && !s->buffering) s->ring_ema = s->ring_ema * 0.9 + atomic_load(&s->queue_now) * 0.1;

	if (v2) {
		/* recording: while the device says so and its beat goes on */
		uint32_t beat = atomic_load_explicit(&m->mic_beat, memory_order_acquire);
		if (beat != s->mic_beat) s->mic_beat = beat, clock_gettime(CLOCK_MONOTONIC, &s->mic_beat_ts);
		set_mic_active(s, atomic_load_explicit(&m->mic_on, memory_order_acquire) && ms_since(&s->mic_beat_ts) < MIC_IDLE_MS);

		take_guest_level(&s->out_target, &m->guest_out, &s->seen_guest_out);
		take_guest_level(&s->in_target, &m->guest_in, &s->seen_guest_in);
		target_push(&s->out_target);
		target_push(&s->in_target);
	}

	if (++s->ticks % (1000 / TICK_MS)) return;
	/* once a second */
	if (v2) {
		atomic_store_explicit(&m->out_latency, s->active ? total_out_latency(s) : 0, memory_order_relaxed);
		atomic_store_explicit(&m->in_latency, s->mic_active ? total_in_latency(s) : 0, memory_order_relaxed);
	}
	if (s->verbose && s->active && (s->cycle_gap > 15 || s->underruns != s->ev_underruns || s->drops != s->ev_drops))
		fprintf(stderr, "xnu-sound-sink: event: queue %u-%u frames, cycle gap %.1f ms, underruns +%lu, drops +%lu\n",
			s->qmin == UINT32_MAX ? 0 : s->qmin, s->qmax, s->cycle_gap, s->underruns - s->ev_underruns,
			s->drops - s->ev_drops);
	s->qmin = UINT32_MAX, s->qmax = 0, s->cycle_gap = 0;
	s->ev_underruns = s->underruns, s->ev_drops = s->drops;
	if (s->verbose && (s->active || s->mic_active) && s->ticks % (10000 / TICK_MS) == 0)
		fprintf(stderr, "xnu-sound-sink: queued %u frames, corr %.6f; mic %u frames behind (kept %.0f), corr %.6f; "
			"latency out/in %.1f/%.1f ms; underruns %lu, drops %lu, resets %lu\n",
			atomic_load(&s->queue_now), s->corr, atomic_load(&s->cap_fill), s->cap_setpoint, s->cap_corr,
			total_out_latency(s) * 1000.0 / RATE, total_in_latency(s) * 1000.0 / RATE, s->underruns, s->drops,
			s->resets);
}

static struct pw_stream *new_stream(struct sink *s, int capture, const struct pw_stream_events *events,
				     struct spa_hook *listener)
{
	struct pw_stream *st = pw_stream_new(s->core, capture ? "xnulinux-mic" : "xnulinux",
		pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, capture ? "Capture" : "Playback",
				  PW_KEY_MEDIA_ROLE, capture ? "Communication" : "Music", PW_KEY_APP_NAME, "macOS (xnulinux)",
				  PW_KEY_NODE_NAME, capture ? "xnulinux-mic" : "xnulinux",
				  PW_KEY_NODE_DESCRIPTION, capture ? "macOS (xnulinux) Mic" : "macOS (xnulinux)",
				  PW_KEY_NODE_LATENCY, LATENCY, NULL));
	if (!st) return NULL;
	pw_stream_add_listener(st, listener, events, s);
	uint8_t pod[1024];
	struct spa_pod_builder bld = SPA_POD_BUILDER_INIT(pod, sizeof pod);
	const struct spa_pod *params[1] = { spa_format_audio_raw_build(&bld, SPA_PARAM_EnumFormat,
		&SPA_AUDIO_INFO_RAW_INIT(.format = SPA_AUDIO_FORMAT_S16_LE, .channels = CHANNELS, .rate = RATE,
					 .position = { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR })) };
	if (pw_stream_connect(st, capture ? PW_DIRECTION_INPUT : PW_DIRECTION_OUTPUT, PW_ID_ANY,
			      PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS |
			      PW_STREAM_FLAG_INACTIVE, params, 1) < 0) {
		pw_stream_destroy(st);
		return NULL;
	}
	return st;
}

int main(int argc, char **argv)
{
	static struct sink s = { .dev = DEV, .fd = -1, .meta_id = PW_ID_ANY, .buffering = 1, .corr = 1.0, .cap_corr = 1.0,
				 .ring_ema = TARGET, .qmin = UINT32_MAX };
	static struct spa_hook stream_listener, cap_stream_listener;
	for (int i = 0; i < 2; i++) {
		struct pw_target *t = i ? &s.in_target : &s.out_target;
		t->s = &s;
		t->is_source = i;
		t->node_id = t->device_id = PW_ID_ANY;
		t->card_profile_device = -1;
		t->ui_vol = 1.0f;
	}
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-v")) s.verbose = 1;
		else if (!strcmp(argv[i], "-f") && i + 1 < argc) s.dev = argv[++i];
		else {
			fprintf(stderr, "usage: xnu-sound-sink [-v] [-f FILE]\n");
			return 2;
		}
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
		fprintf(stderr, "xnu-sound-sink: cannot connect to PipeWire\n");
		return 1;
	}
	pw_core_add_listener(s.core, &s.core_listener, &core_events, &s);
	s.registry = pw_core_get_registry(s.core, PW_VERSION_REGISTRY, 0);
	if (s.registry)
		pw_registry_add_listener(s.registry, &s.reg_listener, &reg_events, &s);

	s.stream = new_stream(&s, 0, &stream_events, &stream_listener);
	if (!s.stream) {
		fprintf(stderr, "xnu-sound-sink: cannot connect the playback stream to PipeWire\n");
		return 1;
	}
	s.cap_stream = new_stream(&s, 1, &cap_stream_events, &cap_stream_listener);
	if (!s.cap_stream) fprintf(stderr, "xnu-sound-sink: no capture stream: the hosted system's microphone is silent\n");

	s.timer = pw_loop_add_timer(l, on_timer, &s);
	set_tick(&s, 1000);
	try_open(&s);
	if (s.verbose) fprintf(stderr, "xnu-sound-sink: started\n");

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
