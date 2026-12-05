// Core Audio AudioServerPlugIn exposing the Zoom L-8 as two input and two output devices:
//   Master      Master L/R; the stereo input that can be the default device
//   Multitrack  the 12 recording channels: Master L/R, Ch 1..6, Ch 7 L/R, Ch 8 L/R
//   USB 1-2     stereo output to the L-8's USB returns 1/2 (mixer channel 7)
//   USB 3-4     stereo output to the L-8's USB returns 3/4 (mixer channel 8)
//
// Object model: plug-in (1) -> Master device (2) -> input stream (3)
//                           -> Multitrack device (4) -> input stream (5)
//                           -> USB 1-2 device (6) -> output stream (7)
//                           -> USB 3-4 device (8) -> output stream (9).
// All devices are published for as long as the plug-in is loaded, with fixed UIDs, so
// apps (OBS) can always reopen their saved device. They run on the same clock, so a
// sample position means the same instant on all of them; each device has its own IO
// state. The inputs read the same capture ring; each output writes its own playback ring,
// which the USB stream reads. While the L-8 is absent the inputs deliver silence on a
// continuously running clock (outputs go nowhere); when it returns, audio resumes without
// restarting IO.
#include <CoreAudio/AudioServerPlugIn.h>
#include <mach/mach_time.h>
#include <math.h>
#include <os/log.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>

#include "l8_device.h"

#define kPlugIn_BundleID "nl.jeroenrinzema.zoom-l8.driver"
#define kDevice_ModelUID "nl.jeroenrinzema.zoom-l8.model"
#define kManufacturer "zoom-l8-macos"

enum {
	kObjectID_PlugIn = kAudioObjectPlugInObject,
	kObjectID_Master = 2,
	kObjectID_MasterStream = 3,
	kObjectID_Multitrack = 4,
	kObjectID_MultitrackStream = 5,
	kObjectID_USB12 = 6,
	kObjectID_USB12Stream = 7,
	kObjectID_USB34 = 8,
	kObjectID_USB34Stream = 9,
};

#define kSampleRate 48000.0
#define kZeroTimeStampPeriod 16384
// Measured USB completion lateness reaches 12 ms under scheduling stalls; 32 ms keeps
// Core Audio's reads behind the data with margin.
#define kSafetyOffset 1536
#define kDeviceLatency 32
// Outputs. HAL writes the output for timeline position P before the timeline reaches
// P - safety offset. The USB stream reads a transfer's frames when the timeline is at most
// L8_OUT_ACTIVE_DEPTH transfers before them (it keeps that many queued), plus the drift of
// the fill position it tolerates before re-establishing it: 1024 + 384 frames. 128 frames
// margin makes 1536 (32 ms). Total output latency: this + HAL's IO buffer (512 frames by
// default) + the device latency = 43 ms.
#define kOutputSafetyOffset (L8_OUT_ACTIVE_DEPTH * L8_OUT_XFER_FRAMES + L8_OUT_TOLERANCE + 128)
// The fill position puts a frame at the timeline time it leaves the USB queue; what remains
// is the L-8's own processing to its mixer, taken as equal to the input side's 32 frames.
#define kOutputLatency 32

// Custom properties (status, diagnostic tone, takeover setting)
#define kL8Prop_Status 'l8st'
#define kL8Prop_TestTone 'l8tn'
#define kL8Prop_Takeover 'l8tk'
#define kL8Prop_InjectFault 'l8fi' // diagnostic: set any number to abort the USB stream once
#define kL8Prop_Reenumerate 'l8re' // diagnostic: set any number to reset (re-enumerate) the L-8
#define kStorageKey_Takeover CFSTR("takeover")

static os_log_t gLog;
static void log_init(void) { gLog = os_log_create("nl.jeroenrinzema.zoom-l8", "plugin"); }
static os_log_t plog(void) {
	static pthread_once_t once = PTHREAD_ONCE_INIT;
	pthread_once(&once, log_init);
	return gLog;
}

// ---------------------------------------------------------------------------------------
// state

static AudioServerPlugInHostRef gHost;
static l8_device *gDevice;
static _Atomic uint32_t gRefCount = 1;
static pthread_mutex_t gStateMutex = PTHREAD_MUTEX_INITIALIZER;

// A published Core Audio device: identity plus its own IO state.
typedef struct {
	AudioObjectID id, stream;
	CFStringRef uid, name;
	const char *key; // status-key prefix and log name
	UInt32 channels; // stream channels: inputs read capture ring channels [0, channels)
	const CFStringRef *channel_names; // element n of the device's scope is entry n-1
	bool master;     // can be the default input; owns the custom properties
	bool output;     // an output device, writing playback ring `play`
	UInt32 play;     // output devices: the L-8 playback output (L8_PLAY_OUTPUTS)
	UInt32 io_running;         // StartIO refcount (guarded by gStateMutex)
	_Atomic int64_t anchor_tl; // timeline position of this device's HAL sample time 0
	_Atomic uint32_t clients;
	_Atomic uint64_t io_cycles;
	// last zero timestamp handed out, so repeated queries in one period agree exactly
	pthread_mutex_t zts_mutex;
	int64_t zts_index;
	uint64_t zts_host;
	// continuity of the input HAL reads (guarded by gIOTrackMutex)
	double io_max_end; // furthest sample time any client has read up to
	double io_last_t;  // host seconds of the latest read
} hal_device;

// Capture ring channels in slot order; input element n of a device is entry n-1.
static const CFStringRef kChannelNames[L8_RING_CHANNELS] = {
    CFSTR("Master L"), CFSTR("Master R"), CFSTR("Ch 1"),   CFSTR("Ch 2"),   CFSTR("Ch 3"),   CFSTR("Ch 4"),
    CFSTR("Ch 5"),     CFSTR("Ch 6"),     CFSTR("Ch 7 L"), CFSTR("Ch 7 R"), CFSTR("Ch 8 L"), CFSTR("Ch 8 R"),
};
static const CFStringRef kUSB12Names[] = {CFSTR("USB 1"), CFSTR("USB 2")};
static const CFStringRef kUSB34Names[] = {CFSTR("USB 3"), CFSTR("USB 4")};

static hal_device gDevices[] = {
    {
        .id = kObjectID_Master,
        .stream = kObjectID_MasterStream,
        .uid = CFSTR("nl.jeroenrinzema.zoom-l8.master"),
        .name = CFSTR("Zoom L-8 Master (zoom-l8-macos)"),
        .key = "master",
        .channels = 2,
        .channel_names = kChannelNames,
        .master = true,
        .zts_mutex = PTHREAD_MUTEX_INITIALIZER,
        .zts_index = -1,
    },
    {
        .id = kObjectID_Multitrack,
        .stream = kObjectID_MultitrackStream,
        .uid = CFSTR("nl.jeroenrinzema.zoom-l8.multitrack"),
        .name = CFSTR("Zoom L-8 Multitrack (zoom-l8-macos)"),
        .key = "multitrack",
        .channels = L8_RING_CHANNELS,
        .channel_names = kChannelNames,
        .master = false,
        .zts_mutex = PTHREAD_MUTEX_INITIALIZER,
        .zts_index = -1,
    },
    {
        .id = kObjectID_USB12,
        .stream = kObjectID_USB12Stream,
        .uid = CFSTR("nl.jeroenrinzema.zoom-l8.usb12"),
        .name = CFSTR("Zoom L-8 USB 1-2 (Ch 7)"),
        .key = "usb12",
        .channels = 2,
        .channel_names = kUSB12Names,
        .output = true,
        .play = 0,
        .zts_mutex = PTHREAD_MUTEX_INITIALIZER,
        .zts_index = -1,
    },
    {
        .id = kObjectID_USB34,
        .stream = kObjectID_USB34Stream,
        .uid = CFSTR("nl.jeroenrinzema.zoom-l8.usb34"),
        .name = CFSTR("Zoom L-8 USB 3-4 (Ch 8)"),
        .key = "usb34",
        .channels = 2,
        .channel_names = kUSB34Names,
        .output = true,
        .play = 1,
        .zts_mutex = PTHREAD_MUTEX_INITIALIZER,
        .zts_index = -1,
    },
};
#define kDeviceCount (sizeof gDevices / sizeof *gDevices)

