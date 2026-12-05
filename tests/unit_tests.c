// Deterministic unit tests for the clock (DLL/timeline), the capture ring and the playback
// path (playback ring, OUT fill position and queue depth).
// Build and run: make test
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/l8_clock.h"
#include "../src/l8_playback.h"
#include "../src/l8_ring.h"

static int failures;
#define CHECK(cond, ...)                                                                                               \
	do {                                                                                                               \
		if (!(cond)) {                                                                                                 \
			failures++;                                                                                                \
			printf("FAIL %s:%d: ", __FILE__, __LINE__);                                                                \
			printf(__VA_ARGS__);                                                                                       \
			printf("\n");                                                                                              \
		}                                                                                                              \
	} while (0)

// xorshift + Box-Muller: deterministic jitter
static uint64_t rng = 0x9E3779B97F4A7C15ull;
static double urand(void) {
	rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
	return (rng >> 11) * (1.0 / 9007199254740992.0);
}
static double gauss(void) { return sqrt(-2 * log(urand() + 1e-300)) * cos(2 * M_PI * urand()); }

#define SAFETY_FRAMES 1536.0
// Simulates a USB stream from a device whose clock runs at `rate`, delivering 32-frame
// chunks. Completion lateness follows what was measured on the L-8 (60 s, 90k
// completions): ~0.5 ms spread, a late tail, and rare scheduler stalls of up to 12 ms.
// Checks lock, rate estimate and the data-availability invariant HAL relies on: at any
// time the clock is never more than SAFETY_FRAMES ahead of the frames actually written.
static void test_clock_tracks_device(double ppm) {
	l8_clock c;
	double rate = 48000.0 * (1 + ppm * 1e-6);
	double t0 = 1000.0;
	l8_clock_init(&c, 48000, t0);
	double true_t = t0 + 0.5; // device starts 0.5 s after plugin init
	int64_t written = l8_clock_begin_stream(&c, true_t + 32 / rate, 32, 0) + 32;
	double worst_lead = -1e9, stall_until = 0;
	uint64_t total = 32;
	double last_zero_host = -1;
	for (int i = 0; i < 48000 / 32 * 600; i++) { // 10 minutes
		total += 32;
		double ideal = true_t + total / rate;
		double obs = ideal + 0.0005 * urand();
		if (urand() < 0.02)
			obs += -0.0003 * log(urand() + 1e-300); // late tail, mean 0.3 ms
		if (urand() < 1e-4)
			stall_until = ideal + 0.012 * urand(); // rare scheduler stall up to 12 ms
		if (obs < stall_until)
			obs = stall_until;
		written += 32;
		l8_clock_update(&c, written, obs);
		double lead = l8_clock_tl_at(&c, obs) - (double)written;
		// just before this completion, the previous chunk was the newest data
		double lead_before = l8_clock_tl_at(&c, obs - 1e-6) - (double)(written - 32);
		if (lead > worst_lead)
			worst_lead = lead;
		if (lead_before > worst_lead)
			worst_lead = lead_before;
		// zero timestamps (period 16384) must have strictly increasing host times
		if (i % 4096 == 0) {
			double tl_now = l8_clock_tl_at(&c, obs);
			double k = floor(tl_now / 16384) * 16384;
			double h = l8_clock_t_at(&c, k);
			CHECK(h <= obs + 1e-9, "zero timestamp in the future: %f > %f", h, obs);
			if (last_zero_host >= 0)
				CHECK(h >= last_zero_host, "zero timestamp host time went backwards");
			last_zero_host = h;
		}
	}
	double est_ppm = (l8_clock_rate(&c) / 48000.0 - 1) * 1e6;
	printf("clock %+.0f ppm device: estimate %+.3f ppm, worst clock lead over data %.1f frames, resyncs %llu\n", ppm,
	       est_ppm, worst_lead, (unsigned long long)c.resyncs);
	CHECK(fabs(est_ppm - ppm) < 1.0, "rate estimate off: %f vs %f ppm", est_ppm, ppm);
	CHECK(worst_lead < SAFETY_FRAMES, "clock ran %.1f frames ahead of data (safety %f)", worst_lead, SAFETY_FRAMES);
}

// USB disappears for 5 s and comes back: the timeline must keep running across the gap,
// the new stream must continue it (no overlap, no jump back), and the anchor must not jump.
static void test_clock_gap_and_resume(void) {
	l8_clock c;
	l8_clock_init(&c, 48000, 0);
	int64_t w = l8_clock_begin_stream(&c, 0.001, 32, 0) + 32;
	double t = 0.001;
	for (int i = 0; i < 48000 / 32 * 20; i++) {
		t += 32 / 48000.0;
		w += 32;
		l8_clock_update(&c, w, t + 0.0001 * gauss());
	}
	l8_clock_end_stream(&c);
	double before = l8_clock_tl_at(&c, t + 5.0);
	double resume_t = t + 5.0;
	int64_t start = l8_clock_begin_stream(&c, resume_t, 32, w);
	double after = l8_clock_tl_at(&c, resume_t);
	CHECK(start >= w, "new stream overlaps old data: %lld < %lld", (long long)start, (long long)w);
	CHECK(fabs((double)(start - w) - 5.0 * 48000) < 64, "gap length wrong: %lld frames", (long long)(start - w));
	CHECK(fabs(after - before) < 1.0, "timeline jumped by %f frames on resume", after - before);
	printf("gap/resume: gap %lld frames (expected 240000), timeline jump %.3f frames\n", (long long)(start - w),
	       after - before);
}

