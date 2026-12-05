// halhost: loads the real ZoomL8.driver bundle and drives it the way coreaudiod does,
// against the real L-8. Used for functional and stress testing without installing.
//
//   halhost DRIVER props   [--threads N] [--seconds S]
//   halhost DRIVER record  -o out.wav -d SECONDS [--tone] [--readers N] [--storm N]
//                          [--startstop N] [--losses N] [--seize-attack] [--buffer FRAMES]
//
// record: starts IO, emulates the HAL IO thread (zero-timestamp driven reads of
// `buffer` frames, honouring the safety offset) and writes what the driver returned.
//   --tone          enable the driver's diagnostic tone (USB returns 1/2 -> Master L/R)
//   --readers N     additional concurrent IO readers (extra clients) discarding data
//   --storm N       N threads issuing random property queries during the recording
//   --startstop N   extra client doing N rapid StartIO/StopIO cycles during recording
//   --faults N      abort the USB stream N times while the device stays present
//   --losses N      force N real USB losses: the driver re-enumerates the L-8 ('l8re')
//   --zoom-resets N replay Zoom driver 1.1.2's reset N times; must be blocked (no gap)
//   --seize-attack  another thread repeatedly opens/seizes the whole USB device, as
//                   Chromium's libusb does on every arrival
#import <CoreAudio/AudioServerPlugIn.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOCFPlugIn.h>
#import <IOKit/usb/IOUSBLib.h>
#import <IOUSBHost/IOUSBHost.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>

#include "../src/wav_writer.h"

#define DEV 2
#define STREAM 3

static AudioServerPlugInDriverRef drv;
#define D (*drv)

// ---------------------------------------------------------------- fake host
static NSMutableDictionary *storage;
static _Atomic uint64_t props_changed;
static OSStatus H_PropertiesChanged(AudioServerPlugInHostRef h, AudioObjectID o, UInt32 n,
                                    const AudioObjectPropertyAddress *a) {
	(void)h, (void)o, (void)a;
	atomic_fetch_add(&props_changed, n);
	return 0;
}
static OSStatus H_CopyFromStorage(AudioServerPlugInHostRef h, CFStringRef k, CFPropertyListRef *out) {
	(void)h;
	@synchronized(storage) {
		id v = storage[(__bridge NSString *)k];
		*out = v ? CFBridgingRetain(v) : NULL;
	}
	return 0;
}
static OSStatus H_WriteToStorage(AudioServerPlugInHostRef h, CFStringRef k, CFPropertyListRef v) {
	(void)h;
	@synchronized(storage) {
		storage[(__bridge NSString *)k] = (__bridge id)v;
	}
	return 0;
}
static OSStatus H_DeleteFromStorage(AudioServerPlugInHostRef h, CFStringRef k) {
	(void)h;
	@synchronized(storage) {
		[storage removeObjectForKey:(__bridge NSString *)k];
	}
	return 0;
}
static OSStatus H_RequestConfigChange(AudioServerPlugInHostRef h, AudioObjectID d, UInt64 a, void *i) {
	(void)h, (void)d, (void)a, (void)i;
	return 0;
}
static AudioServerPlugInHostInterface host = {H_PropertiesChanged, H_CopyFromStorage, H_WriteToStorage,
                                              H_DeleteFromStorage, H_RequestConfigChange};

static void load_driver(const char *path) {
	CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), true);
	CFPlugInRef plug = CFPlugInCreate(NULL, url);
	if (!plug) {
		fprintf(stderr, "cannot load %s\n", path);
		exit(2);
	}
	CFArrayRef factories = CFPlugInFindFactoriesForPlugInTypeInPlugIn(kAudioServerPlugInTypeUUID, plug);
	if (!factories || CFArrayGetCount(factories) != 1) {
		fprintf(stderr, "no AudioServerPlugIn factory\n");
		exit(2);
	}
	IUnknownVTbl **iunknown = CFPlugInInstanceCreate(NULL, CFArrayGetValueAtIndex(factories, 0), kAudioServerPlugInTypeUUID);
	if (!iunknown || (*iunknown)->QueryInterface(iunknown, CFUUIDGetUUIDBytes(kAudioServerPlugInDriverInterfaceUUID),
	                                              (LPVOID *)&drv) != S_OK) {
		fprintf(stderr, "factory failed\n");
		exit(2);
	}
	(*iunknown)->Release(iunknown);
	if (D->Initialize(drv, &host)) {
		fprintf(stderr, "Initialize failed\n");
		exit(2);
	}
}

