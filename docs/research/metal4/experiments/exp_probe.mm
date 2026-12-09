// Consolidated Metal experiment probe. One mode per experiment; run each
// mode as its own process (hang and validation cases must not share state).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <AppKit/AppKit.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <pthread.h>
#include <sched.h>
#include <sys/sysctl.h>
#include <thread>
#include <vector>

using Clock = std::chrono::steady_clock;
using usz = size_t;
using u32 = uint32_t;
using u64 = uint64_t;

static double ms_between(Clock::time_point a, Clock::time_point b)
{
	return std::chrono::duration<double, std::milli>(b - a).count();
}

static id<MTLDevice> get_device()
{
	id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
	if (!dev)
	{
		fprintf(stderr, "no device\n");
		exit(2);
	}
	return dev;
}

static id<MTLTexture> make_tex(id<MTLDevice> dev, NSUInteger w, NSUInteger h, MTLPixelFormat fmt, MTLStorageMode storage)
{
	MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
	d.storageMode = storage;
	d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
	return [dev newTextureWithDescriptor:d];
}

// One trivial compute kernel that writes a constant to out[0].
static id<MTLComputePipelineState> fill_pipeline(id<MTLDevice> dev)
{
	NSString* src = @"kernel void fill(device uint* out [[buffer(0)]]) { out[0] = 1; }";
	id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:nil];
	if (!lib) { fprintf(stderr, "fill lib failed\n"); exit(2); }
	return [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"fill"] error:nil];
}

