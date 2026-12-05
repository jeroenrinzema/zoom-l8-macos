// l8verify: verify a recording that carries known continuous sine tones.
//
//   l8verify file.wav --tone CH:HZ [--tone CH:HZ ...] [--min-dbfs -40] [--max-events 50]
//            [--expect-gaps N --max-gap-ms MS] [--settle-ms MS]
//
// --settle-ms: skip the discontinuity and phase-step tests for MS milliseconds after the
// tone starts or resumes after a dropout (default 0). For recorders whose encoder ramps in
// at the start (QuickTime's AAC), not for hiding glitches inside a recording.
//
// --expect-gaps: the recording contains exactly N deliberate interruptions (e.g. forced
// USB losses). Each must be a clean silence of at most MS milliseconds; discontinuities
// within two blocks of a gap edge belong to that gap; anything else still fails.
//
// For each listed channel the tone is fitted per 10 ms block (least squares on
// sin/cos at the nominal frequency, indexed by the global sample position). From that:
//   - silence/dropout: block amplitude far below the median amplitude
//   - discontinuity (gap, duplicated or dropped samples): sample-level residual spike
//     or a phase step between consecutive blocks; the phase step is converted into an
//     estimated sample offset
//   - drift: slope of the unwrapped block phase -> frequency error in ppm between the
//     tone source clock and the recording clock
//   - wrong source / channel order: tone missing on its channel, or present on another
// Exit status: 0 pass, 1 fail, 2 usage/IO error.
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BLOCK 480
#define MAX_TONES 8

typedef struct {
	int ch;
	double hz;
	// running state
	double cr, ci;     // phasor cos/sin at global index of block start
	double wr, wi;     // per-sample rotation
	uint64_t blocks, silent_blocks, glitch_blocks, phase_steps;
	double amp_sum;
	double *amps;      // per-block amplitude (for median)
	double *phases;    // per-block phase
	uint8_t *flags;    // per-block: 1 = discontinuity, 2 = phase step
	size_t cap;
	double first_tone_s;
	double resid_rms_sum;
	uint64_t onset_pos; // sample position where the tone last started or resumed
} tone_t;

typedef struct {
	FILE *f;
	int channels, bits, is_float;
	uint32_t rate;
	uint64_t frames;
} wav_t;

static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t rd16(const uint8_t *p) { return p[0] | p[1] << 8; }

static int wav_open(const char *path, wav_t *w) {
	memset(w, 0, sizeof *w);
	w->f = fopen(path, "rb");
	if (!w->f)
		return -1;
	uint8_t h[12];
	if (fread(h, 1, 12, w->f) != 12 || (memcmp(h, "RIFF", 4) && memcmp(h, "RF64", 4)) || memcmp(h + 8, "WAVE", 4))
		return -1;
	uint64_t ds64_data = 0;
	for (;;) {
		uint8_t c[8];
		if (fread(c, 1, 8, w->f) != 8)
			return -1;
		uint32_t sz = rd32(c + 4);
		if (!memcmp(c, "fmt ", 4)) {
			uint8_t fmt[64] = {0};
			if (sz > sizeof fmt || fread(fmt, 1, sz, w->f) != sz)
				return -1;
			uint16_t tag = rd16(fmt);
			w->channels = rd16(fmt + 2);
			w->rate = rd32(fmt + 4);
			w->bits = rd16(fmt + 14);
			if (tag == 0xFFFE && sz >= 40)
				tag = rd16(fmt + 24);
			w->is_float = tag == 3;
			if (tag != 1 && tag != 3)
				return -1;
		} else if (!memcmp(c, "ds64", 4)) {
			uint8_t b[28];
			if (fread(b, 1, 28, w->f) != 28)
				return -1;
			ds64_data = rd32(b + 8) | (uint64_t)rd32(b + 12) << 32;
			fseeko(w->f, sz - 28, SEEK_CUR);
		} else if (!memcmp(c, "data", 4)) {
			uint64_t bytes = sz == 0xFFFFFFFF ? ds64_data : sz;
			if (sz == 0xFFFFFFFF && !ds64_data) { // unknown length: to end of file
				off_t pos = ftello(w->f);
				fseeko(w->f, 0, SEEK_END);
				bytes = ftello(w->f) - pos;
				fseeko(w->f, pos, SEEK_SET);
			}
			w->frames = bytes / ((uint64_t)w->channels * (w->bits / 8));
			return w->channels && w->bits ? 0 : -1;
		} else {
			fseeko(w->f, sz + (sz & 1), SEEK_CUR);
		}
	}
}