// ---------------------------------------------------------------- properties
static const AudioObjectPropertySelector selectors[] = {
    kAudioObjectPropertyBaseClass, kAudioObjectPropertyClass, kAudioObjectPropertyOwner, kAudioObjectPropertyName,
    kAudioObjectPropertyManufacturer, kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyElementName,
    kAudioObjectPropertyCustomPropertyInfoList, kAudioPlugInPropertyDeviceList, kAudioPlugInPropertyTranslateUIDToDevice,
    kAudioPlugInPropertyResourceBundle, kAudioDevicePropertyDeviceUID, kAudioDevicePropertyModelUID,
    kAudioDevicePropertyTransportType, kAudioDevicePropertyRelatedDevices, kAudioDevicePropertyClockDomain,
    kAudioDevicePropertyDeviceIsAlive, kAudioDevicePropertyDeviceIsRunning, kAudioDevicePropertyDeviceCanBeDefaultDevice,
    kAudioDevicePropertyDeviceCanBeDefaultSystemDevice, kAudioDevicePropertyLatency, kAudioDevicePropertyStreams,
    kAudioObjectPropertyControlList, kAudioDevicePropertySafetyOffset, kAudioDevicePropertyNominalSampleRate,
    kAudioDevicePropertyAvailableNominalSampleRates, kAudioDevicePropertyIsHidden,
    kAudioDevicePropertyPreferredChannelsForStereo, kAudioDevicePropertyZeroTimeStampPeriod,
    kAudioDevicePropertyClockIsStable, kAudioStreamPropertyIsActive, kAudioStreamPropertyDirection,
    kAudioStreamPropertyTerminalType, kAudioStreamPropertyStartingChannel, kAudioStreamPropertyLatency,
    kAudioStreamPropertyVirtualFormat, kAudioStreamPropertyPhysicalFormat, kAudioStreamPropertyAvailableVirtualFormats,
    kAudioStreamPropertyAvailablePhysicalFormats, 'l8st', 'l8tn', 'l8tk', 'l8fi', 'l8re', 'xxxx', 0};

static _Atomic uint64_t prop_calls, prop_errors_unexpected;

// One property query exercising has/size/get with good, short and missing buffers.
static void query(AudioObjectID obj, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope,
                  AudioObjectPropertyElement el) {
	AudioObjectPropertyAddress a = {sel, scope, el};
	atomic_fetch_add_explicit(&prop_calls, 1, memory_order_relaxed);
	Boolean has = D->HasProperty(drv, obj, 0, &a);
	CFStringRef uid = CFSTR("nl.jeroenrinzema.zoom-l8.master");
	UInt32 qsize = sel == kAudioPlugInPropertyTranslateUIDToDevice ? sizeof uid : 0;
	const void *qdata = qsize ? &uid : NULL;
	UInt32 size = 0;
	OSStatus e = D->GetPropertyDataSize(drv, obj, 0, &a, qsize, qdata, &size);
	if (!has) {
		if (e != kAudioHardwareUnknownPropertyError)
			atomic_fetch_add(&prop_errors_unexpected, 1);
		return;
	}
	if (e || size > 4096) {
		atomic_fetch_add(&prop_errors_unexpected, 1);
		return;
	}
	uint8_t buf[4096];
	UInt32 out = 0;
	e = D->GetPropertyData(drv, obj, 0, &a, qsize, qdata, size, &out, buf);
	if (e || out != size) {
		atomic_fetch_add(&prop_errors_unexpected, 1);
		return;
	}
	// release CF objects handed out
	switch (sel) {
	case kAudioObjectPropertyName:
	case kAudioObjectPropertyManufacturer:
	case kAudioObjectPropertyElementName:
	case kAudioDevicePropertyDeviceUID:
	case kAudioDevicePropertyModelUID:
	case kAudioPlugInPropertyResourceBundle:
		break; // constant strings (CFSTR); HAL releases them, which is a no-op for constants
	case 'l8st':
	case 'l8tn':
	case 'l8tk':
	case 'l8fi':
	case 'l8re':
		if (out == sizeof(CFTypeRef) && *(CFTypeRef *)buf)
			CFRelease(*(CFTypeRef *)buf);
		break;
	}
	// too-small buffer must fail cleanly, not write past the end
	if (size > 1) {
		uint8_t small[4096 + 8];
		memset(small, 0xAB, sizeof small);
		e = D->GetPropertyData(drv, obj, 0, &a, qsize, qdata, size - 1, &out, small);
		if (!e)
			atomic_fetch_add(&prop_errors_unexpected, 1);
		for (UInt32 i = size - 1; i < size - 1 + 8; i++)
			if (small[i] != 0xAB)
				atomic_fetch_add(&prop_errors_unexpected, 1);
	}
}

