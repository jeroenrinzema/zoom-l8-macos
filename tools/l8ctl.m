// l8ctl: inspect and control the installed zoom-l8-macos driver via Core Audio.
//
//   l8ctl status                 driver status (USB state, sessions, losses, IO counters)
//   l8ctl wait-streaming [SECS]  exit 0 once the driver streams from the L-8 (default 15 s)
//   l8ctl tone SECONDS           diagnostic tone on USB returns 1/2 for SECONDS (0 = off)
//   l8ctl takeover on|off        take the L-8 over from another driver (persisted)
//   l8ctl fault                  diagnostic: abort the USB stream once (tests recovery)
//   l8ctl handback               re-enumerate the L-8 so another driver (Zoom's) can claim it;
//                                use after uninstalling or with takeover off
//   l8ctl devices                list Core Audio input devices with UIDs
//   l8ctl default-input [UID]    print the default input device UID, or set it by UID
#import <CoreAudio/CoreAudio.h>
#import <Foundation/Foundation.h>
#import <IOUSBHost/IOUSBHost.h>

#define UID "nl.jeroenrinzema.zoom-l8.master"

static AudioObjectID find_device(void) {
	CFStringRef uid = CFSTR(UID);
	AudioObjectID dev = kAudioObjectUnknown;
	AudioValueTranslation tr = {&uid, sizeof uid, &dev, sizeof dev};
	AudioObjectPropertyAddress a = {kAudioHardwarePropertyDeviceForUID, kAudioObjectPropertyScopeGlobal,
	                                kAudioObjectPropertyElementMain};
	UInt32 size = sizeof tr;
	if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &size, &tr) != noErr)
		return kAudioObjectUnknown;
	return dev;
}

static int get_plist(AudioObjectID dev, AudioObjectPropertySelector sel, CFPropertyListRef *out) {
	AudioObjectPropertyAddress a = {sel, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
	UInt32 size = sizeof *out;
	*out = NULL;
	OSStatus e = AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, out);
	return e == noErr && *out ? 0 : (int)e ?: -1;
}

static int set_plist(AudioObjectID dev, AudioObjectPropertySelector sel, CFPropertyListRef v) {
	AudioObjectPropertyAddress a = {sel, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
	return (int)AudioObjectSetPropertyData(dev, &a, 0, NULL, sizeof v, &v);
}

static int handback(void) {
	CFMutableDictionaryRef m = [IOUSBHostDevice createMatchingDictionaryWithVendorID:@0x1686
	                                                                      productID:@0x0525
	                                                                      bcdDevice:nil
	                                                                    deviceClass:nil
	                                                                 deviceSubclass:nil
	                                                                 deviceProtocol:nil
	                                                                          speed:nil
	                                                                 productIDArray:nil];
	io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, m);
	if (!svc) {
		fprintf(stderr, "L-8 not connected\n");
		return 1;
	}
	NSError *err = nil;
	IOUSBHostDevice *d = nil;
	for (int i = 0; i < 50 && !d; i++) {
		d = [[IOUSBHostDevice alloc] initWithIOService:svc options:0 queue:nil error:&err interestHandler:nil];
		if (!d)
			usleep(20000);
	}
	IOObjectRelease(svc);
	if (!d || ![d resetWithError:&err]) {
		fprintf(stderr, "re-enumeration failed: %s\n", err.localizedDescription.UTF8String);
		[d destroy];
		return 1;
	}
	[d destroy];
	printf("L-8 re-enumerated\n");
	return 0;
}

static AudioObjectID device_for_uid(const char *uid_c) {
	CFStringRef uid = CFStringCreateWithCString(NULL, uid_c, kCFStringEncodingUTF8);
	AudioObjectID dev = kAudioObjectUnknown;
	AudioValueTranslation tr = {&uid, sizeof uid, &dev, sizeof dev};
	AudioObjectPropertyAddress a = {kAudioHardwarePropertyDeviceForUID, kAudioObjectPropertyScopeGlobal,
	                                kAudioObjectPropertyElementMain};
	UInt32 size = sizeof tr;
	AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &size, &tr);
	CFRelease(uid);
	return dev;
}