// The scope a device's stream, channels and IO belong to.
static AudioObjectPropertyScope device_scope(const hal_device *dv) {
	return dv->output ? kAudioObjectPropertyScopeOutput : kAudioObjectPropertyScopeInput;
}

static hal_device *device_for(AudioObjectID id) {
	for (size_t i = 0; i < kDeviceCount; i++)
		if (gDevices[i].id == id)
			return &gDevices[i];
	return NULL;
}

static hal_device *stream_owner(AudioObjectID stream) {
	for (size_t i = 0; i < kDeviceCount; i++)
		if (gDevices[i].stream == stream)
			return &gDevices[i];
	return NULL;
}

// IO statistics of the input devices, summed over them
static _Atomic uint64_t gFramesRead, gFramesMissingFuture, gFramesMissingPast, gFramesMissingGap;
// Frames the output devices wrote, summed over them
static _Atomic uint64_t gPlaybackFramesWritten;
// Continuity of the sample times HAL asks for, per device. HAL reads a device's input as
// one contiguous sequence; with several clients it splits or repeats ranges between them
// (e.g. [S, S+344) for one client, [S+344, S+512) for the next), so continuity is a
// property of the device, not of a client. A read starting past everything read so far
// means input no client received (a HAL skip, e.g. an IO overload): an audible glitch even
// when every frame we returned was valid.
static pthread_mutex_t gIOTrackMutex = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint64_t gIOSkips, gIORepeats, gIOJumpFrames;
static _Atomic int64_t gIOLastJump;   // frames, + = skipped ahead
static _Atomic double gIOLastJumpT;   // host seconds
static _Atomic int64_t gIOMinMargin = INT64_MAX; // smallest frames of data beyond a read's end

static AudioStreamBasicDescription stream_format(UInt32 channels) {
	AudioStreamBasicDescription f = {0};
	f.mSampleRate = kSampleRate;
	f.mFormatID = kAudioFormatLinearPCM;
	f.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
	f.mBytesPerPacket = 4 * channels;
	f.mFramesPerPacket = 1;
	f.mBytesPerFrame = 4 * channels;
	f.mChannelsPerFrame = channels;
	f.mBitsPerChannel = 32;
	return f;
}

// ---------------------------------------------------------------------------------------
// COM boilerplate

static HRESULT L8_QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface);
static ULONG L8_AddRef(void *inDriver);
static ULONG L8_Release(void *inDriver);
static OSStatus L8_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost);
static OSStatus L8_CreateDevice(AudioServerPlugInDriverRef, CFDictionaryRef, const AudioServerPlugInClientInfo *,
                                AudioObjectID *);
static OSStatus L8_DestroyDevice(AudioServerPlugInDriverRef, AudioObjectID);
static OSStatus L8_AddDeviceClient(AudioServerPlugInDriverRef, AudioObjectID, const AudioServerPlugInClientInfo *);
static OSStatus L8_RemoveDeviceClient(AudioServerPlugInDriverRef, AudioObjectID, const AudioServerPlugInClientInfo *);
static OSStatus L8_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef, AudioObjectID, UInt64, void *);
static OSStatus L8_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef, AudioObjectID, UInt64, void *);
static Boolean L8_HasProperty(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *);
static OSStatus L8_IsPropertySettable(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *,
                                      Boolean *);
static OSStatus L8_GetPropertyDataSize(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *,
                                       UInt32, const void *, UInt32 *);
static OSStatus L8_GetPropertyData(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *,
                                   UInt32, const void *, UInt32, UInt32 *, void *);
static OSStatus L8_SetPropertyData(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *,
                                   UInt32, const void *, UInt32, const void *);
static OSStatus L8_StartIO(AudioServerPlugInDriverRef, AudioObjectID, UInt32);
static OSStatus L8_StopIO(AudioServerPlugInDriverRef, AudioObjectID, UInt32);
static OSStatus L8_GetZeroTimeStamp(AudioServerPlugInDriverRef, AudioObjectID, UInt32, Float64 *, UInt64 *, UInt64 *);
static OSStatus L8_WillDoIOOperation(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, Boolean *, Boolean *);
static OSStatus L8_BeginIOOperation(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, UInt32,
                                    const AudioServerPlugInIOCycleInfo *);
static OSStatus L8_DoIOOperation(AudioServerPlugInDriverRef, AudioObjectID, AudioObjectID, UInt32, UInt32, UInt32,
                                 const AudioServerPlugInIOCycleInfo *, void *, void *);
static OSStatus L8_EndIOOperation(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, UInt32,
                                  const AudioServerPlugInIOCycleInfo *);

static AudioServerPlugInDriverInterface gInterface = {
    NULL,
    L8_QueryInterface,
    L8_AddRef,
    L8_Release,
    L8_Initialize,
    L8_CreateDevice,
    L8_DestroyDevice,
    L8_AddDeviceClient,
    L8_RemoveDeviceClient,
    L8_PerformDeviceConfigurationChange,
    L8_AbortDeviceConfigurationChange,
    L8_HasProperty,
    L8_IsPropertySettable,
    L8_GetPropertyDataSize,
    L8_GetPropertyData,
    L8_SetPropertyData,
    L8_StartIO,
    L8_StopIO,
    L8_GetZeroTimeStamp,
    L8_WillDoIOOperation,
    L8_BeginIOOperation,
    L8_DoIOOperation,
    L8_EndIOOperation,
};
static AudioServerPlugInDriverInterface *gInterfacePtr = &gInterface;
static AudioServerPlugInDriverRef gDriverRef = &gInterfacePtr;

// Factory named in Info.plist (CFPlugInFactories).
void *ZoomL8_Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID);
void *ZoomL8_Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID) {
	(void)inAllocator;
	if (CFEqual(inRequestedTypeUUID, kAudioServerPlugInTypeUUID))
		return gDriverRef;
	return NULL;
}

static HRESULT L8_QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface) {
	if (inDriver != gDriverRef || !outInterface)
		return kAudioHardwareBadObjectError;
	CFUUIDRef req = CFUUIDCreateFromUUIDBytes(NULL, inUUID);
	HRESULT r = E_NOINTERFACE;
	if (CFEqual(req, IUnknownUUID) || CFEqual(req, kAudioServerPlugInDriverInterfaceUUID)) {
		atomic_fetch_add(&gRefCount, 1);
		*outInterface = gDriverRef;
		r = S_OK;
	}
	CFRelease(req);
	return r;
}

static ULONG L8_AddRef(void *inDriver) {
	if (inDriver != gDriverRef)
		return 0;
	return atomic_fetch_add(&gRefCount, 1) + 1;
}