static uint64_t xr = 88172645463325252ull;
static uint32_t rnd(void) {
	xr ^= xr << 13, xr ^= xr >> 7, xr ^= xr << 17;
	return (uint32_t)xr;
}

static _Atomic bool stop_all;
static void *storm_thread(void *arg) {
	(void)arg;
	static const AudioObjectID objs[] = {1, 2, 3, 0, 99};
	static const AudioObjectPropertyScope scopes[] = {kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyScopeInput,
	                                                  kAudioObjectPropertyScopeOutput};
	uint64_t local = (uint64_t)pthread_self();
	while (!atomic_load(&stop_all)) {
		local ^= local << 13, local ^= local >> 7, local ^= local << 17;
		size_t ns = sizeof selectors / sizeof *selectors;
		query(objs[local % 5], selectors[(local >> 8) % ns], scopes[(local >> 16) % 3], (local >> 24) % 4);
	}
	return NULL;
}

static int cmd_props(int threads, double seconds) {
	// exhaustive pass
	for (AudioObjectID o = 0; o <= 4; o++)
		for (size_t s = 0; selectors[s]; s++)
			for (int sc = 0; sc < 3; sc++)
				for (int el = 0; el < 4; el++)
					query(o, selectors[s], (AudioObjectPropertyScope[]){kAudioObjectPropertyScopeGlobal,
					                                                    kAudioObjectPropertyScopeInput,
					                                                    kAudioObjectPropertyScopeOutput}[sc],
					      el);
	// UID translation
	AudioObjectPropertyAddress a = {kAudioPlugInPropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal, 0};
	CFStringRef good = CFSTR("nl.jeroenrinzema.zoom-l8.master"), bad = CFSTR("nope");
	AudioObjectID id = 0;
	UInt32 out = 0;
	D->GetPropertyData(drv, 1, 0, &a, sizeof good, &good, sizeof id, &out, &id);
	int fail = id != DEV;
	D->GetPropertyData(drv, 1, 0, &a, sizeof bad, &bad, sizeof id, &out, &id);
	fail |= id != kAudioObjectUnknown;
	// OwnedObjects honours the class qualifier: controls -> none, streams -> the stream
	AudioObjectPropertyAddress oo = {kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyScopeGlobal, 0};
	AudioClassID qc = kAudioControlClassID, qs = kAudioStreamClassID;
	UInt32 sz = 99;
	D->GetPropertyDataSize(drv, DEV, 0, &oo, sizeof qc, &qc, &sz);
	fail |= sz != 0;
	D->GetPropertyDataSize(drv, DEV, 0, &oo, sizeof qs, &qs, &sz);
	AudioObjectID owned = 0;
	D->GetPropertyData(drv, DEV, 0, &oo, sizeof qs, &qs, sizeof owned, &out, &owned);
	fail |= sz != sizeof(AudioObjectID) || owned != STREAM;
	if (fail)
		printf("props: UID translation or OwnedObjects qualifier handling wrong\n");
	// concurrent storm
	pthread_t th[64];
	for (int i = 0; i < threads && i < 64; i++)
		pthread_create(&th[i], NULL, storm_thread, NULL);
	usleep((useconds_t)(seconds * 1e6));
	atomic_store(&stop_all, true);
	for (int i = 0; i < threads && i < 64; i++)
		pthread_join(th[i], NULL);
	printf("props: %llu calls, %llu unexpected results, uid translation %s\n", prop_calls, prop_errors_unexpected,
	       fail ? "WRONG" : "ok");
	return (prop_errors_unexpected || fail) ? 1 : 0;
}