// A restarted stream can begin with a burst of buffered chunks (all completing at once)
// and then continue in real time, or begin early and then lag. Either way the rate
// estimate must stay put and the clock must end up no further ahead of the data than
// the safety offset allows, within a bounded time.
static void test_clock_restart(int burst_chunks, double late_offset_s) {
	l8_clock c;
	l8_clock_init(&c, 48000, 0);
	double t = 0.001;
	int64_t w = l8_clock_begin_stream(&c, t, 32, 0) + 32;
	for (int i = 0; i < 48000 / 32 * 30; i++) { // 30 s steady state
		t += 32 / 48000.0;
		w += 32;
		l8_clock_update(&c, w, t + 0.0004 * urand());
	}
	double rate_before = l8_clock_rate(&c);
	l8_clock_end_stream(&c);
	t += 0.3; // stream down for 300 ms
	w = l8_clock_begin_stream(&c, t, 32, w) + 32;
	for (int i = 0; i < burst_chunks; i++) { // burst: buffered chunks complete immediately
		w += 32;
		l8_clock_update(&c, w, t + 0.00001 * i);
	}
	// then real time, optionally with every completion later than the first one implied
	double worst_lead_after_1s = -1e9;
	double t_rt = t + late_offset_s;
	for (int i = 0; i < 48000 / 32 * 60; i++) {
		t_rt += 32 / 48000.0;
		w += 32;
		double obs = t_rt + 0.0004 * urand();
		l8_clock_update(&c, w, obs);
		double lead = l8_clock_tl_at(&c, obs - 1e-6) - (double)(w - 32);
		if (t_rt - t > 1.0 && lead > worst_lead_after_1s)
			worst_lead_after_1s = lead;
	}
	double drift_ppm = (l8_clock_rate(&c) / rate_before - 1) * 1e6;
	printf("restart burst=%d late=%.0f ms: rate change %+.2f ppm, worst clock lead after 1 s %.1f frames, resyncs %llu\n",
	       burst_chunks, late_offset_s * 1000, drift_ppm, worst_lead_after_1s, (unsigned long long)c.resyncs);
	CHECK(fabs(drift_ppm) < 2, "rate wound up by %.1f ppm after restart", drift_ppm);
	CHECK(worst_lead_after_1s < SAFETY_FRAMES, "clock %.1f frames ahead of data after restart", worst_lead_after_1s);
}

// Completion handling as observed inside coreaudiod's driver helper: the USB completion
// thread runs in batches (it wakes every 1-12 ms and timestamps every pending completion
// with its wake time) and occasionally stalls for 50-300 ms. Over 30 simulated minutes the
// clock must stay locked: never more than the safety offset ahead of the data, never far
// behind it (latency), rate within a few ppm, and no persistent outlier state.
static void test_clock_batched(double ppm) {
	l8_clock c;
	double rate = 48000.0 * (1 + ppm * 1e-6);
	l8_clock_init(&c, 48000, 0);
	double next_wake = 0.01, t_chunk = 0.01;
	int64_t w = -1;
	double worst_lead = -1e9, worst_lag = -1e9;
	const double SIM_S = 30 * 60;
	while (t_chunk < SIM_S) {
		t_chunk += 32 / rate; // the next chunk completes (in hardware) at t_chunk
		if (t_chunk > next_wake) {
			// the thread wakes later than the chunk; stalls sometimes
			double gap = 0.001 + 0.011 * urand();
			if (urand() < 0.0005)
				gap += 0.05 + 0.25 * urand();
			next_wake = t_chunk + gap * urand();
		}
		double obs = next_wake > t_chunk ? next_wake : t_chunk;
		if (w < 0)
			w = l8_clock_begin_stream(&c, obs, 32, 0) + 32;
		else {
			w += 32;
			l8_clock_update(&c, w, obs);
		}
		if (t_chunk > 60) { // after one minute of settling
			// clock lead over the data (frames), evaluated at the real time of this chunk
			double lead = l8_clock_tl_at(&c, t_chunk) - (double)w;
			if (lead > worst_lead)
				worst_lead = lead;
			if (-lead > worst_lag)
				worst_lag = -lead;
		}
	}
	double est_ppm = (l8_clock_rate(&c) / 48000.0 - 1) * 1e6;
	printf("batched %+.0f ppm: estimate %+.2f ppm, worst lead %.0f frames, worst lag %.0f frames\n", ppm, est_ppm,
	       worst_lead, worst_lag);
	CHECK(fabs(est_ppm - ppm) < 5, "rate estimate %.2f ppm, device %.0f ppm", est_ppm, ppm);
	CHECK(worst_lead < SAFETY_FRAMES, "clock %.0f frames ahead of data", worst_lead);
	CHECK(worst_lag < 48000 * 0.1, "clock %.0f frames behind data (latency)", worst_lag);
}

#define RC L8_RING_CHANNELS

static void test_ring_basic(void) {
	static l8_ring r;
	static float in[RC * 1000], out[RC * 1000], wide[RC * 4200];
	l8_ring_init(&r);
	for (int i = 0; i < 1000; i++)
		for (int c = 0; c < RC; c++)
			in[RC * i + c] = (float)(c % 2 ? -i : i) + 1000.0f * c;
	l8_ring_begin_run(&r, 5000);
	l8_ring_write(&r, in, 1000);
	l8_ring_read_stats st = {0};
	l8_ring_read(&r, 5000, 1000, 0, RC, out, &st);
	CHECK(!memcmp(in, out, sizeof in), "readback mismatch");
	CHECK(st.frames_read == 1000, "frames_read %llu", (unsigned long long)st.frames_read);
	// read spanning the end: 500 valid, 500 future
	memset(&st, 0, sizeof st);
	l8_ring_read(&r, 5500, 1000, 0, RC, out, &st);
	CHECK(st.frames_read == 500 && st.frames_missing_future == 500, "future split %llu/%llu",
	      (unsigned long long)st.frames_read, (unsigned long long)st.frames_missing_future);
	CHECK(out[RC * 499] == 999 && out[RC * 499 + RC - 1] == -999 + 1000.0f * (RC - 1) && out[RC * 500] == 0 &&
	          out[RC * 500 + RC - 1] == 0,
	      "boundary values");
	// gap then new run: previous run stays readable, gap is silence
	l8_ring_begin_run(&r, 10000);
	l8_ring_write(&r, in, 1000);
	memset(&st, 0, sizeof st);
	l8_ring_read(&r, 5900, 4200, 0, RC, wide, &st);
	CHECK(st.frames_read == 100 + 100 && st.frames_missing_gap == 4000, "gap stats read %llu gap %llu",
	      (unsigned long long)st.frames_read, (unsigned long long)st.frames_missing_gap);
	// overwritten data is reported as past, never returned
	for (int k = 0; k < (int)(L8_RING_FRAMES / 1000) + 2; k++)
		l8_ring_write(&r, in, 1000);
	memset(&st, 0, sizeof st);
	l8_ring_read(&r, 10000, 1000, 0, RC, out, &st);
	CHECK(st.frames_missing_past == 1000, "overwritten frames returned: past=%llu", (unsigned long long)st.frames_missing_past);
	printf("ring basic: ok\n");
}