static ULONG L8_Release(void *inDriver) {
	if (inDriver != gDriverRef)
		return 0;
	uint32_t old = atomic_load(&gRefCount);
	while (old > 0 && !atomic_compare_exchange_weak(&gRefCount, &old, old - 1)) {
	}
	return old ? old - 1 : 0; // the driver is a static object and is never deallocated
}

static bool load_takeover_setting(void) {
	bool takeover = true; // default: take the L-8 over from Zoom's driver
	CFPropertyListRef v = NULL;
	if (gHost && gHost->CopyFromStorage(gHost, kStorageKey_Takeover, &v) == 0 && v) {
		if (CFGetTypeID(v) == CFBooleanGetTypeID())
			takeover = CFBooleanGetValue((CFBooleanRef)v);
		CFRelease(v);
	}
	return takeover;
}

static OSStatus L8_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost) {
	if (inDriver != gDriverRef)
		return kAudioHardwareBadObjectError;
	gHost = inHost;
	if (!gDevice) {
		bool takeover = load_takeover_setting();
		gDevice = l8_device_create(takeover);
		os_log(plog(), "initialized (takeover %{public}s)", takeover ? "on" : "off");
	}
	return 0;
}

static OSStatus L8_CreateDevice(AudioServerPlugInDriverRef d, CFDictionaryRef desc, const AudioServerPlugInClientInfo *ci,
                                AudioObjectID *out) {
	(void)d, (void)desc, (void)ci, (void)out;
	return kAudioHardwareUnsupportedOperationError;
}
static OSStatus L8_DestroyDevice(AudioServerPlugInDriverRef d, AudioObjectID id) {
	(void)d, (void)id;
	return kAudioHardwareUnsupportedOperationError;
}
static OSStatus L8_AddDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID id, const AudioServerPlugInClientInfo *ci) {
	(void)ci;
	hal_device *dv = device_for(id);
	if (d != gDriverRef || !dv)
		return kAudioHardwareBadObjectError;
	atomic_fetch_add(&dv->clients, 1);
	return 0;
}
static OSStatus L8_RemoveDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID id, const AudioServerPlugInClientInfo *ci) {
	(void)ci;
	hal_device *dv = device_for(id);
	if (d != gDriverRef || !dv)
		return kAudioHardwareBadObjectError;
	uint32_t old = atomic_load(&dv->clients);
	while (old > 0 && !atomic_compare_exchange_weak(&dv->clients, &old, old - 1)) {
	}
	return 0;
}
static OSStatus L8_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID id, UInt64 a, void *b) {
	(void)d, (void)id, (void)a, (void)b;
	return 0;
}
static OSStatus L8_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID id, UInt64 a, void *b) {
	(void)d, (void)id, (void)a, (void)b;
	return 0;
}

// ---------------------------------------------------------------------------------------
// properties

static const AudioServerPlugInCustomPropertyInfo gCustomProps[] = {
    {kL8Prop_Status, kAudioServerPlugInCustomPropertyDataTypeCFPropertyList, kAudioServerPlugInCustomPropertyDataTypeNone},
    {kL8Prop_TestTone, kAudioServerPlugInCustomPropertyDataTypeCFPropertyList,
     kAudioServerPlugInCustomPropertyDataTypeNone},
    {kL8Prop_Takeover, kAudioServerPlugInCustomPropertyDataTypeCFPropertyList,
     kAudioServerPlugInCustomPropertyDataTypeNone},
    {kL8Prop_InjectFault, kAudioServerPlugInCustomPropertyDataTypeCFPropertyList,
     kAudioServerPlugInCustomPropertyDataTypeNone},
    {kL8Prop_Reenumerate, kAudioServerPlugInCustomPropertyDataTypeCFPropertyList,
     kAudioServerPlugInCustomPropertyDataTypeNone},
};

static bool device_has(const hal_device *dv, const AudioObjectPropertyAddress *a) {
	switch (a->mSelector) {
	case kAudioObjectPropertyBaseClass:
	case kAudioObjectPropertyClass:
	case kAudioObjectPropertyOwner:
	case kAudioObjectPropertyName:
	case kAudioObjectPropertyManufacturer:
	case kAudioObjectPropertyOwnedObjects:
	case kAudioDevicePropertyDeviceUID:
	case kAudioDevicePropertyModelUID:
	case kAudioDevicePropertyTransportType:
	case kAudioDevicePropertyRelatedDevices:
	case kAudioDevicePropertyClockDomain:
	case kAudioDevicePropertyDeviceIsAlive:
	case kAudioDevicePropertyDeviceIsRunning:
	case kAudioDevicePropertyDeviceCanBeDefaultDevice:
	case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
	case kAudioDevicePropertyLatency:
	case kAudioDevicePropertyStreams:
	case kAudioObjectPropertyControlList:
	case kAudioDevicePropertySafetyOffset:
	case kAudioDevicePropertyNominalSampleRate:
	case kAudioDevicePropertyAvailableNominalSampleRates:
	case kAudioDevicePropertyIsHidden:
	case kAudioDevicePropertyPreferredChannelsForStereo:
	case kAudioDevicePropertyZeroTimeStampPeriod:
	case kAudioDevicePropertyClockIsStable:
		return true;
	case kAudioObjectPropertyCustomPropertyInfoList:
	case kL8Prop_Status:
	case kL8Prop_TestTone:
	case kL8Prop_Takeover:
	case kL8Prop_InjectFault:
	case kL8Prop_Reenumerate:
		return dv->master;
	case kAudioObjectPropertyElementName:
		return a->mScope == device_scope(dv) && a->mElement >= 1 && a->mElement <= dv->channels;
	}
	return false;
}

static bool stream_has(const AudioObjectPropertyAddress *a) {
	switch (a->mSelector) {
	case kAudioObjectPropertyBaseClass:
	case kAudioObjectPropertyClass:
	case kAudioObjectPropertyOwner:
	case kAudioObjectPropertyOwnedObjects:
	case kAudioStreamPropertyIsActive:
	case kAudioStreamPropertyDirection:
	case kAudioStreamPropertyTerminalType:
	case kAudioStreamPropertyStartingChannel:
	case kAudioStreamPropertyLatency:
	case kAudioStreamPropertyVirtualFormat:
	case kAudioStreamPropertyPhysicalFormat:
	case kAudioStreamPropertyAvailableVirtualFormats:
	case kAudioStreamPropertyAvailablePhysicalFormats:
		return true;
	}
	return false;
}

static bool plugin_has(const AudioObjectPropertyAddress *a) {
	switch (a->mSelector) {
	case kAudioObjectPropertyBaseClass:
	case kAudioObjectPropertyClass:
	case kAudioObjectPropertyOwner:
	case kAudioObjectPropertyManufacturer:
	case kAudioObjectPropertyOwnedObjects:
	case kAudioPlugInPropertyDeviceList:
	case kAudioPlugInPropertyTranslateUIDToDevice:
	case kAudioPlugInPropertyResourceBundle:
		return true;
	}
	return false;
}

static Boolean L8_HasProperty(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid,
                              const AudioObjectPropertyAddress *a) {
	(void)pid;
	if (d != gDriverRef || !a)
		return false;
	if (obj == kObjectID_PlugIn)
		return plugin_has(a);
	const hal_device *dv = device_for(obj);
	if (dv)
		return device_has(dv, a);
	if (stream_owner(obj))
		return stream_has(a);
	return false;
}