static void run_fill(id<MTLCommandQueue> q, id<MTLComputePipelineState> ps, id<MTLBuffer> out)
{
	id<MTLCommandBuffer> cb = [q commandBuffer];
	id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
	[enc setComputePipelineState:ps];
	[enc setBuffer:out offset:0 atIndex:0];
	[enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
	[enc endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
}

// ---------------- info ----------------
static int mode_info()
{
	id<MTLDevice> dev = get_device();
	printf("name=%s\n", dev.name.UTF8String);
	printf("recommendedMaxWorkingSetSize=%llu\n", (unsigned long long)dev.recommendedMaxWorkingSetSize);
	printf("currentAllocatedSize=%llu\n", (unsigned long long)dev.currentAllocatedSize);
	printf("supportsFamilyMetal4=%d\n", (int)[dev supportsFamily:MTLGPUFamilyMetal4]);
	printf("supportsFamilyApple10=%d\n", (int)[dev supportsFamily:MTLGPUFamilyApple10]);
	printf("supportsFamilyApple9=%d\n", (int)[dev supportsFamily:MTLGPUFamilyApple9]);
	printf("maxArgumentBufferSamplerCount=%lu\n", (unsigned long)[dev maxArgumentBufferSamplerCount]);
	return 0;
}

// ---------------- e1: cross-queue event wait timeout ----------------
// Queue B waits (encoded) for an event, then fills a timestamp buffer twice
// (before/after a second fill).  The event is signalled after T seconds.
static int mode_e1(const char* kind, double delay_sec)
{
	id<MTLDevice> dev = get_device();
	id<MTLCommandQueue> qa = [dev newCommandQueue];
	id<MTLCommandQueue> qb = [dev newCommandQueue];
	const bool shared = strcmp(kind, "shared") == 0;
	id<MTLEvent> ev = shared ? (id<MTLEvent>)[dev newSharedEvent] : (id<MTLEvent>)[dev newEvent];

	// Timestamp marker buffer: kernel writes GPUEndTime via clock64?  Simpler:
	// measure wall time of B's completion relative to signal time, plus the
	// buffer error state.  GPUStartTime on the command buffer gives the
	// hardware-side start after the wait.
	id<MTLBuffer> marker = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
	*((uint64_t*)marker.contents) = 0;

	auto ps = fill_pipeline(dev);

	id<MTLCommandBuffer> wait_cb = [qb commandBuffer];
	[wait_cb encodeWaitForEvent:ev value:1];
	id<MTLComputeCommandEncoder> enc = [wait_cb computeCommandEncoder];
	[enc setComputePipelineState:ps];
	[enc setBuffer:marker offset:0 atIndex:0];
	[enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
	[enc endEncoding];
	__block double gpu_start_rel = -1;
	auto t0 = Clock::now();
	[wait_cb addCompletedHandler:^(id<MTLCommandBuffer> cb) {
		gpu_start_rel = ms_between(t0, Clock::now());
		(void)cb;
	}];
	[wait_cb commit];

	std::thread([=]() {
		std::this_thread::sleep_for(std::chrono::duration<double>(delay_sec));
		if (shared)
		{
			((id<MTLSharedEvent>)ev).signaledValue = 1;
		}
		else
		{
			id<MTLCommandBuffer> cb = [qa commandBuffer];
			[cb encodeSignalEvent:ev value:1];
			[cb commit];
		}
	}).detach();

	[wait_cb waitUntilCompleted];
	double after = ms_between(t0, Clock::now());
	printf("kind=%s delay=%.2f error=%s cpu_complete_ms=%.1f handler_ms=%.1f gpu_start_time=%.6f gpu_end_time=%.6f\n",
		kind, delay_sec, wait_cb.error ? wait_cb.error.localizedDescription.UTF8String : "(nil)",
		after, gpu_start_rel, wait_cb.GPUStartTime, wait_cb.GPUEndTime);
	return 0;
}

// ---------------- e2: residency set growth timing ----------------
static int mode_e2(usz mb, bool pressure)
{
	id<MTLDevice> dev = get_device();
	if (pressure)
	{
		// Hold 5 GB of anonymous memory to create pressure (X-10).
		usz bytes = 5ull << 30;
		void* p = malloc(bytes);
		if (!p) { printf("pressure alloc failed\n"); return 2; }
		memset(p, 1, bytes);
		printf("pressure: holding 5 GiB anonymous\n");
		// leak intentionally for process lifetime
		(void)p;
	}

	MTLHeapDescriptor* hd = [MTLHeapDescriptor new];
	hd.size = mb << 20;
	hd.type = MTLHeapTypePlacement;
	hd.storageMode = MTLStorageModePrivate;
	auto t0 = Clock::now();
	id<MTLHeap> heap = [dev newHeapWithDescriptor:hd];
	auto t1 = Clock::now();

	MTLResidencySetDescriptor* rd = [MTLResidencySetDescriptor new];
	rd.label = @"exp-e2";
	id<MTLResidencySet> rs = [dev newResidencySetWithDescriptor:rd error:nil];

	// 4 command buffers in flight occupying another queue (trivial fills).
	id<MTLCommandQueue> q = [dev newCommandQueue];
	std::vector<id<MTLCommandBuffer>> inflight;
	auto ps = fill_pipeline(dev);
	id<MTLBuffer> scratch = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
	for (int i = 0; i < 4; i++)
	{
		id<MTLCommandBuffer> cb = [q commandBuffer];
		id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
		[enc setComputePipelineState:ps];
		[enc setBuffer:scratch offset:0 atIndex:0];
		[enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
		[enc endEncoding];
		[cb commit];
		inflight.push_back(cb);
	}

	auto t2 = Clock::now();
	[rs addAllocation:heap];
	auto t3 = Clock::now();
	[rs commit];
	auto t4 = Clock::now();
	[rs requestResidency];
	auto t5 = Clock::now();

	// Touch every 16 KB page with a compute write into a heap texture view:
	// use a buffer in the heap instead (placement heap -> buffer at offsets).
	id<MTLBuffer> buf = [heap newBufferWithLength:mb << 20 options:MTLResourceStorageModePrivate];
	NSError* err = nil;
	NSString* src = @"kernel void touch(device uchar* b [[buffer(0)]], constant uint& n [[buffer(1)]], uint i [[thread_position_in_grid]]) { if (i < n) b[i * 16384] = 1; }";
	id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
	if (!lib) { printf("e2 touch lib failed: %s\n", err.localizedDescription.UTF8String); return 2; }
	id<MTLFunction> fn = [lib newFunctionWithName:@"touch"];
	id<MTLComputePipelineState> touch_ps = [dev newComputePipelineStateWithFunction:fn error:nil];
	uint n = (uint)((mb << 20) / 16384);

	id<MTLCommandBuffer> cb = [q commandBuffer];
	id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
	[enc setComputePipelineState:touch_ps];
	[enc setBuffer:buf offset:0 atIndex:0];
	[enc setBuffer:[dev newBufferWithBytes:&n length:sizeof(n) options:MTLResourceStorageModeShared] offset:0 atIndex:1];
	[enc dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
	[enc endEncoding];
	auto t6 = Clock::now();
	__block double gpu_start_rel = -1;
	[cb addCompletedHandler:^(id<MTLCommandBuffer> c) { gpu_start_rel = c.GPUStartTime; }];
	[cb commit];
	auto t7 = Clock::now();
	[cb waitUntilCompleted];
	auto t8 = Clock::now();

	printf("mb=%zu pressure=%d newHeap=%.3fms addAlloc=%.3fms commit=%.3fms requestResidency=%.3fms firstUseCPU=%.3fms wait=%.3fms error=%s\n",
		mb, (int)pressure, ms_between(t0, t1), ms_between(t2, t3), ms_between(t3, t4), ms_between(t4, t5),
		ms_between(t6, t7), ms_between(t7, t8), cb.error ? cb.error.localizedDescription.UTF8String : "(nil)");
	(void)gpu_start_rel;
	return 0;
}

// ---------------- e3: store actions ----------------
static int mode_e3()
{
	id<MTLDevice> dev = get_device();
	auto make_desc = [&]() {
		MTLRenderPassDescriptor* d = [MTLRenderPassDescriptor new];
		id<MTLTexture> tex = make_tex(dev, 4, 4, MTLPixelFormatRGBA8Unorm, MTLStorageModePrivate);
		MTLRenderPassColorAttachmentDescriptor* a = d.colorAttachments[0];
		a.texture = tex;
		a.loadAction = MTLLoadActionDontCare;
		a.storeAction = MTLStoreActionStore;
		id<MTLTexture> ds = make_tex(dev, 4, 4, MTLPixelFormatDepth32Float_Stencil8, MTLStorageModePrivate);
		d.depthAttachment.texture = ds;
		d.depthAttachment.loadAction = MTLLoadActionDontCare;
		d.depthAttachment.storeAction = MTLStoreActionStore;
		d.stencilAttachment.texture = ds;
		d.stencilAttachment.loadAction = MTLLoadActionDontCare;
		d.stencilAttachment.storeAction = MTLStoreActionUnknown;
		return d;
	};
	NSString* src = @"kernel void w(device uint* o [[buffer(0)]]) { o[0]=1; }";
	(void)src;

	id<MTLCommandQueue> q = [dev newCommandQueue];
	auto run_case = [&](const char* name, int mutate) {
		MTLRenderPassDescriptor* d = make_desc();
		id<MTLCommandBuffer> cb = [q commandBuffer];
		id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:d];
		if (mutate == 1) [enc setColorStoreAction:MTLStoreActionDontCare atIndex:0];
		if (mutate == 2) [enc setColorStoreAction:MTLStoreActionStore atIndex:0];
		[enc endEncoding];
		// Read back pixel (0,0) after commit via blit into shared staging.
		[cb commit];
		[cb waitUntilCompleted];
		printf("e3 %s error=%s\n", name, cb.error ? cb.error.localizedDescription.UTF8String : "(nil)");
		fflush(stdout);
	};
	run_case("Store->DontCare after init", 1);
	run_case("Store->Store after init", 2);
	run_case("Store untouched", 0);
	return 0;
}

// ---------------- e4: memoryless ----------------
static int mode_e4()
{
	id<MTLDevice> dev = get_device();
	id<MTLCommandQueue> q = [dev newCommandQueue];
	NSString* vsrc = @"#include <metal_stdlib>\nusing namespace metal;\nvertex float4 v(uint i [[vertex_id]]) { float2 p = float2(float(int(i&1)*2-1), float(int(i>>1&1)*2-1)); return float4(p,0,1); }\n";
	NSString* fsrc = @"#include <metal_stdlib>\nusing namespace metal;\nfragment float4 f() { return float4(1,0,0,1); }\n";
	id<MTLLibrary> vlib = [dev newLibraryWithSource:vsrc options:nil error:nil];
	id<MTLLibrary> flib = [dev newLibraryWithSource:fsrc options:nil error:nil];
	MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
	pd.vertexFunction = [vlib newFunctionWithName:@"v"];
	pd.fragmentFunction = [flib newFunctionWithName:@"f"];
	pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
	pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
	pd.rasterSampleCount = 4;
	id<MTLRenderPipelineState> ps = [dev newRenderPipelineStateWithDescriptor:pd error:nil];

	auto run = [&](const char* name, int storage_mode, int load_action, bool add_to_residency) {
		// memoryless via texture descriptor on a heap-less device texture:
		MTLTextureDescriptor* md = [MTLTextureDescriptor new];
		md.textureType = MTLTextureType2DMultisample;
		md.pixelFormat = MTLPixelFormatBGRA8Unorm;
		md.width = 4;
		md.height = 4;
		md.sampleCount = 4;
		md.storageMode = (MTLStorageMode)storage_mode;
		md.usage = MTLTextureUsageRenderTarget;
		id<MTLTexture> msaa = [dev newTextureWithDescriptor:md];
		id<MTLTexture> resolve = make_tex(dev, 4, 4, MTLPixelFormatBGRA8Unorm, MTLStorageModeShared);

		if (add_to_residency && !msaa)
		{
			printf("e4 %s no texture\n", name);
			return;
		}
		if (add_to_residency)
		{
			MTLResidencySetDescriptor* rd = [MTLResidencySetDescriptor new];
			id<MTLResidencySet> rs = [dev newResidencySetWithDescriptor:rd error:nil];
			[rs addAllocation:msaa];
			[rs commit];
			printf("e4 %s residency-ok\n", name);
			fflush(stdout);
		}

		MTLRenderPassDescriptor* d = [MTLRenderPassDescriptor new];
		MTLRenderPassColorAttachmentDescriptor* a = d.colorAttachments[0];
		a.texture = msaa;
		a.resolveTexture = resolve;
		a.loadAction = (MTLLoadAction)load_action;
		a.storeAction = MTLStoreActionMultisampleResolve;
		MTLTextureDescriptor* dd = [MTLTextureDescriptor new];
		dd.textureType = MTLTextureType2DMultisample;
		dd.pixelFormat = MTLPixelFormatDepth32Float;
		dd.width = 4;
		dd.height = 4;
		dd.sampleCount = 4;
		dd.storageMode = (MTLStorageMode)storage_mode;
		dd.usage = MTLTextureUsageRenderTarget;
		MTLRenderPassDepthAttachmentDescriptor* da = d.depthAttachment;
		da.texture = [dev newTextureWithDescriptor:dd];
		da.loadAction = (MTLLoadAction)load_action;
		da.storeAction = MTLStoreActionDontCare;

		id<MTLCommandBuffer> cb = [q commandBuffer];
		id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:d];
		[enc setRenderPipelineState:ps];
		[enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
		[enc endEncoding];
		[cb commit];
		[cb waitUntilCompleted];
		printf("e4 %s error=%s\n", name, cb.error ? cb.error.localizedDescription.UTF8String : "(nil)");
		fflush(stdout);
	};

	// storage_mode: MTLStorageModeMemoryless == 2
	run("memoryless clear+resolve", 2, MTLLoadActionClear, false);
	run("memoryless load colour", 2, MTLLoadActionLoad, false);
	run("memoryless in residency", 2, MTLLoadActionClear, true);
	return 0;
}

// ---------------- e5: wake latency ----------------
static int mode_e5()
{
	id<MTLDevice> dev = get_device();
	id<MTLCommandQueue> q = [dev newCommandQueue];
	auto ps = fill_pipeline(dev);
	id<MTLBuffer> out = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];

	auto measure = [&](const char* name, int method) {
		std::vector<double> samples;
		for (int i = 0; i < 100; i++)
		{
			id<MTLSharedEvent> ev = [dev newSharedEvent];
			id<MTLCommandBuffer> cb = [q commandBuffer];
			[cb encodeSignalEvent:ev value:1];
			id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
			[enc setComputePipelineState:ps];
			[enc setBuffer:out offset:0 atIndex:0];
			[enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
			[enc endEncoding];
			auto t0 = Clock::now();
			[cb commit];
			if (method == 0)
			{
				[ev waitUntilSignaledValue:1 timeoutMS:1000];
			}
			else if (method == 1)
			{
				while (ev.signaledValue < 1) usleep(50);
			}
			else
			{
				while (ev.signaledValue < 1) { }
			}
			auto t1 = Clock::now();
			(void)t0;
			samples.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
		}
		std::sort(samples.begin(), samples.end());
		auto pct = [&](double p) { return samples[std::min<usz>(samples.size() - 1, (usz)(p * samples.size()))]; };
		printf("e5 %s p50=%.1fus p90=%.1fus p99=%.1fus max=%.1fus\n", name, pct(0.50), pct(0.90), pct(0.99), samples.back());
	};
	measure("waitUntilSignaledValue", 0);
	measure("poll usleep(50)", 1);
	measure("busy spin", 2);

	for (u32 tmo : { 1u, 5u, 20u, 100u })
	{
		id<MTLSharedEvent> ev = [dev newSharedEvent];
		auto t0 = Clock::now();
		BOOL ok = [ev waitUntilSignaledValue:1 timeoutMS:tmo];
		double el = ms_between(t0, Clock::now());
		printf("e5 timeout=%u returned=%d after=%.2fms\n", tmo, (int)ok, el);
	}
	return 0;
}

// ---------------- e6: out-of-bounds access ----------------
static int mode_e6(bool fragment)
{
	(void)fragment;
	id<MTLDevice> dev = get_device();
	id<MTLCommandQueue> q = [dev newCommandQueue];
	id<MTLBuffer> buf = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
	memset(buf.contents, 0, 4096);
	id<MTLBuffer> out = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];

	NSString* wsrc = @"kernel void w(device uchar* b [[buffer(0)]], device uint* o [[buffer(1)]], constant ulong& off [[buffer(2)]]) { device uchar* p = b + off; o[0] = *p; *p = 0xAB; }";
	NSString* rsrc = @"kernel void r(device uchar* b [[buffer(0)]], device uint* o [[buffer(1)]], constant ulong& off [[buffer(2)]]) { o[0] = *(b + off); }";
	id<MTLComputePipelineState> wps, rps;
	{
		id<MTLLibrary> wl = [dev newLibraryWithSource:wsrc options:nil error:nil];
		id<MTLLibrary> rl = [dev newLibraryWithSource:rsrc options:nil error:nil];
		if (!wl || !rl) { printf("e6 lib failed\n"); return 2; }
		wps = [dev newComputePipelineStateWithFunction:[wl newFunctionWithName:@"w"] error:nil];
		rps = [dev newComputePipelineStateWithFunction:[rl newFunctionWithName:@"r"] error:nil];
	}

	const uint64_t offsets[] = { 0, 4096, 16384, 1ull << 30, 1ull << 34, 1ull << 38 };
	for (uint64_t off : offsets)
	{
		memset(out.contents, 0, 16);
		memset(buf.contents, 0, 4096);
		uint64_t offv = off;
		// Write dispatch (records the pre-read in out[0]).
		id<MTLCommandBuffer> cbw = [q commandBuffer];
		id<MTLComputeCommandEncoder> wenc = [cbw computeCommandEncoder];
		[wenc setComputePipelineState:wps];
		[wenc setBuffer:buf offset:0 atIndex:0];
		[wenc setBuffer:out offset:0 atIndex:1];
		[wenc setBytes:&offv length:sizeof(offv) atIndex:2];
		[wenc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
		[wenc endEncoding];
		[cbw commit];
		[cbw waitUntilCompleted];
		uint32_t pre = ((uint32_t*)out.contents)[0];

		// Separate read dispatch in a fresh command buffer.
		memset(out.contents, 0, 16);
		id<MTLCommandBuffer> cbr = [q commandBuffer];
		id<MTLComputeCommandEncoder> renc = [cbr computeCommandEncoder];
		[renc setComputePipelineState:rps];
		[renc setBuffer:buf offset:0 atIndex:0];
		[renc setBuffer:out offset:0 atIndex:1];
		[renc setBytes:&offv length:sizeof(offv) atIndex:2];
		[renc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
		[renc endEncoding];
		[cbr commit];
		[cbr waitUntilCompleted];
		uint32_t post = ((uint32_t*)out.contents)[0];
		printf("e6 off=%llu pre_read=%u post_read=%u werr=%s rerr=%s\n",
			(unsigned long long)off, pre, post,
			cbw.error ? cbw.error.localizedDescription.UTF8String : "(nil)",
			cbr.error ? cbr.error.localizedDescription.UTF8String : "(nil)");
		fflush(stdout);
	}
	return 0;
}

// ---------------- e7: hang scenarios (one per process) ----------------
static NSString* hang_src(bool compute, bool infinite)
{
	const char* loop = infinite ? "for (uint i = 0;; i++)" : "for (uint i = 0; i < n; i++)";
	if (compute)
	{
		return [NSString stringWithFormat:@"#include <metal_stdlib>\nusing namespace metal;\nkernel void h(device atomic_uint* o [[buffer(0)]], constant uint& n [[buffer(1)]]) { uint x = 0; %s { x = (x * 2654435761u) ^ (x >> 13) + i; atomic_fetch_add_explicit(o, x, memory_order_relaxed); } atomic_store_explicit(o, x, memory_order_relaxed); }", loop];
	}
	return [NSString stringWithFormat:@"#include <metal_stdlib>\nusing namespace metal;\nvertex float4 v(uint i [[vertex_id]]) { float2 p = float2(float(int(i&1)*4-1), float(int((i>>1)&1)*4-1)); return float4(p,0,1); }\n"
		@"fragment float4 f(device atomic_uint* o [[buffer(0)]], constant uint& n [[buffer(1)]]) { atomic_store_explicit(o, 777u, memory_order_relaxed); uint x = 0; %s { x = (x * 2654435761u) ^ (x >> 13) + i; atomic_fetch_add_explicit(o, x, memory_order_relaxed); } atomic_store_explicit(o, x, memory_order_relaxed); return float4(0); }", loop];
}

static uint hang_count(double seconds)
{
	return (uint)(seconds * 3.75e7);
}

static int mode_e7(const char* scenario)
{
	id<MTLDevice> dev = get_device();
	id<MTLCommandQueue> q = [dev newCommandQueue];
	id<MTLBuffer> out = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];

	auto run_cb = [&](id<MTLCommandBuffer> cb, const char* tag) {
		__block NSString* err = nil;
		__block long code = -999;
		__block NSString* under = nil;
		auto t0 = Clock::now();
		[cb addCompletedHandler:^(id<MTLCommandBuffer> c) {
			if (c.error)
			{
				err = c.error.localizedDescription;
				code = c.error.code;
				NSError* u = c.error.userInfo[NSUnderlyingErrorKey];
				under = u ? u.localizedDescription : nil;
			}
		}];
		[cb commit];
		[cb waitUntilCompleted];
		double el = ms_between(t0, Clock::now());
		printf("e7 %s %s after=%.1fms out0=%u code=%ld err=%s under=%s\n", scenario, tag, el, *(uint32_t*)out.contents, code,
			err ? err.UTF8String : "(nil)", under ? under.UTF8String : "(nil)");
		fflush(stdout);
	};

	auto make_frag_cb = [&](id<MTLCommandQueue> queue, double seconds, int draws) {
		NSError* liberr = nil;
		NSString* src = hang_src(false, seconds > 30.0);
		uint count = hang_count(seconds);
		printf("e7 frag count=%u\n", count); fflush(stdout);
		id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&liberr];
		if (!lib) printf("e7 frag lib failed: %s\n", liberr.localizedDescription.UTF8String);
		MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
		pd.vertexFunction = [lib newFunctionWithName:@"v"];
		pd.fragmentFunction = [lib newFunctionWithName:@"f"];
		pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
		id<MTLRenderPipelineState> ps = [dev newRenderPipelineStateWithDescriptor:pd error:&liberr];
		if (!ps) printf("e7 frag pipeline failed: %s\n", liberr.localizedDescription.UTF8String);
		id<MTLTexture> tex = make_tex(dev, 4, 4, MTLPixelFormatBGRA8Unorm, MTLStorageModePrivate);
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		MTLRenderPassDescriptor* rd = [MTLRenderPassDescriptor new];
		rd.colorAttachments[0].texture = tex;
		rd.colorAttachments[0].loadAction = MTLLoadActionClear;
		rd.colorAttachments[0].storeAction = MTLStoreActionStore;
		printf("e7 fragcb tex=%p ps=%p cb=%p\n", tex, ps, cb); fflush(stdout);
		id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rd];
		printf("e7 fragcb enc=%p\n", enc); fflush(stdout);
		[enc setRenderPipelineState:ps];
		[enc setFragmentBuffer:out offset:0 atIndex:0];
		[enc setFragmentBytes:&count length:sizeof(count) atIndex:1];
		for (int i = 0; i < draws; i++) [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
		[enc endEncoding];
		return cb;
	};

	auto make_compute_cb = [&](id<MTLCommandQueue> queue, double seconds) {
		NSError* liberr = nil;
		NSString* src = hang_src(true, seconds > 30.0);
		uint count = hang_count(seconds);
		id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&liberr];
		if (!lib) printf("e7 compute lib failed: %s\n", liberr.localizedDescription.UTF8String);
		id<MTLComputePipelineState> ps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"h"] error:nil];
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
		[enc setComputePipelineState:ps];
		[enc setBuffer:out offset:0 atIndex:0];
		[enc setBytes:&count length:sizeof(count) atIndex:1];
		[enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
		[enc endEncoding];
		return cb;
	};

	auto trivial = [&](id<MTLCommandQueue> queue) {
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
		[enc endEncoding];
		return cb;
	};

	if (!strcmp(scenario, "inf_frag") || !strcmp(scenario, "finite_frag"))
	{
		bool inf = !strcmp(scenario, "inf_frag");
		run_cb(make_frag_cb(q, inf ? 60.0 : 0.056, 1), "hang");
		run_cb(trivial(q), "trivial-after");
	}
	else if (!strcmp(scenario, "finite_compute"))
	{
		run_cb(make_compute_cb(q, 0.056), "finite");
	}
	else if (!strcmp(scenario, "inf_compute"))
	{
		run_cb(make_compute_cb(q, 120.0), "hang");
		run_cb(trivial(q), "trivial-after");
	}
	else if (!strcmp(scenario, "two_hangs"))
	{
		run_cb(make_frag_cb(q, 60.0, 1), "hang1");
		run_cb(make_frag_cb(q, 60.0, 1), "hang2");
		run_cb(trivial(q), "trivial-after2");
		id<MTLCommandQueue> q2 = [dev newCommandQueue];
		run_cb(trivial(q2), "fresh-queue");
	}
	else if (!strcmp(scenario, "many_draws"))
	{
		run_cb(make_frag_cb(q, 0.0035, 400), "400-draws");
	}
	else
	{
		printf("unknown e7 scenario\n");
		return 2;
	}
	printf("e7 %s done\n", scenario);
	fflush(stdout);
	return 0;
}

// ---------------- e8: QoS vs SCHED_RR ----------------
static int mode_e8()
{
	auto report = [](const char* name) {
		pthread_t self = pthread_self();
		qos_class_t qos = QOS_CLASS_UNSPECIFIED;
		pthread_get_qos_class_np(self, &qos, nullptr);
		struct sched_param sp {};
		int policy = -1;
		pthread_getschedparam(self, &policy, &sp);
		printf("e8 %-28s qos=%u policy=%d prio=%d\n", name, (unsigned)qos, policy, sp.sched_priority);
		fflush(stdout);
	};
	report("default");
	if (pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0) == 0) report("after UI qos");
	else printf("e8 set UI qos failed\n");

	// Child: QoS then RR.
	std::thread child([&]() {
		pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
		report("child QoS only");
		struct sched_param sp {};
		sp.sched_priority = 99;
		int rc = pthread_setschedparam(pthread_self(), SCHED_RR, &sp);
		printf("e8 child setschedparam RR/99 rc=%d\n", rc);
		report("child after RR");
	});
	child.join();

	printf("e8 sched_get_priority_max(RR)=%d\n", sched_get_priority_max(SCHED_RR));
	return 0;
}