// ---------------------------------------------------------------- IO emulation
static double ticks_to_s(uint64_t t) {
	static mach_timebase_info_data_t tb;
	if (!tb.denom)
		mach_timebase_info(&tb);
	return (double)t * tb.numer / tb.denom / 1e9;
}

typedef struct {
	UInt32 client;
	UInt32 buffer;
	double seconds;
	wav_writer *w; // NULL: discard
	uint64_t cycles, zts_backwards;
	double first_audio_s; // time from StartIO to first non-zero frame
	double zts_rate;      // rate derived from the last two zero timestamps
} reader_args;

static void *reader_thread(void *p) {
	reader_args *r = p;
	UInt32 safety = 0, size = sizeof safety;
	AudioObjectPropertyAddress sa = {kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeInput, 0};
	D->GetPropertyData(drv, DEV, 0, &sa, 0, NULL, size, &size, &safety);
	uint64_t t_start = mach_absolute_time();
	D->StartIO(drv, DEV, r->client);
	Float64 zs = 0, prev_zs = -1;
	UInt64 zh = 0, prev_zh = 0, seed = 0;
	double ticks_per_frame = 24e6 / 48000.0;
	double next = 0;
	bool started = false; // the first read position is legitimately negative
	float *buf = malloc(sizeof(float) * 2 * r->buffer);
	int32_t *ibuf = malloc(sizeof(int32_t) * 2 * r->buffer);
	uint64_t written = 0, target = (uint64_t)(r->seconds * 48000);
	r->first_audio_s = -1;
	while (!atomic_load(&stop_all) && (r->w ? written < target : true)) {
		D->GetZeroTimeStamp(drv, DEV, r->client, &zs, &zh, &seed);
		if (zs != prev_zs) {
			if (prev_zs >= 0) {
				if (zh <= prev_zh || zs < prev_zs)
					r->zts_backwards++;
				else {
					ticks_per_frame = (double)(zh - prev_zh) / (zs - prev_zs);
					r->zts_rate = 1.0 / ticks_to_s((uint64_t)llround(ticks_per_frame * 1e6)) * 1e6;
				}
			}
			prev_zs = zs, prev_zh = zh;
		}
		double now = zs + (double)(mach_absolute_time() - zh) / ticks_per_frame;
		if (!started) {
			next = floor(now) - safety - r->buffer;
			started = true;
		}
		while (next + r->buffer <= now - safety) {
			AudioServerPlugInIOCycleInfo ci = {0};
			ci.mIOCycleCounter = r->cycles++;
			ci.mNominalIOBufferFrameSize = r->buffer;
			ci.mInputTime.mSampleTime = next;
			ci.mInputTime.mFlags = kAudioTimeStampSampleTimeValid;
			D->BeginIOOperation(drv, DEV, r->client, kAudioServerPlugInIOOperationReadInput, r->buffer, &ci);
			D->DoIOOperation(drv, DEV, STREAM, r->client, kAudioServerPlugInIOOperationReadInput, r->buffer, &ci, buf, NULL);
			D->EndIOOperation(drv, DEV, r->client, kAudioServerPlugInIOOperationReadInput, r->buffer, &ci);
			if (r->first_audio_s < 0)
				for (UInt32 i = 0; i < 2 * r->buffer; i++)
					if (buf[i] != 0) {
						r->first_audio_s = ticks_to_s(mach_absolute_time() - t_start);
						break;
					}
			if (r->w) {
				uint32_t n = r->buffer;
				if (written + n > target)
					n = (uint32_t)(target - written);
				for (uint32_t i = 0; i < 2 * n; i++) {
					double v = buf[i] * 2147483648.0;
					ibuf[i] = v >= 2147483647.0 ? 2147483647 : v <= -2147483648.0 ? INT32_MIN : (int32_t)v;
				}
				wav_writer_write(r->w, ibuf, n);
				written += n;
			}
			next += r->buffer;
		}
		usleep((useconds_t)(r->buffer / 48000.0 * 1e6 / 4));
	}
	D->StopIO(drv, DEV, r->client);
	free(buf);
	free(ibuf);
	return NULL;
}