static OSStatus L8_IsPropertySettable(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid,
                                      const AudioObjectPropertyAddress *a, Boolean *out) {
	if (!L8_HasProperty(d, obj, pid, a) || !out)
		return kAudioHardwareUnknownPropertyError;
	*out = false;
	if (device_for(obj))
		*out = a->mSelector == kAudioDevicePropertyNominalSampleRate || a->mSelector == kL8Prop_TestTone ||
		       a->mSelector == kL8Prop_Takeover || a->mSelector == kL8Prop_InjectFault ||
		       a->mSelector == kL8Prop_Reenumerate;
	else if (stream_owner(obj))
		*out = a->mSelector == kAudioStreamPropertyVirtualFormat || a->mSelector == kAudioStreamPropertyPhysicalFormat ||
		       a->mSelector == kAudioStreamPropertyIsActive;
	return 0;
}

// Number of objects `obj` owns that match the scope and the optional class-ID qualifier
// of a kAudioObjectPropertyOwnedObjects query (HAL filters e.g. for controls only).
static UInt32 owned_count(AudioObjectID obj, const AudioObjectPropertyAddress *a, UInt32 qsize, const void *qdata) {
	AudioClassID child;
	UInt32 n;
	const hal_device *dv = device_for(obj);
	if (obj == kObjectID_PlugIn)
		child = kAudioDeviceClassID, n = kDeviceCount;
	else if (dv && (a->mScope == kAudioObjectPropertyScopeGlobal || a->mScope == device_scope(dv)))
		child = kAudioStreamClassID, n = 1;
	else
		return 0;
	if (!qdata || qsize < sizeof(AudioClassID))
		return n;
	const AudioClassID *q = qdata;
	for (UInt32 i = 0; i < qsize / sizeof(AudioClassID); i++)
		if (q[i] == child || q[i] == kAudioObjectClassID)
			return n;
	return 0;
}

// Size of a property's data; 0 with an error for unknown properties.
static OSStatus property_size(AudioObjectID obj, const AudioObjectPropertyAddress *a, UInt32 qsize, const void *qdata,
                              UInt32 *out) {
	switch (a->mSelector) {
	case kAudioObjectPropertyBaseClass:
	case kAudioObjectPropertyClass:
		*out = sizeof(AudioClassID);
		return 0;
	case kAudioObjectPropertyOwner:
		*out = sizeof(AudioObjectID);
		return 0;
	case kAudioObjectPropertyName:
	case kAudioObjectPropertyManufacturer:
	case kAudioObjectPropertyElementName:
	case kAudioDevicePropertyDeviceUID:
	case kAudioDevicePropertyModelUID:
	case kAudioPlugInPropertyResourceBundle:
		*out = sizeof(CFStringRef);
		return 0;
	case kAudioObjectPropertyOwnedObjects:
		*out = owned_count(obj, a, qsize, qdata) * sizeof(AudioObjectID);
		return 0;
	case kAudioPlugInPropertyDeviceList:
		*out = kDeviceCount * sizeof(AudioObjectID);
		return 0;
	case kAudioPlugInPropertyTranslateUIDToDevice:
		*out = sizeof(AudioObjectID);
		return 0;
	case kAudioObjectPropertyCustomPropertyInfoList:
		*out = sizeof gCustomProps;
		return 0;
	case kL8Prop_Status:
	case kL8Prop_TestTone:
	case kL8Prop_Takeover:
	case kL8Prop_InjectFault:
	case kL8Prop_Reenumerate:
		*out = sizeof(CFPropertyListRef);
		return 0;
	case kAudioDevicePropertyRelatedDevices:
		*out = sizeof(AudioObjectID);
		return 0;
	case kAudioDevicePropertyStreams: {
		// the device's one stream, in its own direction's scope (and the global scope)
		const hal_device *dv = device_for(obj);
		AudioObjectPropertyScope other = dv && dv->output ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput;
		*out = (a->mScope == other) ? 0 : sizeof(AudioObjectID);
		return 0;
	}
	case kAudioObjectPropertyControlList:
		*out = 0;
		return 0;
	case kAudioDevicePropertyNominalSampleRate:
		*out = sizeof(Float64);
		return 0;
	case kAudioDevicePropertyAvailableNominalSampleRates:
		*out = sizeof(AudioValueRange);
		return 0;
	case kAudioDevicePropertyPreferredChannelsForStereo:
		*out = 2 * sizeof(UInt32);
		return 0;
	case kAudioStreamPropertyVirtualFormat:
	case kAudioStreamPropertyPhysicalFormat:
		*out = sizeof(AudioStreamBasicDescription);
		return 0;
	case kAudioStreamPropertyAvailableVirtualFormats:
	case kAudioStreamPropertyAvailablePhysicalFormats:
		*out = sizeof(AudioStreamRangedDescription);
		return 0;
	default: // all remaining properties are UInt32
		*out = sizeof(UInt32);
		return 0;
	}
}

static OSStatus L8_GetPropertyDataSize(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid,
                                       const AudioObjectPropertyAddress *a, UInt32 qsize, const void *qdata, UInt32 *out) {
	if (!L8_HasProperty(d, obj, pid, a))
		return kAudioHardwareUnknownPropertyError;
	if (!out)
		return kAudioHardwareIllegalOperationError;
	return property_size(obj, a, qsize, qdata, out);
}

// Adds "<device key>_<key>" = number to a status dictionary.
static void put_device_num(CFMutableDictionaryRef dict, const hal_device *dv, const char *key, CFNumberType type,
                           const void *value) {
	CFStringRef k = CFStringCreateWithFormat(NULL, NULL, CFSTR("%s_%s"), dv->key, key);
	CFNumberRef n = CFNumberCreate(NULL, type, value);
	CFDictionarySetValue(dict, k, n);
	CFRelease(n);
	CFRelease(k);
}