// ---------------- e11: empty-stage barrier drop ----------------
static int mode_e11(int iterations)
{
	(void)iterations;
	printf("e11 SKIPPED: needs MTL4 argument-table encoders (barrierAfterStages exists only there); classic encoders have no equivalent empty-pass barrier to test\n");
	return 0;
}

// ---------------- e12: opaque layer A/B ----------------
static int mode_e12()
{
	id<MTLDevice> dev = get_device();
	id<MTLCommandQueue> q = [dev newCommandQueue];
	auto ps = fill_pipeline(dev);
	id<MTLBuffer> out = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];

	for (int opaque = 1; opaque >= 0; opaque--)
	{
		NSWindow* win = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 64, 64)
			styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
		CAMetalLayer* layer = [CAMetalLayer layer];
		layer.device = dev;
		layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
		layer.framebufferOnly = YES;
		layer.opaque = opaque != 0;
		win.contentView.layer = layer;
		[win orderOut:nil];

		int nil_drawables = 0, errors = 0;
		auto t0 = Clock::now();
		for (int i = 0; i < 300; i++)
		{
			id<CAMetalDrawable> drawable = [layer nextDrawable];
			if (!drawable) { nil_drawables++; continue; }
			id<MTLCommandBuffer> cb = [q commandBuffer];
			id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
			[enc setComputePipelineState:ps];
			[enc setBuffer:out offset:0 atIndex:0];
			[enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
			[enc endEncoding];
			[cb presentDrawable:drawable];
			[cb commit];
			[cb waitUntilCompleted];
			if (cb.error) errors++;
		}
		double el = ms_between(t0, Clock::now());
		printf("e12 opaque=%d frames=300 nil=%d errors=%d total=%.1fms avg=%.3fms/frame\n",
			opaque, nil_drawables, errors, el, el / 300.0);
		fflush(stdout);
		[win close];
	}
	return 0;
}