// L-8 capture slot `k` of frame `f`, exactly representable after the ring's int32 -> float
// conversion, so every read value identifies its frame and slot.
static int32_t slot_value(int64_t f, int k) { return (int32_t)(((f % 4096) * 32 + k) << 14); }
static float slot_float(int64_t f, int k) { return (float)slot_value(f, k) * (1.0f / 2147483648.0f); }

// Channel-range reads: the Master device reads slots [0, 2), the Multitrack device [0, 12).
// Each must get exactly those slots of the requested frames, in order, from the USB layout
// (32 slots per frame, slots 12..31 not stored).
static void test_ring_channel_range(void) {
	enum { STRIDE = 32, N = 3000 };
	static l8_ring r;
	static int32_t slots[STRIDE * N];
	static float out[RC * N];
	l8_ring_init(&r);
	for (int f = 0; f < N; f++)
		for (int k = 0; k < STRIDE; k++)
			slots[STRIDE * f + k] = k < RC ? slot_value(f, k) : INT32_MIN; // unused slots carry junk
	l8_ring_begin_run(&r, 100);
	l8_ring_write_slots(&r, slots, STRIDE, N);
	static const struct {
		uint32_t first, n;
	} ranges[] = {{0, 2}, {0, RC}, {8, 4}, {RC - 1, 1}};
	for (size_t q = 0; q < sizeof ranges / sizeof *ranges; q++) {
		uint32_t first = ranges[q].first, n = ranges[q].n;
		l8_ring_read_stats st = {0};
		// data frames [50, 1050) of the run that starts at timeline position 100
		int64_t tl = 50;
		memset(out, 0xAB, sizeof out);
		l8_ring_read(&r, 100 + tl, 1000, first, n, out, &st);
		uint64_t bad = 0;
		for (int i = 0; i < 1000; i++)
			for (uint32_t c = 0; c < n; c++)
				bad += out[(size_t)i * n + c] != slot_float(tl + i, (int)(first + c));
		CHECK(bad == 0 && st.frames_read == 1000, "range [%u, %u): %llu wrong values, %llu read", first, first + n,
		      (unsigned long long)bad, (unsigned long long)st.frames_read);
		// spanning the end of the data: valid frames, then all channels zero, nothing beyond n written
		memset(out, 0xAB, sizeof out);
		memset(&st, 0, sizeof st);
		l8_ring_read(&r, 100 + N - 10, 20, first, n, out, &st);
		bad = 0;
		for (int i = 0; i < 20; i++)
			for (uint32_t c = 0; c < n; c++)
				bad += out[(size_t)i * n + c] != (i < 10 ? slot_float(N - 10 + i, (int)(first + c)) : 0.0f);
		uint8_t guard[sizeof(float)];
		memset(guard, 0xAB, sizeof guard);
		CHECK(bad == 0 && st.frames_read == 10 && st.frames_missing_future == 10 && !memcmp(&out[20 * n], guard, sizeof guard),
		      "range [%u, %u) at the end: %llu wrong values, read %llu future %llu", first, first + n,
		      (unsigned long long)bad, (unsigned long long)st.frames_read, (unsigned long long)st.frames_missing_future);
	}
	printf("ring channel range: ok\n");
}

// Concurrent writer/reader: every frame carries its own timeline position, and every channel
// its index on top. Any value the reader sees must equal the position and channel it asked
// for (no duplicated, shifted or torn frames).
#define CH_STEP 1048576.0f // 2^20: position % 1e6 + c * 2^20 stays exact in a float
static l8_ring cring;
static _Atomic int stop_flag;
static void *writer(void *arg) {
	(void)arg;
	float buf[RC * 37];
	int64_t pos = 1;
	l8_ring_begin_run(&cring, pos);
	while (!atomic_load(&stop_flag)) {
		for (int i = 0; i < 37; i++)
			for (int c = 0; c < RC; c++)
				buf[RC * i + c] = (float)((pos + i) % 1000000) + c * CH_STEP;
		l8_ring_write(&cring, buf, 37);
		pos += 37;
		if (pos % 7400 == 0) { // periodic gaps
			pos += 911;
			l8_ring_begin_run(&cring, pos);
		}
	}
	return NULL;
}
// The real-time IO thread reads the clock while the USB thread publishes updates: every
// snapshot a reader gets must come from one publication (never torn), and publications
// must never appear to go backwards.
static l8_clock g_snap_clock;
static _Atomic int g_snap_done;
static void *snap_writer(void *arg) {
	(void)arg;
	for (int k = 1; k <= 2000000; k++)
		l8_clock_test_publish(&g_snap_clock, k, 2.0 * k, 3.0 * k);
	atomic_store(&g_snap_done, 1);
	return NULL;
}