static CFDictionaryRef copy_status(void) {
	l8_device_status s;
	l8_device_get_status(gDevice, &s);
	CFMutableDictionaryRef dict =
	    CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
#define PUT_NUM(key, type, val)                                                                                        \
	do {                                                                                                               \
		__typeof__(val) _v = (val);                                                                                    \
		CFNumberRef n = CFNumberCreate(NULL, type, &_v);                                                               \
		CFDictionarySetValue(dict, CFSTR(key), n);                                                                     \
		CFRelease(n);                                                                                                  \
	} while (0)
	CFDictionarySetValue(dict, CFSTR("usb_streaming"), s.usb_streaming ? kCFBooleanTrue : kCFBooleanFalse);
	CFDictionarySetValue(dict, CFSTR("takeover"), s.takeover_enabled ? kCFBooleanTrue : kCFBooleanFalse);
	PUT_NUM("sessions", kCFNumberSInt64Type, (int64_t)s.sessions);
	PUT_NUM("losses", kCFNumberSInt64Type, (int64_t)s.losses);
	PUT_NUM("takeovers", kCFNumberSInt64Type, (int64_t)s.takeovers);
	PUT_NUM("open_failures", kCFNumberSInt64Type, (int64_t)s.open_failures);
	PUT_NUM("frames_captured", kCFNumberSInt64Type, (int64_t)s.frames_captured);
	PUT_NUM("usb_in_errors", kCFNumberSInt64Type, (int64_t)s.usb_in_errors);
	PUT_NUM("usb_out_errors", kCFNumberSInt64Type, (int64_t)s.usb_out_errors);
	PUT_NUM("usb_stalls", kCFNumberSInt64Type, (int64_t)s.usb_stalls);
	PUT_NUM("usb_last_stall_ms", kCFNumberFloat64Type, s.usb_last_stall_ms);
	PUT_NUM("usb_last_stall_age_s", kCFNumberFloat64Type,
	        s.usb_last_stall_s > 0 ? l8_host_seconds() - s.usb_last_stall_s : -1.0);
	PUT_NUM("usb_max_gap_ms", kCFNumberFloat64Type, s.usb_max_gap_ms);
	PUT_NUM("clock_windows", kCFNumberSInt64Type, (int64_t)s.clock_windows);
	PUT_NUM("clock_resyncs", kCFNumberSInt64Type, (int64_t)s.clock_resyncs);
	PUT_NUM("clock_err_ms", kCFNumberFloat64Type, s.clock_err_ms);
	PUT_NUM("clock_max_err_ms", kCFNumberFloat64Type, s.clock_max_err_ms);
	PUT_NUM("clock_lead_ms", kCFNumberFloat64Type, s.clock_lead_ms);
	CFDictionarySetValue(dict, CFSTR("device_guard"), s.device_guard ? kCFBooleanTrue : kCFBooleanFalse);
	PUT_NUM("guard_failures", kCFNumberSInt64Type, (int64_t)s.guard_failures);
	PUT_NUM("last_error", kCFNumberSInt32Type, s.last_error);
	PUT_NUM("device_rate", kCFNumberSInt32Type, (int32_t)s.device_rate);
	PUT_NUM("clock_rate", kCFNumberFloat64Type, s.clock_rate);
	PUT_NUM("tone_remaining_s", kCFNumberFloat64Type, s.tone_remaining_s);
	PUT_NUM("seconds_since_change", kCFNumberFloat64Type, s.last_change_s > 0 ? l8_host_seconds() - s.last_change_s : -1.0);
	// per device, then the input devices' totals under the original keys
	int32_t io_running = 0, clients = 0;
	int64_t io_cycles = 0;
	for (size_t i = 0; i < kDeviceCount; i++) {
		const hal_device *dv = &gDevices[i];
		pthread_mutex_lock(&gStateMutex);
		int32_t r = (int32_t)dv->io_running;
		pthread_mutex_unlock(&gStateMutex);
		int32_t c = (int32_t)atomic_load(&dv->clients);
		int64_t n = (int64_t)atomic_load(&dv->io_cycles);
		put_device_num(dict, dv, "io_running", kCFNumberSInt32Type, &r);
		put_device_num(dict, dv, "clients", kCFNumberSInt32Type, &c);
		put_device_num(dict, dv, "io_cycles", kCFNumberSInt64Type, &n);
		if (!dv->output)
			io_running += r, clients += c, io_cycles += n;
	}
	PUT_NUM("io_running", kCFNumberSInt32Type, io_running);
	PUT_NUM("clients", kCFNumberSInt32Type, clients);
	PUT_NUM("io_cycles", kCFNumberSInt64Type, io_cycles);
	PUT_NUM("frames_read", kCFNumberSInt64Type, (int64_t)atomic_load(&gFramesRead));
	PUT_NUM("frames_missing_future", kCFNumberSInt64Type, (int64_t)atomic_load(&gFramesMissingFuture));
	PUT_NUM("frames_missing_past", kCFNumberSInt64Type, (int64_t)atomic_load(&gFramesMissingPast));
	PUT_NUM("frames_missing_gap", kCFNumberSInt64Type, (int64_t)atomic_load(&gFramesMissingGap));
	PUT_NUM("io_skips", kCFNumberSInt64Type, (int64_t)atomic_load(&gIOSkips));
	PUT_NUM("io_repeats", kCFNumberSInt64Type, (int64_t)atomic_load(&gIORepeats));
	PUT_NUM("io_jump_frames", kCFNumberSInt64Type, (int64_t)atomic_load(&gIOJumpFrames));
	PUT_NUM("io_last_jump_frames", kCFNumberSInt64Type, (int64_t)atomic_load(&gIOLastJump));
	double jt = atomic_load(&gIOLastJumpT);
	PUT_NUM("io_last_jump_age_s", kCFNumberFloat64Type, jt > 0 ? l8_host_seconds() - jt : -1.0);
	int64_t mm = atomic_load(&gIOMinMargin);
	PUT_NUM("io_min_margin_frames", kCFNumberSInt64Type, mm == INT64_MAX ? (int64_t)-1 : mm);
	// playback
	PUT_NUM("out_depth", kCFNumberSInt32Type, (int32_t)s.out_depth);
	PUT_NUM("out_lead_ms", kCFNumberFloat64Type, s.out_lead_ms);
	PUT_NUM("out_underrun_frames", kCFNumberSInt64Type, (int64_t)s.out_underrun_frames);
	PUT_NUM("out_resyncs", kCFNumberSInt64Type, (int64_t)s.out_resyncs);
	PUT_NUM("playback_frames_written", kCFNumberSInt64Type, (int64_t)atomic_load(&gPlaybackFramesWritten));
#undef PUT_NUM
	return dict;
}

#define REQUIRE_SIZE(sz)                                                                                               \
	do {                                                                                                               \
		if (inDataSize < (sz))                                                                                         \
			return kAudioHardwareBadPropertySizeError;                                                                 \
		*outDataSize = (sz);                                                                                           \
	} while (0)

