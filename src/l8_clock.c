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
	c->clamped = 0;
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
	if (err > L8_DLL_STALL_S) {
		c->clamped++;
		return; // keep the anchor; the next on-time completion is measured against it
	}
	if (err < -L8_DLL_STALL_S) {
		c->clamped++;
		err = -L8_DLL_STALL_S;
	}
	// Second-order DLL; gains scaled by the time this update covers.
	double dt = frames * s.period;
	double w = 2 * M_PI * c->bandwidth_hz * dt;
	double b = sqrt(2) * w, cc = w * w;
	double new_t = predicted + b * err;
	double new_period = s.period + cc * err / frames;
	// The L-8 is specified at 48 kHz; never let noise push the estimate beyond ±0.1 %.
	double lo = c->nominal_period * 0.999, hi = c->nominal_period * 1.001;
	if (new_period < lo)
		new_period = lo;
	if (new_period > hi)
		new_period = hi;
	write_snap(c, (double)end_tl, new_t, new_period);
	c->updates++;
}

void l8_clock_end_stream(l8_clock *c) { c->locked = false; }
