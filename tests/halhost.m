// halhost: loads the real ZoomL8.driver bundle and drives it the way coreaudiod does,
// against the real L-8. Used for functional and stress testing without installing.
//
//   halhost DRIVER props   [--threads N] [--seconds S]
//   halhost DRIVER record  -o out.wav -d SECONDS [--uid UID] [--tone] [--readers N] [--storm N]
//                          [--other-readers N] [--startstop N] [--losses N] [--seize-attack]
//                          [--buffer FRAMES]
//
// props: every property of every object (plus invalid ones), the device model of all four
// devices (Master, Multitrack, USB 1-2, USB 3-4), then a concurrent property storm.
//
// record: starts IO, emulates the HAL IO thread (zero-timestamp driven reads of
// `buffer` frames, honouring the safety offset) and writes what the driver returned.
//   --uid UID       device to record (default the Master, nl.jeroenrinzema.zoom-l8.master);
//                   nl.jeroenrinzema.zoom-l8.multitrack records all 12 channels
//   --tone          enable the driver's diagnostic tone (USB returns 1/2 -> Master L/R)
//   --readers N     additional concurrent IO readers (extra clients) discarding data
//   --other-readers N  concurrent IO readers on the other device (Master <-> Multitrack)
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

#define MASTER_UID "nl.jeroenrinzema.zoom-l8.master"
#define MULTITRACK_UID "nl.jeroenrinzema.zoom-l8.multitrack"
#define USB12_UID "nl.jeroenrinzema.zoom-l8.usb12"
#define USB34_UID "nl.jeroenrinzema.zoom-l8.usb34"

static AudioServerPlugInDriverRef drv;
#define D (*drv)
// The Master device; it owns the driver's custom properties ('l8st', 'l8tn', ...).
static AudioObjectID master;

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
	static const AudioObjectID objs[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 0, 99};
	static const AudioObjectPropertyScope scopes[] = {kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyScopeInput,
	                                                  kAudioObjectPropertyScopeOutput};
	uint64_t local = (uint64_t)pthread_self();
	while (!atomic_load(&stop_all)) {
		local ^= local << 13, local ^= local >> 7, local ^= local << 17;
		size_t ns = sizeof selectors / sizeof *selectors;
		query(objs[local % (sizeof objs / sizeof *objs)], selectors[(local >> 8) % ns], scopes[(local >> 16) % 3],
		      (local >> 24) % 4);
	}
	return NULL;
}

static AudioObjectID uid_to_device(const char *uid_c) {
	CFStringRef uid = CFStringCreateWithCString(NULL, uid_c, kCFStringEncodingUTF8);
	AudioObjectPropertyAddress a = {kAudioPlugInPropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal, 0};
	AudioObjectID id = kAudioObjectUnknown;
	UInt32 out = 0;
	D->GetPropertyData(drv, kAudioObjectPlugInObject, 0, &a, sizeof uid, &uid, sizeof id, &out, &id);
	CFRelease(uid);
	return id;
}

// A device to drive: its stream in `scope` and that stream's channel count.
typedef struct {
	AudioObjectID dev, stream;
	UInt32 channels;
} io_target;

static bool resolve_target(const char *uid, AudioObjectPropertyScope scope, io_target *t) {
	*t = (io_target){uid_to_device(uid), kAudioObjectUnknown, 0};
	if (t->dev == kAudioObjectUnknown)
		return false;
	AudioObjectPropertyAddress sa = {kAudioDevicePropertyStreams, scope, 0};
	UInt32 out = 0;
	if (D->GetPropertyData(drv, t->dev, 0, &sa, 0, NULL, sizeof t->stream, &out, &t->stream) || out != sizeof t->stream)
		return false;
	AudioObjectPropertyAddress fa = {kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyScopeGlobal, 0};
	AudioStreamBasicDescription f = {0};
	if (D->GetPropertyData(drv, t->stream, 0, &fa, 0, NULL, sizeof f, &out, &f))
		return false;
	t->channels = f.mChannelsPerFrame;
	return t->channels > 0;
}

static UInt32 get_u32(AudioObjectID o, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope,
                      AudioObjectPropertyElement el) {
	AudioObjectPropertyAddress a = {sel, scope, el};
	UInt32 v = 0xFFFFFFFF, out = 0;
	D->GetPropertyData(drv, o, 0, &a, 0, NULL, sizeof v, &out, &v);
	return v;
}