static OSStatus L8_GetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid,
                                   const AudioObjectPropertyAddress *a, UInt32 qsize, const void *qdata, UInt32 inDataSize,
                                   UInt32 *outDataSize, void *outData) {
	if (!L8_HasProperty(d, obj, pid, a))
		return kAudioHardwareUnknownPropertyError;
	if (!outDataSize || (!outData && inDataSize))
		return kAudioHardwareIllegalOperationError;
	UInt32 sz = 0;
	property_size(obj, a, qsize, qdata, &sz);
	if (sz == 0) {
		*outDataSize = 0;
		return 0;
	}
	if (!outData)
		return kAudioHardwareIllegalOperationError;

	const hal_device *dv = device_for(obj), *sv = stream_owner(obj);
	if (obj == kObjectID_PlugIn) {
		switch (a->mSelector) {
		case kAudioObjectPropertyBaseClass:
			REQUIRE_SIZE(sizeof(AudioClassID));
			*(AudioClassID *)outData = kAudioObjectClassID;
			return 0;
		case kAudioObjectPropertyClass:
			REQUIRE_SIZE(sizeof(AudioClassID));
			*(AudioClassID *)outData = kAudioPlugInClassID;
			return 0;
		case kAudioObjectPropertyOwner:
			REQUIRE_SIZE(sizeof(AudioObjectID));
			*(AudioObjectID *)outData = kAudioObjectUnknown;
			return 0;
		case kAudioObjectPropertyManufacturer:
			REQUIRE_SIZE(sizeof(CFStringRef));
			*(CFStringRef *)outData = CFSTR(kManufacturer);
			return 0;
		case kAudioObjectPropertyOwnedObjects:
		case kAudioPlugInPropertyDeviceList:
			// sz holds every device (the only owned objects) or, for a non-matching class
			// qualifier, none, which returned above
			REQUIRE_SIZE(sz);
			for (size_t i = 0; i < kDeviceCount; i++)
				((AudioObjectID *)outData)[i] = gDevices[i].id;
			return 0;
		case kAudioPlugInPropertyTranslateUIDToDevice: {
			REQUIRE_SIZE(sizeof(AudioObjectID));
			AudioObjectID found = kAudioObjectUnknown;
			CFStringRef uid = qsize == sizeof(CFStringRef) && qdata ? *(CFStringRef *)qdata : NULL;
			if (uid && CFGetTypeID(uid) == CFStringGetTypeID())
				for (size_t i = 0; i < kDeviceCount; i++)
					if (CFStringCompare(uid, gDevices[i].uid, 0) == kCFCompareEqualTo)
						found = gDevices[i].id;
			*(AudioObjectID *)outData = found;
			return 0;
		}
		case kAudioPlugInPropertyResourceBundle:
			REQUIRE_SIZE(sizeof(CFStringRef));
			*(CFStringRef *)outData = CFSTR("");
			return 0;
		}
	} else if (dv) {
		switch (a->mSelector) {
		case kAudioObjectPropertyBaseClass:
			REQUIRE_SIZE(sizeof(AudioClassID));
			*(AudioClassID *)outData = kAudioObjectClassID;
			return 0;
		case kAudioObjectPropertyClass:
			REQUIRE_SIZE(sizeof(AudioClassID));
			*(AudioClassID *)outData = kAudioDeviceClassID;
			return 0;
		case kAudioObjectPropertyOwner:
			REQUIRE_SIZE(sizeof(AudioObjectID));
			*(AudioObjectID *)outData = kObjectID_PlugIn;
			return 0;
		case kAudioObjectPropertyName:
			REQUIRE_SIZE(sizeof(CFStringRef));
			*(CFStringRef *)outData = dv->name;
			return 0;
		case kAudioObjectPropertyManufacturer:
			REQUIRE_SIZE(sizeof(CFStringRef));
			*(CFStringRef *)outData = CFSTR(kManufacturer);
			return 0;
		case kAudioObjectPropertyElementName:
			REQUIRE_SIZE(sizeof(CFStringRef));
			*(CFStringRef *)outData = dv->channel_names[a->mElement - 1];
			return 0;
		case kAudioObjectPropertyOwnedObjects:
		case kAudioDevicePropertyStreams:
			REQUIRE_SIZE(sizeof(AudioObjectID));
			*(AudioObjectID *)outData = dv->stream;
			return 0;
		case kAudioObjectPropertyCustomPropertyInfoList:
			REQUIRE_SIZE(sizeof gCustomProps);
			memcpy(outData, gCustomProps, sizeof gCustomProps);
			return 0;
		case kAudioDevicePropertyDeviceUID:
			REQUIRE_SIZE(sizeof(CFStringRef));
			*(CFStringRef *)outData = dv->uid;
			return 0;
		case kAudioDevicePropertyModelUID:
			REQUIRE_SIZE(sizeof(CFStringRef));
			*(CFStringRef *)outData = CFSTR(kDevice_ModelUID);
			return 0;
		case kAudioDevicePropertyTransportType:
			REQUIRE_SIZE(sizeof(UInt32));
			*(UInt32 *)outData = kAudioDeviceTransportTypeUSB;
			return 0;
		case kAudioDevicePropertyRelatedDevices:
			REQUIRE_SIZE(sizeof(AudioObjectID));
			*(AudioObjectID *)outData = dv->id;
			return 0;
		case kAudioDevicePropertyClockDomain:
			REQUIRE_SIZE(sizeof(UInt32));
			*(UInt32 *)outData = 0;
			return 0;
		case kAudioDevicePropertyDeviceIsAlive:
			REQUIRE_SIZE(sizeof(UInt32));
			*(UInt32 *)outData = 1;
			return 0;
		case kAudioDevicePropertyDeviceIsRunning:
			REQUIRE_SIZE(sizeof(UInt32));
			pthread_mutex_lock(&gStateMutex);
			*(UInt32 *)outData = dv->io_running > 0;
			pthread_mutex_unlock(&gStateMutex);
			return 0;
		case kAudioDevicePropertyDeviceCanBeDefaultDevice:
			// The outputs can be the default output; alert sounds never go to the mixer
			// (CanBeDefaultSystemDevice is 0 for every device).
			REQUIRE_SIZE(sizeof(UInt32));
			*(UInt32 *)outData = dv->output ? a->mScope == kAudioObjectPropertyScopeOutput
			                                : dv->master && a->mScope == kAudioObjectPropertyScopeInput;
			return 0;
		case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
			REQUIRE_SIZE(sizeof(UInt32));
			*(UInt32 *)outData = 0;
			return 0;
		case kAudioDevicePropertyLatency:
			REQUIRE_SIZE(sizeof(UInt32));
			*(UInt32 *)outData = a->mScope != device_scope(dv) ? 0 : dv->output ? kOutputLatency : kDeviceLatency;
			return 0;
		case kAudioDevicePropertySafetyOffset:
			REQUIRE_SIZE(sizeof(UInt32));
			*(UInt32 *)outData = a->mScope != device_scope(dv) ? 0 : dv->output ? kOutputSafetyOffset : kSafetyOffset;
			return 0;
		case kAudioDevicePropertyNominalSampleRate:
			REQUIRE_SIZE(sizeof(Float64));
			*(Float64 *)outData = kSampleRate;
			return 0;
		case kAudioDevicePropertyAvailableNominalSampleRates:
			REQUIRE_SIZE(sizeof(AudioValueRange));
			((AudioValueRange *)outData)->mMinimum = kSampleRate;
			((AudioValueRange *)outData)->mMaximum = kSampleRate;
			return 0;
		case kAudioDevicePropertyIsHidden:
			REQUIRE_SIZE(sizeof(UInt32));
			*(UInt32 *)outData = 0;
			return 0;
		case kAudioDevicePropertyPreferredChannelsForStereo:
			REQUIRE_SIZE(2 * sizeof(UInt32));
			((UInt32 *)outData)[0] = 1;
			((UInt32 *)outData)[1] = 2;
			return 0;
		case kAudioDevicePropertyZeroTimeStampPeriod:
			REQUIRE_SIZE(sizeof(UInt32));
			*(UInt32 *)outData = kZeroTimeStampPeriod;
			return 0;
		case kAudioDevicePropertyClockIsStable:
			REQUIRE_SIZE(sizeof(UInt32));
			*(UInt32 *)outData = 1;
			return 0;
		case kL8Prop_Status:
			REQUIRE_SIZE(sizeof(CFPropertyListRef));
			*(CFPropertyListRef *)outData = copy_status();
			return 0;
		case kL8Prop_TestTone: {
			REQUIRE_SIZE(sizeof(CFPropertyListRef));
			l8_device_status s;
			l8_device_get_status(gDevice, &s);
			*(CFPropertyListRef *)outData = CFNumberCreate(NULL, kCFNumberFloat64Type, &s.tone_remaining_s);
			return 0;
		}
		case kL8Prop_InjectFault:
		case kL8Prop_Reenumerate: {
			REQUIRE_SIZE(sizeof(CFPropertyListRef));
			int32_t zero = 0;
			*(CFPropertyListRef *)outData = CFNumberCreate(NULL, kCFNumberSInt32Type, &zero);
			return 0;
		}
		case kL8Prop_Takeover: {
			REQUIRE_SIZE(sizeof(CFPropertyListRef));
			l8_device_status s;
			l8_device_get_status(gDevice, &s);
			*(CFPropertyListRef *)outData = CFRetain(s.takeover_enabled ? kCFBooleanTrue : kCFBooleanFalse);
			return 0;
		}
		}
	} else if (sv) {
		switch (a->mSelector) {
		case kAudioObjectPropertyBaseClass:
			REQUIRE_SIZE(sizeof(AudioClassID));
			*(AudioClassID *)outData = kAudioObjectClassID;
			return 0;
		case kAudioObjectPropertyClass:
			REQUIRE_SIZE(sizeof(AudioClassID));
			*(AudioClassID *)outData = kAudioStreamClassID;
			return 0;
		case kAudioObjectPropertyOwner:
			REQUIRE_SIZE(sizeof(AudioObjectID));
			*(AudioObjectID *)outData = sv->id;
			return 0;
		case kAudioStreamPropertyIsActive:
			REQUIRE_SIZE(sizeof(UInt32));
			*(UInt32 *)outData = 1;
			return 0;
		case kAudioStreamPropertyDirection:
			REQUIRE_SIZE(sizeof(UInt32));
			*(UInt32 *)outData = sv->output ? 0 : 1; // 0 output, 1 input
			return 0;
		case kAudioStreamPropertyTerminalType:
			REQUIRE_SIZE(sizeof(UInt32));
			*(UInt32 *)outData = kAudioStreamTerminalTypeLine;
			return 0;
		case kAudioStreamPropertyStartingChannel:
			REQUIRE_SIZE(sizeof(UInt32));
			*(UInt32 *)outData = 1;
			return 0;
		case kAudioStreamPropertyLatency:
			REQUIRE_SIZE(sizeof(UInt32));
			*(UInt32 *)outData = 0;
			return 0;
		case kAudioStreamPropertyVirtualFormat:
		case kAudioStreamPropertyPhysicalFormat:
			REQUIRE_SIZE(sizeof(AudioStreamBasicDescription));
			*(AudioStreamBasicDescription *)outData = stream_format(sv->channels);
			return 0;
		case kAudioStreamPropertyAvailableVirtualFormats:
		case kAudioStreamPropertyAvailablePhysicalFormats: {
			REQUIRE_SIZE(sizeof(AudioStreamRangedDescription));
			AudioStreamRangedDescription *r = outData;
			r->mFormat = stream_format(sv->channels);
			r->mSampleRateRange.mMinimum = r->mSampleRateRange.mMaximum = kSampleRate;
			return 0;
		}
		}
	}
	return kAudioHardwareUnknownPropertyError;
}