static int default_input(const char *set_uid) {
	AudioObjectPropertyAddress a = {kAudioHardwarePropertyDefaultInputDevice, kAudioObjectPropertyScopeGlobal,
	                                kAudioObjectPropertyElementMain};
	if (set_uid) {
		AudioObjectID dev = device_for_uid(set_uid);
		if (dev == kAudioObjectUnknown) {
			fprintf(stderr, "no device with UID %s\n", set_uid);
			return 1;
		}
		return (int)AudioObjectSetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, sizeof dev, &dev);
	}
	AudioObjectID dev = kAudioObjectUnknown;
	UInt32 size = sizeof dev;
	if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &size, &dev))
		return 1;
	CFStringRef uid = NULL;
	size = sizeof uid;
	AudioObjectPropertyAddress ua = {kAudioDevicePropertyDeviceUID, kAudioObjectPropertyScopeGlobal,
	                                 kAudioObjectPropertyElementMain};
	if (AudioObjectGetPropertyData(dev, &ua, 0, NULL, &size, &uid) || !uid)
		return 1;
	printf("%s\n", [(__bridge NSString *)uid UTF8String]);
	CFRelease(uid);
	return 0;
}

static int list_devices(void) {
	AudioObjectPropertyAddress a = {kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal,
	                                kAudioObjectPropertyElementMain};
	UInt32 size = 0;
	AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &a, 0, NULL, &size);
	AudioObjectID ids[64];
	if (size > sizeof ids)
		size = sizeof ids;
	AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &size, ids);
	for (UInt32 i = 0; i < size / sizeof *ids; i++) {
		AudioObjectPropertyAddress sa = {kAudioDevicePropertyStreams, kAudioObjectPropertyScopeInput,
		                                 kAudioObjectPropertyElementMain};
		UInt32 ss = 0;
		AudioObjectGetPropertyDataSize(ids[i], &sa, 0, NULL, &ss);
		if (!ss)
			continue;
		CFStringRef name = NULL, uid = NULL;
		UInt32 n = sizeof name;
		AudioObjectPropertyAddress na = {kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal,
		                                 kAudioObjectPropertyElementMain};
		AudioObjectGetPropertyData(ids[i], &na, 0, NULL, &n, &name);
		na.mSelector = kAudioDevicePropertyDeviceUID;
		n = sizeof uid;
		AudioObjectGetPropertyData(ids[i], &na, 0, NULL, &n, &uid);
		printf("%u\t%s\t%s\n", ids[i], name ? [(__bridge NSString *)name UTF8String] : "?",
		       uid ? [(__bridge NSString *)uid UTF8String] : "?");
		if (name)
			CFRelease(name);
		if (uid)
			CFRelease(uid);
	}
	return 0;
}

int main(int argc, char **argv) {
	@autoreleasepool {
		const char *cmd = argc > 1 ? argv[1] : "status";
		if (!strcmp(cmd, "handback"))
			return handback();
		if (!strcmp(cmd, "devices"))
			return list_devices();
		if (!strcmp(cmd, "default-input"))
			return default_input(argc > 2 ? argv[2] : NULL);
		AudioObjectID dev = find_device();
		if (dev == kAudioObjectUnknown) {
			fprintf(stderr, "driver not loaded (no device with UID %s)\n", UID);
			return 3;
		}
		if (!strcmp(cmd, "status") || !strcmp(cmd, "wait-streaming")) {
			double timeout = argc > 2 ? atof(argv[2]) : 15;
			NSDate *until = [NSDate dateWithTimeIntervalSinceNow:timeout];
			for (;;) {
				CFPropertyListRef v;
				int e = get_plist(dev, 'l8st', &v);
				if (e) {
					fprintf(stderr, "status query failed: %d\n", e);
					return 1;
				}
				NSDictionary *d = CFBridgingRelease(v);
				bool streaming = [d[@"usb_streaming"] boolValue];
				if (!strcmp(cmd, "status") || streaming || [until timeIntervalSinceNow] < 0) {
					for (NSString *k in [d.allKeys sortedArrayUsingSelector:@selector(compare:)])
						printf("%s=%s\n", k.UTF8String, [d[k] description].UTF8String);
					return !strcmp(cmd, "status") || streaming ? 0 : 1;
				}
				usleep(100000);
			}
		}
		if (!strcmp(cmd, "tone") && argc > 2) {
			double s = atof(argv[2]);
			return set_plist(dev, 'l8tn', (__bridge CFNumberRef) @(s));
		}
		if (!strcmp(cmd, "takeover") && argc > 2)
			return set_plist(dev, 'l8tk', strcmp(argv[2], "on") ? kCFBooleanFalse : kCFBooleanTrue);
		if (!strcmp(cmd, "fault"))
			return set_plist(dev, 'l8fi', (__bridge CFNumberRef) @1);
		fprintf(stderr, "usage: l8ctl status|wait-streaming [s]|tone SECONDS|takeover on|off|fault|handback|devices\n");
		return 2;
	}
}
