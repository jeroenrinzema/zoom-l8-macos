// Playback path: Core Audio output devices -> L-8 USB returns.
//
// Each stereo output device (USB 1-2, USB 3-4) has a playback ring indexed by absolute
// timeline position, like the capture ring. HAL's IO thread writes the device's mix at the
// timeline position its output sample time maps to; the USB engine reads every OUT transfer
// at that transfer's own timeline position (the fill position). A position holds audio only
// if it was written in the device's current run, so a read never replays old data: a write
// that does not continue the previous one starts a new run, and stopping the device's IO
// silences the ring at once.
//
// The OUT stream's fill position and queue depth are plain C here so they can be tested:
//   - Fill position: the timeline position of the next OUT frame. It is established as
//     "timeline now + frames already queued" when the OUT stream starts and then advances
//     by the frames of every transfer, so the frame sequence sent to the L-8 stays
//     contiguous and a frame's position is the timeline time it is played at. Each fill
//     compares the position with the queue it implies; a persistent offset (the L-8 ran
//     dry, or the clock re-anchored) re-establishes it.
//   - Queue depth: deep while no output device runs (while no app does IO, macOS throttles
//     the driver helper and USB completions stall for up to ~450 ms; queued transfers ride
//     through that), shallow while one does (playback latency). Shrinking holds completed
//     buffers back until the queue has drained to the target; growing submits a few extra
//     buffers per completion. Neither creates a gap in the frame sequence.
#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define L8_PLAY_RING_FRAMES (1u << 15) // 683 ms at 48 kHz
#define L8_PLAY_CHANNELS 2
// Frames just behind the overwrite edge are treated as invalid so a slow reader never races
// the writer (HAL writes at most one IO buffer between a reader's checks).
#define L8_PLAY_RING_GUARD 8192

#define L8_OUT_XFER_FRAMES 64 // frames per OUT transfer (the engine's frames_per_xfer)
// The two depths can be overridden for experiments (-DL8_OUT_ACTIVE_DEPTH=N); the output
// safety offset follows the active depth.
// OUT transfers kept queued while no output device runs: 683 ms.
#ifndef L8_OUT_IDLE_DEPTH
#define L8_OUT_IDLE_DEPTH 512
#endif
// OUT transfers kept queued while an output device runs: 1024 frames, 21 ms.
#ifndef L8_OUT_ACTIVE_DEPTH
#define L8_OUT_ACTIVE_DEPTH 16
#endif
// Extra transfers submitted per OUT completion while the queue grows back to the idle depth
// (bounds the work added to one completion; 512 transfers are back in ~170 ms).
#define L8_OUT_GROW_STEP 4
// Frames the fill position may be off the queue it implies before it is re-established.
#define L8_OUT_TOLERANCE 384
// The offset is observed as the largest value in each window: a completion handled late
// only lowers it, so the largest is the cleanest estimate (as in the clock loop).
#define L8_OUT_WINDOW_S 0.1
#define L8_OUT_RESYNC_WINDOWS 2 // consecutive windows beyond the tolerance before re-establishing

// ---------------------------------------------------------------------------------------
// playback ring: one writer (the output device's HAL IO thread), one reader (USB engine),
// lock-free; l8_play_ring_stop may be called from any thread.

typedef struct {
	// Relaxed atomics: plain loads/stores on arm64 and x86_64, but well-defined under the
	// C11 memory model for the seqlock and for a reader that is lapped by the writer.
	_Atomic(float) data[L8_PLAY_RING_FRAMES * L8_PLAY_CHANNELS];
	_Atomic uint32_t seq; // seqlock over the bounds below (odd while being written)
	// valid runs: [run_start, write_end) and the readable part of the previous run
	_Atomic int64_t run_start, write_end, prev_start, prev_end;
	_Atomic uint32_t run_id;    // changes with every new run
	_Atomic uint32_t stop_mark; // value of `stops` when the current run began
	_Atomic uint32_t stops;     // bumped by every stop; a run from before a stop is invalid
} l8_play_ring;

typedef struct {
	uint64_t frames_read;     // frames that held audio
	uint64_t frames_underrun; // frames past the end of the running output's data (not written yet)
} l8_play_read_stats;

void l8_play_ring_init(l8_play_ring *r);
// Writer: `frames` interleaved stereo frames for timeline positions [tl, tl+frames).
void l8_play_ring_write(l8_play_ring *r, int64_t tl, const float *stereo, uint32_t frames);
// Any thread: the output stopped. Reads return silence until the next write starts a new run.
void l8_play_ring_stop(l8_play_ring *r);
// Reader: frames [tl, tl+frames) as S32 into slots[0] and slots[1] of each frame (`stride`
// int32 slots per frame); positions without valid data are zero.
void l8_play_ring_read_slots(const l8_play_ring *r, int64_t tl, uint32_t frames, int32_t *slots, uint32_t stride,
                             l8_play_read_stats *stats);

// ---------------------------------------------------------------------------------------
// OUT stream position and depth (USB engine queue only)

typedef struct {
	bool established;
	int64_t fill_tl;       // timeline position of the next frame to fill
	int64_t submitted_end; // end of the positions filled so far; never filled again in this stream
	double win_start_s;    // current observation window
	double win_max;
	uint32_t win_n;
	uint32_t bad_windows;
	double last_offset; // offset of the last complete window, frames
	uint64_t resyncs;
} l8_out_pos;

// The OUT stream (re)starts: the next fill establishes the position.
void l8_out_pos_reset(l8_out_pos *p);
// The next OUT transfer of `frames` frames is about to be filled. now_tl: timeline position at
// host time now_s; queued: frames of the OUT transfers submitted before it that have not
// completed yet. Returns the timeline position of the transfer's first frame; *silent is the
// number of leading frames that must stay silent (positions already sent once, after the
// position moved back).
int64_t l8_out_pos_next(l8_out_pos *p, double now_tl, double now_s, int64_t queued, uint32_t frames,
                        uint32_t *silent);

// OUT transfers to keep queued.
uint32_t l8_out_depth(bool output_running);
// OUT buffers to submit after a completion: `pending` transfers are still queued, `idle`
// buffers (including the one that just completed) are free. 0 holds the completed buffer
// back (the queue drains towards `target`); more than 1 grows the queue.
uint32_t l8_out_submit_count(uint32_t pending, uint32_t target, uint32_t idle);

#ifdef __cplusplus
}
#endif