static void test_clock_snapshot_concurrent(void) {
	l8_clock_init(&g_snap_clock, 48000, 0);
	l8_clock_test_publish(&g_snap_clock, 0, 0, 0);
	atomic_store(&g_snap_done, 0);
	pthread_t th;
	pthread_create(&th, NULL, snap_writer, NULL);
	uint64_t reads = 0, torn = 0, backwards = 0;
	double last = 0;
	while (!atomic_load(&g_snap_done)) {
		double v[3];
		l8_clock_test_read(&g_snap_clock, v);
		reads++;
		if (v[1] != 2 * v[0] || v[2] != 3 * v[0])
			torn++;
		if (v[0] < last)
			backwards++;
		last = v[0];
	}
	pthread_join(th, NULL);
	printf("clock snapshot concurrent: %llu reads, %llu torn, %llu backwards\n", (unsigned long long)reads,
	       (unsigned long long)torn, (unsigned long long)backwards);
	CHECK(torn == 0, "%llu torn clock snapshots", (unsigned long long)torn);
	CHECK(backwards == 0, "%llu snapshots older than one already read", (unsigned long long)backwards);
}

static void test_ring_concurrent(void) {
	l8_ring_init(&cring);
	pthread_t th;
	pthread_create(&th, NULL, writer, NULL);
	uint64_t reads = 0, bad = 0, valid = 0;
	float out[RC * 512];
	for (int iter = 0; iter < 400000; iter++) {
		// alternate the Master (slots 0..1) and Multitrack (slots 0..11) reads
		uint32_t n = iter % 2 ? 2 : RC;
		int64_t end = l8_ring_write_end(&cring);
		int64_t tl = end - (int64_t)(urand() * (L8_RING_FRAMES + 4000)) + 1000; // includes future & overwritten
		l8_ring_read(&cring, tl, 512, 0, n, out, NULL);
		for (int i = 0; i < 512; i++) {
			float v = out[n * i];
			if (v == 0)
				continue;
			valid++;
			bool ok = v == (float)((tl + i) % 1000000);
			for (uint32_t c = 1; c < n; c++)
				ok &= out[n * i + c] == v + c * CH_STEP;
			bad += !ok;
		}
		reads++;
	}
	atomic_store(&stop_flag, 1);
	pthread_join(th, NULL);
	printf("ring concurrent: %llu reads, %llu valid frames, %llu wrong\n", (unsigned long long)reads,
	       (unsigned long long)valid, (unsigned long long)bad);
	CHECK(bad == 0, "%llu frames returned at the wrong position", (unsigned long long)bad);
	CHECK(valid > 0, "reader never saw data");
}

// ---------------------------------------------------------------- playback ring

// Playback sample for timeline position p: exact as a float and after the ring's S32
// conversion, so every value read identifies its position.
static float play_value(int64_t p) { return (float)((p % 4096) + 1) / 8192.0f; }
static int32_t play_s32(int64_t p) { return (int32_t)(((p % 4096) + 1) << 18); }

// Writes positions [tl, tl+n) as HAL would: L = sign * value, R = -L.
static void play_write(l8_play_ring *r, int64_t tl, uint32_t n, float sign) {
	float buf[2 * 256];
	while (n) {
		uint32_t k = n < 256 ? n : 256;
		for (uint32_t i = 0; i < k; i++) {
			buf[2 * i] = sign * play_value(tl + i);
			buf[2 * i + 1] = -sign * play_value(tl + i);
		}
		l8_play_ring_write(r, tl, buf, k);
		tl += k, n -= k;
	}
}

#define PSTRIDE 32 // L-8 slots per frame
#define PFIRST 2   // read into slots 2/3 (USB 3-4), as the device does
#define PSENTINEL 0x5A5A5A5A

// Reads [tl, tl+n) the way the USB engine does (into two slots of 32-slot frames) and
// checks every frame: positions in `valid` must hold sign * value, all others silence; the
// other slots must stay untouched. Returns the number of wrong frames.
typedef struct {
	int64_t from, to;
	float sign;
} play_span;
static uint64_t play_check(const l8_play_ring *r, int64_t tl, uint32_t n, const play_span *valid, int nvalid,
                           l8_play_read_stats *st) {
	static int32_t slots[PSTRIDE * 8192];
	for (size_t i = 0; i < (size_t)PSTRIDE * n; i++)
		slots[i] = PSENTINEL;
	l8_play_ring_read_slots(r, tl, n, slots + PFIRST, PSTRIDE, st);
	uint64_t bad = 0;
	for (uint32_t i = 0; i < n; i++) {
		int64_t p = tl + i;
		int32_t want_l = 0, want_r = 0;
		for (int v = 0; v < nvalid; v++)
			if (p >= valid[v].from && p < valid[v].to)
				want_l = valid[v].sign > 0 ? play_s32(p) : -play_s32(p), want_r = -want_l;
		const int32_t *f = slots + (size_t)i * PSTRIDE;
		bool ok = f[PFIRST] == want_l && f[PFIRST + 1] == want_r;
		for (int s = 0; s < PSTRIDE; s++)
			ok &= s == PFIRST || s == PFIRST + 1 || f[s] == PSENTINEL;
		bad += !ok;
	}
	return bad;
}

