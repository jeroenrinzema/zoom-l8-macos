// l8loop: loopback test of the installed driver's output devices, through Core Audio.
//
// Plays known stereo tones into the output devices while recording the Multitrack device.
// The L-8 returns USB 1..4 bit-exactly on Multitrack channels 9..12, so the recording shows
// exactly what the outputs delivered, at -20 dBFS:
//   USB 1-2 (Ch 7): 1000 Hz on USB 1 -> channel 9,  1500 Hz on USB 2 -> channel 10
//   USB 3-4 (Ch 8):  700 Hz on USB 3 -> channel 11, 1100 Hz on USB 4 -> channel 12
// Each output stays silent for --lead seconds after its IO starts (the driver's USB queue
// takes ~0.7 s to drain from its idle depth to the playback depth, and what is played
// meanwhile is never heard). Its tones then start with the first IO buffer after the lead,
// at full amplitude (cosine), which marks the onset sample-exactly in the recording.
//
//   l8loop [-d SECONDS] [-o capture.wav] [--out usb12|usb34|both] [--lead SECONDS]
//
//   -d       recording length, default 10 s
//   -o       WAV of all 12 Multitrack channels (32-bit), default l8loop.wav
//   --out    which output(s) to play, default both at once
//   --lead   silence before the tones, default 1.5 s
//
// Prints per output:
//   output latency  host time the onset arrived back from the L-8 minus the time the output
//                   IOProc that wrote it was called: an app writing a sample until the mixer
//                   returns it over USB. Designed: safety offset + IO buffer + device
//                   latency, also printed (43 ms with HAL's default 512-frame buffer).
//   loop offset     capture host time minus the presentation time HAL stamped on the onset
//                   (the output time stamp): the driver's output timing error plus the
//                   L-8's own delay; ideally close to the output device latency.
// then the level of channels 9..12 after the onset, any audio before the onset, HAL time
// jumps of each IOProc, and the driver's counters during the run (input misses and skips,
// playback underruns and re-syncs). Exit 0 when every played output was detected with
// -20.00 dBFS on its channels, nothing played before the onsets, no IOProc's time jumped
// and the driver counted no missing input frames, input skips, playback underruns or
// re-syncs; 1 otherwise; 2 on usage or setup errors.
//
// Verify the recording's continuity and channel order with l8verify (0-based indexes):
//   build/l8verify l8loop.wav --tone 8:1000 --tone 9:1500 --tone 10:700 --tone 11:1100
// (only the channels of the outputs that played).
//
// Needs the driver installed, the L-8 connected at 48 kHz and the diagnostic tone off (it
// replaces USB 1/2; l8loop refuses to run while it is on). The tones reach mixer channels
// 7/8, and so the Master and the monitors unless those faders are down.
#import <CoreAudio/CoreAudio.h>
#import <Foundation/Foundation.h>
#include <mach/mach_time.h>
#include <math.h>
#include <stdatomic.h>

#include "../src/wav_writer.h"

#define MASTER_UID "nl.jeroenrinzema.zoom-l8.master"
#define MULTITRACK_UID "nl.jeroenrinzema.zoom-l8.multitrack"
#define RATE 48000.0
#define CHANNELS 12
#define LEVEL 0.1           // -20 dBFS
#define ONSET 0.05          // the onset sample is LEVEL; silence is exactly 0
#define NOISE 1e-7          // anything above this before the onset is audio that should not be there
#define LEVEL_SKIP_S 0.1    // levels are measured from this long after the onset
#define RING_FRAMES (1u << 18) // capture buffer between the IO thread and the main thread (5.5 s)

typedef struct {
	const char *key, *name, *uid;
	double hz[2];
	int ch; // Multitrack channel index (0-based) of the output's left channel
	bool play;
	AudioObjectID dev;
	AudioDeviceIOProcID proc;
	// output IOProc (IO thread)
	uint64_t frames;
	uint64_t tone_start; // output frame of the onset: the first IO buffer starting after the lead
	bool tone_started;
	double next_sample;
	_Atomic uint64_t jumps;
	_Atomic uint64_t onset_write_host, onset_present_host;
	_Atomic double hal_lead; // output sample time - "now" sample time of the IOProc call that wrote the onset
	// input IOProc (IO thread)
	_Atomic bool detected;
	_Atomic int64_t onset_index;  // capture frame index of the onset
	_Atomic uint64_t onset_capture_host;
	_Atomic uint64_t pre_onset_audio; // samples on its channels before the onset
	// main thread
	double sumsq[2];
	uint64_t n[2];
} output;

