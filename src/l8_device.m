#import "l8_device.h"
#import "l8_engine.h"

#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOUSBHost/IOUSBHost.h>
#include <mach/mach_time.h>
#include <math.h>
#include <os/lock.h>
#include <os/log.h>
#include <stdatomic.h>

#define TAKEOVER_MIN_INTERVAL_S 10.0 // never re-enumerate more often than this
#define RECLAIM_WINDOW_S 3.0         // after a loss, poll this long for the device to return
#define RECLAIM_POLL_US 2000
#define SAME_DEVICE_RETRY_S 0.02  // a terminating device object is gone within a few ms
#define TONE_MAX_S (6 * 3600.0)
#define L8_STALL_S 0.050 // a gap between USB completions longer than this is logged as a stall

static os_log_t dlog(void) {
	static os_log_t log;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
	  log = os_log_create("nl.jeroenrinzema.zoom-l8", "device");
	});
	return log;
}

static mach_timebase_info_data_t timebase(void) {
	static mach_timebase_info_data_t tb;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
	  mach_timebase_info(&tb);
	});
	return tb;
}

double l8_host_ticks_to_seconds(uint64_t ticks) {
	mach_timebase_info_data_t tb = timebase();
	return (double)ticks * tb.numer / tb.denom / 1e9;
}
uint64_t l8_host_seconds_to_ticks(double s) {
	mach_timebase_info_data_t tb = timebase();
	return (uint64_t)llround(s * 1e9 * tb.denom / tb.numer);
}
double l8_host_seconds(void) { return l8_host_ticks_to_seconds(mach_absolute_time()); }

// Callback context of one USB session. Never freed before the device: engine interest
// handlers may still be running while a session is torn down.
typedef struct l8_session {
	struct l8_device *d;
	uint64_t gen;
	struct l8_session *next;
} l8_session;

struct l8_device {
	dispatch_queue_t ctl; // serialises connection management
	dispatch_source_t timer;
	IONotificationPortRef notify_port;
	// The L-8 device itself, held open while we stream so no other client can reset it.
	IOUSBHostDevice *guard;
	uint64_t guard_id;
	io_iterator_t arrival_iter;
	l8_engine *engine; // owned by ctl
	uint64_t gen;      // session generation; stale loss events are ignored
	uint64_t session_device_id; // registry ID of the IOUSBHostDevice of the current/last session
	l8_session *sessions;
	_Atomic bool takeover;
	double last_takeover_s;
	bool destroying;

	// capture state: written on the engine queue only
	bool first_chunk;
	double last_capture_t; // engine queue only: host seconds of the previous IN completion
	double max_capture_gap; // engine queue only
	l8_clock clock;
	l8_ring ring;

	// playback: rings written by the Core Audio output devices, read on the engine queue
	l8_play_ring play[L8_PLAY_OUTPUTS];
	_Atomic uint32_t play_running; // bit per output whose IO runs
	bool out_first;                // engine queue: the next OUT fill begins a new stream
	l8_out_pos out_pos;            // engine queue
	_Atomic int64_t out_fill_tl;   // out_pos.fill_tl, for status
	_Atomic uint64_t out_underrun_frames, out_resyncs;

	// playback tone: engine queue
	_Atomic int64_t tone_frames_left;
	uint64_t tone_pos;

	// status (ctl queue writes; readers copy under lock)
	os_unfair_lock status_lock;
	l8_device_status st;
};

const l8_clock *l8_device_clock(l8_device *d) { return &d->clock; }
const l8_ring *l8_device_ring(l8_device *d) { return &d->ring; }
l8_play_ring *l8_device_play_ring(l8_device *d, uint32_t output) {
	return output < L8_PLAY_OUTPUTS ? &d->play[output] : NULL;
}
_Static_assert(L8_SLOTS >= L8_RING_CHANNELS, "the ring stores capture slots 0..L8_RING_CHANNELS-1");
_Static_assert(L8_PLAY_OUTPUTS * L8_PLAY_CHANNELS == L8_PLAYBACK_CHANNELS, "outputs cover playback slots 0..3");

static void set_status(l8_device *d, void (^fn)(l8_device_status *));