// ---------------- e13: residency churn race ----------------
static int mode_e13()
{
	id<MTLDevice> dev = get_device();
	id<MTLCommandQueue> q = [dev newCommandQueue];
	MTLHeapDescriptor* hd = [MTLHeapDescriptor new];
	hd.size = 64ull << 20;
	hd.type = MTLHeapTypePlacement;
	hd.storageMode = MTLStorageModePrivate;
	id<MTLHeap> heap = [dev newHeapWithDescriptor:hd];
	id<MTLBuffer> buf = [heap newBufferWithLength:1 << 20 options:MTLResourceStorageModePrivate];

	MTLResidencySetDescriptor* rd = [MTLResidencySetDescriptor new];
	id<MTLResidencySet> rs = [dev newResidencySetWithDescriptor:rd error:nil];
	[rs addAllocation:heap];
	[rs commit];
	[rs requestResidency];

	auto ps = fill_pipeline(dev);
	id<MTLBuffer> out = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];

	std::atomic<bool> stop{false};
	std::atomic<int> errors{0};
	std::thread churn([&]() {
		while (!stop.load())
		{
			[rs addAllocation:buf];
			[rs commit];
			[rs removeAllocation:buf];
			[rs commit];
			[rs addAllocation:buf];
			[rs commit];
		}
	});
	int done = 0;
	for (int i = 0; i < 500; i++)
	{
		id<MTLCommandBuffer> cb = [q commandBuffer];
		id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
		[enc setComputePipelineState:ps];
		[enc setBuffer:out offset:0 atIndex:0];
		[enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
		[enc endEncoding];
		[cb commit];
		[cb waitUntilCompleted];
		if (cb.error) errors++;
		else done++;
	}
	stop.store(true);
	churn.join();
	[rs requestResidency];
	printf("e13 commits_ok=%d errors=%d\n", done, errors.load());
	return errors.load() ? 1 : 0;
}