static void test_play_ring(void) {
	static l8_play_ring r;
	l8_play_read_stats st = {0};
	uint64_t bad;

	// nothing written yet: silence, and not an underrun (the output has not started)
	l8_play_ring_init(&r);
	bad = play_check(&r, 0, 512, NULL, 0, &st);
	CHECK(bad == 0 && st.frames_read == 0 && st.frames_underrun == 0, "empty ring: %llu wrong, read %llu under %llu",
	      (unsigned long long)bad, (unsigned long long)st.frames_read, (unsigned long long)st.frames_underrun);

	// contiguous writes read back exactly; unwritten positions are silence; positions past the
	// written end are underruns, positions before the run are not
	play_write(&r, 1000, 512, 1);
	play_write(&r, 1512, 300, 1);
	memset(&st, 0, sizeof st);
	bad = play_check(&r, 900, 1000, (play_span[]){{1000, 1812, 1}}, 1, &st);
	CHECK(bad == 0 && st.frames_read == 812 && st.frames_underrun == 88, "contiguous: %llu wrong, read %llu under %llu",
	      (unsigned long long)bad, (unsigned long long)st.frames_read, (unsigned long long)st.frames_underrun);

	// HAL skips ahead: the unread rest of the run stays readable, the gap is silence (not an underrun)
	play_write(&r, 3000, 100, 1);
	memset(&st, 0, sizeof st);
	bad = play_check(&r, 1700, 1500, (play_span[]){{1000, 1812, 1}, {3000, 3100, 1}}, 2, &st);
	CHECK(bad == 0 && st.frames_read == 212 && st.frames_underrun == 100, "skip ahead: %llu wrong, read %llu under %llu",
	      (unsigned long long)bad, (unsigned long long)st.frames_read, (unsigned long long)st.frames_underrun);

	// HAL writes again from an earlier position: the new data replaces the old from there on;
	// the old data after the new run's end is never returned
	play_write(&r, 3050, 20, -1);
	memset(&st, 0, sizeof st);
	bad = play_check(&r, 2990, 120, (play_span[]){{3000, 3050, 1}, {3050, 3070, -1}}, 2, &st);
	CHECK(bad == 0 && st.frames_read == 70 && st.frames_underrun == 40, "rewrite: %llu wrong, read %llu under %llu",
	      (unsigned long long)bad, (unsigned long long)st.frames_read, (unsigned long long)st.frames_underrun);

	// IO stops: silent at once, no underruns
	l8_play_ring_stop(&r);
	memset(&st, 0, sizeof st);
	bad = play_check(&r, 2990, 120, NULL, 0, &st);
	CHECK(bad == 0 && st.frames_read == 0 && st.frames_underrun == 0, "after stop: %llu wrong, read %llu under %llu",
	      (unsigned long long)bad, (unsigned long long)st.frames_read, (unsigned long long)st.frames_underrun);
	// IO restarts exactly where it stopped: a new run, the data from before the stop stays gone
	play_write(&r, 3070, 30, 1);
	memset(&st, 0, sizeof st);
	bad = play_check(&r, 2990, 120, (play_span[]){{3070, 3100, 1}}, 1, &st);
	CHECK(bad == 0 && st.frames_read == 30 && st.frames_underrun == 10, "restart: %llu wrong, read %llu under %llu",
	      (unsigned long long)bad, (unsigned long long)st.frames_read, (unsigned long long)st.frames_underrun);
	// ... and a restart at an earlier position never brings back data from before the stop
	l8_play_ring_stop(&r);
	play_write(&r, 2000, 10, -1);
	memset(&st, 0, sizeof st);
	bad = play_check(&r, 1990, 1200, (play_span[]){{2000, 2010, -1}}, 1, &st);
	CHECK(bad == 0 && st.frames_read == 10, "restart earlier: %llu wrong, read %llu", (unsigned long long)bad,
	      (unsigned long long)st.frames_read);

	// overwritten positions are silence, not underruns
	play_write(&r, 2010, L8_PLAY_RING_FRAMES + 1000, 1);
	memset(&st, 0, sizeof st);
	bad = play_check(&r, 2000, 1000, NULL, 0, &st);
	CHECK(bad == 0 && st.frames_read == 0 && st.frames_underrun == 0, "overwritten: %llu wrong, read %llu under %llu",
	      (unsigned long long)bad, (unsigned long long)st.frames_read, (unsigned long long)st.frames_underrun);

	// conversion: full scale clips, NaN is silence
	l8_play_ring_init(&r);
	float v[8] = {1.5f, -1.5f, 1.0f, -1.0f, NAN, 0.5f, -0.25f, 0};
	l8_play_ring_write(&r, 0, v, 4);
	int32_t s[4 * PSTRIDE];
	l8_play_ring_read_slots(&r, 0, 4, s, PSTRIDE, NULL);
	CHECK(s[0] == INT32_MAX && s[1] == INT32_MIN && s[PSTRIDE] == INT32_MAX && s[PSTRIDE + 1] == INT32_MIN &&
	          s[2 * PSTRIDE] == 0 && s[2 * PSTRIDE + 1] == 1 << 30 && s[3 * PSTRIDE] == -(1 << 29) && s[3 * PSTRIDE + 1] == 0,
	      "conversion");
	printf("playback ring: ok\n");
}

// Concurrent writer (HAL IO thread) and reader (USB engine): the writer writes contiguous
// chunks, skips ahead, rewrites from earlier positions with other values and stops. Every
// frame the reader gets must be the value of its own position from one of the runs, never
// torn between two; and a read that starts after a stop must be silent.
static l8_play_ring g_pring;
static _Atomic int g_play_done;
static _Atomic uint32_t g_play_stopped, g_play_acked;
static void *play_writer(void *arg) {
	(void)arg;
	float buf[2 * 37];
	int64_t pos = 1;
	float sign = 1;
	uint32_t gen = 0;
	for (uint64_t chunk = 1; !atomic_load(&g_play_done); chunk++) {
		for (int i = 0; i < 37; i++) {
			buf[2 * i] = sign * play_value(pos + i);
			buf[2 * i + 1] = -sign * play_value(pos + i);
		}
		l8_play_ring_write(&g_pring, pos, buf, 37);
		pos += 37;
		if (chunk % 200 == 0) {
			pos += 911; // HAL skipped ahead
		} else if (chunk % 70 == 0) {
			pos -= 50; // rewrite the last 50 frames with the other sign
			sign = -sign;
		}
		if (chunk % 1000 == 0) {
			// IO stops; nothing is written until the reader has read once after the stop
			l8_play_ring_stop(&g_pring);
			atomic_store(&g_play_stopped, ++gen);
			for (int spin = 0; spin < 10000000 && atomic_load(&g_play_acked) != gen && !atomic_load(&g_play_done); spin++)
				sched_yield();
		}
	}
	return NULL;
}

