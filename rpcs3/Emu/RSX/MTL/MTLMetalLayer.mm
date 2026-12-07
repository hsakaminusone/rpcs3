// The AppKit half of the presenter.  This is the only Objective-C++ unit of the
// Metal 4 backend, and it holds no RSX logic: it takes the CAMetalLayer of the Qt
// NSView, or attaches one when the view carries none, and it keeps the drawable the
// size of the client area.
//
// The project builds this file with -Werror, and the AppKit and QuartzCore
// headers are not ours, so the diagnostics are neutralised locally (the
// VK/vkutils/metal_layer.mm idiom).
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"

#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#import <Metal/Metal.h>

#include <atomic>
#include <cstdio>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <objc/runtime.h>

#include "MTLMetalLayer.h"

#include "MTLInstrumentation.h"

#include "Emu/System.h"

#include "util/logs.hpp"

#ifdef RSX_ENABLE_METAL4

namespace
{
	// The callback state a display link carries.  It lives on the acquire thread's
	// stack for the length of metal_display_link_run, so a late framework callback
	// after the run loop stops cannot reach a freed presenter.
	struct display_link_sink
	{
		void (*deliver)(void*, void*) = nullptr;
		void* ctx = nullptr;
		std::atomic<bool>* stop = nullptr;
	};
}

@interface RPCMetalDisplayLinkDelegate : NSObject <CAMetalDisplayLinkDelegate>
@property(nonatomic, assign) display_link_sink* sink;
@end

@implementation RPCMetalDisplayLinkDelegate
- (void)metalDisplayLink:(CAMetalDisplayLink*)link needsUpdate:(CAMetalDisplayLinkUpdate*)update
{
	(void)link;
	display_link_sink* sink = self.sink;

	if (!sink || !update.drawable || !sink->deliver ||
		(sink->stop && sink->stop->load(std::memory_order_acquire)))
	{
		return;
	}

	// The update owns its drawable only for the callback.  Retain it and hand the
	// reference to the presenter, which releases it after the present.
	id<CAMetalDrawable> drawable = update.drawable;
	[drawable retain];
	sink->deliver(sink->ctx, (__bridge void*)drawable);
}
@end

namespace mtl
{
	// L4: the layer's size and visibility are owned by the main thread and
	// published to the RSX thread through atomics.  AppKit may only be read on the
	// main thread, so the RSX thread never calls hiddenOrHasHiddenAncestor, reads
	// occlusionState or writes drawableSize.  The state is one frame stale at
	// worst; an occluded window simply drops one more frame.
	static struct
	{
		// The layer the record belongs to.  One window is one layer, but recording it
		// makes a read for a second layer an explicit miss instead of a wrong value
		// (L4).
		std::atomic<void*> layer{nullptr};
		// M-11(c): width and height are one drawable size, so one atomic carries
		// both.  Separate atomics let a reader see the new width with the old
		// height and acquire a drawable of the wrong extent.
		std::atomic<u64> size{0};
		std::atomic<u32> format{0};
		std::atomic<bool> visible{true};
		std::atomic<bool> refresh_pending{false};
		// R3-37: one screen refresh in seconds.  NSScreen is AppKit, so the
		// main-thread refresh publishes it for the RSX thread.
		std::atomic<f64> interval{1.0 / 60.0};
	} g_published_layer_state;

	static bool read_layer_visible(NSView* ns_view)
	{
		if (!ns_view)
		{
			return false;
		}

		if (ns_view.hiddenOrHasHiddenAncestor)
		{
			return false;
		}

		NSWindow* window = ns_view.window;

		if (!window || !window.visible || window.miniaturized)
		{
			return false;
		}

		return (window.occlusionState & NSWindowOcclusionStateVisible) != 0;
	}

