// l8rec: record Master L/R from the Zoom L-8 directly over USB into a WAV file.
//
//   l8rec -o out.wav [-d seconds] [--takeover] [--tone] [--all all12.wav]
//
//   --takeover  for use while Zoom's driver holds the streaming interfaces: re-enumerate
//               the L-8, claim the interfaces as soon as they reappear, and re-enumerate
//               again afterwards so Zoom's driver gets them back.
//   --tone      send test tones to USB returns 1/2 (997 Hz, 1499 Hz, -20 dBFS)
//   --all       additionally write all 12 capture channels
#import <Foundation/Foundation.h>
#import <IOUSBHost/IOUSBHost.h>
#include <math.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "../src/l8_engine.h"
#include "../src/wav_writer.h"

static io_service_t find_device(void) {
	CFMutableDictionaryRef m = [IOUSBHostDevice createMatchingDictionaryWithVendorID:@(L8_VENDOR_ID)
	                                                                      productID:@(L8_PRODUCT_ID)
	                                                                      bcdDevice:nil
	                                                                    deviceClass:nil
	                                                                 deviceSubclass:nil
	                                                                 deviceProtocol:nil
	                                                                          speed:nil
	                                                                 productIDArray:nil];
	return IOServiceGetMatchingService(kIOMainPortDefault, m);
}

// Re-enumerates the L-8 (terminates and recreates its IOService objects).
static int reenumerate(void) {
	io_service_t svc = find_device();
	if (!svc) {
		fprintf(stderr, "reenumerate: L-8 not found\n");
		return -1;
	}
	NSError *error = nil;
	IOUSBHostDevice *d = nil;
	// The device may be briefly held by other processes (e.g. Chromium's libusb reading descriptors).
	for (int i = 0; i < 50 && !d; i++) {
		d = [[IOUSBHostDevice alloc] initWithIOService:svc
		                                       options:IOUSBHostObjectInitOptionsNone
		                                         queue:nil
		                                         error:&error
		                               interestHandler:nil];
		if (!d)
			usleep(20000);
	}
	IOObjectRelease(svc);
	if (!d) {
		fprintf(stderr, "reenumerate: device open failed: %s\n", error.localizedDescription.UTF8String);
		return -1;
	}
	BOOL ok = [d resetWithError:&error];
	[d destroy];
	if (!ok) {
		fprintf(stderr, "reenumerate: reset failed: %s\n", error.localizedDescription.UTF8String);
		return -1;
	}
	return 0;
}

// After re-enumeration, poll for the new interfaces and open them before anyone else.
static l8_engine *open_after_reenumerate(const l8_options *opt, const l8_callbacks *cb, int32_t *err) {
	io_service_t old = find_device();
	uint64_t old_id = 0;
	if (old) {
		IORegistryEntryGetRegistryEntryID(old, &old_id);
		IOObjectRelease(old);
	}
	if (reenumerate())
		return NULL;
	for (int i = 0; i < 5000; i++) { // up to ~5 s
		io_service_t now = find_device();
		uint64_t id = 0;
		if (now) {
			IORegistryEntryGetRegistryEntryID(now, &id);
			IOObjectRelease(now);
		}
		if (id && id != old_id) {
			l8_engine *e = l8_engine_open(opt, cb, err);
			if (e) {
				fprintf(stderr, "takeover: claimed interfaces %.0f ms after reset\n", i * 1.0);
				return e;
			}
		}
		usleep(1000);
	}
	return NULL;
}

// USB 1/2 only: USB 3/4 also reach Master through another stereo channel and would mask glitches.
static const double tone_hz[2] = {997, 1499};

typedef struct {
	wav_writer *stereo;
	wav_writer *all;
	bool tone;
	uint64_t tone_pos;
	uint64_t target_frames;
	_Atomic bool done;
	_Atomic int32_t stop_reason;
	double peak[L8_CAPTURE_CHANNELS];
	double sumsq[L8_CAPTURE_CHANNELS];
	uint64_t frames;
	uint32_t low_byte_nonzero; // samples whose lowest byte is non-zero (resolution check)
	FILE *timing;              // optional CSV of (frames_before, frames, host_time) per completion
	uint64_t timing_frames;
} recorder;