static void test_play_ring_concurrent(void) {
	l8_play_ring_init(&g_pring);
	pthread_t th;
	pthread_create(&th, NULL, play_writer, NULL);
	static int32_t slots[PSTRIDE * 64];
	uint64_t reads = 0, valid = 0, bad = 0, stop_checks = 0, after_stop = 0;
	uint32_t acked = 0;
	for (int iter = 0; iter < 300000; iter++) {
		uint32_t stopped = atomic_load(&g_play_stopped);
		int64_t end = atomic_load_explicit(&g_pring.write_end, memory_order_relaxed);
		int64_t tl = end - (int64_t)(urand() * 3000) + 200; // includes not-yet-written positions
		l8_play_ring_read_slots(&g_pring, tl, 64, slots, PSTRIDE, NULL);
		uint64_t nonzero = 0;
		for (int i = 0; i < 64; i++) {
			int32_t l = slots[PSTRIDE * i], r = slots[PSTRIDE * i + 1];
			if (!l && !r)
				continue;
			nonzero++;
			int32_t want = tl + i >= 0 ? play_s32(tl + i) : 0;
			bad += !((l == want && r == -want) || (l == -want && r == want));
		}
		valid += nonzero;
		if (stopped != acked) {
			// the stop happened before this read began, and the writer waits for us
			stop_checks++;
			after_stop += nonzero;
			atomic_store(&g_play_acked, stopped);
			acked = stopped;
		}
		reads++;
	}
	atomic_store(&g_play_done, 1);
	pthread_join(th, NULL);
	printf("playback ring concurrent: %llu reads, %llu valid frames, %llu wrong, %llu reads after a stop with %llu "
	       "frames of audio\n",
	       (unsigned long long)reads, (unsigned long long)valid, (unsigned long long)bad, (unsigned long long)stop_checks,
	       (unsigned long long)after_stop);
	CHECK(bad == 0, "%llu frames wrong or torn", (unsigned long long)bad);
	CHECK(valid > 0 && stop_checks > 0, "reader never saw data (%llu) or a stop (%llu)", (unsigned long long)valid,
	      (unsigned long long)stop_checks);
	CHECK(after_stop == 0, "%llu frames of audio read after a stop", (unsigned long long)after_stop);
}

// ---------------------------------------------------------------- OUT fill position and depth

static void test_out_pos_basic(void) {
	l8_out_pos p;
	uint32_t silent = 99;
	l8_out_pos_reset(&p);
	int64_t a = l8_out_pos_next(&p, 1000.4, 1.0, 0, 64, &silent);
	int64_t b = l8_out_pos_next(&p, 1000.6, 1.0, 64, 64, &silent);
	CHECK(a == 1000 && b == 1064 && silent == 0, "first positions %lld %lld silent %u", (long long)a, (long long)b,
	      silent);
	// a stream that starts with transfers already queued begins after them
	l8_out_pos_reset(&p);
	a = l8_out_pos_next(&p, 500.0, 2.0, 640, 64, &silent);
	CHECK(a == 1140, "established at %lld, want 1140", (long long)a);
	// queue depth policy: hold back at or above the target, refill, grow a few at a time
	CHECK(l8_out_submit_count(16, 16, 10) == 0 && l8_out_submit_count(300, 16, 10) == 0, "hold back");
	CHECK(l8_out_submit_count(15, 16, 10) == 1, "refill");
	CHECK(l8_out_submit_count(100, 512, 400) == 1 + L8_OUT_GROW_STEP && l8_out_submit_count(510, 512, 400) == 2,
	      "grow");
	CHECK(l8_out_submit_count(0, 512, 3) == 3, "limited by idle buffers");
	CHECK(l8_out_depth(false) == L8_OUT_IDLE_DEPTH && l8_out_depth(true) == L8_OUT_ACTIVE_DEPTH, "depths");
	printf("out position basics: ok\n");
}

// Model of the OUT stream, driving l8_out_submit_count and l8_out_pos_next exactly as
// l8_engine.m and l8_device.m do. The L-8 takes one 64-frame transfer per 64 frames of its
// clock (and plays nothing when the queue is empty); the completions reach the engine when
// its thread wakes, in batches and sometimes after long stalls.
typedef struct {
	double seconds;
	double active_from, active_until; // an output device's IO runs in [from, until)
	double wake_max_s;                // the completion thread wakes every 0.5 ms .. this
	double stall_every_s, stall_max_s; // random stalls: mean interval, longest (0: none)
	double stall_at_s, stall_s;       // one stall at a fixed time
	double jump_at_s, jump_frames;    // the timeline estimate steps (clock re-anchored)
	double measure_from_s;            // read-ahead is measured from here on
} out_sim_cfg;

typedef struct {
	uint64_t dry_ticks;   // 64-frame periods the L-8 found the queue empty
	uint64_t label_jumps; // transfers whose position does not follow the previous one
	uint64_t resyncs, silent_frames;
	int64_t offset_first, offset_last, offset_min, offset_max; // position - L-8 clock of each played transfer
	double max_read_ahead;   // largest (end of a filled transfer - timeline now) while an output runs
	double drained_after_s;  // output start until the queue held at most the active depth
	double grown_after_s;    // output stop until the queue held the idle depth again
} out_sim_result;

