// Device timeline and clock recovery.
//
// The timeline counts frames at the L-8's sample clock. A second-order delay-locked
// loop (Adriaensen, "Using a DLL to filter time") tracks the mapping between timeline
// frames and host time from USB completion timestamps. Those timestamps are only ever
// late (scheduling, batching: inside coreaudiod's driver helper the completion thread
// wakes every few ms and handles everything pending at once), so the loop is fed the
// earliest completion of every 100 ms window, the cleanest estimate of real arrival time. When USB is gone the
// timeline free-runs at the last estimated rate, so Core Audio's clock never stops or
// jumps; when USB returns, the new stream is anchored onto the running timeline.
//
// Writer: one thread (USB completions). Readers: any thread, lock-free (seqlock).
#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
	// DLL state, guarded by seq (odd while being written)
	_Atomic uint32_t seq;
	_Atomic double anchor_tl; // timeline position of the anchor
	_Atomic double anchor_t;  // host seconds at anchor
	_Atomic double period;    // seconds per frame
	// writer-only
	double nominal_period;
	double bandwidth_hz;
	uint64_t updates;
	bool locked; // a USB stream is feeding the loop
	// current observation window
	uint32_t win_n;
	double win_start_t;
	double win_min_err; // earliest (smallest) lateness in the window, seconds
	int64_t win_min_tl;
	double win_min_t;
	uint32_t big_run; // consecutive windows with an offset beyond the resync threshold
	// diagnostics (atomic: read from other threads)
	_Atomic uint64_t windows;      // loop updates
	_Atomic uint64_t resyncs;      // phase re-anchors after a persistent large offset
	_Atomic double last_err;       // phase error of the last window, seconds
	_Atomic double max_abs_err;    // largest window phase error since the stream began, seconds
} l8_clock;

void l8_clock_init(l8_clock *c, double rate, double now_s);
// Timeline position (frames, fractional) at host time t (seconds). Lock-free.
double l8_clock_tl_at(const l8_clock *c, double t);
// Host time (seconds) at timeline position tl. Lock-free.
double l8_clock_t_at(const l8_clock *c, double tl);
// Current estimated sample rate (frames per second). Lock-free.
double l8_clock_rate(const l8_clock *c);

// Writer API.
// A new USB stream delivered its first `frames` frames at host time t. Returns the
// timeline position of the first of those frames, chosen so the stream continues the
// running timeline and never overlaps frames already written (min_tl).
int64_t l8_clock_begin_stream(l8_clock *c, double t, uint32_t frames, int64_t min_tl);
// The stream delivered frames up to (exclusive) timeline position end_tl at host time t.
void l8_clock_update(l8_clock *c, int64_t end_tl, double t);
// The USB stream ended; keep free-running at the last rate.
void l8_clock_end_stream(l8_clock *c);

#ifdef L8_TESTING
// Direct access to the published snapshot, for concurrency tests.
void l8_clock_test_publish(l8_clock *c, double anchor_tl, double anchor_t, double period);
void l8_clock_test_read(const l8_clock *c, double out[3]);
#endif

#ifdef __cplusplus
}
#endif