static int cmd_props(int threads, double seconds) {
	// exhaustive pass: plug-in, all devices, all streams, invalid objects
	for (AudioObjectID o = 0; o <= 10; o++)
		for (size_t s = 0; selectors[s]; s++)
			for (int sc = 0; sc < 3; sc++)
				for (int el = 0; el < 4; el++)
					query(o, selectors[s], (AudioObjectPropertyScope[]){kAudioObjectPropertyScopeGlobal,
					                                                    kAudioObjectPropertyScopeInput,
					                                                    kAudioObjectPropertyScopeOutput}[sc],
					      el);
	int fail = 0;
#define EXPECT(cond, ...)                                                                                              \
	do {                                                                                                               \
		if (!(cond)) {                                                                                                 \
			fail = 1;                                                                                                  \
			printf("props: ");                                                                                         \
			printf(__VA_ARGS__);                                                                                       \
			printf("\n");                                                                                              \
		}                                                                                                              \
	} while (0)
	// UID translation and the device list
	AudioObjectID mt = uid_to_device(MULTITRACK_UID), u12 = uid_to_device(USB12_UID), u34 = uid_to_device(USB34_UID);
	EXPECT(master == 2 && mt == 4 && u12 == 6 && u34 == 8, "UID translation: master %u, multitrack %u, usb12 %u, usb34 %u",
	       master, mt, u12, u34);
	EXPECT(uid_to_device("nope") == kAudioObjectUnknown, "unknown UID translated to a device");
	AudioObjectPropertyAddress dl = {kAudioPlugInPropertyDeviceList, kAudioObjectPropertyScopeGlobal, 0};
	AudioObjectID devs[8] = {0};
	UInt32 out = 0;
	D->GetPropertyData(drv, kAudioObjectPlugInObject, 0, &dl, 0, NULL, sizeof devs, &out, devs);
	EXPECT(out == 4 * sizeof(AudioObjectID) && devs[0] == master && devs[1] == mt && devs[2] == u12 && devs[3] == u34,
	       "device list: %u bytes, %u %u %u %u", out, devs[0], devs[1], devs[2], devs[3]);
	// OwnedObjects honours the class qualifier: the plug-in owns the devices, each device its
	// stream and no controls
	AudioObjectPropertyAddress oo = {kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyScopeGlobal, 0};
	AudioClassID qc = kAudioControlClassID, qs = kAudioStreamClassID, qd = kAudioDeviceClassID;
	UInt32 sz = 99;
	D->GetPropertyDataSize(drv, kAudioObjectPlugInObject, 0, &oo, sizeof qd, &qd, &sz);
	EXPECT(sz == 4 * sizeof(AudioObjectID), "plug-in OwnedObjects(devices): %u bytes", sz);
	D->GetPropertyDataSize(drv, kAudioObjectPlugInObject, 0, &oo, sizeof qs, &qs, &sz);
	EXPECT(sz == 0, "plug-in OwnedObjects(streams): %u bytes", sz);
	static const char *in_names[] = {"Master L", "Master R", "Ch 1",   "Ch 2",   "Ch 3",   "Ch 4",
	                                 "Ch 5",     "Ch 6",     "Ch 7 L", "Ch 7 R", "Ch 8 L", "Ch 8 R"};
	static const char *usb12_names[] = {"USB 1", "USB 2"}, *usb34_names[] = {"USB 3", "USB 4"};
	const AudioObjectPropertyScope IN = kAudioObjectPropertyScopeInput, OUT = kAudioObjectPropertyScopeOutput;
	const struct {
		const char *uid;
		AudioObjectPropertyScope scope; // the device's direction
		UInt32 channels, can_default;   // can_default: in the device's own scope
		bool custom;
		const char **names;
		UInt32 latency, safety;
	} want[] = {
	    {MASTER_UID, IN, 2, 1, true, in_names, 32, 1536},
	    {MULTITRACK_UID, IN, 12, 0, false, in_names, 32, 1536},
	    {USB12_UID, OUT, 2, 1, false, usb12_names, 32, 1536},
	    {USB34_UID, OUT, 2, 1, false, usb34_names, 32, 1536},
	};
	for (size_t w = 0; w < sizeof want / sizeof *want; w++) {
		const char *uid = want[w].uid;
		AudioObjectPropertyScope scope = want[w].scope, other = scope == IN ? OUT : IN;
		io_target t;
		bool ok = resolve_target(uid, scope, &t);
		EXPECT(ok && t.channels == want[w].channels, "%s: device %u stream %u, %u channels", uid, t.dev, t.stream,
		       t.channels);
		if (!ok)
			continue;
		D->GetPropertyDataSize(drv, t.dev, 0, &oo, sizeof qc, &qc, &sz);
		EXPECT(sz == 0, "%s: OwnedObjects(controls): %u bytes", uid, sz);
		AudioObjectID owned = 0;
		D->GetPropertyDataSize(drv, t.dev, 0, &oo, sizeof qs, &qs, &sz);
		D->GetPropertyData(drv, t.dev, 0, &oo, sizeof qs, &qs, sizeof owned, &out, &owned);
		EXPECT(sz == sizeof owned && owned == t.stream, "%s: OwnedObjects(streams) %u bytes, %u", uid, sz, owned);
		// no stream in the other direction
		AudioObjectPropertyAddress so = {kAudioDevicePropertyStreams, other, 0};
		sz = 99;
		D->GetPropertyDataSize(drv, t.dev, 0, &so, 0, NULL, &sz);
		EXPECT(sz == 0, "%s: streams in the other direction: %u bytes", uid, sz);
		EXPECT(get_u32(t.stream, kAudioObjectPropertyOwner, kAudioObjectPropertyScopeGlobal, 0) == t.dev,
		       "%s: stream owner", uid);
		EXPECT(get_u32(t.stream, kAudioStreamPropertyDirection, kAudioObjectPropertyScopeGlobal, 0) == (scope == IN),
		       "%s: stream direction", uid);
		EXPECT(get_u32(t.dev, kAudioDevicePropertyDeviceCanBeDefaultDevice, scope, 0) == want[w].can_default &&
		           get_u32(t.dev, kAudioDevicePropertyDeviceCanBeDefaultDevice, other, 0) == 0,
		       "%s: can be default device", uid);
		EXPECT(get_u32(t.dev, kAudioDevicePropertyDeviceCanBeDefaultSystemDevice, IN, 0) == 0 &&
		           get_u32(t.dev, kAudioDevicePropertyDeviceCanBeDefaultSystemDevice, OUT, 0) == 0,
		       "%s: can be default system device", uid);
		EXPECT(get_u32(t.dev, kAudioDevicePropertyLatency, scope, 0) == want[w].latency &&
		           get_u32(t.dev, kAudioDevicePropertySafetyOffset, scope, 0) == want[w].safety &&
		           get_u32(t.dev, kAudioDevicePropertyLatency, other, 0) == 0 &&
		           get_u32(t.dev, kAudioDevicePropertySafetyOffset, other, 0) == 0,
		       "%s: latency %u / safety offset %u", uid, get_u32(t.dev, kAudioDevicePropertyLatency, scope, 0),
		       get_u32(t.dev, kAudioDevicePropertySafetyOffset, scope, 0));
		AudioObjectPropertyAddress pa = {kAudioDevicePropertyPreferredChannelsForStereo, scope, 0};
		UInt32 stereo[2] = {0};
		D->GetPropertyData(drv, t.dev, 0, &pa, 0, NULL, sizeof stereo, &out, stereo);
		EXPECT(stereo[0] == 1 && stereo[1] == 2, "%s: stereo pair %u/%u", uid, stereo[0], stereo[1]);
		for (UInt32 el = 1; el <= t.channels + 1; el++) {
			AudioObjectPropertyAddress na = {kAudioObjectPropertyElementName, scope, el};
			CFStringRef s = NULL;
			OSStatus e = D->GetPropertyData(drv, t.dev, 0, &na, 0, NULL, sizeof s, &out, &s);
			if (el > t.channels)
				EXPECT(e && !D->HasProperty(drv, t.dev, 0, &na), "%s: element %u has a name", uid, el);
			else
				EXPECT(!e && s && [(__bridge NSString *)s isEqualToString:@(want[w].names[el - 1])],
				       "%s: element %u is %s", uid, el, s ? [(__bridge NSString *)s UTF8String] : "(none)");
			na.mScope = other;
			EXPECT(!D->HasProperty(drv, t.dev, 0, &na), "%s: element %u named in the other direction", uid, el);
		}
		// IO operations: inputs read, outputs take the mix
		Boolean will = false, in_place = false;
		D->WillDoIOOperation(drv, t.dev, 0, kAudioServerPlugInIOOperationReadInput, &will, &in_place);
		Boolean will_read = will;
		D->WillDoIOOperation(drv, t.dev, 0, kAudioServerPlugInIOOperationWriteMix, &will, &in_place);
		EXPECT(will_read == (scope == IN) && will == (scope == OUT) && in_place, "%s: IO operations read %d write %d",
		       uid, will_read, will);
		AudioObjectPropertyAddress ca = {'l8st', kAudioObjectPropertyScopeGlobal, 0};
		EXPECT(D->HasProperty(drv, t.dev, 0, &ca) == want[w].custom, "%s: custom properties", uid);
	}
#undef EXPECT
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
	io_target t;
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
	D->GetPropertyData(drv, r->t.dev, 0, &sa, 0, NULL, size, &size, &safety);
	uint64_t t_start = mach_absolute_time();
	D->StartIO(drv, r->t.dev, r->client);
	Float64 zs = 0, prev_zs = -1;
	UInt64 zh = 0, prev_zh = 0, seed = 0;
	double ticks_per_frame = 24e6 / 48000.0;
	double next = 0;
	bool started = false; // the first read position is legitimately negative
	float *buf = malloc(sizeof(float) * r->t.channels * r->buffer);
	int32_t *ibuf = malloc(sizeof(int32_t) * r->t.channels * r->buffer);
	uint64_t written = 0, target = (uint64_t)(r->seconds * 48000);
	r->first_audio_s = -1;
	while (!atomic_load(&stop_all) && (r->w ? written < target : true)) {
		D->GetZeroTimeStamp(drv, r->t.dev, r->client, &zs, &zh, &seed);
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
			D->BeginIOOperation(drv, r->t.dev, r->client, kAudioServerPlugInIOOperationReadInput, r->buffer, &ci);
			D->DoIOOperation(drv, r->t.dev, r->t.stream, r->client, kAudioServerPlugInIOOperationReadInput, r->buffer, &ci,
			                 buf, NULL);
			D->EndIOOperation(drv, r->t.dev, r->client, kAudioServerPlugInIOOperationReadInput, r->buffer, &ci);
			if (r->first_audio_s < 0)
				for (UInt32 i = 0; i < r->t.channels * r->buffer; i++)
					if (buf[i] != 0) {
						r->first_audio_s = ticks_to_s(mach_absolute_time() - t_start);
						break;
					}
			if (r->w) {
				uint32_t n = r->buffer;
				if (written + n > target)
					n = (uint32_t)(target - written);
				for (uint32_t i = 0; i < r->t.channels * n; i++) {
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
	D->StopIO(drv, r->t.dev, r->client);
	free(buf);
	free(ibuf);
	return NULL;
}

typedef struct {
	int n;
	AudioObjectID dev;
} startstop_args;

static void *startstop_thread(void *p) {
	startstop_args *a = p;
	for (int i = 0; i < a->n && !atomic_load(&stop_all); i++) {
		D->StartIO(drv, a->dev, 900);
		usleep(1000 + rnd() % 20000);
		D->StopIO(drv, a->dev, 900);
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
	OSStatus e = D->SetPropertyData(drv, master, 0, &a, 0, NULL, sizeof v, &v);
	if (e)
		fprintf(stderr, "set '%.4s' failed: %d\n", (char *)&sel, e);
}

static void print_status(void) {
	AudioObjectPropertyAddress a = {'l8st', kAudioObjectPropertyScopeGlobal, 0};
	CFPropertyListRef v = NULL;
	UInt32 out = 0;
	if (D->GetPropertyData(drv, master, 0, &a, 0, NULL, sizeof v, &out, &v) == 0 && v) {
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
		if (D->GetPropertyData(drv, master, 0, &a, 0, NULL, sizeof v, &out, &v) == 0 && v) {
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
		master = uid_to_device(MASTER_UID);
		if (master == kAudioObjectUnknown) {
			fprintf(stderr, "driver publishes no device with UID %s\n", MASTER_UID);
			return 2;
		}
		const char *cmd = argv[2];
		const char *out = NULL, *uid = MASTER_UID;
		double seconds = 10;
		int readers = 0, other_readers = 0, storm = 0, startstop = 0, losses = 0, faults = 0, zoom_resets = 0, threads = 8;
		bool tone = false, seize = false;
		double preroll = 0.3;
		UInt32 buffer = 512;
		for (int i = 3; i < argc; i++) {
			if (!strcmp(argv[i], "-o") && i + 1 < argc)
				out = argv[++i];
			else if ((!strcmp(argv[i], "-d") || !strcmp(argv[i], "--seconds")) && i + 1 < argc)
				seconds = atof(argv[++i]);
			else if (!strcmp(argv[i], "--uid") && i + 1 < argc)
				uid = argv[++i];
			else if (!strcmp(argv[i], "--readers") && i + 1 < argc)
				readers = atoi(argv[++i]);
			else if (!strcmp(argv[i], "--other-readers") && i + 1 < argc)
				other_readers = atoi(argv[++i]);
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
		io_target t, other;
		const char *other_uid = strcmp(uid, MASTER_UID) ? MASTER_UID : MULTITRACK_UID;
		if (!resolve_target(uid, kAudioObjectPropertyScopeInput, &t) ||
		    !resolve_target(other_uid, kAudioObjectPropertyScopeInput, &other)) {
			fprintf(stderr, "driver publishes no input device with UID %s\n", uid);
			return 2;
		}
		printf("recording %s: device %u, %u channels\n", uid, t.dev, t.channels);
		uint64_t t0 = mach_absolute_time();
		bool up = wait_streaming(10);
		printf("driver streaming after %.3f s: %s\n", ticks_to_s(mach_absolute_time() - t0), up ? "yes" : "NO");
		if (tone)
			set_cf_prop('l8tn', (__bridge CFNumberRef) @(seconds + 30));
		usleep((useconds_t)(preroll * 1e6)); // let the tone travel through the mixer before recording
		reader_args main_r = {
		    .t = t, .client = 1, .buffer = buffer, .seconds = seconds, .w = wav_writer_open(out, (uint16_t)t.channels, 48000)};
		pthread_t th_main, th_r[16], th_o[16], th_s[64], th_ss, th_seize;
		reader_args extra[16], others[16];
		pthread_create(&th_main, NULL, reader_thread, &main_r);
		for (int i = 0; i < readers && i < 16; i++) {
			extra[i] = (reader_args){.t = t, .client = 10 + i, .buffer = 256 << (i % 3), .seconds = seconds};
			pthread_create(&th_r[i], NULL, reader_thread, &extra[i]);
		}
		for (int i = 0; i < other_readers && i < 16; i++) {
			others[i] = (reader_args){.t = other, .client = 30 + i, .buffer = 256 << (i % 3), .seconds = seconds};
			pthread_create(&th_o[i], NULL, reader_thread, &others[i]);
		}
		for (int i = 0; i < storm && i < 64; i++)
			pthread_create(&th_s[i], NULL, storm_thread, NULL);
		startstop_args ss = {startstop, t.dev};
		if (startstop)
			pthread_create(&th_ss, NULL, startstop_thread, &ss);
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
		uint64_t other_backwards = 0;
		for (int i = 0; i < other_readers && i < 16; i++) {
			pthread_join(th_o[i], NULL);
			other_backwards += others[i].zts_backwards;
		}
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
		for (int i = 0; i < other_readers && i < 16; i++)
			printf("other reader %d (%s): cycles=%llu zts_backwards=%llu first_audio_s=%.3f\n", i, other_uid,
			       others[i].cycles, others[i].zts_backwards, others[i].first_audio_s);
		if (storm)
			printf("storm: %llu property calls, %llu unexpected\n", prop_calls, prop_errors_unexpected);
		if (seize)
			printf("seize attack: %llu attempts, %llu succeeded\n", seize_attempts, seize_succeeded);
		print_status();
		return (main_r.zts_backwards || other_backwards || prop_errors_unexpected || zoom_resets_done) ? 1 : 0;
	}
}