static void out_sim(const out_sim_cfg *c, out_sim_result *r) {
	enum { CAP = 1024, X = L8_OUT_XFER_FRAMES };
	static int64_t hw[CAP]; // transfers queued at the L-8, in order
	uint32_t head = 0, n_hw = 0, done = 0, pending = 0, idle = L8_OUT_IDLE_DEPTH;
	l8_out_pos pos;
	l8_out_pos_reset(&pos);
	memset(r, 0, sizeof *r);
	r->max_read_ahead = -1e9;
	r->drained_after_s = r->grown_after_s = -1;
	bool played = false, stalled_once = false;
	int64_t last = 0;
	double next_wake = 0, next_stall = c->stall_every_s > 0 ? c->stall_every_s * 2 * urand() : 1e300;
	for (uint64_t k = 0;; k++) {
		double t = (double)k * X / 48000.0, T = (double)k * X;
		if (t >= c->seconds)
			break;
		bool active = t >= c->active_from && t < c->active_until;
		if (k > 0) { // the L-8 takes the next transfer
			if (n_hw) {
				int64_t label = hw[head];
				head = (head + 1) % CAP, n_hw--, done++;
				int64_t off = label - (int64_t)T;
				if (!played)
					r->offset_first = r->offset_min = r->offset_max = off;
				else if (label != last + X)
					r->label_jumps++;
				r->offset_min = off < r->offset_min ? off : r->offset_min;
				r->offset_max = off > r->offset_max ? off : r->offset_max;
				r->offset_last = off;
				last = label, played = true;
			} else {
				r->dry_ticks++;
			}
			if (t < next_wake)
				continue;
		}
		// the completion thread runs: each completion frees its buffer and refills
		double now_tl = T + 3.0 * gauss() + (t >= c->jump_at_s ? c->jump_frames : 0);
		uint32_t target = l8_out_depth(active);
		uint32_t todo = k == 0 ? 1 : done; // k == 0: the engine starts the stream
		for (; todo; todo--) {
			uint32_t n = target;
			if (k > 0) {
				done--, pending--, idle++;
				n = l8_out_submit_count(pending, target, idle);
			}
			for (; n && idle; n--) {
				uint32_t silent;
				int64_t label = l8_out_pos_next(&pos, now_tl, t, (int64_t)pending * X, X, &silent);
				r->silent_frames += silent;
				if (active && t >= c->measure_from_s && label + X - now_tl > r->max_read_ahead)
					r->max_read_ahead = label + X - now_tl;
				hw[(head + n_hw++) % CAP] = label;
				pending++, idle--;
			}
		}
		done = 0;
		if (active && r->drained_after_s < 0 && pending <= L8_OUT_ACTIVE_DEPTH)
			r->drained_after_s = t - c->active_from;
		if (t >= c->active_until && r->grown_after_s < 0 && pending == L8_OUT_IDLE_DEPTH)
			r->grown_after_s = t - c->active_until;
		next_wake = t + 0.0005 + (c->wake_max_s - 0.0005) * urand();
		if (t >= next_stall) {
			next_wake = t + c->stall_max_s * urand();
			next_stall = next_wake + c->stall_every_s * 2 * urand();
		}
		if (!stalled_once && c->stall_s > 0 && t >= c->stall_at_s) {
			next_wake = t + c->stall_s;
			stalled_once = true;
		}
	}
	r->resyncs = pos.resyncs;
}

static void print_out_sim(const char *name, const out_sim_result *r) {
	printf("OUT %s: dry %llu, position jumps %llu, resyncs %llu, silent %llu, offset %lld..%lld (first %lld, last %lld), "
	       "read-ahead %.0f, drained %.3f s, regrown %.3f s\n",
	       name, (unsigned long long)r->dry_ticks, (unsigned long long)r->label_jumps, (unsigned long long)r->resyncs,
	       (unsigned long long)r->silent_frames, (long long)r->offset_min, (long long)r->offset_max,
	       (long long)r->offset_first, (long long)r->offset_last, r->max_read_ahead, r->drained_after_s,
	       r->grown_after_s);
}

// Bound the output safety offset is derived from: a transfer's end is never further ahead of
// the timeline than this when it is filled (l8_plugin.c, kOutputSafetyOffset).
#define READ_AHEAD_MAX (L8_OUT_ACTIVE_DEPTH * L8_OUT_XFER_FRAMES + L8_OUT_TOLERANCE)

