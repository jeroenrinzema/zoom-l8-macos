// L-8 device manager: owns the USB connection for the lifetime of the driver.
//
// - Claims the L-8 streaming interfaces whenever the device is present and streams
//   continuously (capture into the ring; the playback rings or zeros, and the diagnostic
//   tone, to the USB returns).
// - Reclaims within milliseconds after any loss (unplug, re-enumeration by another
//   driver) and retries every second.
// - If another driver holds the interfaces and takeover is enabled, re-enumerates the
//   device (rate-limited) and claims the interfaces as they reappear.
// - Feeds the clock (timeline) so Core Audio sees one continuous clock across USB gaps.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "l8_clock.h"
#include "l8_playback.h"
#include "l8_ring.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct l8_device l8_device;

// Stereo playback outputs: 0 = USB 1-2 (playback slots 0, 1), 1 = USB 3-4 (slots 2, 3).
#define L8_PLAY_OUTPUTS 2

typedef struct {
	bool usb_streaming;
	bool takeover_enabled;
	uint64_t sessions;        // USB streaming sessions started
	uint64_t losses;          // sessions that ended (unplug, re-enumeration, errors)
	uint64_t takeovers;       // re-enumerations performed to take the device over
	uint64_t open_failures;   // failed claim attempts
	uint64_t frames_captured; // total capture frames
	uint64_t usb_in_errors, usb_out_errors;
	uint64_t usb_stalls;      // gaps of more than 50 ms between USB completions (process not scheduled)
	double usb_last_stall_ms; // length of the last such gap
	double usb_last_stall_s;  // host seconds at its end
	double usb_max_gap_ms;    // longest gap between USB completions since load
	uint64_t clock_windows;   // clock loop updates (one per 100 ms while streaming)
	uint64_t clock_resyncs;   // clock phase re-anchors after a persistent large offset
	double clock_err_ms;      // phase error of the last loop update
	double clock_max_err_ms;  // largest phase error since the stream began
	double clock_lead_ms;     // how far the clock is ahead of the newest data (must stay below the safety offset)
	bool device_guard;        // the L-8 device is held open (blocks resets by other clients)
	uint64_t guard_failures;  // attempts to hold the device that failed (retried every second)
	int32_t last_error;       // IOReturn of the last failure
	uint32_t device_rate;     // rate reported by the L-8 at the last connect (0 = unknown)
	double clock_rate;        // estimated L-8 rate vs host clock
	double tone_remaining_s;  // diagnostic tone time left (0 = off)
	double last_change_s;     // host seconds of the last connect/loss
	uint32_t out_depth;           // OUT transfers the USB stream keeps queued now
	double out_lead_ms;           // OUT fill position ahead of the timeline (the OUT queue); 0 when not streaming
	uint64_t out_underrun_frames; // frames sent while an output ran that it had not written yet
	uint64_t out_resyncs;         // OUT fill position re-established after drifting from the queue
} l8_device_status;

l8_device *l8_device_create(bool takeover_enabled);
void l8_device_destroy(l8_device *d);

const l8_clock *l8_device_clock(l8_device *d);
const l8_ring *l8_device_ring(l8_device *d);
// Playback ring of an output (L8_PLAY_OUTPUTS); written by that output device's IO.
l8_play_ring *l8_device_play_ring(l8_device *d, uint32_t output);
// An output device's IO started or stopped. Stopping silences its ring at once. While any
// output runs, the USB OUT queue is kept short (playback latency).
void l8_device_set_playing(l8_device *d, uint32_t output, bool running);

void l8_device_set_takeover(l8_device *d, bool enabled);
// Diagnostic: 997 Hz on USB return 1 and 1499 Hz on USB return 2 at -20 dBFS for
// `seconds` (capped at 6 h), then automatically off. 0 turns it off. While on, it replaces
// the USB 1-2 output on those returns.
void l8_device_set_test_tone(l8_device *d, double seconds);
// Diagnostic: abort the running USB stream as a transfer error would, while the device
// stays present. Used to test recovery.
void l8_device_inject_fault(l8_device *d);
// Diagnostic: reset (re-enumerate) the L-8, a real USB disconnect/reconnect.
void l8_device_force_reenumerate(l8_device *d);
void l8_device_get_status(l8_device *d, l8_device_status *out);

// Host seconds (mach_absolute_time based) used for all clock math.
double l8_host_seconds(void);
double l8_host_ticks_to_seconds(uint64_t ticks);
uint64_t l8_host_seconds_to_ticks(double s);

#ifdef __cplusplus
}
#endif