	// Runs on the main thread.  Reads the window state once and publishes it.
	static void publish_layer_state(NSView* ns_view, CAMetalLayer* layer)
	{
		const bool visible = read_layer_visible(ns_view);
		g_published_layer_state.visible.store(visible, std::memory_order_relaxed);

		if (layer)
		{
			const u32 layer_width = static_cast<u32>(std::max<CGFloat>(layer.drawableSize.width, 0.0));
			const u32 layer_height = static_cast<u32>(std::max<CGFloat>(layer.drawableSize.height, 0.0));
			g_published_layer_state.size.store((static_cast<u64>(layer_width) << 32) | layer_height, std::memory_order_relaxed);
			g_published_layer_state.layer.store(static_cast<void*>(layer), std::memory_order_release);
			g_published_layer_state.format.store(static_cast<u32>(layer.pixelFormat), std::memory_order_relaxed);
		}

		// R3-37: the adaptive present paces to this, and only the main thread may
		// read NSScreen.
		f64 interval = 1.0 / 60.0;

		if (ns_view && ns_view.window && ns_view.window.screen)
		{
			const NSInteger rate = ns_view.window.screen.maximumFramesPerSecond;

			if (rate > 0)
			{
				interval = 1.0 / static_cast<f64>(rate);
			}
		}

		g_published_layer_state.interval.store(interval, std::memory_order_relaxed);
		g_published_layer_state.refresh_pending.store(false, std::memory_order_release);
	}

	// The CAMetalLayer a view presents with.  Qt keeps the layer it gave the window
	// as the view's content layer, and it wraps that layer in a container layer
	// (Qt, qnsview_drawing.mm, setLayer), so the layer is not always the view's own.
	static CAMetalLayer* find_metal_layer(NSView* ns_view)
	{
		CALayer* layer = ns_view.layer;

		if ([layer isKindOfClass:[CAMetalLayer class]])
		{
			return static_cast<CAMetalLayer*>(layer);
		}

		for (CALayer* sublayer in layer.sublayers)
		{
			if ([sublayer isKindOfClass:[CAMetalLayer class]])
			{
				return static_cast<CAMetalLayer*>(sublayer);
			}
		}

		return nil;
	}

	// TODO(excise): everything from here to metal_layer_watch_drawable is temporary
	// diagnostic scaffolding for the acquire-stall investigation; remove it with the
	// MTL diagnostics before this backend is proposed for merge.

#if MTL_DEBUG_LOGS
	// A heartbeat on the main run loop.  It fires only while the main thread is idle,
	// so its lateness is the time the emulator's own GUI work held the main thread,
	// which is a candidate for a stall and for an input that arrives late.
	// TODO(excise): level 4; the main-thread heartbeat.
	static std::atomic<u64> g_main_tick_ns{0};

	static void start_main_heartbeat()
	{
		static std::once_flag once;

		std::call_once(once, []
		{
			dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
			dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 0), 2ull * NSEC_PER_MSEC, 1ull * NSEC_PER_MSEC);
			dispatch_source_set_event_handler(timer, ^{ g_main_tick_ns.store(probe::now_ns(), std::memory_order_relaxed); });
			dispatch_resume(timer);
		});
	}

	static f64 main_thread_gap_ms()
	{
		const u64 tick = g_main_tick_ns.load(std::memory_order_relaxed);

		// A negative value is a "no sample yet" token, not an age.  The record prints
		// a word for it, so it never reaches the log as a negative age.
		return tick ? static_cast<f64>(probe::now_ns() - tick) * 1e-6 : -1.0;
	}
#endif // MTL_DEBUG_LOGS

#if MTL_DIAGNOSTICS
	// The time the present call left and the time the display showed the drawable,
	// kept per drawable identifier.  The difference is how long the display server
	// held the drawable the acquire waits on.
	// TODO(excise): level 4; the display-side present stamp.
	static std::atomic<u64> g_present_ns[8];
	static std::atomic<u64> g_displayed_ns{0};