// ---------------- e14: NaN under math modes ----------------
static int mode_e14()
{
	id<MTLDevice> dev = get_device();
	id<MTLCommandQueue> q = [dev newCommandQueue];
	NSString* src = @"#include <metal_stdlib>\nusing namespace metal;\n"
		@"kernel void k(device uint* o [[buffer(0)]]) {"
		@" float nanv = as_type<float>(0x7fc00000u);"
		@" float p = nanv * 0.0f;"
		@" float c = (0.0f < fabs(nanv)) ? 1.0f : 2.0f;"
		@" bool isn = isnan(nanv);"
		@" o[0] = as_type<uint>(p); o[1] = as_type<uint>(c); o[2] = isn ? 1u : 0u;"
		@" float d = 1.0f / 0.0f; o[3] = as_type<uint>(d); }";
	for (int mode_i = 0; mode_i < 3; mode_i++)
	{
		MTLCompileOptions* opts = [MTLCompileOptions new];
		opts.mathMode = mode_i == 0 ? MTLMathModeSafe : mode_i == 1 ? MTLMathModeRelaxed : MTLMathModeFast;
		id<MTLLibrary> lib = [dev newLibraryWithSource:src options:opts error:nil];
		if (!lib) { printf("e14 lib failed mode=%d\n", mode_i); continue; }
		id<MTLComputePipelineState> ps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k"] error:nil];
		id<MTLBuffer> out = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
		memset(out.contents, 0, 16);
		id<MTLCommandBuffer> cb = [q commandBuffer];
		id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
		[enc setComputePipelineState:ps];
		[enc setBuffer:out offset:0 atIndex:0];
		[enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
		[enc endEncoding];
		[cb commit];
		[cb waitUntilCompleted];
		uint32_t* o = (uint32_t*)out.contents;
		const char* names[] = { "safe", "relaxed", "fast" };
		printf("e14 %s nan*0=0x%08x cmp=%u isnan=%u 1/0=0x%08x error=%s\n", names[mode_i], o[0], o[1], o[2], o[3],
			cb.error ? cb.error.localizedDescription.UTF8String : "(nil)");
	}
	return 0;
}

// ---------------- e15: sRGB view of a swizzled view ----------------
static int mode_e15()
{
	id<MTLDevice> dev = get_device();
	id<MTLCommandQueue> q = [dev newCommandQueue];
	// Texture with distinct per-channel bytes: R=10,G=80,B=160,A=255 (BGRA memory).
	id<MTLTexture> tex = make_tex(dev, 1, 1, MTLPixelFormatBGRA8Unorm, MTLStorageModeShared);
	{
		MTLRegion region = MTLRegionMake2D(0, 0, 1, 1);
		uint8_t px[4] = { 160, 80, 10, 255 }; // B,G,R,A in memory
		[tex replaceRegion:region mipmapLevel:0 withBytes:px bytesPerRow:4];
	}
	// Swizzled view: swap R and B channels (red<->blue) relative to the texture.
	MTLPixelFormat swizzled_fmt = MTLPixelFormatBGRA8Unorm;
	id<MTLTexture> swizzled = [tex newTextureViewWithPixelFormat:swizzled_fmt
		textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1)
		swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue, MTLTextureSwizzleGreen, MTLTextureSwizzleRed, MTLTextureSwizzleAlpha)];
	if (!swizzled) { printf("e15 swizzle view failed\n"); return 2; }
	// sRGB format view of the swizzled view (identity swizzle on the second view).
	id<MTLTexture> srgb_view = [swizzled newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB];
	if (!srgb_view) { printf("e15 srgb view failed\n"); return 2; }

	NSString* src = @"#include <metal_stdlib>\nusing namespace metal;\n"
		@"kernel void k(texture2d<float> t [[texture(0)]], device uint* o [[buffer(0)]]) {"
		@" float4 v = t.read(0); o[0] = pack_float4x8(v); } uint pack_float4x8(float4 v) { return 0; }";
	// pack helper above is wrong; use direct component capture instead:
	src = @"#include <metal_stdlib>\nusing namespace metal;\n"
		@"kernel void k(texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]], device float* o [[buffer(0)]]) {"
		@" float4 v = t.sample(s, float2(0)); o[0]=v.x; o[1]=v.y; o[2]=v.z; o[3]=v.w; }";
	id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:nil];
	if (!lib) { printf("e15 lib failed\n"); return 2; }
	id<MTLFunction> fn = [lib newFunctionWithName:@"k"];
	id<MTLComputePipelineState> ps = [dev newComputePipelineStateWithFunction:fn error:nil];
	// samplerless read path: float4 textures sampled with sampler; use read via texture2d<float> sample needs sampler.
	MTLSamplerDescriptor* sd = [MTLSamplerDescriptor new];
	sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterNearest;
	id<MTLSamplerState> samp = [dev newSamplerStateWithDescriptor:sd];

	auto sample = [&](id<MTLTexture> t, const char* name) {
		id<MTLBuffer> out = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
		memset(out.contents, 0, 16);
		id<MTLCommandBuffer> cb = [q commandBuffer];
		id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
		[enc setComputePipelineState:ps];
		[enc setTexture:t atIndex:0];
		[enc setSamplerState:samp atIndex:0];
		[enc setBuffer:out offset:0 atIndex:0];
		[enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
		[enc endEncoding];
		[cb commit];
		[cb waitUntilCompleted];
		float* o = (float*)out.contents;
		printf("e15 %-22s r=%.3f g=%.3f b=%.3f a=%.3f error=%s\n", name, o[0], o[1], o[2], o[3],
			cb.error ? cb.error.localizedDescription.UTF8String : "(nil)");
	};

	// Expected raw: R=10/255=0.039 (sRGB-decoded ~0.0035 if srgb), etc.
	sample(tex, "base texture");
	sample(swizzled, "swizzled (R<->B)");
	sample(srgb_view, "srgb of swizzled");
	return 0;
}