static bool format_is_ours(const AudioStreamBasicDescription *f, UInt32 channels) {
	AudioStreamBasicDescription o = stream_format(channels);
	return f->mSampleRate == o.mSampleRate && f->mFormatID == o.mFormatID && f->mChannelsPerFrame == o.mChannelsPerFrame &&
	       f->mBitsPerChannel == o.mBitsPerChannel && (f->mFormatFlags & kAudioFormatFlagIsFloat);
}

static OSStatus L8_SetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid,
                                   const AudioObjectPropertyAddress *a, UInt32 qsize, const void *qdata, UInt32 inDataSize,
                                   const void *inData) {
	(void)qsize, (void)qdata;
	Boolean settable = false;
	OSStatus err = L8_IsPropertySettable(d, obj, pid, a, &settable);
	if (err)
		return err;
	if (!settable)
		return kAudioHardwareUnsupportedOperationError;
	if (!inData)
		return kAudioHardwareIllegalOperationError;
	switch (a->mSelector) {
	case kAudioDevicePropertyNominalSampleRate:
		if (inDataSize != sizeof(Float64))
			return kAudioHardwareBadPropertySizeError;
		return *(const Float64 *)inData == kSampleRate ? 0 : kAudioDeviceUnsupportedFormatError;
	case kAudioStreamPropertyVirtualFormat:
	case kAudioStreamPropertyPhysicalFormat:
		if (inDataSize != sizeof(AudioStreamBasicDescription))
			return kAudioHardwareBadPropertySizeError;
		return format_is_ours(inData, stream_owner(obj)->channels) ? 0 : kAudioDeviceUnsupportedFormatError;
	case kAudioStreamPropertyIsActive:
		return inDataSize == sizeof(UInt32) ? 0 : kAudioHardwareBadPropertySizeError;
	case kL8Prop_TestTone: {
		if (inDataSize != sizeof(CFPropertyListRef))
			return kAudioHardwareBadPropertySizeError;
		CFPropertyListRef v = *(const CFPropertyListRef *)inData;
		double seconds = 0;
		if (!v || CFGetTypeID(v) != CFNumberGetTypeID() || !CFNumberGetValue(v, kCFNumberFloat64Type, &seconds))
			return kAudioHardwareIllegalOperationError;
		l8_device_set_test_tone(gDevice, seconds);
		AudioObjectPropertyAddress changed = {kL8Prop_TestTone, kAudioObjectPropertyScopeGlobal,
		                                      kAudioObjectPropertyElementMain};
		gHost->PropertiesChanged(gHost, kObjectID_Master, 1, &changed);
		return 0;
	}
	case kL8Prop_InjectFault:
		if (inDataSize != sizeof(CFPropertyListRef))
			return kAudioHardwareBadPropertySizeError;
		l8_device_inject_fault(gDevice);
		return 0;
	case kL8Prop_Reenumerate:
		if (inDataSize != sizeof(CFPropertyListRef))
			return kAudioHardwareBadPropertySizeError;
		l8_device_force_reenumerate(gDevice);
		return 0;
	case kL8Prop_Takeover: {
		if (inDataSize != sizeof(CFPropertyListRef))
			return kAudioHardwareBadPropertySizeError;
		CFPropertyListRef v = *(const CFPropertyListRef *)inData;
		if (!v || CFGetTypeID(v) != CFBooleanGetTypeID())
			return kAudioHardwareIllegalOperationError;
		l8_device_set_takeover(gDevice, CFBooleanGetValue(v));
		gHost->WriteToStorage(gHost, kStorageKey_Takeover, v);
		AudioObjectPropertyAddress changed = {kL8Prop_Takeover, kAudioObjectPropertyScopeGlobal,
		                                      kAudioObjectPropertyElementMain};
		gHost->PropertiesChanged(gHost, kObjectID_Master, 1, &changed);
		return 0;
	}
	}
	return kAudioHardwareUnknownPropertyError;
}

// ---------------------------------------------------------------------------------------
// IO

static OSStatus L8_StartIO(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client) {
	(void)client;
	hal_device *dv = device_for(dev);
	if (d != gDriverRef || !dv)
		return kAudioHardwareBadObjectError;
	pthread_mutex_lock(&gStateMutex);
	if (dv->io_running++ == 0) {
		// HAL sample time 0 = the current timeline position. The timeline keeps running
		// whether or not USB is connected, so this is always valid.
		int64_t anchor = (int64_t)floor(l8_clock_tl_at(l8_device_clock(gDevice), l8_host_seconds()));
		atomic_store(&dv->anchor_tl, anchor);
		pthread_mutex_lock(&dv->zts_mutex);
		dv->zts_index = -1;
		pthread_mutex_unlock(&dv->zts_mutex);
		// HAL's sample times restart with the new anchor: continuity starts fresh
		pthread_mutex_lock(&gIOTrackMutex);
		dv->io_last_t = 0;
		pthread_mutex_unlock(&gIOTrackMutex);
		if (dv->output)
			l8_device_set_playing(gDevice, dv->play, true);
		os_log(plog(), "%{public}s: IO started", dv->key);
	}
	pthread_mutex_unlock(&gStateMutex);
	return 0;
}