#endif // MTL_DIAGNOSTICS

	void* attach_metal_layer(void* view, void* device, bool& owned)
	{
		owned = false;

		if (!view || !device)
		{
			return nullptr;
		}

		// N42: every AppKit and CoreAnimation touch happens on the main thread.
		// The caller is the RSX thread at init, and it needs the layer back before
		// it can present, so this one is synchronous.  No main-thread path waits on
		// the RSX thread at this point, which is what makes that safe; detach is
		// asynchronous because shutdown can run while the main thread joins.
		__block CAMetalLayer* result = nil;
		__block bool result_owned = false;

		const auto attach = ^{
			NSView* ns_view = static_cast<NSView*>(view);

			// The layer Qt gave the window is the one the display composites, so it is the
			// one to configure and present with.  Only a view without one gets a layer
			// from here, and only that layer is this backend's to release.
			CAMetalLayer* layer = find_metal_layer(ns_view);

			if (!layer)
			{
				layer = [[CAMetalLayer alloc] init];
				ns_view.wantsLayer = YES;
				ns_view.layer = layer;
				result_owned = true;
			}

			// The adopted layer may belong to Qt, but this backend keeps it across the
			// session, so it takes its own reference (L4).  detach_metal_layer releases it.
			[layer retain];

			layer.device = static_cast<id<MTLDevice>>(device);
			// The drawable is the output pass's render target and is never sampled, so
			// the framebuffer-only fast path stays available (HLD-04 §4.1).
			layer.framebufferOnly = YES;
			// The guest output is opaque and fills the whole drawable, and an opaque layer
			// is what the direct-to-display path requires (Apple, presenting metal
			// drawables); a non-opaque layer is always composited by the window server.
			// C-30: KosmicKrisp sets this NO to work around a Metal 4 presentation bug,
			// so the switch exists to A/B that behaviour against the direct path.
			layer.opaque = YES;
			// EXCISE-BEGIN layer-opaque-switch
			// TODO(excise): level 5; the A/B switch for the opaque layer.  The
			// shipped layer is opaque; the range only lets a dev run turn it off.
			if (const char* opaque_env = getenv("MTL_LAYER_OPAQUE"); opaque_env && opaque_env[0] == '0')
			{
				layer.opaque = NO;
			}
			// EXCISE-END layer-opaque-switch
			layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
			// One drawable per frame slot, so the ring never starves the pool; a vsynced
			// present; and a bounded acquire, because a nil drawable is a dropped frame
			// and not a stall on the RSX thread (HLD-06 §2.2).
			layer.maximumDrawableCount = 3;
			layer.displaySyncEnabled = YES;
			layer.allowsNextDrawableTimeout = YES;

			// The guest output is sRGB-encoded, so the layer carries the sRGB colour
			// space and the display applies no conversion.  Qt sets this same colour space
			// on its display updates, from the view's colour space, and both agree.
			CGColorSpaceRef colorspace = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
			layer.colorspace = colorspace;
			CGColorSpaceRelease(colorspace);

			result = layer;

#if MTL_DEBUG_LOGS
			// TODO(excise): level 4; starts the main-thread heartbeat.
			if (::mtl::probe::at_least(4))
			{
				start_main_heartbeat();
			}
#endif // MTL_DEBUG_LOGS
		};

		if ([NSThread isMainThread])
		{
			attach();
		}
		else
		{
			// M-11(a): dispatch_sync deadlocks against shutdown.  The main thread
			// may already be joining the RSX thread when the attach is requested,
			// and neither side can make progress.  The emulator's blocking call is
			// stop-aware, so it returns without running the attach when the session
			// is ending; the caller then presents nothing for this view.
			Emu.BlockingCallFromMainThread([&attach] { attach(); });
		}

		owned = result_owned;
		return result;
	}

	void set_metal_layer_drawable(void* layer, u32 width, u32 height, u32 format)
	{
		if (!layer || !width || !height)
		{
			return;
		}

		// A CAMetalLayer is main-thread state, so the RSX thread never writes it.
		// The write is queued and the presenter's published size covers the gap
		// until the main thread has applied it (L4).
		g_published_layer_state.size.store((static_cast<u64>(width) << 32) | height, std::memory_order_relaxed);
		g_published_layer_state.layer.store(layer, std::memory_order_release);
		g_published_layer_state.format.store(format, std::memory_order_relaxed);

		if ([NSThread isMainThread])
		{
			CAMetalLayer* metal_layer = static_cast<CAMetalLayer*>(layer);
			metal_layer.pixelFormat = static_cast<MTLPixelFormat>(format);
			metal_layer.drawableSize = CGSizeMake(width, height);
			return;
		}

		// The block can outlive a shutdown, so it holds its own reference to the
		// layer rather than reading a pointer detach may already have released.
		CAMetalLayer* retained = [static_cast<CAMetalLayer*>(layer) retain];

		dispatch_async(dispatch_get_main_queue(), ^{
			retained.pixelFormat = static_cast<MTLPixelFormat>(format);
			retained.drawableSize = CGSizeMake(width, height);
			[retained release];
		});
	}

	void metal_layer_request_state_refresh(void* view, void* layer)
	{
		if (!view)
		{
			return;
		}

		// One refresh in flight at a time.  The RSX thread calls this once per
		// frame; the main thread reads AppKit and publishes the result (L4).
		if (g_published_layer_state.refresh_pending.exchange(true, std::memory_order_acq_rel))
		{
			return;
		}

		// The block holds its own references: a queued refresh can run after the
		// presenter has detached, and reading a released view or layer would fault.
		NSView* retained_view = [static_cast<NSView*>(view) retain];
		CAMetalLayer* retained_layer = layer ? [static_cast<CAMetalLayer*>(layer) retain] : nil;

		dispatch_async(dispatch_get_main_queue(), ^{
			publish_layer_state(retained_view, retained_layer);
			[retained_view release];
			[retained_layer release];
		});
	}

	void set_metal_layer_sync(void* layer, bool enabled)
	{
		if (!layer)
		{
			return;
		}

		// R3-37: CAMetalLayer is main-thread state.  The setting is only re-read
		// on an emu flip, so the queued write is applied before the next present
		// and the RSX thread never touches the layer.
		if ([NSThread isMainThread])
		{
			static_cast<CAMetalLayer*>(layer).displaySyncEnabled = enabled;
			return;
		}

		CAMetalLayer* retained = [static_cast<CAMetalLayer*>(layer) retain];

		dispatch_async(dispatch_get_main_queue(), ^{
			retained.displaySyncEnabled = enabled;
			[retained release];
		});
	}

	f64 metal_layer_refresh_interval(void* view)
	{
		// R3-37: the main-thread refresh publishes this value; reading NSScreen
		// from the RSX thread is not allowed.  Before the first refresh the
		// default is the same 60 Hz fallback this used to return.
		(void)view;
		return g_published_layer_state.interval.load(std::memory_order_relaxed);
	}

	void detach_metal_layer(void* view, void* layer, bool owned)
	{
		if (!layer)
		{
			return;
		}

		// N42: the view and the layer are AppKit/CoreAnimation state, so the writes
		// and releases happen on the main thread.  The block retains the view for
		// its own lifetime, because shutdown may release it before the block runs.
		// It is asynchronous: shutdown can run while the main thread is joining the
		// RSX thread, and a synchronous hop there would deadlock.
		NSView* retained_view = view ? [static_cast<NSView*>(view) retain] : nil;
		CAMetalLayer* retained_layer = [static_cast<CAMetalLayer*>(layer) retain];

		const auto detach = ^{
			// The layer Qt gave the window belongs to Qt, which tears it down with the
			// window, so only a layer from attach_metal_layer leaves the view here.  The
			// reference attach took is released in both cases (L4).
			if (owned)
			{
				if (retained_view)
				{
					retained_view.layer = nil;
				}

				// The creation reference.
				[retained_layer release];
			}

			// The reference attach_metal_layer took, for an adopted Qt layer as well.
			// It is released outside the `owned` branch so the two cases balance.
			[retained_layer release];
			[retained_view release];
		};

		if ([NSThread isMainThread])
		{
			detach();
		}
		else
		{
			dispatch_async(dispatch_get_main_queue(), detach);
		}
	}

	void* metal_layer_residency_set(void* layer)
	{
		if (!layer)
		{
			return nullptr;
		}

		// The layer keeps its residency set, which carries the drawable textures, only
		// on macOS 26 and later.
		if (@available(macOS 26.0, *))
		{
			return static_cast<void*>(static_cast<CAMetalLayer*>(layer).residencySet);
		}

		return nullptr;
	}

	void metal_display_link_run(void* layer, void (*deliver)(void* ctx, void* drawable), void* ctx,
		std::atomic<bool>* stop, double guest_hz)
	{
		if (!layer || !deliver || !stop)
		{
			return;
		}

		@autoreleasepool
		{
			display_link_sink sink{ deliver, ctx, stop };
			CAMetalLayer* metal_layer = static_cast<CAMetalLayer*>(layer);

			if (@available(macOS 14.0, *))
			{
				RPCMetalDisplayLinkDelegate* delegate = [[RPCMetalDisplayLinkDelegate alloc] init];
				delegate.sink = &sink;

				CAMetalDisplayLink* link = [[CAMetalDisplayLink alloc] initWithMetalLayer:metal_layer];
				link.delegate = delegate;

				// A-9: two frames ahead keeps acquisition off the present thread's
				// critical path without letting a stalled present build a drawable
				// queue.  The display link replaces the blocking nextDrawable, so
				// acquisition follows the display's cadence rather than a timeout.
				link.preferredFrameLatency = 2.0f;

				// PF-8: the display link is a pacing source of its own, and without
				// a preferred range it ticks at the panel's maximum (120 Hz on
				// ProMotion) while the guest produces 60 or 50.  Match the guest's
				// rate so the two pacing sources agree and the fanless machine is
				// not woken twice per frame.
				if (guest_hz >= 1.0)
				{
					link.preferredFrameRateRange = CAFrameRateRangeMake(guest_hz, guest_hz, guest_hz);
				}

				[link addToRunLoop:[NSRunLoop currentRunLoop] forMode:NSRunLoopCommonModes];

				while (!stop->load(std::memory_order_acquire))
				{
					@autoreleasepool
					{
						[[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
							beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
					}
				}

				[link invalidate];
				[link release];
				delegate.sink = nullptr;
				[delegate release];
				return;
			}

			// The display link is macOS 14 and later, below the backend's floor, but
			// keep the ahead-of-time acquire as a fallback for a layer that cannot
			// carry one.
			while (!stop->load(std::memory_order_acquire))
			{
				@autoreleasepool
				{
					id<CAMetalDrawable> drawable = [metal_layer nextDrawable];

					if (drawable)
					{
						[drawable retain];
						deliver(ctx, (__bridge void*)drawable);
					}
				}
			}
		}
	}

	bool metal_layer_published_size(void* layer, u32& width, u32& height)
	{
		if (!layer || g_published_layer_state.layer.load(std::memory_order_acquire) != layer)
		{
			return false;
		}

		const u64 drawable_size = g_published_layer_state.size.load(std::memory_order_relaxed);
		width = static_cast<u32>(drawable_size >> 32);
		height = static_cast<u32>(drawable_size & 0xFFFFFFFFull);
		return width && height;
	}

	bool metal_layer_visible(void*)
	{
		// L4: the AppKit read happens on the main thread in publish_layer_state().
		// The RSX thread only observes the published value.  The initial value is
		// visible so the first frame is not dropped before the first refresh lands.
		return g_published_layer_state.visible.load(std::memory_order_acquire);
	}



#if MTL_DEBUG_LOGS
	// TODO(excise): level 4; the layer-state walk of one stall.
	void metal_layer_log_state(void* view, void* layer)
	{
		if (!view)
		{
			return;
		}

		NSView* ns_view = static_cast<NSView*>(view);
		NSWindow* window = ns_view.window;
		CAMetalLayer* metal_layer = static_cast<CAMetalLayer*>(layer);
		CAMetalLayer* content_layer = find_metal_layer(ns_view);

		// TODO(excise): level 4; deep-probe line.
		MTL_NOTE(4, "Metal 4: view hidden %d, window %p visible %d occluded %d, layer %.0fx%.0f drawable %.0fx%.0f max %u",
			static_cast<int>(ns_view.hiddenOrHasHiddenAncestor),
			static_cast<void*>(window),
			window ? static_cast<int>(window.visible) : -1,
			window ? static_cast<int>((window.occlusionState & NSWindowOcclusionStateVisible) == 0) : -1,
			metal_layer ? metal_layer.bounds.size.width : 0.0,
			metal_layer ? metal_layer.bounds.size.height : 0.0,
			metal_layer ? metal_layer.drawableSize.width : 0.0,
			metal_layer ? metal_layer.drawableSize.height : 0.0,
			metal_layer ? static_cast<unsigned>(metal_layer.maximumDrawableCount) : 0u);

		// TODO(excise): level 4; deep-probe line.
		MTL_NOTE(4, "Metal 4: layer %p (%s), view layer %p (%s), view content layer %p, is content layer %d, delegate %s, transaction %d",
			static_cast<void*>(metal_layer), object_getClassName(static_cast<id>(metal_layer)),
			static_cast<void*>(ns_view.layer), object_getClassName(ns_view.layer),
			static_cast<void*>(content_layer), static_cast<int>(content_layer == metal_layer),
			object_getClassName(static_cast<id>(metal_layer ? metal_layer.delegate : nil)),
			static_cast<int>(metal_layer ? metal_layer.presentsWithTransaction : -1));
	}
#endif // MTL_DEBUG_LOGS

#if MTL_DIAGNOSTICS
	// TODO(excise): level 4; the display-side present stamp.
	void metal_layer_note_present(void* drawable)
	{
		if (!drawable)
		{
			return;
		}

		const u64 identifier = static_cast<id<MTLDrawable>>(drawable).drawableID & 7;

		g_present_ns[identifier].store(probe::now_ns(), std::memory_order_relaxed);
	}

	// TODO(excise): level 4; the display-side stamp, and the level-1 present bookkeeping.
	void metal_layer_note_displayed(void* drawable)
	{
		if (!drawable)
		{
			return;
		}

		// TODO(excise): level 1; drawable presented.
		MTL_PERF_NOTE_PRESENTED(1);

		if (!::mtl::probe::at_least(4))
		{
			return;
		}

		const u64 now = probe::now_ns();
		const u64 previous = g_displayed_ns.exchange(now, std::memory_order_relaxed);

#if MTL_PERF_ENABLED
		const u64 identifier = static_cast<id<MTLDrawable>>(drawable).drawableID & 7;
		const u64 start = g_present_ns[identifier].load(std::memory_order_relaxed);

		if (start)
		{
			// TODO(excise): level 4; instantaneous value.
			MTL_PERF_GAUGE(4, "present/displayed latency", (now - start) / 1000);
		}

		// TODO(excise): temporary diagnostic; the gap is the display cadence itself,
		// so a gap far above the refresh interval is the display server and not the
		// emulator, which is what separates the two causes of a drained drawable pool.
		if (previous)
		{
			// TODO(excise): level 4; instantaneous value.
			MTL_PERF_GAUGE(4, "present/display gap", (now - previous) / 1000);
		}

		// TODO(excise): level 4; running total.
		MTL_PERF_COUNT(4, "present/displayed", 1);
#else
		(void)previous;
#endif // MTL_PERF_ENABLED
	}
#endif // MTL_DIAGNOSTICS

#if MTL_DEBUG_LOGS
	// TODO(excise): level 4; the acquire-stall probe.
	void metal_layer_log_stall(void* view, void* layer, f64 elapsed_ms, u64 drawables_in_flight, f64 present_gap_ms)
	{
		if (elapsed_ms < probe::stall_ms())
		{
			return;
		}

		static std::atomic<u32> reported{0};
		const u32 index = reported.fetch_add(1, std::memory_order_relaxed);

		if (index >= 2000)
		{
			return;
		}

		NSView* ns_view = view ? static_cast<NSView*>(view) : nil;
		NSWindow* window = ns_view.window;
		CAMetalLayer* metal_layer = static_cast<CAMetalLayer*>(layer);

		const u64 displayed = g_displayed_ns.load(std::memory_order_relaxed);
		const f64 main_gap_ms = main_thread_gap_ms();

		// TODO(excise): level 2; the stall, its magnitude, and the window state it
		// happened in (area O hang/stall sampler, area L frontend surface).
		MTL_PROBE_LATCH(2, "stall/acquire reported");
		MTL_PROBE_LATCH(2, window && (window.occlusionState & NSWindowOcclusionStateVisible) == 0
			? "window/occluded" : "window/visible");
		MTL_PROBE_HISTOGRAM(2, "stall duration",
			elapsed_ms <= 32.0 ? 0 : elapsed_ms <= 64.0 ? 1 : elapsed_ms <= 128.0 ? 2 : 3, "stall ms bucket");

		// Both ages carry a token when they have no value yet, so a sentinel never
		// reaches the log as a negative age (Rule: two defects in the level-1 probe).
		char present_gap[32] = {};
		char since_display[32] = {};
		char main_gap[32] = {};

		if (present_gap_ms > 0.0)
		{
			std::snprintf(present_gap, sizeof(present_gap), "%.1f ms", present_gap_ms);
		}
		else
		{
			std::snprintf(present_gap, sizeof(present_gap), "none");
		}

		if (displayed)
		{
			std::snprintf(since_display, sizeof(since_display), "%.1f ms",
				static_cast<f64>(probe::now_ns() - displayed) * 1e-6);
		}
		else
		{
			std::snprintf(since_display, sizeof(since_display), "none");
		}

		if (main_gap_ms >= 0.0)
		{
			std::snprintf(main_gap, sizeof(main_gap), "%.1f ms", main_gap_ms);
		}
		else
		{
			std::snprintf(main_gap, sizeof(main_gap), "none");
		}

		mtl_log.notice("Metal 4: acquire stall %u, %.1f ms, drawables in flight %llu, present gap %s, main gap %s, since display %s, view hidden %d, window visible %d occluded %d, bounds %.0fx%.0f drawable %.0fx%.0f max %u sync %d",
			index, elapsed_ms, static_cast<unsigned long long>(drawables_in_flight), present_gap,
			main_gap, since_display,
			static_cast<int>(ns_view ? ns_view.hiddenOrHasHiddenAncestor : 1),
			window ? static_cast<int>(window.visible) : -1,
			window ? static_cast<int>((window.occlusionState & NSWindowOcclusionStateVisible) == 0) : -1,
			metal_layer ? metal_layer.bounds.size.width : 0.0,
			metal_layer ? metal_layer.bounds.size.height : 0.0,
			metal_layer ? metal_layer.drawableSize.width : 0.0,
			metal_layer ? metal_layer.drawableSize.height : 0.0,
			metal_layer ? static_cast<unsigned>(metal_layer.maximumDrawableCount) : 0u,
			metal_layer ? static_cast<int>(metal_layer.displaySyncEnabled) : -1);
	}
#endif // MTL_DEBUG_LOGS

#if MTL_DIAGNOSTICS
	// TODO(excise): level 4; installs the presented callback of one drawable.
	void metal_layer_watch_drawable(void* drawable)
	{
		if (!drawable)
		{
			return;
		}

		static const MTLDrawablePresentedHandler handler = ^(id<MTLDrawable> presented) {
			metal_layer_note_displayed(static_cast<void*>(presented));
			// TODO(excise): level 4; deep-probe line.
			MTL_NOTE(4, "Metal 4: display showed drawable %p", static_cast<void*>(presented));
		};

		[static_cast<id<MTLDrawable>>(drawable) addPresentedHandler:handler];
	}
#endif // MTL_DIAGNOSTICS
}

#endif // RSX_ENABLE_METAL4

#pragma GCC diagnostic pop
