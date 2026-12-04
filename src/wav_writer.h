// Minimal streaming WAV writer: 32-bit signed integer PCM, WAVE_FORMAT_EXTENSIBLE.
// Uses RF64 framing automatically when the data exceeds 4 GiB.
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct wav_writer wav_writer;

wav_writer *wav_writer_open(const char *path, uint16_t channels, uint32_t rate);
// Writes `frames` interleaved frames of `channels` int32 samples. Returns 0 on success.
int wav_writer_write(wav_writer *w, const int32_t *samples, uint32_t frames);
// Patches the header sizes and closes the file. Returns 0 on success.
int wav_writer_close(wav_writer *w);

#ifdef __cplusplus
}
#endif