static double sample_at(const uint8_t *p, const wav_t *w) {
	switch (w->bits) {
	case 16:
		return (int16_t)rd16(p) / 32768.0;
	case 24:
		return ((int32_t)(rd32(p - 1) & 0xFFFFFF00) >> 8) / 8388608.0; // safe: p-1 is inside the frame buffer
	case 32:
		if (w->is_float) {
			float f;
			memcpy(&f, p, 4);
			return f;
		}
		return (int32_t)rd32(p) / 2147483648.0;
	}
	return 0;
}

static int cmp_double(const void *a, const void *b) {
	double x = *(const double *)a, y = *(const double *)b;
	return x < y ? -1 : x > y;
}

static double median(const double *v, size_t n) {
	if (!n)
		return 0;
	double *c = malloc(n * sizeof *c);
	memcpy(c, v, n * sizeof *c);
	qsort(c, n, sizeof *c, cmp_double);
	double m = c[n / 2];
	free(c);
	return m;
}

int main(int argc, char **argv) {
	if (argc < 3) {
		fprintf(stderr, "usage: %s file.wav --tone CH:HZ [...] [--min-dbfs DB] [--max-events N]\n", argv[0]);
		return 2;
	}
	tone_t tones[MAX_TONES];
	int nt = 0, max_events = 50, expect_gaps = 0;
	double max_gap_ms = 0, settle_ms = 0;
	double min_dbfs = -40;
	for (int i = 2; i < argc; i++) {
		if (!strcmp(argv[i], "--tone") && i + 1 < argc && nt < MAX_TONES) {
			memset(&tones[nt], 0, sizeof tones[nt]);
			if (sscanf(argv[++i], "%d:%lf", &tones[nt].ch, &tones[nt].hz) != 2)
				return 2;
			tones[nt].first_tone_s = -1;
			nt++;
		} else if (!strcmp(argv[i], "--min-dbfs") && i + 1 < argc) {
			min_dbfs = atof(argv[++i]);
		} else if (!strcmp(argv[i], "--expect-gaps") && i + 1 < argc) {
			expect_gaps = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--max-gap-ms") && i + 1 < argc) {
			max_gap_ms = atof(argv[++i]);
		} else if (!strcmp(argv[i], "--settle-ms") && i + 1 < argc) {
			settle_ms = atof(argv[++i]);
		} else if (!strcmp(argv[i], "--max-events") && i + 1 < argc) {
			max_events = atoi(argv[++i]);
		} else {
			fprintf(stderr, "bad argument %s\n", argv[i]);
			return 2;
		}
	}
	wav_t w;
	if (wav_open(argv[1], &w)) {
		fprintf(stderr, "cannot read %s as PCM WAV\n", argv[1]);
		return 2;
	}
	for (int t = 0; t < nt; t++)
		if (tones[t].ch >= w.channels) {
			fprintf(stderr, "channel %d out of range (%d channels)\n", tones[t].ch, w.channels);
			return 2;
		}
	printf("file=%s channels=%d rate=%u bits=%d%s frames=%llu duration_s=%.3f\n", argv[1], w.channels, w.rate, w.bits,
	       w.is_float ? "f" : "", (unsigned long long)w.frames, (double)w.frames / w.rate);

	size_t fbytes = (size_t)w.channels * (w.bits / 8);
	uint8_t *raw = malloc(fbytes * BLOCK + 1);
	double *x = malloc(sizeof(double) * BLOCK);
	double min_amp = pow(10, min_dbfs / 20);
	int events = 0;
	for (int t = 0; t < nt; t++) {
		double om = 2 * M_PI * tones[t].hz / w.rate;
		tones[t].wr = cos(om), tones[t].wi = sin(om);
		tones[t].cr = 1, tones[t].ci = 0;
	}
	// per-channel matrix of tone presence (for channel-order / wrong-source checks)
	double cross[MAX_TONES][64] = {{0}};
	int nch = w.channels < 64 ? w.channels : 64;

	uint64_t pos = 0;
	while (pos < w.frames) {
		size_t n = w.frames - pos < BLOCK ? (size_t)(w.frames - pos) : BLOCK;
		if (fread(raw + 1, fbytes, n, w.f) != n)
			break;
		for (int t = 0; t < nt; t++) {
			tone_t *T = &tones[t];
			const int bps = w.bits / 8;
			// Least squares fit of a*cos + b*sin + dc on the block using the global phase reference.
			double scc = 0, sss = 0, ssc = 0, sc = 0, ss = 0, sx = 0, sxc = 0, sxs = 0;
			double cr = T->cr, ci = T->ci;
			for (size_t k = 0; k < n; k++) {
				double v = sample_at(raw + 1 + k * fbytes + (size_t)T->ch * bps, &w);
				x[k] = v;
				scc += cr * cr, sss += ci * ci, ssc += cr * ci, sc += cr, ss += ci, sx += v;
				sxc += v * cr, sxs += v * ci;
				double nr = cr * T->wr - ci * T->wi, ni = cr * T->wi + ci * T->wr;
				cr = nr, ci = ni;
			}
			// solve 3x3 normal equations [scc ssc sc; ssc sss ss; sc ss n] [a b d] = [sxc sxs sx]
			double M[3][4] = {{scc, ssc, sc, sxc}, {ssc, sss, ss, sxs}, {sc, ss, (double)n, sx}};
			for (int i = 0; i < 3; i++) {
				int p = i;
				for (int j = i + 1; j < 3; j++)
					if (fabs(M[j][i]) > fabs(M[p][i]))
						p = j;
				for (int k = 0; k < 4; k++) {
					double tmp = M[i][k];
					M[i][k] = M[p][k], M[p][k] = tmp;
				}
				if (fabs(M[i][i]) < 1e-12)
					continue;
				for (int j = 0; j < 3; j++)
					if (j != i) {
						double f = M[j][i] / M[i][i];
						for (int k = i; k < 4; k++)
							M[j][k] -= f * M[i][k];
					}
			}
			double a = M[0][3] / M[0][0], b = M[1][3] / M[1][1], d = M[2][3] / M[2][2];
			double amp = hypot(a, b), ph = atan2(-b, a);
			// residual pass
			double rss = 0, rmax = 0;
			size_t rmax_k = 0;
			cr = T->cr, ci = T->ci;
			for (size_t k = 0; k < n; k++) {
				double r = x[k] - (a * cr + b * ci + d);
				rss += r * r;
				if (fabs(r) > rmax)
					rmax = fabs(r), rmax_k = k;
				double nr = cr * T->wr - ci * T->wi, ni = cr * T->wi + ci * T->wr;
				cr = nr, ci = ni;
			}
			// renormalise the phasor to stop numeric drift
			double mag = hypot(cr, ci);
			T->cr = cr / mag, T->ci = ci / mag;
			if (n < BLOCK)
				continue; // ignore trailing partial block
			if (T->blocks == T->cap) {
				T->cap = T->cap ? T->cap * 2 : 4096;
				T->amps = realloc(T->amps, T->cap * sizeof(double));
				T->phases = realloc(T->phases, T->cap * sizeof(double));
				T->flags = realloc(T->flags, T->cap);
			}
			T->flags[T->blocks] = 0;
			T->amps[T->blocks] = amp;
			T->phases[T->blocks] = ph;
			T->blocks++;
			double rrms = sqrt(rss / n);
			T->resid_rms_sum += rrms;
			if (amp < min_amp) {
				T->silent_blocks++;
				if (events < max_events && (T->silent_blocks == 1 || T->blocks < 2 || T->amps[T->blocks - 2] >= min_amp)) {
					printf("event ch%d t=%.3fs silence/dropout amp=%.1f dBFS\n", T->ch, (double)pos / w.rate,
					       20 * log10(amp + 1e-12));
					events++;
				}
				continue;
			}
			// Blocks at the tone onset or right after a dropout contain a level change by
			// construction (the dropout itself is already reported); skip their spike test.
			bool boundary = T->first_tone_s < 0 || (T->blocks >= 2 && T->amps[T->blocks - 2] < min_amp);
			if (boundary)
				T->onset_pos = pos;
			if (T->first_tone_s < 0)
				T->first_tone_s = (double)pos / w.rate;
			bool settling = (double)(pos - T->onset_pos) < settle_ms * w.rate / 1000.0;
			T->amp_sum += amp;
			// A clean tone leaves only noise; a discontinuity leaves a spike. Threshold: 2% of amplitude.
			if (!boundary && !settling && rmax > 0.02 * amp) {
				T->glitch_blocks++;
				T->flags[T->blocks - 1] |= 1;
				if (events < max_events) {
					printf("event ch%d t=%.5fs discontinuity residual=%.1f dB rel tone\n", T->ch,
					       (double)(pos + rmax_k) / w.rate, 20 * log10(rmax / amp));
					events++;
				}
			}
			if (!settling && T->blocks >= 2 && T->amps[T->blocks - 2] >= min_amp) {
				double dp = remainder(ph - T->phases[T->blocks - 2], 2 * M_PI);
				// slow drift moves phase by far less than 0.05 rad per 10 ms block
				if (fabs(dp) > 0.05) {
					T->phase_steps++;
					T->flags[T->blocks - 1] |= 2;
					if (events < max_events) {
						printf("event ch%d t=%.3fs phase step %.3f rad (~%+.2f samples)\n", T->ch, (double)pos / w.rate, dp,
						       -dp / (2 * M_PI * T->hz / w.rate));
						events++;
					}
				}
			}
		}
		// tone presence of every listed tone on every channel (first 10 s only, cheap)
		if (pos < (uint64_t)w.rate * 10)
			for (int t = 0; t < nt; t++)
				for (int c = 0; c < nch; c++) {
					double om = 2 * M_PI * tones[t].hz / w.rate, re = 0, im = 0;
					for (size_t k = 0; k < n; k++) {
						double v = sample_at(raw + 1 + k * fbytes + (size_t)c * (w.bits / 8), &w);
						re += v * cos(om * (double)(pos + k));
						im += v * sin(om * (double)(pos + k));
					}
					cross[t][c] += 2 * hypot(re, im) / n;
				}
		pos += n;
	}
	int fail = 0;
	if (pos != w.frames) {
		printf("FAIL short read at frame %llu\n", (unsigned long long)pos);
		fail = 1;
	}
	for (int t = 0; t < nt; t++) {
		tone_t *T = &tones[t];
		double amp_med = median(T->amps, T->blocks);
		// drift: linear fit of unwrapped phase over blocks that carry the tone
		double sx = 0, sy = 0, sxx = 0, sxy = 0, prev = 0, unwrap = 0;
		uint64_t m = 0;
		for (uint64_t i = 0; i < T->blocks; i++) {
			if (T->amps[i] < min_amp)
				continue;
			double p = T->phases[i];
			if (m)
				unwrap += remainder(p - prev, 2 * M_PI);
			prev = p;
			double tt = (double)i * BLOCK / w.rate;
			sx += tt, sy += unwrap, sxx += tt * tt, sxy += tt * unwrap;
			m++;
		}
		double slope = m > 1 ? (m * sxy - sx * sy) / (m * sxx - sx * sx) : 0; // rad/s
		double ppm = slope / (2 * M_PI * T->hz) * 1e6;
		printf("tone ch%d %.1fHz: median_amp=%.2f dBFS blocks=%llu silent=%llu discontinuities=%llu phase_steps=%llu "
		       "first_tone_s=%.3f freq_error_ppm=%+.3f resid=%.1f dB\n",
		       T->ch, T->hz, 20 * log10(amp_med + 1e-12), (unsigned long long)T->blocks,
		       (unsigned long long)T->silent_blocks, (unsigned long long)T->glitch_blocks,
		       (unsigned long long)T->phase_steps, T->first_tone_s, ppm,
		       20 * log10(T->resid_rms_sum / (T->blocks ? T->blocks : 1) / (amp_med + 1e-12) + 1e-12));
		uint64_t nb = 0;
		for (uint64_t i = 0; i < 10ull * w.rate / BLOCK && i < T->blocks; i++)
			nb++;
		printf("  presence (first 10 s):");
		for (int c = 0; c < nch; c++)
			printf(" ch%d=%.1f", c, 20 * log10(cross[t][c] / (nb ? nb : 1) + 1e-12));
		printf("\n");
		// Channel order: among the channels under test, this tone must be strongest on its own.
		// (The same source may legitimately appear on other channels, e.g. a pre-fader send.)
		int best = T->ch;
		for (int u = 0; u < nt; u++)
			if (tones[u].ch < nch && cross[t][tones[u].ch] > cross[t][best])
				best = tones[u].ch;
		if (amp_med < min_amp) {
			printf("FAIL ch%d: tone %.1f Hz not present (wrong source or silent)\n", T->ch, T->hz);
			fail = 1;
		} else if (best != T->ch) {
			printf("FAIL ch%d: tone %.1f Hz is strongest on ch%d (channel order)\n", T->ch, T->hz, best);
			fail = 1;
		}
		// Silence after the tone first appeared is a gap (dropout). Discontinuities within
		// two blocks of a gap edge are part of that gap.
		uint64_t lead = T->first_tone_s >= 0 ? (uint64_t)(T->first_tone_s * w.rate / BLOCK) : T->blocks;
		uint8_t *near_gap = calloc(T->blocks + 1, 1);
		int gaps = 0, long_gaps = 0;
		double longest_ms = 0;
		for (uint64_t i = lead; i < T->blocks;) {
			if (T->amps[i] >= min_amp) {
				i++;
				continue;
			}
			uint64_t j = i;
			while (j < T->blocks && T->amps[j] < min_amp)
				j++;
			double ms = (double)(j - i) * BLOCK * 1000.0 / w.rate;
			printf("gap ch%d t=%.3fs duration=%.0f ms\n", T->ch, (double)i * BLOCK / w.rate, ms);
			gaps++;
			if (ms > longest_ms)
				longest_ms = ms;
			if (ms > max_gap_ms)
				long_gaps++;
			for (uint64_t k = i >= 2 ? i - 2 : 0; k < j + 2 && k < T->blocks; k++)
				near_gap[k] = 1;
			i = j;
		}
		uint64_t unexplained = 0;
		for (uint64_t i = 0; i < T->blocks; i++)
			if (T->flags[i] && !near_gap[i])
				unexplained++;
		free(near_gap);
		printf("  gaps=%d (expected %d) longest_gap_ms=%.0f unexplained_discontinuities=%llu\n", gaps, expect_gaps,
		       longest_ms, (unsigned long long)unexplained);
		if (gaps != expect_gaps || long_gaps || unexplained) {
			printf("FAIL ch%d: %d gaps (expected %d, %d longer than %.0f ms), %llu discontinuities outside gaps\n", T->ch,
			       gaps, expect_gaps, long_gaps, max_gap_ms, (unsigned long long)unexplained);
			fail = 1;
		}
		free(T->amps);
		free(T->phases);
		free(T->flags);
	}
	printf("%s\n", fail ? "RESULT FAIL" : "RESULT PASS");
	fclose(w.f);
	free(raw);
	free(x);
	return fail;
}