static void on_capture(void *ctx, const int32_t *slots, uint32_t frames, uint64_t host_time) {
	l8_device *d = ((l8_session *)ctx)->d;
	double t = l8_host_ticks_to_seconds(host_time);
	if (!d->first_chunk) {
		// Completions arrive every ~1.3 ms; a long gap means this process was not scheduled
		// (the transfers queued at the controller kept recording meanwhile).
		double gap = t - d->last_capture_t;
		if (gap > d->max_capture_gap) {
			d->max_capture_gap = gap;
			set_status(d, ^(l8_device_status *s) {
			  s->usb_max_gap_ms = gap * 1000;
			});
		}
		if (gap > L8_STALL_S) {
			os_log(dlog(), "USB completions stalled for %.0f ms", gap * 1000);
			set_status(d, ^(l8_device_status *s) {
			  s->usb_stalls++;
			  s->usb_last_stall_ms = gap * 1000;
			  s->usb_last_stall_s = t;
			});
		}
	}
	d->last_capture_t = t;
	if (d->first_chunk) {
		d->first_chunk = false;
		int64_t start = l8_clock_begin_stream(&d->clock, t, frames, l8_ring_write_end(&d->ring));
		l8_ring_begin_run(&d->ring, start);
		l8_ring_write_slots(&d->ring, slots, L8_SLOTS, frames);
		return;
	}
	l8_ring_write_slots(&d->ring, slots, L8_SLOTS, frames);
	l8_clock_update(&d->clock, l8_ring_write_end(&d->ring), t);
}

// Fills one OUT transfer: each output's frames at the transfer's timeline position, then the
// diagnostic tone over USB 1/2.
static void on_playback(void *ctx, int32_t *slots, uint32_t frames, uint32_t queued) {
	l8_device *d = ((l8_session *)ctx)->d;
	if (d->out_first) {
		d->out_first = false;
		l8_out_pos_reset(&d->out_pos);
	}
	double now = l8_host_seconds();
	uint64_t resyncs = d->out_pos.resyncs;
	uint32_t silent = 0;
	int64_t tl = l8_out_pos_next(&d->out_pos, l8_clock_tl_at(&d->clock, now), now, queued, frames, &silent);
	atomic_store_explicit(&d->out_fill_tl, d->out_pos.fill_tl, memory_order_relaxed);
	if (d->out_pos.resyncs != resyncs) {
		atomic_fetch_add_explicit(&d->out_resyncs, 1, memory_order_relaxed);
		os_log(dlog(), "OUT fill position re-established (%+.0f frames off the queue)", d->out_pos.last_offset);
	}
	if (silent < frames) {
		uint32_t running = atomic_load_explicit(&d->play_running, memory_order_relaxed);
		for (uint32_t o = 0; o < L8_PLAY_OUTPUTS; o++) {
			l8_play_read_stats st = {0};
			l8_play_ring_read_slots(&d->play[o], tl + silent, frames - silent,
			                        slots + (size_t)silent * L8_SLOTS + o * L8_PLAY_CHANNELS, L8_SLOTS, &st);
			if (st.frames_underrun && (running & (1u << o)))
				atomic_fetch_add_explicit(&d->out_underrun_frames, st.frames_underrun, memory_order_relaxed);
		}
	}
	int64_t left = atomic_load_explicit(&d->tone_frames_left, memory_order_relaxed);
	if (left <= 0)
		return;
	uint32_t n = left < frames ? (uint32_t)left : frames;
	for (uint32_t f = 0; f < n; f++, d->tone_pos++) {
		double ph = (double)d->tone_pos / L8_SAMPLE_RATE;
		slots[(size_t)f * L8_SLOTS] = (int32_t)(0.1 * 2147483647.0 * sin(2 * M_PI * 997.0 * ph));
		slots[(size_t)f * L8_SLOTS + 1] = (int32_t)(0.1 * 2147483647.0 * sin(2 * M_PI * 1499.0 * ph));
	}
	atomic_fetch_sub_explicit(&d->tone_frames_left, n, memory_order_relaxed);
}

static uint32_t on_out_depth(void *ctx) {
	l8_device *d = ((l8_session *)ctx)->d;
	return l8_out_depth(atomic_load_explicit(&d->play_running, memory_order_relaxed) != 0);
}

static void handle_loss(l8_device *d, uint64_t gen, int32_t why);

