#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cstdio>
int main() {
 @autoreleasepool {
  id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
  NSString* src = @"#include <metal_stdlib>\nusing namespace metal;\nvertex float4 v(uint i [[vertex_id]]) { float2 p = float2(float(int(i&1)*4-1), float(int((i>>1)&1)*4-1)); return float4(p,0,1); }\nfragment float4 f(device const uint* t [[buffer(0)]], constant uint& n [[buffer(1)]]) { uint x = 0; for (uint i = 0; i < n; i++) { x = t[(x ^ i) & 0xFFFFFu] + i; } return float4(float(x & 0xffu) * (1.0/255.0), 0, 0, 1); }";
  NSError* err = nil;
  id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
  if (!lib) { printf("lib fail: %s\n", err.localizedDescription.UTF8String); return 2; }
  MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
  pd.vertexFunction = [lib newFunctionWithName:@"v"];
  pd.fragmentFunction = [lib newFunctionWithName:@"f"];
  pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
  id<MTLRenderPipelineState> ps = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
  if (!ps) { printf("ps fail: %s\n", err.localizedDescription.UTF8String); return 2; }
  MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:4 height:4 mipmapped:NO];
  td.storageMode = MTLStorageModeShared;
  td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
  id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
  id<MTLCommandQueue> q = [dev newCommandQueue];
  id<MTLCommandBuffer> cb = [q commandBuffer];
  MTLRenderPassDescriptor* rd = [MTLRenderPassDescriptor new];
  rd.colorAttachments[0].texture = tex;
  rd.colorAttachments[0].loadAction = MTLLoadActionClear;
  rd.colorAttachments[0].clearColor = MTLClearColorMake(0,0,1,1);
  rd.colorAttachments[0].storeAction = MTLStoreActionStore;
  id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rd];
  [enc setRenderPipelineState:ps];
  id<MTLBuffer> ob = [dev newBufferWithLength:(1u<<20)*4 options:MTLResourceStorageModeShared];
  { uint32_t* tp = (uint32_t*)ob.contents; uint32_t s = 12345; for (int i = 0; i < (1<<20); i++) { s = s * 2654435761u ^ (s >> 13); tp[i] = s; } }
  uint nv = 420000000u;
  [enc setFragmentBuffer:ob offset:0 atIndex:0];
  [enc setFragmentBytes:&nv length:sizeof(nv) atIndex:1];
  (void)ob;
  [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
  [enc endEncoding];
  [cb commit];
  [cb waitUntilCompleted];
  uint8_t px[4] = {0,0,0,0};
  [tex getBytes:px bytesPerRow:4 fromRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:0];
  printf("pixel BGRA = %u %u %u %u ob0=%u err=%s\n", px[0],px[1],px[2],px[3], *(uint32_t*)ob.contents, cb.error ? cb.error.localizedDescription.UTF8String : "(nil)");
  return 0;
 }
}
