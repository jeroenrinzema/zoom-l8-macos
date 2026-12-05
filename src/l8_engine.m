#import "l8_engine.h"

#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/IOMessage.h>
#import <IOUSBHost/IOUSBHost.h>
#include <mach/mach_time.h>
#include <os/log.h>
#include <stdatomic.h>

#include "l8_playback.h"

#define L8_ALT_32BIT 3
#define L8_EP_OUT 0x01
#define L8_EP_IN 0x82
#define L8_CLOCK_ID 0x28

static os_log_t l8_log(void) {
	static os_log_t log;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
	  log = os_log_create("nl.jeroenrinzema.zoom-l8", "engine");
	});
	return log;
}

struct l8_engine {
	l8_options opt;
	l8_callbacks cb;
	dispatch_queue_t queue;
	IOUSBHostInterface *ctl;
	IOUSBHostInterface *out_intf;
	IOUSBHostInterface *in_intf;
	IOUSBHostPipe *out_pipe;
	IOUSBHostPipe *in_pipe;
	NSMutableArray<NSMutableData *> *out_bufs;
	NSMutableArray<NSMutableData *> *in_bufs;
	_Atomic bool running;
	_Atomic int32_t pending; // outstanding requests in both directions
	dispatch_semaphore_t drained;
	l8_stats stats; // mutated on queue only
	_Atomic bool died;
	// OUT buffers not queued at the controller, as indexes into out_bufs (queue only)
	uint32_t *out_idle;
	uint32_t out_idle_n;
	uint32_t out_pending; // OUT transfers submitted and not yet completed (queue only)
};

static int32_t ns_error_code(NSError *err) { return err ? (int32_t)err.code : kIOReturnError; }

static io_service_t find_interface(uint8_t number) {
	CFMutableDictionaryRef match = [IOUSBHostInterface createMatchingDictionaryWithVendorID:@(L8_VENDOR_ID)
	                                                                              productID:@(L8_PRODUCT_ID)
	                                                                              bcdDevice:nil
	                                                                        interfaceNumber:@(number)
	                                                                     configurationValue:@1 // USB matching rules require it with bInterfaceNumber
	                                                                         interfaceClass:nil
	                                                                      interfaceSubclass:nil
	                                                                      interfaceProtocol:nil
	                                                                                  speed:nil
	                                                                         productIDArray:nil];
	return IOServiceGetMatchingService(kIOMainPortDefault, match); // consumes match
}

static void emit(l8_engine *e, l8_event ev, int32_t detail) {
	if (e->cb.event)
		e->cb.event(e->cb.ctx, ev, detail);
}

static IOUSBHostInterface *open_interface(l8_engine *e, uint8_t number, int32_t *err) {
	io_service_t svc = find_interface(number);
	if (!svc) {
		*err = kIOReturnNotFound;
		return nil;
	}
	IOUSBHostInterestHandler handler = ^(IOUSBHostObject *obj, uint32_t type, void *arg) {
	  (void)obj;
	  (void)arg;
	  if (type == kIOMessageServiceIsTerminated) {
		  os_log(l8_log(), "interface %u terminated", number);
		  emit(e, L8_EVENT_TERMINATED, number);
	  } else if (type == kIOMessageServiceIsRequestingClose || type == kUSBHostMessageDeviceIsRequestingClose) {
		  os_log(l8_log(), "interface %u: another client requests close (0x%x)", number, type);
		  emit(e, L8_EVENT_CLOSE_REQUESTED, number);
	  }
	};
	NSError *error = nil;
	IOUSBHostInterface *intf = [[IOUSBHostInterface alloc] initWithIOService:svc
	                                                                options:IOUSBHostObjectInitOptionsNone
	                                                                  queue:e->queue
	                                                                  error:&error
	                                                        interestHandler:handler];
	IOObjectRelease(svc);
	if (!intf)
		*err = ns_error_code(error);
	return intf;
}

