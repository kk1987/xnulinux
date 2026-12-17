// SPDX-License-Identifier: GPL-2.0-only
// xnu-sound-loop: analyzes what XnuSoundLoop.app (xnu-sound-loop-rec.c) recorded in the hosted macOS: a test signal
// played on one sound device and recorded on another, looped through the Linux host (loopback.py links the sink's
// playback stream to its capture stream). Both ends are timed by macOS's own clock, so what came back measures the
// whole round trip:
//
//   left:  a 1 kHz sine. Its phase every 10 ms gives the speed the loop runs at: wow and flutter, pitch error, and
//          glitches (a step of the phase, or the level falling) where frames were lost, repeated or cut.
//   right: white noise, a function of the frame's number. Cross-correlating every 50 ms window of the recording with it
//          finds which frame came back, to a fraction of a frame: the latency, its jitter and drift, and jumps (frames
//          dropped or inserted a whole number of the sine's periods at a time, which its phase does not see).
//
// The latency is from the HAL's time stamps: the time the output cycle's frame is to be played to the time the input
// cycle's frame was taken, as the devices report them.
//
//   xnu-sound-loop [-s settle-seconds] [file]
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "xnu-sound-loop.h"

#define BLOCK	480		/* 10 ms: the sine's phase, a whole number of periods */
#define WIN	2400		/* 50 ms: a latency measurement */
#define TRACK	96		/* frames either side of the last delay a window searches */

static float amp, *rec, *nz, sine[RATE / TONE];
static long nnz;
static double ns_per_tick;

/* the time (ns, macOS's clock) of frame x of a run of cycles, from the cycle it is in at the nominal rate */
static double when(const struct stamp *st, long cbs, double x)
{
	long lo = 0, hi = cbs - 1;
	while (lo < hi) {
		long mid = (lo + hi + 1) / 2;
		if (st[mid].n <= x) lo = mid; else hi = mid - 1;
	}
	return st[lo].host * ns_per_tick + (x - st[lo].n) * 1e9 / RATE;
}

static int cmp_d(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;
	return x < y ? -1 : x > y;
}

static double pct(double *v, long n, double p)	/* sorts v */
{
	if (!n) return NAN;
	qsort(v, n, sizeof *v, cmp_d);
	return v[(long)(p * (n - 1) + 0.5)];
}

/* the correlation of the recording's right channel at frames [m, m + WIN) with the noise at delay d */
static double corr(long m, long d, double *energy)
{
	double s = 0, e = 0;
	for (long i = m; i < m + WIN; i++) {
		float r = rec[2 * i + 1];
		long t = i - d;
		if (t >= 0 && t < nnz) s += r * nz[t];
		e += r * r;
	}
	if (energy) *energy = e;
	return s;
}

static void fit(const double *x, const double *y, long n, double *a, double *b)	/* y = a + b x */
{
	double sx = 0, sy = 0, sxx = 0, sxy = 0;
	for (long i = 0; i < n; i++) sx += x[i], sy += y[i], sxx += x[i] * x[i], sxy += x[i] * y[i];
	double den = n * sxx - sx * sx;
	*b = den ? (n * sxy - sx * sy) / den : 0;
	*a = n ? (sy - *b * sx) / n : 0;
}