static void *startstop_thread(void *p) {
	int n = *(int *)p;
	for (int i = 0; i < n && !atomic_load(&stop_all); i++) {
		D->StartIO(drv, DEV, 900);
		usleep(1000 + rnd() % 20000);
		D->StopIO(drv, DEV, 900);
		usleep(1000 + rnd() % 20000);
	}
	return NULL;
}

// Replays Zoom driver 1.1.2's ItfAudioPlugin_USB::ReEnumerate(): IOUSBLib USBDeviceOpen
// (non-seizing), USBDeviceReEnumerate(0), USBDeviceClose. Returns true if the reset happened.
static bool zoom_style_reset(void) {
	CFMutableDictionaryRef m = IOServiceMatching("IOUSBHostDevice");
	int vid = 0x1686, pid = 0x0525;
	CFDictionarySetValue(m, CFSTR("idVendor"), CFNumberCreate(NULL, kCFNumberIntType, &vid));
	CFDictionarySetValue(m, CFSTR("idProduct"), CFNumberCreate(NULL, kCFNumberIntType, &pid));
	io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, m);
	if (!svc)
		return false;
	IOCFPlugInInterface **pi = NULL;
	SInt32 score;
	bool reset = false;
	if (IOCreatePlugInInterfaceForService(svc, kIOUSBDeviceUserClientTypeID, kIOCFPlugInInterfaceID, &pi, &score) == 0 && pi) {
		IOUSBDeviceInterface650 **di = NULL;
		(*pi)->QueryInterface(pi, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID650), (LPVOID *)&di);
		IODestroyPlugInInterface(pi);
		if ((*di)->USBDeviceOpen(di) == kIOReturnSuccess) {
			reset = (*di)->USBDeviceReEnumerate(di, 0) == kIOReturnSuccess;
			(*di)->USBDeviceClose(di);
		}
		(*di)->Release(di);
	}
	IOObjectRelease(svc);
	return reset;
}

// What Chromium's libusb does on each arrival: open the device with seize, read, close.
static _Atomic uint64_t seize_attempts, seize_succeeded;
static void *seize_thread(void *arg) {
	(void)arg;
	while (!atomic_load(&stop_all)) {
		CFMutableDictionaryRef m = IOServiceMatching("IOUSBHostDevice");
		int vid = 0x1686, pid = 0x0525;
		CFDictionarySetValue(m, CFSTR("idVendor"), CFNumberCreate(NULL, kCFNumberIntType, &vid));
		CFDictionarySetValue(m, CFSTR("idProduct"), CFNumberCreate(NULL, kCFNumberIntType, &pid));
		io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, m);
		if (svc) {
			IOCFPlugInInterface **pi = NULL;
			SInt32 score;
			if (IOCreatePlugInInterfaceForService(svc, kIOUSBDeviceUserClientTypeID, kIOCFPlugInInterfaceID, &pi, &score) ==
			        0 &&
			    pi) {
				IOUSBDeviceInterface650 **di = NULL;
				(*pi)->QueryInterface(pi, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID650), (LPVOID *)&di);
				IODestroyPlugInInterface(pi);
				atomic_fetch_add(&seize_attempts, 1);
				if ((*di)->USBDeviceOpenSeize(di) == kIOReturnSuccess) {
					atomic_fetch_add(&seize_succeeded, 1);
					UInt8 desc[18];
					IOUSBDevRequest req = {0x80, 6, 0x0100, 0, sizeof desc, desc, 0};
					(*di)->DeviceRequest(di, &req);
					(*di)->USBDeviceClose(di);
				}
				(*di)->Release(di);
			}
			IOObjectRelease(svc);
		}
		usleep(200000);
	}
	return NULL;
}