l8_engine *l8_engine_open(const l8_options *opt, const l8_callbacks *cb, int32_t *err) {
	int32_t dummy;
	if (!err)
		err = &dummy;
	*err = 0;
	l8_engine *e = calloc(1, sizeof(*e));
	e->opt = opt ? *opt : (l8_options){0};
	if (!e->opt.frames_per_xfer)
		e->opt.frames_per_xfer = 32;
	e->opt.frames_per_xfer = (e->opt.frames_per_xfer + 3) & ~3u;
	if (!e->opt.in_flight)
		e->opt.in_flight = 16;
	e->cb = *cb;
	dispatch_queue_attr_t attr =
	    dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
	e->queue = dispatch_queue_create("nl.jeroenrinzema.zoom-l8.engine", attr);
	e->drained = dispatch_semaphore_create(0);

	// Interfaces only, never the device: other processes (e.g. Chromium's libusb)
	// open and seize the device itself, which must not disturb our streams.
	e->ctl = open_interface(e, 0, err);
	if (e->ctl)
		e->out_intf = open_interface(e, 1, err);
	if (e->out_intf)
		e->in_intf = open_interface(e, 2, err);
	if (!e->in_intf) {
		os_log_error(l8_log(), "open failed: 0x%x", *err);
		l8_engine_close(e);
		return NULL;
	}
	return e;
}

uint32_t l8_engine_sample_rate(l8_engine *e) {
	IOUSBDeviceRequest req = {
	    .bmRequestType = 0xA1, // IN, class, interface
	    .bRequest = 0x01,      // CUR
	    .wValue = 0x0100,      // CS_SAM_FREQ_CONTROL
	    .wIndex = (L8_CLOCK_ID << 8) | 0,
	    .wLength = 4,
	};
	NSMutableData *d = [NSMutableData dataWithLength:4];
	NSUInteger n = 0;
	NSError *error = nil;
	if (![e->ctl sendDeviceRequest:req data:d bytesTransferred:&n completionTimeout:1.0 error:&error] || n != 4) {
		os_log_error(l8_log(), "sample rate request failed: %{public}@", error);
		return 0;
	}
	uint32_t rate;
	memcpy(&rate, d.bytes, 4);
	return rate;
}

static void request_done(l8_engine *e) {
	if (atomic_fetch_sub(&e->pending, 1) == 1 && !atomic_load(&e->running))
		dispatch_semaphore_signal(e->drained);
}

static void stream_died(l8_engine *e, IOReturn status) {
	if (atomic_load(&e->running) && !atomic_exchange(&e->died, true)) {
		os_log_error(l8_log(), "stream died: 0x%x", status);
		atomic_store(&e->running, false);
		emit(e, L8_EVENT_STOPPED_ERROR, status);
	}
}

static bool submit_in(l8_engine *e, NSMutableData *buf);
static bool submit_out(l8_engine *e, uint32_t i);

static bool submit_in(l8_engine *e, NSMutableData *buf) {
	atomic_fetch_add(&e->pending, 1);
	NSError *error = nil;
	BOOL ok = [e->in_pipe enqueueIORequestWithData:buf
	                             completionTimeout:0
	                                         error:&error
	                             completionHandler:^(IOReturn status, NSUInteger bytes) {
	                               uint64_t now = mach_absolute_time();
	                               l8_stats *s = &e->stats;
	                               s->in_transfers++;
	                               s->last_in_status = status;
	                               if (status != kIOReturnSuccess) {
		                               if (status != kIOReturnAborted)
			                               s->in_errors++;
		                               stream_died(e, status);
		                               request_done(e);
		                               return;
	                               }
	                               if (bytes < buf.length)
		                               s->in_short++;
	                               if (bytes % L8_FRAME_BYTES)
		                               s->in_partial_bytes++;
	                               uint32_t frames = (uint32_t)(bytes / L8_FRAME_BYTES);
	                               if (!s->first_in_host_time)
		                               s->first_in_host_time = now;
	                               s->last_in_host_time = now;
	                               s->frames_in += frames;
	                               if (frames && atomic_load(&e->running))
		                               e->cb.capture(e->cb.ctx, buf.bytes, frames, now);
	                               if (atomic_load(&e->running))
		                               submit_in(e, buf);
	                               request_done(e);
	                             }];
	if (!ok) {
		atomic_fetch_sub(&e->pending, 1);
		os_log_error(l8_log(), "enqueue IN failed: %{public}@", error);
		stream_died(e, ns_error_code(error));
	}
	return ok;
}