// ---------------- e16: stencil-only view without PixelFormatView ----------------
static int mode_e16()
{
	id<MTLDevice> dev = get_device();
	MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8 width:4 height:4 mipmapped:NO];
	d.storageMode = MTLStorageModePrivate;
	d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	// Deliberately no PixelFormatView usage bit.
	id<MTLTexture> tex = [dev newTextureWithDescriptor:d];
	if (!tex) { printf("e16 texture failed\n"); return 2; }
	printf("e16 created WithoutPixelFormatView\n");
	fflush(stdout);
	@try {
		id<MTLTexture> view = [tex newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8];
		printf("e16 X32_Stencil8 view=%s\n", view ? "ok" : "nil");
		fflush(stdout);
	} @catch (NSException* e) {
		printf("e16 exception: %s\n", e.reason.UTF8String);
	}
	printf("e16 done (validation run decides)\n");
	return 0;
}

int main(int argc, char** argv)
{
	@autoreleasepool
	{
		if (argc < 2)
		{
			fprintf(stderr, "modes: info e1 e2 e3 e4 e5 e6 e7 e8 e11 e12 e13 e14 e15 e16\n");
			return 2;
		}
		const char* mode = argv[1];
		if (!strcmp(mode, "info")) return mode_info();
		if (!strcmp(mode, "e1")) return mode_e1(argc > 2 ? argv[2] : "shared", argc > 3 ? atof(argv[3]) : 1.0);
		if (!strcmp(mode, "e2")) return mode_e2(argc > 2 ? (usz)atoll(argv[2]) : 256, argc > 3 && !strcmp(argv[3], "pressure"));
		if (!strcmp(mode, "e3")) return mode_e3();
		if (!strcmp(mode, "e4")) return mode_e4();
		if (!strcmp(mode, "e5")) return mode_e5();
		if (!strcmp(mode, "e6")) return mode_e6(argc > 2 && !strcmp(argv[2], "fragment"));
		if (!strcmp(mode, "e7")) return mode_e7(argc > 2 ? argv[2] : "inf_frag");
		if (!strcmp(mode, "e8")) return mode_e8();
		if (!strcmp(mode, "e11")) return mode_e11(argc > 2 ? atoi(argv[2]) : 1000);
		if (!strcmp(mode, "e12")) return mode_e12();
		if (!strcmp(mode, "e13")) return mode_e13();
		if (!strcmp(mode, "e14")) return mode_e14();
		if (!strcmp(mode, "e15")) return mode_e15();
		if (!strcmp(mode, "e16")) return mode_e16();
		fprintf(stderr, "unknown mode %s\n", mode);
		return 2;
	}
}