static output outputs[] = {
    {.key = "usb12", .name = "USB 1-2 (Ch 7)", .uid = "nl.jeroenrinzema.zoom-l8.usb12", .hz = {1000, 1500}, .ch = 8},
    {.key = "usb34", .name = "USB 3-4 (Ch 8)", .uid = "nl.jeroenrinzema.zoom-l8.usb34", .hz = {700, 1100}, .ch = 10},
};
#define NOUT (sizeof outputs / sizeof *outputs)

static uint64_t lead_frames;

// capture: IO thread writes, main thread reads
static float *ring;
static _Atomic uint64_t ring_w, ring_r, ring_dropped;
static _Atomic uint64_t in_jumps;
static double in_next_sample;
static bool in_started;

static mach_timebase_info_data_t tb;
static double ticks_to_ms(int64_t t) { return (double)t * tb.numer / tb.denom / 1e6; }
// Host ticks spanned by `frames` frames of a time stamp's clock.
static uint64_t frames_to_ticks(const AudioTimeStamp *ts, double frames) {
	double scalar = (ts->mFlags & kAudioTimeStampRateScalarValid) && ts->mRateScalar > 0 ? ts->mRateScalar : 1.0;
	return (uint64_t)llround(frames / RATE * 1e9 * tb.denom / tb.numer * scalar);
}

static AudioObjectID device_for_uid(const char *uid_c) {
	CFStringRef uid = CFStringCreateWithCString(NULL, uid_c, kCFStringEncodingUTF8);
	AudioObjectID dev = kAudioObjectUnknown;
	AudioValueTranslation tr = {&uid, sizeof uid, &dev, sizeof dev};
	AudioObjectPropertyAddress a = {kAudioHardwarePropertyDeviceForUID, kAudioObjectPropertyScopeGlobal,
	                                kAudioObjectPropertyElementMain};
	UInt32 size = sizeof tr;
	OSStatus e = AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &size, &tr);
	CFRelease(uid);
	return e ? kAudioObjectUnknown : dev;
}

static UInt32 get_u32(AudioObjectID dev, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope) {
	AudioObjectPropertyAddress a = {sel, scope, kAudioObjectPropertyElementMain};
	UInt32 v = 0, size = sizeof v;
	AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, &v);
	return v;
}

// The format of the device's one stream in `scope`; false if it has none.
static bool stream_format(AudioObjectID dev, AudioObjectPropertyScope scope, AudioStreamBasicDescription *f) {
	AudioObjectPropertyAddress a = {kAudioDevicePropertyStreams, scope, kAudioObjectPropertyElementMain};
	AudioObjectID stream = kAudioObjectUnknown;
	UInt32 size = sizeof stream;
	if (AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, &stream) || size != sizeof stream)
		return false;
	AudioObjectPropertyAddress fa = {kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyScopeGlobal,
	                                 kAudioObjectPropertyElementMain};
	size = sizeof *f;
	return AudioObjectGetPropertyData(stream, &fa, 0, NULL, &size, f) == noErr;
}

static bool is_float_format(const AudioStreamBasicDescription *f, UInt32 channels) {
	return f->mSampleRate == RATE && f->mFormatID == kAudioFormatLinearPCM && (f->mFormatFlags & kAudioFormatFlagIsFloat) &&
	       !(f->mFormatFlags & kAudioFormatFlagIsNonInterleaved) && f->mBitsPerChannel == 32 &&
	       f->mChannelsPerFrame == channels;
}