int main(int argc, char **argv)
{
	double settle = 15;
	int o;
	while ((o = getopt(argc, argv, "s:")) != -1) {
		if (o != 's') {
			fprintf(stderr, "usage: %s [-s settle-seconds] [file]\n", argv[0]);
			return 2;
		}
		settle = atof(optarg);
	}
	const char *path = optind < argc ? argv[optind] : "/tmp/xnu-sound-loop.dat";
	FILE *fi = fopen(path, "rb");
	struct loop_file f;
	if (!fi || fread(&f, sizeof f, 1, fi) != 1 || memcmp(f.magic, "XSL1", 4)) {
		fprintf(stderr, "xnu-sound-loop: %s: not a recording of XnuSoundLoop.app\n", path);
		return 2;
	}
	long ocb = f.out_cycles, icb = f.in_cycles, nrec = f.recorded;
	struct stamp *out_st = malloc((ocb + 1) * sizeof *out_st), *in_st = malloc((icb + 1) * sizeof *in_st);
	rec = malloc((nrec + 1) * 2 * sizeof *rec);
	if (fread(out_st, sizeof *out_st, ocb, fi) != (size_t)ocb || fread(in_st, sizeof *in_st, icb, fi) != (size_t)icb ||
	    fread(rec, 2 * sizeof *rec, nrec, fi) != (size_t)nrec) {
		fprintf(stderr, "xnu-sound-loop: %s: cut short\n", path);
		return 2;
	}
	fclose(fi);
	amp = f.amp, ns_per_tick = f.ns_per_tick, nnz = f.played;
	double secs = f.secs;
	for (int i = 0; i < RATE / TONE; i++) sine[i] = (float)sin(2 * M_PI * i / (RATE / TONE));
	printf("%s\n%s\n", f.out_info, f.in_info);
	if (ocb < 2 || icb < 2 || nrec < (long)(settle + 3) * RATE) {
		printf("FAIL: %ld output cycles, %ld input cycles, %ld frames recorded\n", ocb, icb, nrec);
		return 1;
	}
	/* the cycles themselves: their spacing in frames and in time */
	long cyc_gaps = 0;
	for (long k = 1; k < icb; k++)
		if (fabs(in_st[k].sample - in_st[k - 1].sample - (in_st[k].n - in_st[k - 1].n)) > 0.5) cyc_gaps++;
	long ocyc_gaps = 0;
	for (long k = 1; k < ocb; k++)
		if (fabs(out_st[k].sample - out_st[k - 1].sample - (out_st[k].n - out_st[k - 1].n)) > 0.5) ocyc_gaps++;

	nz = malloc(nnz * sizeof *nz);
	for (long t = 0; t < nnz; t++) nz[t] = noise(t);
	/* the latency: each 50 ms window's delay by the noise */
	long nwin = nrec / WIN - 1;
	double *lat = calloc(nwin, sizeof *lat), *lt = calloc(nwin, sizeof *lt), *rho = calloc(nwin, sizeof *rho);
	long nl = 0, lost = 0, reacq = 0, jumps = 0, first = -1;
	double d = 0, ref_e = 0;
	int have = 0;
	for (long i = 0; i < WIN; i++) ref_e += (double)amp * amp * noise(i) * noise(i);
	char jump_at[512] = "";
	for (long w = 0; w < nwin; w++) {
		long m = w * WIN;
		if (first >= 0 && m + WIN > first + nnz - RATE / 10) break;	/* the silence after the output stopped */
		double e;
		corr(m, 0, &e);
		if (e < ref_e * 0.05) {		/* silence: before the loop brings anything back, or a dropout */
			if (have) lost++;
			continue;
		}
		long lo, hi;
		/* the delay d = m - n (input frame m brought back output frame n): input started first, and the loop
		 * takes less than a second, so n is within [m - 1.5 s, m + 0.5 s], and n >= 0 */
		if (have) lo = (long)d - TRACK, hi = (long)d + TRACK;
		else if (nl && w % 20) lo = (long)d - 40 * TRACK, hi = (long)d + 40 * TRACK;	/* near where it was */
		else lo = -RATE / 2, hi = 3 * RATE / 2;	/* anywhere: 0.2 s of searching a window */
		if (hi > m) hi = m;
		if (lo < m - nnz) lo = m - nnz;
		long best = lo;
		double bv = -1e30;
		for (long x = lo; x <= hi; x++) {
			double c = corr(m, x, NULL);
			if (c > bv) bv = c, best = x;
		}
		double r = bv / sqrt(e * ref_e / ((double)amp * amp));	/* normalized: 1 for the noise as played */
		if (r < 0.5) {
			if (have) {
				have = 0, reacq++;	/* lost it: search everything again */
				w--;
			} else lost++;
			continue;
		}
		double cm = corr(m, best - 1, NULL), cp = corr(m, best + 1, NULL);
		double den = cm - 2 * bv + cp, frac = den ? 0.5 * (cm - cp) / den : 0;
		double nd = best + frac;
		if (have && fabs(nd - d) > 0.5 * RATE / 1000.0 && m - first >= settle * RATE) {
			jumps++;
			size_t l = strlen(jump_at);
			if (l < sizeof jump_at - 40)
				snprintf(jump_at + l, sizeof jump_at - l, " %.2fs:%+.2fms", (double)m / RATE,
					 (nd - d) * 1000.0 / RATE);
		}
		d = nd, have = 1;
		double mc = m + WIN / 2.0;
		if (first < 0) first = m;
		lt[nl] = (mc - first) / RATE;
		lat[nl] = (when(in_st, icb, mc) - when(out_st, ocb, mc - d)) / 1e6;
		rho[nl] = r;
		nl++;
	}
	if (nl < 20) {
		printf("FAIL: the loop brought back %ld windows of %ld; is the playback stream linked to the capture "
		       "stream?\n", nl, nwin);
		return 1;
	}
	/* steady state: after the settling time */
	long s0 = 0;
	while (s0 < nl && lt[s0] < settle) s0++;
	long ns = nl - s0;
	double a, b;
	fit(lt + s0, lat + s0, ns, &a, &b);
	double *res = calloc(ns, sizeof *res), sd = 0, rmin = 1e9, rmax = -1e9, lmean = 0;
	for (long i = 0; i < ns; i++) {
		res[i] = lat[s0 + i] - (a + b * lt[s0 + i]);
		sd += res[i] * res[i], lmean += lat[s0 + i];
		if (res[i] < rmin) rmin = res[i];
		if (res[i] > rmax) rmax = res[i];
	}
	sd = sqrt(sd / ns), lmean /= ns;
	double *sorted = malloc(ns * sizeof *sorted), rmin_r = 1;
	memcpy(sorted, lat + s0, ns * sizeof *sorted);
	double lmin = pct(sorted, ns, 0), l01 = pct(sorted, ns, 0.01), l50 = pct(sorted, ns, 0.5),
	       l99 = pct(sorted, ns, 0.99), lmax = pct(sorted, ns, 1);
	for (long i = s0; i < nl; i++) if (rho[i] < rmin_r) rmin_r = rho[i];
	double head = 0, tail = 0;
	long nh = 0, nt = 0;
	for (long i = s0; i < nl; i++) {
		if (lt[i] < settle + 5) head += lat[i], nh++;
		if (lt[i] > lt[nl - 1] - 5) tail += lat[i], nt++;
	}

	/* the sine: phase and level every 10 ms from the first window that came back */
	long nb = (nrec - first) / BLOCK;
	double *ph = calloc(nb, sizeof *ph), *lv = calloc(nb, sizeof *lv);
	for (long k = 0; k < nb; k++) {
		double re = 0, im = 0;
		for (long i = 0; i < BLOCK; i++) {
			long t = first + k * BLOCK + i;
			float x = rec[2 * t];
			re += x * sine[(t + 12) % (RATE / TONE)];	/* cos */
			im -= x * sine[t % (RATE / TONE)];
		}
		ph[k] = atan2(im, re);
		lv[k] = 2 * sqrt(re * re + im * im) / BLOCK / amp;
	}
	long kb0 = (long)(settle * RATE / BLOCK), kb1 = nb - (long)(0.6 * RATE / BLOCK);	/* not the stop's tail */
	double *dp = calloc(nb, sizeof *dp);
	long ndp = 0, glitches = 0, low = 0, last_bad = -10;
	char glitch_at[512] = "";
	double *lvs = malloc(nb * sizeof *lvs);
	long nlv = 0;
	for (long k = kb0; k < kb1; k++) lvs[nlv++] = lv[k];
	double lvmed = pct(lvs, nlv, 0.5);
	for (long k = kb0 + 1; k < kb1; k++) {
		double x = ph[k] - ph[k - 1];
		while (x > M_PI) x -= 2 * M_PI;
		while (x < -M_PI) x += 2 * M_PI;
		if (lv[k] < 0.3 * lvmed) low++;
		/* a level off by 30 %, or a step of 0.2 rad (32 us at once: no resampler moves that fast) */
		if (lv[k] < 0.7 * lvmed || lv[k] > 1.3 * lvmed || fabs(x) > 0.2) {
			if (k > last_bad + 2) {		/* one glitch for a run of bad blocks */
				glitches++;
				size_t l = strlen(glitch_at);
				if (l < sizeof glitch_at - 20)
					snprintf(glitch_at + l, sizeof glitch_at - l, " %.2fs",
						 (first + k * (double)BLOCK) / RATE);
			}
			last_bad = k;
			continue;
		}
		if (k == last_bad + 1) continue;	/* its step is from a bad block */
		dp[ndp++] = x;
	}
	/* frequency deviation in ppm of the tone, per 10 ms; then its rms and peak, and the mean (pitch) */
	double fm = 0, fs = 0, fpk = 0;
	for (long i = 0; i < ndp; i++) fm += dp[i];
	fm /= ndp ? ndp : 1;
	for (long i = 0; i < ndp; i++) {
		double f = (dp[i] - fm) / (2 * M_PI * TONE * BLOCK / (double)RATE) * 1e6;
		fs += f * f;
		if (fabs(f) > fpk) fpk = fabs(f);
	}
	fs = ndp ? sqrt(fs / ndp) : 0;
	double pitch = fm / (2 * M_PI * TONE * BLOCK / (double)RATE) * 1e6;
	/* the same, smoothed over 100 ms: the slow part (wow), as a resampler steering the rate makes */
	double ws = 0;
	long nw = 0;
	for (long i = 0; i + 10 <= ndp; i += 10) {
		double s = 0;
		for (int j = 0; j < 10; j++) s += dp[i + j] - fm;
		double f = s / 10 / (2 * M_PI * TONE * BLOCK / (double)RATE) * 1e6;
		ws += f * f, nw++;
	}
	ws = nw ? sqrt(ws / nw) : 0;

	printf("ran %.1f s: %ld output and %ld input cycles (%ld and %ld out of step), %ld frames back\n", secs, ocb, icb,
	       ocyc_gaps, cyc_gaps, nrec);
	printf("first frames back after %.1f ms of recording\n", (double)first / RATE * 1000);
	printf("round trip latency (after %.0f s): median %.2f ms, mean %.2f, min %.2f, p1 %.2f, p99 %.2f, max %.2f\n",
	       settle, l50, lmean, lmin, l01, l99, lmax);
	printf("  jitter (about its trend): %.3f ms rms, %.3f ms peak to peak\n", sd, rmax - rmin);
	printf("  drift: %+.3f ms/min (first 5 s %.2f ms, last 5 s %.2f ms)\n", b * 60, nh ? head / nh : NAN,
	       nt ? tail / nt : NAN);
	printf("  jumps over 0.5 ms: %ld%s\n", jumps, jumps ? jump_at : "");
	printf("  by 10 s:");	/* the mean latency of each 10 s from the first frame back, settling included */
	for (double t0 = 0; t0 < lt[nl - 1]; t0 += 10) {
		double sum = 0;
		long c = 0;
		for (long i = 0; i < nl; i++)
			if (lt[i] >= t0 && lt[i] < t0 + 10) sum += lat[i], c++;
		if (c) printf(" %.2f", sum / c);
	}
	printf("\n");
	printf("  windows lost: %ld silent or unmatched, %ld searched again; worst match %.3f\n", lost, reacq, rmin_r);
	printf("tone: pitch %+.1f ppm, flutter %.1f ppm rms (10 ms), wow %.1f ppm rms (100 ms), peak %.0f ppm\n", pitch, fs,
	       ws, fpk);
	printf("  glitches: %ld%s; blocks under 30%% level: %ld\n", glitches, glitches ? glitch_at : "", low);
	/* for loopback.py */
	printf("RESULT latency_ms=%.3f jitter_ms=%.4f jitter_p2p_ms=%.3f drift_ms_per_min=%.4f jumps=%ld lost=%ld "
	       "reacquired=%ld glitches=%ld low_blocks=%ld pitch_ppm=%.2f flutter_ppm=%.2f wow_ppm=%.2f "
	       "latency_p99_ms=%.3f latency_max_ms=%.3f\n", l50, sd, rmax - rmin, b * 60, jumps, lost, reacq, glitches,
	       low, pitch, fs, ws, l99, lmax);
	return 0;
}
