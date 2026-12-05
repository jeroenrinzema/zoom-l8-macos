#include "l8_ring.h"


#define MASK (L8_RING_FRAMES - 1)
#define LD(x) atomic_load_explicit(&(x), memory_order_relaxed)
#define ST(x, v) atomic_store_explicit(&(x), (v), memory_order_relaxed)

typedef struct {
	int64_t run_start, write_end, prev_start, prev_end;
} bounds;

static bounds read_bounds(const l8_ring *r) {
	l8_ring *m = (l8_ring *)r;
	bounds b;
	uint32_t s1, s2;
	do {
		s1 = atomic_load_explicit(&m->seq, memory_order_acquire);
		b.run_start = LD(m->run_start);
		b.write_end = LD(m->write_end);
		b.prev_start = LD(m->prev_start);
		b.prev_end = LD(m->prev_end);
		atomic_thread_fence(memory_order_acquire);
		s2 = atomic_load_explicit(&m->seq, memory_order_relaxed);
	} while ((s1 & 1) || s1 != s2);
	return b;
}

static void write_bounds(l8_ring *r, bounds b) {
	uint32_t s = atomic_load_explicit(&r->seq, memory_order_relaxed);
	atomic_store_explicit(&r->seq, s + 1, memory_order_relaxed);
	atomic_thread_fence(memory_order_release);
	ST(r->run_start, b.run_start);
	ST(r->write_end, b.write_end);
	ST(r->prev_start, b.prev_start);
	ST(r->prev_end, b.prev_end);
	atomic_store_explicit(&r->seq, s + 2, memory_order_release);
}

void l8_ring_init(l8_ring *r) {
	for (size_t i = 0; i < L8_RING_FRAMES * L8_RING_CHANNELS; i++)
		ST(r->data[i], 0.0f);
	atomic_store(&r->seq, 0);
	write_bounds(r, (bounds){0, 0, 0, 0});
}

void l8_ring_begin_run(l8_ring *r, int64_t start) {
	bounds b = read_bounds(r);
	if (start < b.write_end)
		start = b.write_end;
	if (b.write_end > b.run_start)
		b.prev_start = b.run_start, b.prev_end = b.write_end;
	b.run_start = b.write_end = start;
	write_bounds(r, b);
}

int64_t l8_ring_write_end(const l8_ring *r) { return read_bounds(r).write_end; }

static void publish(l8_ring *r, int64_t end) {
	bounds b = read_bounds(r);
	b.write_end = end;
	// Drop the previous run once it has been fully overwritten.
	if (b.prev_end <= end - (int64_t)L8_RING_FRAMES)
		b.prev_start = b.prev_end = 0;
	write_bounds(r, b);
}

void l8_ring_write(l8_ring *r, const float *in, uint32_t frames) {
	int64_t end = read_bounds(r).write_end;
	for (uint32_t i = 0; i < frames; i++) {
		size_t idx = (size_t)((end + i) & MASK) * L8_RING_CHANNELS;
		for (uint32_t c = 0; c < L8_RING_CHANNELS; c++)
			ST(r->data[idx + c], in[(size_t)i * L8_RING_CHANNELS + c]);
	}
	publish(r, end + frames);
}

void l8_ring_write_slots(l8_ring *r, const int32_t *slots, uint32_t stride, uint32_t frames) {
	int64_t end = read_bounds(r).write_end;
	const float scale = 1.0f / 2147483648.0f;
	for (uint32_t i = 0; i < frames; i++) {
		size_t idx = (size_t)((end + i) & MASK) * L8_RING_CHANNELS;
		const int32_t *s = slots + (size_t)i * stride;
		for (uint32_t c = 0; c < L8_RING_CHANNELS; c++)
			ST(r->data[idx + c], (float)s[c] * scale);
	}
	publish(r, end + frames);
}

void l8_ring_read(const l8_ring *r, int64_t tl, uint32_t frames, uint32_t first, uint32_t channels, float *out,
                  l8_ring_read_stats *st) {
	bounds b = read_bounds(r);
	int64_t oldest = b.write_end - (int64_t)L8_RING_FRAMES + L8_RING_GUARD;
	for (uint32_t i = 0; i < frames; i++) {
		int64_t p = tl + i;
		float *o = out + (size_t)i * channels;
		bool in_run = (p >= b.run_start && p < b.write_end) || (p >= b.prev_start && p < b.prev_end);
		if (in_run && p >= oldest) {
			size_t idx = (size_t)(p & MASK) * L8_RING_CHANNELS + first;
			for (uint32_t c = 0; c < channels; c++)
				o[c] = LD(((l8_ring *)r)->data[idx + c]);
			if (st)
				st->frames_read++;
			continue;
		}
		for (uint32_t c = 0; c < channels; c++)
			o[c] = 0;
		if (!st)
			continue;
		if (p >= b.write_end)
			st->frames_missing_future++;
		else if (p < oldest)
			st->frames_missing_past++;
		else
			st->frames_missing_gap++;
	}
	// Frames copied above could have been overwritten concurrently if the writer
	// advanced past them during the copy; detect and zero them.
	bounds a = read_bounds(r);
	int64_t oldest_after = a.write_end - (int64_t)L8_RING_FRAMES;
	for (uint32_t i = 0; i < frames && tl + i < oldest_after; i++)
		for (uint32_t c = 0; c < channels; c++)
			out[(size_t)i * channels + c] = 0;
}