static void fill_out(l8_engine *e, NSMutableData *buf) {
	memset(buf.mutableBytes, 0, buf.length);
	if (e->cb.playback)
		e->cb.playback(e->cb.ctx, buf.mutableBytes, (uint32_t)(buf.length / L8_FRAME_BYTES),
		               e->out_pending * e->opt.frames_per_xfer);
}

static uint32_t out_target(l8_engine *e) {
	uint32_t n = e->cb.out_depth ? e->cb.out_depth(e->cb.ctx) : e->opt.in_flight;
	return n < 1 ? 1 : n > e->opt.in_flight ? e->opt.in_flight : n;
}

// Fill and queue up to n idle OUT buffers (queue only).
static void submit_idle_out(l8_engine *e, uint32_t n) {
	while (n-- > 0 && e->out_idle_n > 0) {
		uint32_t i = e->out_idle[--e->out_idle_n];
		fill_out(e, e->out_bufs[i]);
		if (!submit_out(e, i))
			break;
	}
}

static bool submit_out(l8_engine *e, uint32_t i) {
	NSMutableData *buf = e->out_bufs[i];
	atomic_fetch_add(&e->pending, 1);
	NSError *error = nil;
	BOOL ok = [e->out_pipe enqueueIORequestWithData:buf
	                              completionTimeout:0
	                                          error:&error
	                              completionHandler:^(IOReturn status, NSUInteger bytes) {
	                                l8_stats *s = &e->stats;
	                                e->out_pending--;
	                                s->out_transfers++;
	                                s->last_out_status = status;
	                                if (status != kIOReturnSuccess) {
		                                if (status != kIOReturnAborted)
			                                s->out_errors++;
		                                stream_died(e, status);
		                                request_done(e);
		                                return;
	                                }
	                                s->frames_out += bytes / L8_FRAME_BYTES;
	                                if (atomic_load(&e->running)) {
		                                // The buffer is idle now; refill it (and grow the queue) only
		                                // while the queue is below the depth asked for.
		                                e->out_idle[e->out_idle_n++] = i;
		                                submit_idle_out(
		                                    e, l8_out_submit_count(e->out_pending, out_target(e), e->out_idle_n));
	                                }
	                                request_done(e);
	                              }];
	if (!ok) {
		atomic_fetch_sub(&e->pending, 1);
		os_log_error(l8_log(), "enqueue OUT failed: %{public}@", error);
		stream_died(e, ns_error_code(error));
	} else {
		e->out_pending++;
	}
	return ok;
}