static void on_event(void *ctx, l8_event ev, int32_t detail) {
	l8_session *sess = ctx;
	l8_device *d = sess->d;
	uint64_t gen = sess->gen;
	if (ev != L8_EVENT_STOPPED_ERROR && ev != L8_EVENT_TERMINATED) {
		if (ev == L8_EVENT_CLOSE_REQUESTED)
			os_log(dlog(), "another client tried to seize interface %d; keeping it", detail);
		return;
	}
	dispatch_async(d->ctl, ^{
	  handle_loss(d, gen, ev == L8_EVENT_TERMINATED ? (int32_t)kIOReturnNoDevice : detail);
	});
}

static void set_status(l8_device *d, void (^fn)(l8_device_status *)) {
	os_unfair_lock_lock(&d->status_lock);
	fn(&d->st);
	os_unfair_lock_unlock(&d->status_lock);
}

static io_service_t find_device_service(void) {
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

static uint64_t current_device_id(void) {
	io_service_t svc = find_device_service();
	uint64_t id = 0;
	if (svc) {
		IORegistryEntryGetRegistryEntryID(svc, &id);
		IOObjectRelease(svc);
	}
	return id;
}

static void release_guard(l8_device *d) {
	if (!d->guard)
		return;
	[d->guard destroy];
	d->guard = nil;
	d->guard_id = 0;
	set_status(d, ^(l8_device_status *s) {
	  s->device_guard = false;
	});
}

// Hold the IOUSBHostDevice open while streaming. A device re-enumeration needs the device
// to be open, so this stops other clients from resetting the L-8 under us: Zoom's driver
// 1.1.2 re-enumerates it whenever OBS starts or quits (its ReEnumerate() does a non-seizing
// USBDeviceOpen and gives up when that fails). Chromium's libusb, which opens the device to
// read descriptors, is refused as well and copes with that.
static void acquire_guard(l8_device *d) {
	if (d->destroying)
		return;
	uint64_t id = current_device_id();
	if (d->guard && d->guard_id == id)
		return;
	release_guard(d); // held a device object that no longer exists
	if (!id)
		return;
	io_service_t svc = find_device_service();
	if (!svc)
		return;
	NSError *error = nil;
	uint64_t gid = id;
	IOUSBHostDevice *g = [[IOUSBHostDevice alloc]
	    initWithIOService:svc
	              options:IOUSBHostObjectInitOptionsNone
	                queue:d->ctl
	                error:&error
	      interestHandler:^(IOUSBHostObject *obj, uint32_t type, void *arg) {
		    (void)obj, (void)arg;
		    if (type == kIOMessageServiceIsTerminated)
			    dispatch_async(d->ctl, ^{
			      if (d->guard_id == gid)
				      release_guard(d);
			    });
		    else if (type == kIOMessageServiceIsRequestingClose || type == kUSBHostMessageDeviceIsRequestingClose)
			    os_log(dlog(), "another client tried to seize the L-8 device; keeping it");
	      }];
	IOObjectRelease(svc);
	if (!g) {
		set_status(d, ^(l8_device_status *s) {
		  s->guard_failures++;
		});
		return; // e.g. a Chromium process is reading descriptors; the timer retries
	}
	d->guard = g;
	d->guard_id = id;
	set_status(d, ^(l8_device_status *s) {
	  s->device_guard = true;
	});
}

// Re-enumerate the L-8 so its interfaces are re-created; whoever opens them first owns them.
static bool reenumerate_device(l8_device *d) {
	if (d->guard) {
		NSError *error = nil;
		BOOL ok = [d->guard resetWithError:&error];
		if (!ok)
			os_log_error(dlog(), "reset via held device failed: %{public}@", error);
		release_guard(d);
		return ok;
	}
	io_service_t svc = find_device_service();
	if (!svc)
		return false;
	NSError *error = nil;
	IOUSBHostDevice *dev = nil;
	// Chromium/CEF processes briefly open the device on every arrival; retry for ~1 s.
	for (int i = 0; i < 50 && !dev; i++) {
		dev = [[IOUSBHostDevice alloc] initWithIOService:svc
		                                         options:IOUSBHostObjectInitOptionsNone
		                                           queue:nil
		                                           error:&error
		                                 interestHandler:nil];
		if (!dev)
			usleep(20000);
	}
	IOObjectRelease(svc);
	if (!dev) {
		os_log_error(dlog(), "takeover: cannot open device: %{public}@", error);
		return false;
	}
	BOOL ok = [dev resetWithError:&error];
	[dev destroy];
	if (!ok)
		os_log_error(dlog(), "takeover: reset failed: %{public}@", error);
	return ok;
}

static bool is_exclusive_error(int32_t err) {
	// IOUSBHost.framework reports "exclusive open failed" as kIOReturnInternalError.
	return err == (int32_t)kIOReturnExclusiveAccess || err == (int32_t)kIOReturnInternalError;
}

// Try to claim and start streaming. Runs on ctl. Returns true when streaming.
static bool try_start(l8_device *d, int32_t *err_out) {
	if (d->engine)
		return true;
	// 512 x 64 frames = 683 ms queued per direction. The host controller keeps filling (and
	// draining) queued transfers by DMA even while this process is not scheduled, so a
	// stall of the Core Audio driver helper shorter than that loses no L-8 audio. While an
	// output device runs, the OUT queue is kept at L8_OUT_ACTIVE_DEPTH (see on_out_depth).
	l8_options opt = {.frames_per_xfer = 64, .in_flight = 512};
	_Static_assert(L8_OUT_XFER_FRAMES == 64 && L8_OUT_IDLE_DEPTH <= 512, "OUT depths fit the engine's buffers");
	l8_session *sess = calloc(1, sizeof *sess);
	sess->d = d;
	sess->gen = d->gen + 1;
	sess->next = d->sessions;
	d->sessions = sess;
	l8_callbacks cb = {.capture = on_capture,
	                   .playback = on_playback,
	                   .out_depth = on_out_depth,
	                   .event = on_event,
	                   .ctx = sess};
	int32_t err = 0;
	uint64_t dev_id = current_device_id();
	l8_engine *e = l8_engine_open(&opt, &cb, &err);
	if (!e) {
		*err_out = err;
		return false;
	}
	uint32_t rate = l8_engine_sample_rate(e);
	if (rate != L8_SAMPLE_RATE) {
		// The mixer is set to another rate; streaming would deliver wrong-speed audio.
		os_log_error(dlog(), "L-8 reports %u Hz; only %u Hz is supported. Not streaming.", rate, L8_SAMPLE_RATE);
		l8_engine_close(e);
		set_status(d, ^(l8_device_status *s) {
		  s->device_rate = rate;
		});
		*err_out = kIOReturnUnsupportedMode;
		return false;
	}
	d->first_chunk = true; // published to the engine queue by dispatch_sync in start
	d->out_first = true;
	err = l8_engine_start(e);
	if (err) {
		l8_engine_close(e);
		*err_out = err;
		return false;
	}
	d->engine = e;
	d->gen = sess->gen;
	d->session_device_id = dev_id;
	acquire_guard(d);
	double now = l8_host_seconds();
	set_status(d, ^(l8_device_status *s) {
	  s->usb_streaming = true;
	  s->sessions++;
	  s->device_rate = rate;
	  s->last_change_s = now;
	});
	os_log(dlog(), "streaming (session %llu)", d->st.sessions);
	return true;
}

// Poll for the device for up to `window` seconds and claim it as soon as it is back.
// While the device that just went away (avoid_id) is still visible, its interfaces are
// terminating and are not tried. Gives up early if a new device's interfaces are already
// held by someone else (the takeover path decides what to do then).
static bool reclaim(l8_device *d, double window, uint64_t avoid_id, int32_t *err) {
	double begin = l8_host_seconds(), until = begin + window;
	do {
		uint64_t id = current_device_id();
		// The same device object is retried after a short delay: a stream can fail
		// (transfer error) while the device itself stays present.
		if (id && (id != avoid_id || l8_host_seconds() - begin > SAME_DEVICE_RETRY_S)) {
			if (try_start(d, err))
				return true;
			if (is_exclusive_error(*err))
				return false;
		}
		usleep(RECLAIM_POLL_US);
	} while (l8_host_seconds() < until && !d->destroying);
	return false;
}

static void connect_attempt(l8_device *d) {
	if (d->engine || d->destroying)
		return;
	int32_t err = 0;
	if (try_start(d, &err))
		return;
	set_status(d, ^(l8_device_status *s) {
	  s->open_failures++;
	  s->last_error = err;
	});
	if (err == (int32_t)kIOReturnNotFound || !is_exclusive_error(err))
		return; // not present, or a failure takeover cannot fix
	double now = l8_host_seconds();
	if (!atomic_load(&d->takeover) || now - d->last_takeover_s < TAKEOVER_MIN_INTERVAL_S)
		return;
	d->last_takeover_s = now;
	os_log(dlog(), "interfaces held by another driver; taking over via re-enumeration");
	set_status(d, ^(l8_device_status *s) {
	  s->takeovers++;
	});
	uint64_t old_id = current_device_id();
	if (reenumerate_device(d) && !reclaim(d, RECLAIM_WINDOW_S, old_id, &err))
		os_log_error(dlog(), "takeover: could not claim the interfaces after re-enumeration (0x%x)", err);
}

static void handle_loss(l8_device *d, uint64_t gen, int32_t why) {
	if (!d->engine || gen != d->gen)
		return; // stale event from an earlier session
	os_log(dlog(), "USB stream lost (0x%x); reclaiming", why);
	l8_engine *e = d->engine;
	d->engine = NULL;
	l8_stats es;
	l8_engine_get_stats(e, &es);
	l8_engine_stop(e);
	l8_engine_close(e);
	// No capture callbacks can run any more: the clock and ring writer is idle.
	l8_clock_end_stream(&d->clock);
	double now = l8_host_seconds();
	set_status(d, ^(l8_device_status *s) {
	  s->usb_streaming = false;
	  s->losses++;
	  s->last_error = why;
	  s->last_change_s = now;
	  s->usb_in_errors += es.in_errors;
	  s->usb_out_errors += es.out_errors;
	});
	int32_t err = 0;
	// After a re-enumeration the device returns within ~10 ms and other drivers react
	// only after ~0.5 s; reclaiming immediately keeps the gap short and the device ours.
	if (!reclaim(d, RECLAIM_WINDOW_S, d->session_device_id, &err))
		connect_attempt(d); // gone for longer, or someone else claimed it: normal/takeover path
}

static void arrival_callback(void *refcon, io_iterator_t it) {
	l8_device *d = refcon;
	io_object_t o;
	while ((o = IOIteratorNext(it)))
		IOObjectRelease(o);
	connect_attempt(d);
}

l8_device *l8_device_create(bool takeover_enabled) {
	l8_device *d = calloc(1, sizeof *d);
	d->status_lock = OS_UNFAIR_LOCK_INIT;
	atomic_store(&d->takeover, takeover_enabled);
	d->st.takeover_enabled = takeover_enabled;
	d->last_takeover_s = -1e9;
	l8_clock_init(&d->clock, L8_SAMPLE_RATE, l8_host_seconds());
	l8_ring_init(&d->ring);
	for (uint32_t o = 0; o < L8_PLAY_OUTPUTS; o++)
		l8_play_ring_init(&d->play[o]);
	dispatch_queue_attr_t attr =
	    dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0);
	d->ctl = dispatch_queue_create("nl.jeroenrinzema.zoom-l8.device", attr);

	// Arrival of the capture interface (also fires after every re-enumeration).
	d->notify_port = IONotificationPortCreate(kIOMainPortDefault);
	IONotificationPortSetDispatchQueue(d->notify_port, d->ctl);
	CFMutableDictionaryRef m = [IOUSBHostInterface createMatchingDictionaryWithVendorID:@(L8_VENDOR_ID)
	                                                                          productID:@(L8_PRODUCT_ID)
	                                                                          bcdDevice:nil
	                                                                    interfaceNumber:@2
	                                                                 configurationValue:@1
	                                                                     interfaceClass:nil
	                                                                  interfaceSubclass:nil
	                                                                  interfaceProtocol:nil
	                                                                              speed:nil
	                                                                     productIDArray:nil];
	kern_return_t kr = IOServiceAddMatchingNotification(d->notify_port, kIOFirstMatchNotification, m, arrival_callback,
	                                                    d, &d->arrival_iter);
	if (kr != KERN_SUCCESS)
		os_log_error(dlog(), "arrival notification failed: 0x%x", kr);

	// Periodic retry covers anything notifications miss (e.g. a failed claim).
	d->timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, d->ctl);
	dispatch_source_set_timer(d->timer, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), NSEC_PER_SEC,
	                          NSEC_PER_SEC / 10);
	dispatch_source_set_event_handler(d->timer, ^{
	  connect_attempt(d);
	  if (d->engine)
		  acquire_guard(d);
	});
	dispatch_async(d->ctl, ^{
	  if (d->arrival_iter)
		  arrival_callback(d, d->arrival_iter); // arms the notification and connects if present
	  else
		  connect_attempt(d);
	});
	dispatch_resume(d->timer);
	return d;
}

