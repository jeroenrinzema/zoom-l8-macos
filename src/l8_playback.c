#include "l8_playback.h"

#include <math.h>

#define MASK (L8_PLAY_RING_FRAMES - 1)
#define LD(x) atomic_load_explicit(&(x), memory_order_relaxed)
#define ST(x, v) atomic_store_explicit(&(x), (v), memory_order_relaxed)

_Static_assert(L8_OUT_ACTIVE_DEPTH >= 2 && L8_OUT_ACTIVE_DEPTH <= L8_OUT_IDLE_DEPTH, "depths");

typedef struct {
	int64_t run_start, write_end, prev_start, prev_end;
	uint32_t run_id, stop_mark;
} bounds;

static bounds read_bounds(const l8_play_ring *r) {
	l8_play_ring *m = (l8_play_ring *)r;
	bounds b;
	uint32_t s1, s2;
	do {
		s1 = atomic_load_explicit(&m->seq, memory_order_acquire);
		b.run_start = LD(m->run_start);
		b.write_end = LD(m->write_end);
		b.prev_start = LD(m->prev_start);
		b.prev_end = LD(m->prev_end);
		b.run_id = LD(m->run_id);
		b.stop_mark = LD(m->stop_mark);
		atomic_thread_fence(memory_order_acquire);
		s2 = atomic_load_explicit(&m->seq, memory_order_relaxed);
	} while ((s1 & 1) || s1 != s2);
	return b;
}

static void write_bounds(l8_play_ring *r, bounds b) {
	uint32_t s = atomic_load_explicit(&r->seq, memory_order_relaxed);
	atomic_store_explicit(&r->seq, s + 1, memory_order_relaxed);
	atomic_thread_fence(memory_order_release);
	ST(r->run_start, b.run_start);
	ST(r->write_end, b.write_end);
	ST(r->prev_start, b.prev_start);
	ST(r->prev_end, b.prev_end);
	ST(r->run_id, b.run_id);
	ST(r->stop_mark, b.stop_mark);
	atomic_store_explicit(&r->seq, s + 2, memory_order_release);
}

void l8_play_ring_init(l8_play_ring *r) {
	for (size_t i = 0; i < L8_PLAY_RING_FRAMES * L8_PLAY_CHANNELS; i++)
		ST(r->data[i], 0.0f);
	atomic_store(&r->seq, 0);
	atomic_store(&r->stops, 1);
	write_bounds(r, (bounds){0}); // stop_mark 0 != stops: nothing is valid before the first write
}

void l8_play_ring_stop(l8_play_ring *r) { atomic_fetch_add_explicit(&r->stops, 1, memory_order_release); }

void l8_play_ring_write(l8_play_ring *r, int64_t tl, const float *in, uint32_t frames) {
	bounds b = read_bounds(r); // only this thread changes the bounds
	uint32_t stops = atomic_load_explicit(&r->stops, memory_order_acquire);
	if (b.stop_mark != stops || tl != b.write_end) {
		// A new run. Of the current run only the part before tl stays readable: it holds the
		// audio for those positions and is not being replaced. After a stop nothing does.
		int64_t keep_end = b.write_end < tl ? b.write_end : tl;
		if (b.stop_mark == stops && keep_end > b.run_start)
			b.prev_start = b.run_start, b.prev_end = keep_end;
		else
			b.prev_start = b.prev_end = 0;
		b.run_start = b.write_end = tl;
		b.run_id++;
		b.stop_mark = stops;
		write_bounds(r, b);
		// A reader that copies any of the data written below also sees the new run (and
		// discards what it copied).
		atomic_thread_fence(memory_order_release);
	}
	for (uint32_t i = 0; i < frames; i++) {
		size_t idx = (size_t)((tl + i) & MASK) * L8_PLAY_CHANNELS;
		ST(r->data[idx], in[(size_t)i * L8_PLAY_CHANNELS]);
		ST(r->data[idx + 1], in[(size_t)i * L8_PLAY_CHANNELS + 1]);
	}
	b.write_end = tl + frames;
	// Drop the previous run once it has been fully overwritten.
	if (b.prev_end <= b.write_end - (int64_t)L8_PLAY_RING_FRAMES)
		b.prev_start = b.prev_end = 0;
	write_bounds(r, b);
}

static int32_t to_s32(float v) {
	if (v >= 1.0f)
		return INT32_MAX;
	if (v > -1.0f)
		return (int32_t)(v * 2147483648.0f);
	return v <= -1.0f ? INT32_MIN : 0; // NaN: silence
}

static bool holds(const bounds *b, int64_t p) {
	return (p >= b->run_start && p < b->write_end) || (p >= b->prev_start && p < b->prev_end);
}