static void test_out_stream(void) {
	out_sim_result r;
	// Idle, then an output runs for 4 s, then idle again; the completion thread wakes every
	// 0.5-3 ms. The queue drains to the active depth and grows back without the L-8 ever
	// running dry, and every frame keeps its place: positions stay contiguous and each plays
	// at the same offset from the L-8 clock throughout.
	out_sim(&(out_sim_cfg){.seconds = 10, .active_from = 2, .active_until = 6, .wake_max_s = 0.003,
	                       .jump_at_s = 1e9, .measure_from_s = 0},
	        &r);
	print_out_sim("idle/active/idle", &r);
	CHECK(r.dry_ticks == 0 && r.label_jumps == 0 && r.resyncs == 0 && r.silent_frames == 0,
	      "depth transitions: dry %llu, jumps %llu, resyncs %llu", (unsigned long long)r.dry_ticks,
	      (unsigned long long)r.label_jumps, (unsigned long long)r.resyncs);
	CHECK(r.offset_min == r.offset_max, "play offset moved: %lld..%lld", (long long)r.offset_min, (long long)r.offset_max);
	CHECK(r.drained_after_s > 0 && r.drained_after_s < 0.75, "drained after %.3f s", r.drained_after_s);
	CHECK(r.grown_after_s >= 0 && r.grown_after_s < 0.3, "regrown after %.3f s", r.grown_after_s);
	CHECK(r.max_read_ahead <= READ_AHEAD_MAX, "read %.0f frames ahead (max %d)", r.max_read_ahead, READ_AHEAD_MAX);

	// Idle for 5 minutes while the driver helper is throttled: batches every 0.5-12 ms and
	// stalls of up to 450 ms. The deep queue rides through, and stalls are not mistaken for drift.
	out_sim(&(out_sim_cfg){.seconds = 300, .active_from = 1e9, .active_until = 1e9, .wake_max_s = 0.012,
	                       .stall_every_s = 5, .stall_max_s = 0.45, .jump_at_s = 1e9},
	        &r);
	print_out_sim("idle with stalls", &r);
	CHECK(r.dry_ticks == 0 && r.label_jumps == 0 && r.resyncs == 0, "idle stalls: dry %llu, jumps %llu, resyncs %llu",
	      (unsigned long long)r.dry_ticks, (unsigned long long)r.label_jumps, (unsigned long long)r.resyncs);

	// An output runs for 5 minutes with batches every 0.5-12 ms and stalls of up to 15 ms.
	out_sim(&(out_sim_cfg){.seconds = 300, .active_from = 1, .active_until = 1e9, .wake_max_s = 0.012,
	                       .stall_every_s = 20, .stall_max_s = 0.015, .jump_at_s = 1e9, .measure_from_s = 0},
	        &r);
	print_out_sim("active", &r);
	CHECK(r.dry_ticks == 0 && r.label_jumps == 0 && r.resyncs == 0, "active: dry %llu, jumps %llu, resyncs %llu",
	      (unsigned long long)r.dry_ticks, (unsigned long long)r.label_jumps, (unsigned long long)r.resyncs);
	CHECK(r.max_read_ahead <= READ_AHEAD_MAX, "active: read %.0f frames ahead (max %d)", r.max_read_ahead,
	      READ_AHEAD_MAX);

	// A 40 ms stall while an output runs: the 21 ms queue runs dry, so every later frame
	// would play ~19 ms late. The position is re-established once and the offset restored.
	out_sim(&(out_sim_cfg){.seconds = 8, .active_from = 1, .active_until = 1e9, .wake_max_s = 0.003, .stall_at_s = 3,
	                       .stall_s = 0.040, .jump_at_s = 1e9, .measure_from_s = 0},
	        &r);
	print_out_sim("active, 40 ms stall", &r);
	CHECK(r.dry_ticks > 0 && r.resyncs == 1 && llabs(r.offset_last - r.offset_first) <= 128,
	      "underrun recovery: dry %llu, resyncs %llu, offset %lld -> %lld", (unsigned long long)r.dry_ticks,
	      (unsigned long long)r.resyncs, (long long)r.offset_first, (long long)r.offset_last);
	CHECK(r.max_read_ahead <= READ_AHEAD_MAX, "after the stall: read %.0f frames ahead", r.max_read_ahead);

	// The timeline estimate steps 30 ms forward (clock re-anchored): the fill position
	// follows once, skipping ahead.
	out_sim(&(out_sim_cfg){.seconds = 6, .active_from = 1, .active_until = 1e9, .wake_max_s = 0.003,
	                       .jump_at_s = 3, .jump_frames = 1440, .measure_from_s = 0},
	        &r);
	print_out_sim("timeline +30 ms", &r);
	CHECK(r.dry_ticks == 0 && r.resyncs == 1 && r.label_jumps == 1 && r.silent_frames == 0 &&
	          llabs(r.offset_last - r.offset_first - 1440) <= 128,
	      "timeline step forward: resyncs %llu, jumps %llu, offset %lld -> %lld", (unsigned long long)r.resyncs,
	      (unsigned long long)r.label_jumps, (long long)r.offset_first, (long long)r.offset_last);
	CHECK(r.max_read_ahead <= READ_AHEAD_MAX, "timeline step forward: read %.0f frames ahead", r.max_read_ahead);

	// ... and 30 ms back: the position moves back once; positions already sent are not sent
	// again (silence instead), and the read-ahead is back within bounds afterwards.
	out_sim(&(out_sim_cfg){.seconds = 6, .active_from = 1, .active_until = 1e9, .wake_max_s = 0.003,
	                       .jump_at_s = 3, .jump_frames = -1440, .measure_from_s = 3.5},
	        &r);
	print_out_sim("timeline -30 ms", &r);
	CHECK(r.dry_ticks == 0 && r.resyncs == 1 && r.silent_frames > 1440 - 128 && r.silent_frames <= 1440 + 128 &&
	          llabs(r.offset_last - r.offset_first + 1440) <= 128,
	      "timeline step back: resyncs %llu, silent %llu, offset %lld -> %lld", (unsigned long long)r.resyncs,
	      (unsigned long long)r.silent_frames, (long long)r.offset_first, (long long)r.offset_last);
	CHECK(r.max_read_ahead <= READ_AHEAD_MAX, "timeline step back: read %.0f frames ahead", r.max_read_ahead);
}

int main(void) {
	test_clock_tracks_device(0);
	test_clock_tracks_device(+100);
	test_clock_tracks_device(-100);
	test_clock_gap_and_resume();
	test_clock_restart(40, 0);      // burst of 40 buffered chunks, then real time
	test_clock_restart(0, 0.020);   // data consistently 20 ms later than the first completion implied
	test_clock_restart(64, 0.050);  // both
	test_clock_batched(0);
	test_clock_batched(+50);
	test_clock_batched(-50);
	test_ring_basic();
	test_ring_channel_range();
	test_ring_concurrent();
	test_clock_snapshot_concurrent();
	test_play_ring();
	test_play_ring_concurrent();
	test_out_pos_basic();
	test_out_stream();
	printf(failures ? "UNIT TESTS FAILED (%d)\n" : "UNIT TESTS PASSED\n", failures);
	return failures != 0;
}