void l8_device_destroy(l8_device *d) {
	if (!d)
		return;
	dispatch_sync(d->ctl, ^{
	  d->destroying = true;
	  dispatch_source_cancel(d->timer);
	  if (d->arrival_iter)
		  IOObjectRelease(d->arrival_iter);
	  d->arrival_iter = 0;
	  if (d->engine) {
		  l8_engine_stop(d->engine);
		  l8_engine_close(d->engine);
		  d->engine = NULL;
	  }
	  release_guard(d);
	});
	IONotificationPortDestroy(d->notify_port);
	d->timer = nil;
	d->ctl = nil;
	while (d->sessions) {
		l8_session *n = d->sessions->next;
		free(d->sessions);
		d->sessions = n;
	}
	free(d);
}

void l8_device_set_takeover(l8_device *d, bool enabled) {
	atomic_store(&d->takeover, enabled);
	set_status(d, ^(l8_device_status *s) {
	  s->takeover_enabled = enabled;
	});
}

void l8_device_set_playing(l8_device *d, uint32_t output, bool running) {
	if (output >= L8_PLAY_OUTPUTS)
		return;
	if (running) {
		atomic_fetch_or(&d->play_running, 1u << output);
	} else {
		atomic_fetch_and(&d->play_running, ~(1u << output));
		l8_play_ring_stop(&d->play[output]);
	}
}

