// Capture ring indexed by absolute timeline position (frames).
//
// One writer (USB completions) and any number of readers (Core Audio IO threads),
// lock-free. A read returns exactly the frames stored at the requested positions, or
// silence for positions that hold no valid data (not yet written, already overwritten,
// or inside a USB gap). Readers therefore can never see duplicated or shifted frames.
#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define L8_RING_FRAMES (1u << 17) // 2.73 s at 48 kHz
// L-8 capture slots 0..11: Master L/R, Ch 1..6, Ch 7 L/R, Ch 8 L/R.
#define L8_RING_CHANNELS 12
// Frames just behind the overwrite edge are treated as invalid so a slow reader never
// races the writer.
#define L8_RING_GUARD 8192

typedef struct {
	// Relaxed atomics: plain loads/stores on arm64 and x86_64, but well-defined under the
	// C11 memory model for the seqlock and for a reader that is lapped by the writer.
	_Atomic(float) data[L8_RING_FRAMES * L8_RING_CHANNELS];
	_Atomic uint32_t seq;
	// valid runs: [run_start, write_end) and the previous run [prev_start, prev_end)
	_Atomic int64_t run_start, write_end, prev_start, prev_end;
} l8_ring;

typedef struct {
	uint64_t frames_read;
	uint64_t frames_missing_future; // requested before the data arrived (reader too early)
	uint64_t frames_missing_past;   // already overwritten (reader too late)
	uint64_t frames_missing_gap;    // inside a USB gap
} l8_ring_read_stats;

void l8_ring_init(l8_ring *r);
// Writer: begin a new run at timeline position `start` (>= current write_end).
void l8_ring_begin_run(l8_ring *r, int64_t start);
// Writer: append frames to the current run. `interleaved` holds frames*L8_RING_CHANNELS floats.
void l8_ring_write(l8_ring *r, const float *interleaved, uint32_t frames);
// Writer: append frames converting from L-8 slots (int32, `stride` >= L8_RING_CHANNELS slots per
// frame, slots 0..L8_RING_CHANNELS-1 used).
void l8_ring_write_slots(l8_ring *r, const int32_t *slots, uint32_t stride, uint32_t frames);
int64_t l8_ring_write_end(const l8_ring *r);
// Reader: copy channels [first, first+channels) of frames [tl, tl+frames) into out
// (frames*channels interleaved floats); invalid positions are zero.
// Requires first + channels <= L8_RING_CHANNELS.
void l8_ring_read(const l8_ring *r, int64_t tl, uint32_t frames, uint32_t first, uint32_t channels, float *out,
                  l8_ring_read_stats *stats);

#ifdef __cplusplus
}
#endif