// The driver's status dictionary ('l8st' on the Master device).
static NSDictionary *driver_status(AudioObjectID master) {
	AudioObjectPropertyAddress a = {'l8st', kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
	CFPropertyListRef v = NULL;
	UInt32 size = sizeof v;
	if (AudioObjectGetPropertyData(master, &a, 0, NULL, &size, &v) || !v)
		return nil;
	return CFBridgingRelease(v);
}

static long long delta(NSDictionary *a, NSDictionary *b, NSString *key) {
	return [b[key] longLongValue] - [a[key] longLongValue];
}

static void capture(const AudioBufferList *in, const AudioTimeStamp *t) {
	if (!in || in->mNumberBuffers < 1 || in->mBuffers[0].mNumberChannels != CHANNELS)
		return;
	const float *x = in->mBuffers[0].mData;
	uint32_t frames = in->mBuffers[0].mDataByteSize / (sizeof(float) * CHANNELS);
	if (in_started && fabs(t->mSampleTime - in_next_sample) > 0.5)
		atomic_fetch_add(&in_jumps, 1);
	in_started = true;
	in_next_sample = t->mSampleTime + frames;
	uint64_t w = atomic_load_explicit(&ring_w, memory_order_relaxed);
	for (size_t o = 0; o < NOUT; o++) {
		output *op = &outputs[o];
		if (!op->play || atomic_load_explicit(&op->detected, memory_order_relaxed))
			continue;
		for (uint32_t i = 0; i < frames; i++) {
			float l = x[(size_t)i * CHANNELS + op->ch], r = x[(size_t)i * CHANNELS + op->ch + 1];
			if (fabsf(l) > ONSET || fabsf(r) > ONSET) {
				atomic_store(&op->onset_index, (int64_t)(w + i));
				atomic_store(&op->onset_capture_host, t->mHostTime + frames_to_ticks(t, i));
				atomic_store(&op->detected, true);
				break;
			}
			if (fabsf(l) > NOISE || fabsf(r) > NOISE)
				atomic_fetch_add_explicit(&op->pre_onset_audio, 1, memory_order_relaxed);
		}
	}
	uint64_t r = atomic_load_explicit(&ring_r, memory_order_acquire);
	uint32_t n = frames;
	if (w + n - r > RING_FRAMES) {
		atomic_fetch_add_explicit(&ring_dropped, n, memory_order_relaxed);
		return;
	}
	for (uint32_t i = 0; i < n; i++)
		memcpy(&ring[((w + i) % RING_FRAMES) * CHANNELS], &x[(size_t)i * CHANNELS], sizeof(float) * CHANNELS);
	atomic_store_explicit(&ring_w, w + n, memory_order_release);
}

static void play(output *op, AudioBufferList *out, const AudioTimeStamp *now, const AudioTimeStamp *t) {
	if (!out || out->mNumberBuffers < 1 || out->mBuffers[0].mNumberChannels != 2)
		return;
	float *y = out->mBuffers[0].mData;
	uint32_t frames = out->mBuffers[0].mDataByteSize / (sizeof(float) * 2);
	if (op->frames && fabs(t->mSampleTime - op->next_sample) > 0.5)
		atomic_fetch_add(&op->jumps, 1);
	op->next_sample = t->mSampleTime + frames;
	if (!op->tone_started && op->frames >= lead_frames) {
		// The onset is the first frame of this buffer, so "written" is this IOProc call.
		op->tone_start = op->frames;
		op->tone_started = true;
		atomic_store(&op->onset_write_host, now->mHostTime);
		atomic_store(&op->onset_present_host, t->mHostTime);
		atomic_store(&op->hal_lead, t->mSampleTime - now->mSampleTime);
	}
	for (uint32_t i = 0; i < frames; i++) {
		if (!op->tone_started) {
			y[2 * i] = y[2 * i + 1] = 0;
			continue;
		}
		double k = (double)(op->frames + i - op->tone_start);
		y[2 * i] = (float)(LEVEL * cos(2 * M_PI * op->hz[0] * k / RATE));
		y[2 * i + 1] = (float)(LEVEL * cos(2 * M_PI * op->hz[1] * k / RATE));
	}
	op->frames += frames;
}

// Writes captured frames to the WAV, up to `limit` frames in total (frames after that are
// dropped: once the outputs stop, the recording would end in silence), and adds them to the
// level sums.
static void drain(wav_writer *w, uint64_t *written, uint64_t limit) {
	static int32_t buf[4096 * CHANNELS];
	uint64_t end = atomic_load_explicit(&ring_w, memory_order_acquire);
	uint64_t r = atomic_load_explicit(&ring_r, memory_order_relaxed);
	uint64_t keep = end - r < limit - *written ? end : r + (limit - *written);
	while (r < keep) {
		uint32_t n = keep - r > 4096 ? 4096 : (uint32_t)(keep - r);
		for (uint32_t i = 0; i < n; i++) {
			const float *x = &ring[((r + i) % RING_FRAMES) * CHANNELS];
			for (int c = 0; c < CHANNELS; c++) {
				double v = x[c] * 2147483648.0;
				buf[(size_t)i * CHANNELS + c] = v >= 2147483647.0 ? INT32_MAX : v <= -2147483648.0 ? INT32_MIN : (int32_t)v;
			}
			for (size_t o = 0; o < NOUT; o++) {
				output *op = &outputs[o];
				if (!atomic_load(&op->detected) || (int64_t)(r + i) < atomic_load(&op->onset_index) + LEVEL_SKIP_S * RATE)
					continue;
				for (int s = 0; s < 2; s++)
					op->sumsq[s] += (double)x[op->ch + s] * x[op->ch + s], op->n[s]++;
			}
		}
		wav_writer_write(w, buf, n);
		r += n;
		*written += n;
		atomic_store_explicit(&ring_r, r, memory_order_release);
	}
	atomic_store_explicit(&ring_r, end, memory_order_release);
}

static void usage(const char *argv0) {
	fprintf(stderr, "usage: %s [-d SECONDS] [-o capture.wav] [--out usb12|usb34|both] [--lead SECONDS]\n", argv0);
}

int main(int argc, char **argv) {
	@autoreleasepool {
		double seconds = 10, lead = 1.5;
		const char *path = "l8loop.wav", *which = "both";
		for (int i = 1; i < argc; i++) {
			if (!strcmp(argv[i], "-d") && i + 1 < argc)
				seconds = atof(argv[++i]);
			else if (!strcmp(argv[i], "-o") && i + 1 < argc)
				path = argv[++i];
			else if (!strcmp(argv[i], "--out") && i + 1 < argc)
				which = argv[++i];
			else if (!strcmp(argv[i], "--lead") && i + 1 < argc)
				lead = atof(argv[++i]);
			else {
				usage(argv[0]);
				return 2;
			}
		}
		bool both = !strcmp(which, "both");
		for (size_t o = 0; o < NOUT; o++)
			outputs[o].play = both || !strcmp(which, outputs[o].key);
		if (!outputs[0].play && !outputs[1].play) {
			usage(argv[0]);
			return 2;
		}
		if (!(lead >= 0.5) || !(seconds >= lead + 2)) {
			fprintf(stderr, "need --lead >= 0.5 and -d >= lead + 2 s\n");
			return 2;
		}
		mach_timebase_info(&tb);
		lead_frames = (uint64_t)llround(lead * RATE);

		AudioObjectID master = device_for_uid(MASTER_UID), mt = device_for_uid(MULTITRACK_UID);
		if (!master || !mt) {
			fprintf(stderr, "driver not loaded (no device with UID %s)\n", !master ? MASTER_UID : MULTITRACK_UID);
			return 2;
		}
		for (size_t o = 0; o < NOUT; o++)
			if (outputs[o].play && !(outputs[o].dev = device_for_uid(outputs[o].uid))) {
				fprintf(stderr, "the installed driver has no output %s (UID %s)\n", outputs[o].name, outputs[o].uid);
				return 2;
			}
		NSDictionary *st0 = driver_status(master);
		if (!st0) {
			fprintf(stderr, "cannot read the driver status\n");
			return 2;
		}
		if (![st0[@"usb_streaming"] boolValue]) {
			fprintf(stderr, "the driver is not streaming from the L-8 (connected, 48 kHz?)\n");
			return 2;
		}
		if ([st0[@"tone_remaining_s"] doubleValue] > 0) {
			fprintf(stderr, "the diagnostic tone is on (%.0f s left); it replaces USB 1/2. Turn it off: l8ctl tone 0\n",
			        [st0[@"tone_remaining_s"] doubleValue]);
			return 2;
		}
		AudioStreamBasicDescription f;
		if (!stream_format(mt, kAudioObjectPropertyScopeInput, &f) || !is_float_format(&f, CHANNELS)) {
			fprintf(stderr, "Multitrack is not 12 channels of 48 kHz Float32\n");
			return 2;
		}
		for (size_t o = 0; o < NOUT; o++) {
			output *op = &outputs[o];
			if (!op->play)
				continue;
			if (!stream_format(op->dev, kAudioObjectPropertyScopeOutput, &f) || !is_float_format(&f, 2)) {
				fprintf(stderr, "%s is not a stereo 48 kHz Float32 output\n", op->name);
				return 2;
			}
			if ([st0[[NSString stringWithFormat:@"%s_io_running", op->key]] intValue] > 0)
				printf("warning: another app runs IO on %s; whatever it plays is mixed into the test\n", op->name);
		}

		ring = calloc((size_t)RING_FRAMES * CHANNELS, sizeof(float));
		wav_writer *w = wav_writer_open(path, CHANNELS, (uint32_t)RATE);
		if (!ring || !w) {
			perror(path);
			return 2;
		}
		AudioDeviceIOProcID in_proc = NULL;
		OSStatus e = AudioDeviceCreateIOProcIDWithBlock(
		    &in_proc, mt, NULL,
		    ^(const AudioTimeStamp *now, const AudioBufferList *in, const AudioTimeStamp *in_t, AudioBufferList *out,
		      const AudioTimeStamp *out_t) {
		      (void)now, (void)out, (void)out_t;
		      capture(in, in_t);
		    });
		for (size_t o = 0; o < NOUT && !e; o++) {
			output *op = &outputs[o];
			if (op->play)
				e = AudioDeviceCreateIOProcIDWithBlock(
				    &op->proc, op->dev, NULL,
				    ^(const AudioTimeStamp *now, const AudioBufferList *in, const AudioTimeStamp *in_t,
				      AudioBufferList *out, const AudioTimeStamp *out_t) {
				      (void)in, (void)in_t;
				      play(op, out, now, out_t);
				    });
		}
		if (e) {
			fprintf(stderr, "cannot create IOProcs: %d\n", (int)e);
			return 2;
		}
		printf("recording %s for %.1f s; tones start %.1f s after each output starts\n", path, seconds, lead);
		// recording first, so it covers the outputs' start
		e = AudioDeviceStart(mt, in_proc);
		for (size_t o = 0; o < NOUT && !e; o++)
			if (outputs[o].play)
				e = AudioDeviceStart(outputs[o].dev, outputs[o].proc);
		if (e) {
			fprintf(stderr, "cannot start IO: %d\n", (int)e);
			return 2;
		}
		uint64_t target = (uint64_t)llround(seconds * RATE), written = 0;
		NSDictionary *st1 = nil;
		NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:seconds + 10];
		while (written < target && [deadline timeIntervalSinceNow] > 0) {
			usleep(20000);
			drain(w, &written, target);
			if (!st1 && written >= target - (uint64_t)(0.5 * RATE))
				st1 = driver_status(master); // while the outputs still run
		}
		for (size_t o = 0; o < NOUT; o++)
			if (outputs[o].play)
				AudioDeviceStop(outputs[o].dev, outputs[o].proc);
		AudioDeviceStop(mt, in_proc);
		for (size_t o = 0; o < NOUT; o++)
			if (outputs[o].play)
				AudioDeviceDestroyIOProcID(outputs[o].dev, outputs[o].proc);
		AudioDeviceDestroyIOProcID(mt, in_proc);
		wav_writer_close(w);
		if (!st1)
			st1 = driver_status(master);

		bool fail = written < target;
		printf("captured %llu frames (%.3f s)%s\n", (unsigned long long)written, written / RATE,
		       fail ? "  FAIL the Multitrack device delivered less than asked" : "");
		for (size_t o = 0; o < NOUT; o++) {
			output *op = &outputs[o];
			if (!op->play)
				continue;
			UInt32 buffer = get_u32(op->dev, kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal);
			UInt32 safety = get_u32(op->dev, kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeOutput);
			UInt32 latency = get_u32(op->dev, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeOutput);
			printf("%s: designed output latency %.1f ms (safety offset %u + buffer %u + device latency %u frames)\n",
			       op->name, (safety + buffer + latency) * 1000.0 / RATE, safety, buffer, latency);
			if (!atomic_load(&op->detected)) {
				printf("  FAIL onset not detected on channels %d/%d\n", op->ch + 1, op->ch + 2);
				fail = true;
			} else {
				int64_t cap = (int64_t)atomic_load(&op->onset_capture_host);
				printf("  output latency %.2f ms, loop offset %+.2f ms, onset at %.3f s in the recording\n",
				       ticks_to_ms(cap - (int64_t)atomic_load(&op->onset_write_host)),
				       ticks_to_ms(cap - (int64_t)atomic_load(&op->onset_present_host)),
				       atomic_load(&op->onset_index) / RATE);
				printf("  HAL output time was %.0f frames after the IOProc's \"now\" (safety offset + buffer = %u)\n",
				       atomic_load(&op->hal_lead), safety + buffer);
			}
			uint64_t pre = atomic_load(&op->pre_onset_audio);
			if (pre) {
				printf("  FAIL %llu samples of audio before the onset\n", (unsigned long long)pre);
				fail = true;
			}
			uint64_t j = atomic_load(&op->jumps);
			if (j) {
				printf("  FAIL output time jumped %llu times\n", (unsigned long long)j);
				fail = true;
			}
		}
		printf("levels after the onset (sine amplitude):\n");
		for (size_t o = 0; o < NOUT; o++) {
			output *op = &outputs[o];
			for (int s = 0; s < 2; s++) {
				if (!op->play) {
					printf("  channel %d (%s): not played\n", op->ch + s + 1, op->name);
					continue;
				}
				double amp = op->n[s] ? sqrt(2 * op->sumsq[s] / op->n[s]) : 0;
				double db = 20 * log10(amp + 1e-12);
				bool ok = fabs(db - 20 * log10(LEVEL)) < 0.1;
				printf("  channel %d (%s, %.0f Hz): %.2f dBFS over %.2f s%s\n", op->ch + s + 1, op->name, op->hz[s], db,
				       op->n[s] / RATE, ok ? "" : "  FAIL (want -20.00)");
				fail |= !ok;
			}
		}
		uint64_t ij = atomic_load(&in_jumps), dropped = atomic_load(&ring_dropped);
		if (ij || dropped) {
			printf("FAIL input time jumped %llu times; %llu frames dropped by l8loop\n", (unsigned long long)ij,
			       (unsigned long long)dropped);
			fail = true;
		}
		if (st1) {
			long long missing = delta(st0, st1, @"frames_missing_future") + delta(st0, st1, @"frames_missing_past") +
			                    delta(st0, st1, @"frames_missing_gap");
			long long skips = delta(st0, st1, @"io_skips") + delta(st0, st1, @"io_repeats");
			long long under = delta(st0, st1, @"out_underrun_frames"), resyncs = delta(st0, st1, @"out_resyncs");
			printf("driver during the run: input missing %lld, input skips/repeats %lld, playback underrun frames %lld, "
			       "OUT re-syncs %lld, frames written %lld, USB stalls %lld, USB losses %lld, clock resyncs %lld; "
			       "OUT depth %d, OUT lead %.1f ms\n",
			       missing, skips, under, resyncs, delta(st0, st1, @"playback_frames_written"),
			       delta(st0, st1, @"usb_stalls"), delta(st0, st1, @"losses"), delta(st0, st1, @"clock_resyncs"),
			       [st1[@"out_depth"] intValue], [st1[@"out_lead_ms"] doubleValue]);
			if (missing || skips || under || resyncs) {
				printf("FAIL driver counters\n");
				fail = true;
			}
		} else {
			printf("FAIL cannot read the driver status after the run\n");
			fail = true;
		}
		printf("%s\n", fail ? "RESULT FAIL" : "RESULT PASS");
		free(ring);
		return fail ? 1 : 0;
	}
}