void l8_device_set_test_tone(l8_device *d, double seconds) {
	if (!(seconds > 0))
		seconds = 0;
	if (seconds > TONE_MAX_S)
		seconds = TONE_MAX_S;
	atomic_store(&d->tone_frames_left, (int64_t)(seconds * L8_SAMPLE_RATE));
	os_log(dlog(), "diagnostic tone %{public}s for %.0f s", seconds > 0 ? "on" : "off", seconds);
}

void l8_device_force_reenumerate(l8_device *d) {
	dispatch_async(d->ctl, ^{
	  os_log(dlog(), "diagnostic: re-enumerating the L-8");
	  reenumerate_device(d);
	});
}

void l8_device_inject_fault(l8_device *d) {
	dispatch_async(d->ctl, ^{
	  if (d->engine) {
		  os_log(dlog(), "diagnostic: injecting a USB stream fault");
		  l8_engine_inject_fault(d->engine);
	  }
	});
}

void l8_device_get_status(l8_device *d, l8_device_status *out) {
	os_unfair_lock_lock(&d->status_lock);
	*out = d->st;
	os_unfair_lock_unlock(&d->status_lock);
	out->takeover_enabled = atomic_load(&d->takeover);
	out->frames_captured = (uint64_t)l8_ring_write_end(&d->ring);
	out->clock_rate = l8_clock_rate(&d->clock);
	out->clock_windows = atomic_load_explicit(&d->clock.windows, memory_order_relaxed);
	out->clock_resyncs = atomic_load_explicit(&d->clock.resyncs, memory_order_relaxed);
	out->clock_err_ms = atomic_load_explicit(&d->clock.last_err, memory_order_relaxed) * 1000;
	out->clock_max_err_ms = atomic_load_explicit(&d->clock.max_abs_err, memory_order_relaxed) * 1000;
	out->clock_lead_ms =
	    (l8_clock_tl_at(&d->clock, l8_host_seconds()) - (double)l8_ring_write_end(&d->ring)) * 1000.0 / L8_SAMPLE_RATE;
	out->tone_remaining_s = (double)atomic_load(&d->tone_frames_left) / L8_SAMPLE_RATE;
	if (out->tone_remaining_s < 0)
		out->tone_remaining_s = 0;
	out->out_depth = l8_out_depth(atomic_load(&d->play_running) != 0);
	out->out_lead_ms = out->usb_streaming ? ((double)atomic_load_explicit(&d->out_fill_tl, memory_order_relaxed) -
	                                         l8_clock_tl_at(&d->clock, l8_host_seconds())) *
	                                            1000.0 / L8_SAMPLE_RATE
	                                      : 0;
	out->out_underrun_frames = atomic_load_explicit(&d->out_underrun_frames, memory_order_relaxed);
	out->out_resyncs = atomic_load_explicit(&d->out_resyncs, memory_order_relaxed);
}