static OSStatus L8_StopIO(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client) {
	(void)client;
	hal_device *dv = device_for(dev);
	if (d != gDriverRef || !dv)
		return kAudioHardwareBadObjectError;
	pthread_mutex_lock(&gStateMutex);
	if (dv->io_running > 0 && --dv->io_running == 0) {
		if (dv->output)
			l8_device_set_playing(gDevice, dv->play, false); // silent at once
		os_log(plog(), "%{public}s: IO stopped", dv->key);
	}
	pthread_mutex_unlock(&gStateMutex);
	return 0;
}

static OSStatus L8_GetZeroTimeStamp(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client, Float64 *outSampleTime,
                                    UInt64 *outHostTime, UInt64 *outSeed) {
	(void)client;
	hal_device *dv = device_for(dev);
	if (d != gDriverRef || !dv)
		return kAudioHardwareBadObjectError;
	const l8_clock *clk = l8_device_clock(gDevice);
	int64_t anchor = atomic_load(&dv->anchor_tl);
	double now_tl = l8_clock_tl_at(clk, l8_host_seconds()) - (double)anchor;
	int64_t k = now_tl > 0 ? (int64_t)floor(now_tl / kZeroTimeStampPeriod) : 0;
	pthread_mutex_lock(&dv->zts_mutex);
	if (k > dv->zts_index) {
		// Only ever move forward: a clock correction that nudges "now" back across a period
		// boundary must not hand out the previous period again (HAL would see time reverse).
		// Each period boundary's host time is computed once and then reused, so repeated
		// queries within a period return identical values.
		uint64_t h = l8_host_seconds_to_ticks(l8_clock_t_at(clk, (double)anchor + (double)k * kZeroTimeStampPeriod));
		if (dv->zts_index >= 0 && k > dv->zts_index && h <= dv->zts_host)
			h = dv->zts_host + 1; // never go backwards
		dv->zts_index = k;
		dv->zts_host = h;
	}
	*outSampleTime = (Float64)(dv->zts_index * kZeroTimeStampPeriod);
	*outHostTime = dv->zts_host;
	pthread_mutex_unlock(&dv->zts_mutex);
	*outSeed = 1; // the timeline never jumps
	return 0;
}

static OSStatus L8_WillDoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client, UInt32 op,
                                     Boolean *outWillDo, Boolean *outInPlace) {
	(void)client;
	const hal_device *dv = device_for(dev);
	if (d != gDriverRef || !dv)
		return kAudioHardwareBadObjectError;
	// in place: inputs fill HAL's buffer, outputs take HAL's mix as it is
	bool will = op == (dv->output ? kAudioServerPlugInIOOperationWriteMix : kAudioServerPlugInIOOperationReadInput);
	if (outWillDo)
		*outWillDo = will;
	if (outInPlace)
		*outInPlace = true;
	return 0;
}

static OSStatus L8_BeginIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 c, UInt32 op, UInt32 n,
                                    const AudioServerPlugInIOCycleInfo *ci) {
	(void)c, (void)op, (void)n, (void)ci;
	return (d == gDriverRef && device_for(dev)) ? 0 : kAudioHardwareBadObjectError;
}

// Track the continuity of one device's input reads (see gIOTrackMutex). StartIO resets it
// (sample times restart); a device nobody has read for 0.5 s also starts fresh.
static void track_io_continuity(hal_device *dv, double sample, UInt32 frames) {
	double now = l8_host_seconds();
	double end = sample + frames;
	pthread_mutex_lock(&gIOTrackMutex);
	if (now - dv->io_last_t < 0.5) {
		double jump = 0;
		if (sample > dv->io_max_end + 0.5)
			jump = sample - dv->io_max_end; // input nobody read: skipped
		else if (sample < dv->io_max_end - kSampleRate)
			jump = sample - dv->io_max_end; // more than a second back: the timeline went backwards
		if (jump != 0) {
			atomic_fetch_add_explicit(jump > 0 ? &gIOSkips : &gIORepeats, 1, memory_order_relaxed);
			atomic_fetch_add_explicit(&gIOJumpFrames, (uint64_t)llround(fabs(jump)), memory_order_relaxed);
			atomic_store_explicit(&gIOLastJump, (int64_t)llround(jump), memory_order_relaxed);
			atomic_store_explicit(&gIOLastJumpT, now, memory_order_relaxed);
			os_log(plog(), "%{public}s: HAL input time jumped %+.0f frames", dv->key, jump);
			dv->io_max_end = end; // measure later reads against the new position
		}
		if (end > dv->io_max_end)
			dv->io_max_end = end;
	} else {
		dv->io_max_end = end;
	}
	dv->io_last_t = now;
	pthread_mutex_unlock(&gIOTrackMutex);
}

static OSStatus L8_DoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, AudioObjectID stream, UInt32 client,
                                 UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *ci, void *main, void *secondary) {
	(void)client, (void)secondary;
	hal_device *dv = device_for(dev);
	if (d != gDriverRef || !dv || stream != dv->stream)
		return kAudioHardwareBadObjectError;
	if (dv->output) {
		// HAL's mix for output sample time T goes to timeline position anchor + T.
		if (op != kAudioServerPlugInIOOperationWriteMix || !main || !ci)
			return 0;
		int64_t tl = atomic_load(&dv->anchor_tl) + (int64_t)llround(ci->mOutputTime.mSampleTime);
		l8_play_ring_write(l8_device_play_ring(gDevice, dv->play), tl, main, frames);
		atomic_fetch_add_explicit(&dv->io_cycles, 1, memory_order_relaxed);
		atomic_fetch_add_explicit(&gPlaybackFramesWritten, frames, memory_order_relaxed);
		return 0;
	}
	if (op != kAudioServerPlugInIOOperationReadInput || !main || !ci)
		return 0;
	double sample = ci->mInputTime.mSampleTime;
	int64_t tl = atomic_load(&dv->anchor_tl) + (int64_t)llround(sample);
	l8_ring_read_stats st = {0};
	const l8_ring *ring = l8_device_ring(gDevice);
	l8_ring_read(ring, tl, frames, 0, dv->channels, main, &st);
	atomic_fetch_add_explicit(&dv->io_cycles, 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&gFramesRead, st.frames_read, memory_order_relaxed);
	if (st.frames_missing_future)
		atomic_fetch_add_explicit(&gFramesMissingFuture, st.frames_missing_future, memory_order_relaxed);
	if (st.frames_missing_past)
		atomic_fetch_add_explicit(&gFramesMissingPast, st.frames_missing_past, memory_order_relaxed);
	if (st.frames_missing_gap)
		atomic_fetch_add_explicit(&gFramesMissingGap, st.frames_missing_gap, memory_order_relaxed);
	int64_t margin = l8_ring_write_end(ring) - (tl + (int64_t)frames);
	int64_t mm = atomic_load_explicit(&gIOMinMargin, memory_order_relaxed);
	if (margin < mm)
		atomic_store_explicit(&gIOMinMargin, margin, memory_order_relaxed);
	track_io_continuity(dv, sample, frames);
	return 0;
}

static OSStatus L8_EndIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 c, UInt32 op, UInt32 n,
                                  const AudioServerPlugInIOCycleInfo *ci) {
	(void)c, (void)op, (void)n, (void)ci;
	return (d == gDriverRef && device_for(dev)) ? 0 : kAudioHardwareBadObjectError;
}
