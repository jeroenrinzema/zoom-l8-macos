#include "l8_clock.h"

#include <math.h>

// Loop bandwidth: the L-8 clock is within ppm of the host clock, so a slow loop is plenty.
#define L8_DLL_BANDWIDTH_HZ 0.05
// The loop is fed once per window with the window's earliest completion.
#define L8_DLL_WINDOW_S 0.1
// An offset this large that persists for L8_DLL_RESYNC_WINDOWS windows is not jitter but a
// real step between clock and data (e.g. a restarted stream that began with buffered data):
// the loop then re-anchors its phase to the data instead of slewing for a long time.
#define L8_DLL_RESYNC_S 0.020
#define L8_DLL_RESYNC_WINDOWS 3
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
	c->win_n = 0;
	c->big_run = 0;
	atomic_store(&c->windows, 0);
	atomic_store(&c->resyncs, 0);
	atomic_store(&c->last_err, 0.0);
	atomic_store(&c->max_abs_err, 0.0);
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
	c->win_n = 0;
	c->big_run = 0;
	atomic_store(&c->max_abs_err, 0.0);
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
	// Within a window the anchor does not move, so all errors share one reference.
	double err = t - (s.anchor_t + frames * s.period);
	if (c->win_n == 0)
		c->win_start_t = t;
	if (c->win_n == 0 || err < c->win_min_err) {
		c->win_min_err = err;
		c->win_min_tl = end_tl;
		c->win_min_t = t;
	}
	c->win_n++;
	if (t - c->win_start_t < L8_DLL_WINDOW_S)
		return;

	// Window complete: update the loop with its earliest completion.
	double e = c->win_min_err;
	double tl_m = (double)c->win_min_tl, t_m = c->win_min_t;
	c->win_n = 0;
	atomic_store_explicit(&c->last_err, e, memory_order_relaxed);
	if (fabs(e) > atomic_load_explicit(&c->max_abs_err, memory_order_relaxed))
		atomic_store_explicit(&c->max_abs_err, fabs(e), memory_order_relaxed);
	atomic_fetch_add_explicit(&c->windows, 1, memory_order_relaxed);
	if (fabs(e) > L8_DLL_RESYNC_S) {
		if (++c->big_run >= L8_DLL_RESYNC_WINDOWS) {
			c->big_run = 0;
			atomic_fetch_add_explicit(&c->resyncs, 1, memory_order_relaxed);
			write_snap(c, tl_m, t_m, s.period); // phase jump to the data; keep the rate
		}
		return;
	}
	c->big_run = 0;
	double fm = tl_m - s.anchor_tl;
	double predicted = s.anchor_t + fm * s.period;
	double dt = fm * s.period;
	double w = 2 * M_PI * c->bandwidth_hz * dt;
	double b = sqrt(2) * w, cc = w * w;
	double new_period = s.period + cc * e / fm;
	double lo = c->nominal_period * (1 - L8_DLL_MAX_PPM), hi = c->nominal_period * (1 + L8_DLL_MAX_PPM);
	if (new_period < lo)
		new_period = lo;
	if (new_period > hi)
		new_period = hi;
	write_snap(c, tl_m, predicted + b * e, new_period);
	c->updates++;
}

void l8_clock_end_stream(l8_clock *c) { c->locked = false; }

#ifdef L8_TESTING
void l8_clock_test_publish(l8_clock *c, double anchor_tl, double anchor_t, double period) {
	write_snap(c, anchor_tl, anchor_t, period);
}
void l8_clock_test_read(const l8_clock *c, double out[3]) {
	snap s = read_snap(c);
	out[0] = s.anchor_tl, out[1] = s.anchor_t, out[2] = s.period;
}
#endif