int32_t l8_engine_start(l8_engine *e) {
	__block int32_t result = 0;
	dispatch_sync(e->queue, ^{
	  if (atomic_load(&e->running))
		  return;
	  NSError *error = nil;
	  // The device falls back to a lower resolution when idle (upstream
	  // observation), so the 32-bit alt setting is selected on every start.
	  if (![e->out_intf selectAlternateSetting:L8_ALT_32BIT error:&error] ||
	      ![e->in_intf selectAlternateSetting:L8_ALT_32BIT error:&error]) {
		  result = ns_error_code(error);
		  os_log_error(l8_log(), "select alt failed: %{public}@", error);
		  return;
	  }
	  e->out_pipe = [e->out_intf copyPipeWithAddress:L8_EP_OUT error:&error];
	  e->in_pipe = e->out_pipe ? [e->in_intf copyPipeWithAddress:L8_EP_IN error:&error] : nil;
	  if (!e->in_pipe) {
		  result = ns_error_code(error);
		  os_log_error(l8_log(), "copy pipe failed: %{public}@", error);
		  e->out_pipe = nil;
		  return;
	  }
	  NSUInteger bytes = (NSUInteger)e->opt.frames_per_xfer * L8_FRAME_BYTES;
	  e->out_bufs = [NSMutableArray array];
	  e->in_bufs = [NSMutableArray array];
	  for (uint32_t i = 0; i < e->opt.in_flight; i++) {
		  NSMutableData *o = [e->out_intf ioDataWithCapacity:bytes error:&error];
		  NSMutableData *n = [e->in_intf ioDataWithCapacity:bytes error:&error];
		  // ioData buffers are created at full capacity and cannot be resized.
		  if (!o || !n || o.length != bytes || n.length != bytes) {
			  result = (o && n) ? kIOReturnNoMemory : ns_error_code(error);
			  return;
		  }
		  [e->out_bufs addObject:o];
		  [e->in_bufs addObject:n];
	  }
	  while (dispatch_semaphore_wait(e->drained, DISPATCH_TIME_NOW) == 0) {
	  }
	  free(e->out_idle);
	  e->out_idle = calloc(e->opt.in_flight, sizeof *e->out_idle);
	  e->out_idle_n = 0;
	  e->out_pending = 0;
	  for (uint32_t i = e->opt.in_flight; i-- > 0;)
		  e->out_idle[e->out_idle_n++] = i; // buffer 0 is submitted first
	  atomic_store(&e->died, false);
	  atomic_store(&e->running, true);
	  submit_idle_out(e, out_target(e));
	  for (NSMutableData *n in e->in_bufs)
		  if (!submit_in(e, n))
			  break;
	  if (atomic_load(&e->died))
		  result = e->stats.last_out_status ? (int32_t)e->stats.last_out_status : kIOReturnError;
	});
	if (result == 0)
		emit(e, L8_EVENT_STARTED, 0);
	else
		l8_engine_stop(e);
	return result;
}

void l8_engine_stop(l8_engine *e) {
	atomic_store(&e->running, false);
	NSError *error = nil;
	[e->out_pipe abortWithOption:IOUSBHostAbortOptionAsynchronous error:&error];
	[e->in_pipe abortWithOption:IOUSBHostAbortOptionAsynchronous error:&error];
	if (atomic_load(&e->pending) > 0)
		dispatch_semaphore_wait(e->drained, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
	dispatch_sync(e->queue, ^{
	  e->out_pipe = nil;
	  e->in_pipe = nil;
	  e->out_bufs = nil;
	  e->in_bufs = nil;
	  NSError *err = nil;
	  [e->out_intf selectAlternateSetting:0 error:&err];
	  [e->in_intf selectAlternateSetting:0 error:&err];
	  free(e->out_idle); // completions still in flight no longer touch it (not running)
	  e->out_idle = NULL;
	  e->out_idle_n = 0;
	});
}

void l8_engine_inject_fault(l8_engine *e) {
	NSError *error = nil;
	[e->in_pipe abortWithOption:IOUSBHostAbortOptionAsynchronous error:&error];
}

void l8_engine_close(l8_engine *e) {
	if (!e)
		return;
	if (e->out_pipe || e->in_pipe)
		l8_engine_stop(e);
	[e->in_intf destroy];
	[e->out_intf destroy];
	[e->ctl destroy];
	e->in_intf = e->out_intf = e->ctl = nil;
	e->queue = nil;
	e->drained = nil;
	free(e->out_idle);
	free(e);
}

void l8_engine_get_stats(l8_engine *e, l8_stats *out) {
	dispatch_sync(e->queue, ^{
	  *out = e->stats;
	});
}