static void set_cf_prop(AudioObjectPropertySelector sel, CFPropertyListRef v) {
	AudioObjectPropertyAddress a = {sel, kAudioObjectPropertyScopeGlobal, 0};
	OSStatus e = D->SetPropertyData(drv, DEV, 0, &a, 0, NULL, sizeof v, &v);
	if (e)
		fprintf(stderr, "set '%.4s' failed: %d\n", (char *)&sel, e);
}

static void print_status(void) {
	AudioObjectPropertyAddress a = {'l8st', kAudioObjectPropertyScopeGlobal, 0};
	CFPropertyListRef v = NULL;
	UInt32 out = 0;
	if (D->GetPropertyData(drv, DEV, 0, &a, 0, NULL, sizeof v, &out, &v) == 0 && v) {
		NSDictionary *d = CFBridgingRelease(v);
		NSMutableArray *parts = [NSMutableArray array];
		for (NSString *k in [d.allKeys sortedArrayUsingSelector:@selector(compare:)])
			[parts addObject:[NSString stringWithFormat:@"%@=%@", k, d[k]]];
		printf("status: %s\n", [parts componentsJoinedByString:@" "].UTF8String);
	}
}

static bool wait_streaming(double timeout) {
	for (double t = 0; t < timeout; t += 0.05) {
		AudioObjectPropertyAddress a = {'l8st', kAudioObjectPropertyScopeGlobal, 0};
		CFPropertyListRef v = NULL;
		UInt32 out = 0;
		if (D->GetPropertyData(drv, DEV, 0, &a, 0, NULL, sizeof v, &out, &v) == 0 && v) {
			NSDictionary *d = CFBridgingRelease(v);
			if ([d[@"usb_streaming"] boolValue])
				return true;
		}
		usleep(50000);
	}
	return false;
}

