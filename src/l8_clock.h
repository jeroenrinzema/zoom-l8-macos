// Device timeline and clock recovery.
//
// The timeline counts frames at the L-8's sample clock. A second-order delay-locked
// loop (Adriaensen, "Using a DLL to filter time") tracks the mapping between timeline
// frames and host time from noisy USB completion timestamps. When USB is gone the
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
	double max_abs_err; // largest phase error seen since reset (seconds), diagnostics
	uint64_t clamped;   // updates whose error was clamped (outliers)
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

#ifdef __cplusplus
}
#endif