static void on_capture(void *ctx, const int32_t *slots, uint32_t frames, uint64_t host_time) {
	recorder *r0 = ctx;
	if (r0->timing) {
		fprintf(r0->timing, "%llu,%u,%llu\n", r0->timing_frames, frames, host_time);
		r0->timing_frames += frames;
	}
	recorder *r = ctx;
	if (atomic_load(&r->done))
		return;
	if (r->target_frames && r->frames + frames > r->target_frames)
		frames = (uint32_t)(r->target_frames - r->frames);
	int32_t stereo[2 * 256], all[L8_CAPTURE_CHANNELS * 256];
	for (uint32_t off = 0; off < frames;) {
		uint32_t n = frames - off < 256 ? frames - off : 256;
		for (uint32_t f = 0; f < n; f++) {
			const int32_t *s = slots + (size_t)(off + f) * L8_SLOTS;
			stereo[2 * f] = s[0];
			stereo[2 * f + 1] = s[1];
			for (int c = 0; c < L8_CAPTURE_CHANNELS; c++) {
				all[f * L8_CAPTURE_CHANNELS + c] = s[c];
				double v = s[c] / 2147483648.0;
				if (fabs(v) > r->peak[c])
					r->peak[c] = fabs(v);
				r->sumsq[c] += v * v;
				if (s[c] & 0xff)
					r->low_byte_nonzero++;
			}
		}
		wav_writer_write(r->stereo, stereo, n);
		if (r->all)
			wav_writer_write(r->all, all, n);
		off += n;
	}
	r->frames += frames;
	if (r->target_frames && r->frames >= r->target_frames)
		atomic_store(&r->done, true);
}

static void on_playback(void *ctx, int32_t *slots, uint32_t frames, uint32_t queued) {
	(void)queued;
	recorder *r = ctx;
	if (!r->tone)
		return;
	for (uint32_t f = 0; f < frames; f++, r->tone_pos++)
		for (int c = 0; c < 2; c++)
			slots[(size_t)f * L8_SLOTS + c] =
			    (int32_t)(0.1 * 2147483647.0 * sin(2.0 * M_PI * tone_hz[c] * (double)r->tone_pos / L8_SAMPLE_RATE));
}

static void on_event(void *ctx, l8_event ev, int32_t detail) {
	recorder *r = ctx;
	fprintf(stderr, "event %d detail 0x%x\n", ev, detail);
	if (ev == L8_EVENT_STOPPED_ERROR || ev == L8_EVENT_TERMINATED) {
		atomic_store(&r->stop_reason, ev);
		atomic_store(&r->done, true);
	}
}

static _Atomic bool interrupted;
static void on_sigint(int sig) {
	(void)sig;
	atomic_store(&interrupted, true);
}