int main(int argc, char **argv) {
	@autoreleasepool {
		if (argc < 3) {
			fprintf(stderr, "usage: halhost DRIVER props|record [options]\n");
			return 2;
		}
		storage = [NSMutableDictionary dictionary];
		load_driver(argv[1]);
		const char *cmd = argv[2];
		const char *out = NULL;
		double seconds = 10;
		int readers = 0, storm = 0, startstop = 0, losses = 0, faults = 0, zoom_resets = 0, threads = 8;
		bool tone = false, seize = false;
		double preroll = 0.3;
		UInt32 buffer = 512;
		for (int i = 3; i < argc; i++) {
			if (!strcmp(argv[i], "-o") && i + 1 < argc)
				out = argv[++i];
			else if ((!strcmp(argv[i], "-d") || !strcmp(argv[i], "--seconds")) && i + 1 < argc)
				seconds = atof(argv[++i]);
			else if (!strcmp(argv[i], "--readers") && i + 1 < argc)
				readers = atoi(argv[++i]);
			else if (!strcmp(argv[i], "--storm") && i + 1 < argc)
				storm = atoi(argv[++i]);
			else if (!strcmp(argv[i], "--threads") && i + 1 < argc)
				threads = atoi(argv[++i]);
			else if (!strcmp(argv[i], "--startstop") && i + 1 < argc)
				startstop = atoi(argv[++i]);
			else if (!strcmp(argv[i], "--zoom-resets") && i + 1 < argc)
				zoom_resets = atoi(argv[++i]);
			else if (!strcmp(argv[i], "--faults") && i + 1 < argc)
				faults = atoi(argv[++i]);
			else if (!strcmp(argv[i], "--losses") && i + 1 < argc)
				losses = atoi(argv[++i]);
			else if (!strcmp(argv[i], "--buffer") && i + 1 < argc)
				buffer = (UInt32)atoi(argv[++i]);
			else if (!strcmp(argv[i], "--preroll") && i + 1 < argc)
				preroll = atof(argv[++i]);
			else if (!strcmp(argv[i], "--tone"))
				tone = true;
			else if (!strcmp(argv[i], "--seize-attack"))
				seize = true;
			else {
				fprintf(stderr, "bad argument %s\n", argv[i]);
				return 2;
			}
		}
		if (!strcmp(cmd, "props"))
			return cmd_props(threads, seconds);
		if (strcmp(cmd, "record") || !out) {
			fprintf(stderr, "record needs -o\n");
			return 2;
		}
		uint64_t t0 = mach_absolute_time();
		bool up = wait_streaming(10);
		printf("driver streaming after %.3f s: %s\n", ticks_to_s(mach_absolute_time() - t0), up ? "yes" : "NO");
		if (tone)
			set_cf_prop('l8tn', (__bridge CFNumberRef) @(seconds + 30));
		usleep((useconds_t)(preroll * 1e6)); // let the tone travel through the mixer before recording
		reader_args main_r = {.client = 1, .buffer = buffer, .seconds = seconds, .w = wav_writer_open(out, 2, 48000)};
		pthread_t th_main, th_r[16], th_s[64], th_ss, th_seize;
		reader_args extra[16];
		pthread_create(&th_main, NULL, reader_thread, &main_r);
		for (int i = 0; i < readers && i < 16; i++) {
			extra[i] = (reader_args){.client = 10 + i, .buffer = 256 << (i % 3), .seconds = seconds};
			pthread_create(&th_r[i], NULL, reader_thread, &extra[i]);
		}
		for (int i = 0; i < storm && i < 64; i++)
			pthread_create(&th_s[i], NULL, storm_thread, NULL);
		if (startstop)
			pthread_create(&th_ss, NULL, startstop_thread, &startstop);
		if (seize)
			pthread_create(&th_seize, NULL, seize_thread, NULL);
		for (int i = 0; i < faults; i++) {
			usleep((useconds_t)(seconds / (faults + losses + zoom_resets + 1) * 1e6));
			set_cf_prop('l8fi', (__bridge CFNumberRef) @1);
			printf("injected stream fault %d at %.3f s\n", i + 1, ticks_to_s(mach_absolute_time() - t0));
		}
		int zoom_resets_done = 0;
		int events = faults + losses + zoom_resets;
		double gap_s = seconds / (events + 1);
		for (int i = 0; i < losses; i++) {
			usleep((useconds_t)(gap_s * 1e6));
			set_cf_prop('l8re', (__bridge CFNumberRef) @1);
			printf("forced USB loss %d at %.3f s\n", i + 1, ticks_to_s(mach_absolute_time() - t0));
		}
		for (int i = 0; i < zoom_resets; i++) {
			usleep((useconds_t)(gap_s * 1e6));
			bool done = zoom_style_reset();
			zoom_resets_done += done;
			printf("zoom-style reset %d at %.3f s: %s\n", i + 1, ticks_to_s(mach_absolute_time() - t0),
			       done ? "DEVICE WAS RESET" : "blocked");
		}
		pthread_join(th_main, NULL);
		atomic_store(&stop_all, true);
		for (int i = 0; i < readers && i < 16; i++)
			pthread_join(th_r[i], NULL);
		for (int i = 0; i < storm && i < 64; i++)
			pthread_join(th_s[i], NULL);
		if (startstop)
			pthread_join(th_ss, NULL);
		if (seize)
			pthread_join(th_seize, NULL);
		wav_writer_close(main_r.w);
		if (tone)
			set_cf_prop('l8tn', (__bridge CFNumberRef) @0);
		printf("io: cycles=%llu zts_backwards=%llu zts_rate=%.3f first_audio_s=%.3f\n", main_r.cycles, main_r.zts_backwards,
		       main_r.zts_rate, main_r.first_audio_s);
		for (int i = 0; i < readers && i < 16; i++)
			printf("reader %d: cycles=%llu zts_backwards=%llu\n", i, extra[i].cycles, extra[i].zts_backwards);
		if (storm)
			printf("storm: %llu property calls, %llu unexpected\n", prop_calls, prop_errors_unexpected);
		if (seize)
			printf("seize attack: %llu attempts, %llu succeeded\n", seize_attempts, seize_succeeded);
		print_status();
		return (main_r.zts_backwards || prop_errors_unexpected || zoom_resets_done) ? 1 : 0;
	}
}
