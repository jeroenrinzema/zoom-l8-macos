#include "wav_writer.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Layout: RIFF hdr(12) | JUNK/ds64 (8+28) | fmt (8+40) | data hdr (8) | samples
#define DS64_OFF 12
#define FMT_OFF (DS64_OFF + 8 + 28)
#define DATA_HDR_OFF (FMT_OFF + 8 + 40)
#define DATA_OFF (DATA_HDR_OFF + 8)

struct wav_writer {
	FILE *f;
	uint16_t channels;
	uint64_t data_bytes;
	int failed;
};

static void put16(uint8_t *p, uint16_t v) { p[0] = v, p[1] = v >> 8; }
static void put32(uint8_t *p, uint32_t v) { put16(p, (uint16_t)v), put16(p + 2, (uint16_t)(v >> 16)); }
static void put64(uint8_t *p, uint64_t v) { put32(p, (uint32_t)v), put32(p + 4, (uint32_t)(v >> 32)); }

wav_writer *wav_writer_open(const char *path, uint16_t channels, uint32_t rate) {
	FILE *f = fopen(path, "wb");
	if (!f)
		return NULL;
	setvbuf(f, NULL, _IOFBF, 1 << 20);
	uint8_t h[DATA_OFF] = {0};
	memcpy(h, "RIFF", 4);
	memcpy(h + 8, "WAVE", 4);
	memcpy(h + DS64_OFF, "JUNK", 4);
	put32(h + DS64_OFF + 4, 28);
	memcpy(h + FMT_OFF, "fmt ", 4);
	put32(h + FMT_OFF + 4, 40);
	uint8_t *fmt = h + FMT_OFF + 8;
	put16(fmt, 0xFFFE); // WAVE_FORMAT_EXTENSIBLE
	put16(fmt + 2, channels);
	put32(fmt + 4, rate);
	put32(fmt + 8, rate * channels * 4);
	put16(fmt + 12, channels * 4);
	put16(fmt + 14, 32);
	put16(fmt + 16, 22);
	put16(fmt + 18, 32);                                 // valid bits
	put32(fmt + 20, channels == 2 ? 0x3 : 0);            // channel mask: FL|FR
	static const uint8_t pcm_guid[16] = {0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
	                                     0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
	memcpy(fmt + 24, pcm_guid, 16);
	memcpy(h + DATA_HDR_OFF, "data", 4);
	if (fwrite(h, sizeof h, 1, f) != 1) {
		fclose(f);
		return NULL;
	}
	wav_writer *w = calloc(1, sizeof *w);
	w->f = f;
	w->channels = channels;
	return w;
}

int wav_writer_write(wav_writer *w, const int32_t *samples, uint32_t frames) {
	size_t n = (size_t)frames * w->channels;
	if (fwrite(samples, 4, n, w->f) != n) // host is little-endian (arm64/x86_64)
		w->failed = 1;
	w->data_bytes += n * 4;
	return w->failed ? -1 : 0;
}

int wav_writer_close(wav_writer *w) {
	uint8_t b[8];
	uint64_t riff = DATA_OFF - 8 + w->data_bytes;
	if (w->data_bytes > 0xFFFFFFFFull - DATA_OFF) {
		uint8_t ds64[8 + 28] = {0};
		memcpy(ds64, "ds64", 4);
		put32(ds64 + 4, 28);
		put64(ds64 + 8, riff);
		put64(ds64 + 16, w->data_bytes);
		put64(ds64 + 24, w->data_bytes / (4u * w->channels));
		fseeko(w->f, 0, SEEK_SET);
		fwrite("RF64", 4, 1, w->f);
		put32(b, 0xFFFFFFFF);
		fwrite(b, 4, 1, w->f);
		fseeko(w->f, DS64_OFF, SEEK_SET);
		fwrite(ds64, sizeof ds64, 1, w->f);
		fseeko(w->f, DATA_HDR_OFF + 4, SEEK_SET);
		fwrite(b, 4, 1, w->f);
	} else {
		fseeko(w->f, 4, SEEK_SET);
		put32(b, (uint32_t)riff);
		fwrite(b, 4, 1, w->f);
		fseeko(w->f, DATA_HDR_OFF + 4, SEEK_SET);
		put32(b, (uint32_t)w->data_bytes);
		fwrite(b, 4, 1, w->f);
	}
	int rc = (fclose(w->f) || w->failed) ? -1 : 0;
	free(w);
	return rc;
}
