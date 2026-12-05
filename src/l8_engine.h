// L-8 USB streaming engine.
//
// Talks to the Zoom LiveTrak L-8 (USB 1686:0525) directly via IOUSBHost.
// Protocol (verified against the device descriptors, see docs/protocol.md):
//   interface 1 alt 3: bulk OUT 0x01, interface 2 alt 3: bulk IN 0x82
//   frames of 32 slots x 4 bytes (S32LE), 4 frames per 512-byte packet
//   capture slots: 0 Master L, 1 Master R, 2..11 inputs
//   playback slots: 0..3 USB 1..4
//
// Design rules (stability):
//   - only interfaces are opened, never the device; the device is never reset
//     or re-enumerated by this engine.
//   - all completions run on one serial queue owned by the engine.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define L8_VENDOR_ID 0x1686
#define L8_PRODUCT_ID 0x0525
#define L8_SLOTS 32
#define L8_FRAME_BYTES (L8_SLOTS * 4)
#define L8_CAPTURE_CHANNELS 12
#define L8_PLAYBACK_CHANNELS 4
#define L8_SAMPLE_RATE 48000

typedef struct l8_engine l8_engine;

typedef struct {
	uint64_t frames_in;          // capture frames delivered
	uint64_t frames_out;         // playback frames submitted and completed
	uint64_t in_transfers;       // completed IN transfers
	uint64_t out_transfers;      // completed OUT transfers
	uint64_t in_errors;          // IN completions with error status
	uint64_t out_errors;         // OUT completions with error status
	uint64_t in_partial_bytes;   // IN completions that were not a multiple of a frame
	uint64_t in_short;           // IN completions shorter than requested
	uint32_t last_in_status;     // IOReturn
	uint32_t last_out_status;    // IOReturn
	uint64_t first_in_host_time; // mach_absolute_time of first IN completion
	uint64_t last_in_host_time;  // mach_absolute_time of latest IN completion
} l8_stats;

typedef enum {
	L8_EVENT_STARTED = 1,
	L8_EVENT_STOPPED_ERROR, // stream died (device gone, pipe error, interface seized)
	L8_EVENT_TERMINATED,    // device/interface terminated (unplug, re-enumeration)
	L8_EVENT_CLOSE_REQUESTED, // another client asked us to give up an interface (seize)
} l8_event;

typedef struct {
	// Called on the engine queue with `frames` interleaved frames of L8_SLOTS int32
	// samples each. host_time is mach_absolute_time at completion.
	void (*capture)(void *ctx, const int32_t *slots, uint32_t frames, uint64_t host_time);
	// Optional. Fill `frames` frames of L8_SLOTS slots (pre-zeroed) for playback. `queued`:
	// frames of the OUT transfers submitted before this one that have not completed yet
	// (this transfer plays after them).
	void (*playback)(void *ctx, int32_t *slots, uint32_t frames, uint32_t queued);
	// Optional. OUT transfers to keep queued (1..in_flight), asked at every OUT completion;
	// default in_flight. Below the current queue, completed buffers are held back until the
	// queue has drained to it; above, a few extra buffers are submitted per completion.
	uint32_t (*out_depth)(void *ctx);
	void (*event)(void *ctx, l8_event ev, int32_t detail);
	void *ctx;
} l8_callbacks;

typedef struct {
	uint32_t frames_per_xfer; // multiple of 4; default 32
	uint32_t in_flight;       // outstanding IN requests and OUT buffers; default 16
} l8_options;

// Returns NULL and sets *err (IOReturn) on failure.
l8_engine *l8_engine_open(const l8_options *opt, const l8_callbacks *cb, int32_t *err);
// Reads the clock source sample rate (UAC2 CUR on clock 0x28). 0 on failure.
uint32_t l8_engine_sample_rate(l8_engine *e);
int32_t l8_engine_start(l8_engine *e);
void l8_engine_stop(l8_engine *e);
// Test hook: abort the IN pipe while streaming, which ends the stream with an error event.
void l8_engine_inject_fault(l8_engine *e);
void l8_engine_close(l8_engine *e);
void l8_engine_get_stats(l8_engine *e, l8_stats *out);

#ifdef __cplusplus
}
#endif