int main(int argc, char **argv) {
	@autoreleasepool {
		const char *out = NULL, *all = NULL, *timing = NULL;
		double restart_at = -1; // diagnostic: stop and restart the stream on the same interfaces
		double seconds = 10;
		l8_options opt = {0};
		recorder r = {0};
		bool takeover = false;
		for (int i = 1; i < argc; i++) {
			if (!strcmp(argv[i], "-o") && i + 1 < argc)
				out = argv[++i];
			else if (!strcmp(argv[i], "-d") && i + 1 < argc)
				seconds = atof(argv[++i]);
			else if (!strcmp(argv[i], "--all") && i + 1 < argc)
				all = argv[++i];
			else if (!strcmp(argv[i], "--takeover"))
				takeover = true;
			else if (!strcmp(argv[i], "--restart-at") && i + 1 < argc)
				restart_at = atof(argv[++i]);
			else if (!strcmp(argv[i], "--timing") && i + 1 < argc)
				timing = argv[++i];
			else if (!strcmp(argv[i], "--tone"))
				r.tone = true;
			else {
				fprintf(stderr, "usage: %s -o out.wav [-d seconds] [--takeover] [--tone] [--all all.wav]\n", argv[0]);
				return 2;
			}
		}
		if (!out) {
			fprintf(stderr, "-o required\n");
			return 2;
		}
		r.target_frames = (uint64_t)llround(seconds * L8_SAMPLE_RATE);
		if (timing && !(r.timing = fopen(timing, "w"))) {
			perror("timing");
			return 1;
		}
		r.stereo = wav_writer_open(out, 2, L8_SAMPLE_RATE);
		if (all)
			r.all = wav_writer_open(all, L8_CAPTURE_CHANNELS, L8_SAMPLE_RATE);
		if (!r.stereo || (all && !r.all)) {
			perror("open output");
			return 1;
		}
		l8_callbacks cb = {.capture = on_capture, .playback = on_playback, .event = on_event, .ctx = &r};
		int32_t err = 0;
		l8_engine *e = takeover ? open_after_reenumerate(&opt, &cb, &err) : l8_engine_open(&opt, &cb, &err);
		if (!e) {
			fprintf(stderr, "open failed: 0x%08x%s\n", err,
			        (err == (int32_t)0xe00002c5 || err == (int32_t)0xe00002c9)
			            ? " (interface owned by another driver, e.g. Zoom; see --takeover)"
			            : "");
			return 1;
		}
		int rc = 0;
		uint32_t rate = l8_engine_sample_rate(e);
		fprintf(stderr, "device sample rate: %u Hz\n", rate);
		if (rate != L8_SAMPLE_RATE) {
			fprintf(stderr, "refusing to record: device is not at %u Hz\n", L8_SAMPLE_RATE);
			l8_engine_close(e);
			rc = 1;
			goto giveback;
		}
		signal(SIGINT, on_sigint);
		uint64_t t0 = mach_absolute_time();
		err = l8_engine_start(e);
		if (err) {
			fprintf(stderr, "start failed: 0x%08x\n", err);
			l8_engine_close(e);
			rc = 1;
			goto giveback;
		}
		double first_audio_ms = -1;
		while (!atomic_load(&r.done) && !atomic_load(&interrupted)) {
			usleep(20000);
			if (restart_at >= 0 && (double)(mach_absolute_time() - t0) / 24e6 >= restart_at) {
				restart_at = -1;
				l8_engine_stop(e);
				fprintf(stderr, "restart: stopped, restarting\n");
				int32_t rerr = l8_engine_start(e);
				fprintf(stderr, "restart: start -> 0x%x\n", rerr);
			}
			if (first_audio_ms < 0) {
				l8_stats s;
				l8_engine_get_stats(e, &s);
				if (s.first_in_host_time) {
					mach_timebase_info_data_t tb;
					mach_timebase_info(&tb);
					first_audio_ms = (double)(s.first_in_host_time - t0) * tb.numer / tb.denom / 1e6;
				}
			}
		}
		l8_engine_stop(e);
		l8_stats s;
		l8_engine_get_stats(e, &s);
		l8_engine_close(e);
		wav_writer_close(r.stereo);
		if (r.timing)
			fclose(r.timing);
		if (r.all)
			wav_writer_close(r.all);

		mach_timebase_info_data_t tb;
		mach_timebase_info(&tb);
		double span = (double)(s.last_in_host_time - s.first_in_host_time) * tb.numer / tb.denom / 1e9;
		printf("frames_written=%llu frames_in=%llu frames_out=%llu in_xfers=%llu out_xfers=%llu in_err=%llu out_err=%llu "
		       "in_short=%llu partial=%llu last_in=0x%x last_out=0x%x\n",
		       r.frames, s.frames_in, s.frames_out, s.in_transfers, s.out_transfers, s.in_errors, s.out_errors, s.in_short,
		       s.in_partial_bytes, s.last_in_status, s.last_out_status);
		printf("first_audio_ms=%.1f host_span_s=%.3f measured_rate=%.2f\n", first_audio_ms, span,
		       span > 0 ? (double)(s.frames_in - s.frames_in / (s.in_transfers ? s.in_transfers : 1)) / span : 0);
		printf("low_byte_nonzero_samples=%u\n", r.low_byte_nonzero);
		for (int c = 0; c < L8_CAPTURE_CHANNELS; c++)
			printf("ch%-2d peak=%7.2f dBFS rms=%7.2f dBFS\n", c, 20 * log10(r.peak[c] + 1e-12),
			       10 * log10(r.sumsq[c] / (r.frames ? r.frames : 1) + 1e-24));
		int reason = atomic_load(&r.stop_reason);
		if (reason) {
			fprintf(stderr, "stream ended early (event %d)\n", reason);
			rc = 3;
		}
	giveback:
		if (takeover && reenumerate() == 0)
			fprintf(stderr, "takeover: re-enumerated the L-8 to hand it back to its previous driver\n");
		return rc;
	}
}
