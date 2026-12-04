#include "l8_clock.h"

#include <math.h>

// Loop bandwidth. Completion jitter is ~±0.3 ms with rare late outliers (12 ms seen);
// the L-8 clock is within ppm of the host clock, so a slow loop is plenty.
#define L8_DLL_BANDWIDTH_HZ 0.05
// A completion later than this is a scheduling stall, not clock movement: it carries no
// timing information and is skipped (clamping it would bias the rate estimate, because
// stalls are always late). Earlier-than-predicted errors this large cannot come from
// scheduling and are clamped instead, so a genuine phase step is still followed slowly.
#define L8_DLL_STALL_S 0.0015
// A lateness that persists this many consecutive completions (~100 ms) is not a stall but
// a real offset between clock and data (e.g. after a stream restart). The loop then
// re-anchors its phase to the data; otherwise it could lock itself out for good.
#define L8_DLL_RESYNC_RUN 150
// Early completions (data ahead of the clock) are harmless; they pull the phase at most
// this fast and never touch the rate estimate, so a burst cannot wind the rate up.
#define L8_DLL_EARLY_SLEW 1000e-6
// The L-8 clock is within ~1 ppm of the host clock; never let the estimate wander further.
#define L8_DLL_MAX_PPM 300e-6

typedef struct {
	double anchor_tl, anchor_t, period;
} snap;

static snap read_snap(const l8_clock *c) {
	l8_clock *m = (l8_clock *)c;
	snap s;
	uint32_t a, b;
	do {
		a = atomic_load_explicit(&m->seq, memory_order_acquire);
		s.anchor_tl = atomic_load_explicit(&m->anchor_tl, memory_order_relaxed);
		s.anchor_t = atomic_load_explicit(&m->anchor_t, memory_order_relaxed);
		s.period = atomic_load_explicit(&m->period, memory_order_relaxed);
		atomic_thread_fence(memory_order_acquire);
		b = atomic_load_explicit(&m->seq, memory_order_relaxed);
	} while ((a & 1) || a != b);
	return s;
}

static void write_snap(l8_clock *c, double anchor_tl, double anchor_t, double period) {
	uint32_t s = atomic_load_explicit(&c->seq, memory_order_relaxed);
	atomic_store_explicit(&c->seq, s + 1, memory_order_relaxed);
	atomic_thread_fence(memory_order_release);
	atomic_store_explicit(&c->anchor_tl, anchor_tl, memory_order_relaxed);
	atomic_store_explicit(&c->anchor_t, anchor_t, memory_order_relaxed);
	atomic_store_explicit(&c->period, period, memory_order_relaxed);
	atomic_store_explicit(&c->seq, s + 2, memory_order_release);
}

void l8_clock_init(l8_clock *c, double rate, double now_s) {
	atomic_store(&c->seq, 0);
	c->nominal_period = 1.0 / rate;
	c->bandwidth_hz = L8_DLL_BANDWIDTH_HZ;
	c->updates = 0;
	c->locked = false;
	c->max_abs_err = 0;
	c->late_run = 0;
	atomic_store(&c->skipped_late, 0);
	atomic_store(&c->early, 0);
	atomic_store(&c->resyncs, 0);
	write_snap(c, 0, now_s, c->nominal_period);
}

double l8_clock_tl_at(const l8_clock *c, double t) {
	snap s = read_snap(c);
	return s.anchor_tl + (t - s.anchor_t) / s.period;
}

double l8_clock_t_at(const l8_clock *c, double tl) {
	snap s = read_snap(c);
	return s.anchor_t + (tl - s.anchor_tl) * s.period;
}

double l8_clock_rate(const l8_clock *c) { return 1.0 / read_snap(c).period; }

int64_t l8_clock_begin_stream(l8_clock *c, double t, uint32_t frames, int64_t min_tl) {
	// Continue the running timeline: the frames just received end "now".
	int64_t start = (int64_t)llround(l8_clock_tl_at(c, t)) - frames;
	if (start < min_tl)
		start = min_tl;
	c->locked = true;
	c->updates = 0;
	c->late_run = 0;
	// Anchor at the exact placement (moves the free-running anchor by < 1 frame unless
	// the start had to be pushed past already-written data).
	snap s = read_snap(c);
	write_snap(c, (double)(start + frames), t, s.period);
	return start;
}

void l8_clock_update(l8_clock *c, int64_t end_tl, double t) {
	if (!c->locked)
		return;
	snap s = read_snap(c);
	double frames = (double)end_tl - s.anchor_tl;
	if (frames <= 0)
		return;
	double predicted = s.anchor_t + frames * s.period;
	double err = t - predicted;
	if (fabs(err) > c->max_abs_err)
		c->max_abs_err = fabs(err);
	double dt = frames * s.period;
	if (err > L8_DLL_STALL_S) {
		atomic_fetch_add_explicit(&c->skipped_late, 1, memory_order_relaxed);
		if (++c->late_run >= L8_DLL_RESYNC_RUN) {
			// Persistent: the clock runs ahead of the data. Re-anchor on this completion.
			atomic_fetch_add_explicit(&c->resyncs, 1, memory_order_relaxed);
			c->late_run = 0;
			write_snap(c, (double)end_tl, t, s.period);
		}
		return; // a stall: keep the anchor, the next on-time completion is measured against it
	}
	c->late_run = 0;
	if (err < -L8_DLL_STALL_S) {
		atomic_fetch_add_explicit(&c->early, 1, memory_order_relaxed);
		double slew = L8_DLL_EARLY_SLEW * dt;
		write_snap(c, (double)end_tl, predicted - slew, s.period);
		return;
	}
	// Second-order DLL; gains scaled by the time this update covers.
	double w = 2 * M_PI * c->bandwidth_hz * dt;
	double b = sqrt(2) * w, cc = w * w;
	double new_t = predicted + b * err;
	double new_period = s.period + cc * err / frames;
	double lo = c->nominal_period * (1 - L8_DLL_MAX_PPM), hi = c->nominal_period * (1 + L8_DLL_MAX_PPM);
	if (new_period < lo)
		new_period = lo;
	if (new_period > hi)
		new_period = hi;
	write_snap(c, (double)end_tl, new_t, new_period);
	c->updates++;
}

void l8_clock_end_stream(l8_clock *c) { c->locked = false; }