void l8_play_ring_read_slots(const l8_play_ring *r, int64_t tl, uint32_t frames, int32_t *slots, uint32_t stride,
                             l8_play_read_stats *st) {
	l8_play_ring *m = (l8_play_ring *)r;
	uint32_t stops = atomic_load_explicit(&m->stops, memory_order_acquire);
	bounds b = read_bounds(r);
	bool live = b.stop_mark == stops; // the output has not stopped since its run began
	int64_t oldest = b.write_end - (int64_t)L8_PLAY_RING_FRAMES + L8_PLAY_RING_GUARD;
	uint64_t got = 0, under = 0;
	for (uint32_t i = 0; i < frames; i++) {
		int64_t p = tl + i;
		int32_t *o = slots + (size_t)i * stride;
		if (live && p >= oldest && holds(&b, p)) {
			size_t idx = (size_t)(p & MASK) * L8_PLAY_CHANNELS;
			o[0] = to_s32(LD(m->data[idx]));
			o[1] = to_s32(LD(m->data[idx + 1]));
			got++;
			continue;
		}
		o[0] = o[1] = 0;
		if (live && b.write_end > b.run_start && p >= b.write_end)
			under++;
	}
	if (got) {
		atomic_thread_fence(memory_order_acquire);
		bounds a = read_bounds(r);
		if (a.run_id != b.run_id || atomic_load_explicit(&m->stops, memory_order_relaxed) != stops) {
			// Stopped or restarted while copying: what was copied may be stale or torn.
			for (uint32_t i = 0; i < frames; i++)
				slots[(size_t)i * stride] = slots[(size_t)i * stride + 1] = 0;
			got = 0;
		} else {
			// Frames overwritten while they were being copied (the writer lapped the reader).
			int64_t oldest_after = a.write_end - (int64_t)L8_PLAY_RING_FRAMES;
			for (uint32_t i = 0; i < frames && tl + i < oldest_after; i++) {
				if (tl + i >= oldest && holds(&b, tl + i))
					got--;
				slots[(size_t)i * stride] = slots[(size_t)i * stride + 1] = 0;
			}
		}
	}
	if (st) {
		st->frames_read += got;
		st->frames_underrun += under;
	}
}

// ---------------------------------------------------------------------------------------

void l8_out_pos_reset(l8_out_pos *p) { *p = (l8_out_pos){0}; }

int64_t l8_out_pos_next(l8_out_pos *p, double now_tl, double now_s, int64_t queued, uint32_t frames,
                        uint32_t *silent) {
	if (!p->established) {
		p->established = true;
		p->fill_tl = (int64_t)llround(now_tl) + queued;
		p->submitted_end = p->fill_tl;
		p->win_n = 0;
		p->bad_windows = 0;
	} else {
		// The transfer that just completed ended at fill_tl - queued (transfers are contiguous
		// and complete in order), which the L-8 took in around timeline now: the difference is
		// the offset between the fill position and the real queue.
		double off = (double)p->fill_tl - now_tl - (double)queued;
		if (p->win_n++ == 0) {
			p->win_start_s = now_s;
			p->win_max = off;
		} else if (off > p->win_max) {
			p->win_max = off;
		}
		if (now_s - p->win_start_s >= L8_OUT_WINDOW_S) {
			p->win_n = 0;
			p->last_offset = p->win_max;
			if (fabs(p->win_max) <= L8_OUT_TOLERANCE) {
				p->bad_windows = 0;
			} else if (++p->bad_windows >= L8_OUT_RESYNC_WINDOWS) {
				// Re-establish at timeline now + queued, as measured at the window's least late
				// completion.
				p->bad_windows = 0;
				p->fill_tl -= (int64_t)llround(p->win_max);
				p->resyncs++;
			}
		}
	}
	int64_t tl = p->fill_tl;
	int64_t sent = p->submitted_end - tl;
	*silent = sent <= 0 ? 0 : sent >= (int64_t)frames ? frames : (uint32_t)sent;
	p->fill_tl += frames;
	if (p->fill_tl > p->submitted_end)
		p->submitted_end = p->fill_tl;
	return tl;
}

uint32_t l8_out_depth(bool output_running) { return output_running ? L8_OUT_ACTIVE_DEPTH : L8_OUT_IDLE_DEPTH; }

uint32_t l8_out_submit_count(uint32_t pending, uint32_t target, uint32_t idle) {
	if (pending >= target)
		return 0;
	uint32_t n = target - pending;
	if (n > 1 + L8_OUT_GROW_STEP)
		n = 1 + L8_OUT_GROW_STEP;
	return n < idle ? n : idle;
}
