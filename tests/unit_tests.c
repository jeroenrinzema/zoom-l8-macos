// Deterministic unit tests for the clock (DLL/timeline) and the capture ring.
// Build and run: make test
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/l8_clock.h"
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

static void test_ring_basic(void) {
	static l8_ring r;
	l8_ring_init(&r);
	float in[2 * 1000], out[2 * 1000];
	for (int i = 0; i < 1000; i++)
		in[2 * i] = (float)i, in[2 * i + 1] = (float)-i;
	l8_ring_begin_run(&r, 5000);
	l8_ring_write(&r, in, 1000);
	l8_ring_read_stats st = {0};
	l8_ring_read(&r, 5000, 1000, out, &st);
	CHECK(!memcmp(in, out, sizeof in), "readback mismatch");
	CHECK(st.frames_read == 1000, "frames_read %llu", (unsigned long long)st.frames_read);
	// read spanning the end: 500 valid, 500 future
	memset(&st, 0, sizeof st);
	l8_ring_read(&r, 5500, 1000, out, &st);
	CHECK(st.frames_read == 500 && st.frames_missing_future == 500, "future split %llu/%llu",
	      (unsigned long long)st.frames_read, (unsigned long long)st.frames_missing_future);
	CHECK(out[2 * 499] == 999 && out[2 * 500] == 0, "boundary values");
	// gap then new run: previous run stays readable, gap is silence
	l8_ring_begin_run(&r, 10000);
	l8_ring_write(&r, in, 1000);
	memset(&st, 0, sizeof st);
	l8_ring_read(&r, 5900, 4200, (float[2 * 4200]){0}, &st);
	CHECK(st.frames_read == 100 + 100 && st.frames_missing_gap == 4000, "gap stats read %llu gap %llu",
	      (unsigned long long)st.frames_read, (unsigned long long)st.frames_missing_gap);
	// overwritten data is reported as past, never returned
	for (int k = 0; k < (int)(L8_RING_FRAMES / 1000) + 2; k++)
		l8_ring_write(&r, in, 1000);
	memset(&st, 0, sizeof st);
	l8_ring_read(&r, 10000, 1000, out, &st);
	CHECK(st.frames_missing_past == 1000, "overwritten frames returned: past=%llu", (unsigned long long)st.frames_missing_past);
	printf("ring basic: ok\n");
}

// Concurrent writer/reader: every frame carries its own timeline position. Any value the
// reader sees must equal the position it asked for (no duplicated or shifted frames).
static l8_ring cring;
static _Atomic int stop_flag;
static void *writer(void *arg) {
	(void)arg;
	float buf[2 * 37];
	int64_t pos = 1;
	l8_ring_begin_run(&cring, pos);
	while (!atomic_load(&stop_flag)) {
		for (int i = 0; i < 37; i++)
			buf[2 * i] = buf[2 * i + 1] = (float)((pos + i) % 1000000);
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
	float out[2 * 512];
	for (int iter = 0; iter < 400000; iter++) {
		int64_t end = l8_ring_write_end(&cring);
		int64_t tl = end - (int64_t)(urand() * (L8_RING_FRAMES + 4000)) + 1000; // includes future & overwritten
		l8_ring_read(&cring, tl, 512, out, NULL);
		for (int i = 0; i < 512; i++) {
			float v = out[2 * i];
			if (v == 0)
				continue;
			valid++;
			if (v != (float)((tl + i) % 1000000) || out[2 * i + 1] != v)
				bad++;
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
	test_ring_concurrent();
	test_clock_snapshot_concurrent();
	printf(failures ? "UNIT TESTS FAILED (%d)\n" : "UNIT TESTS PASSED\n", failures);
	return failures != 0;
}
