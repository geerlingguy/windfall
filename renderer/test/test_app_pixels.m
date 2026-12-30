// SPDX-License-Identifier: GPL-3.0-or-later
// Samplers in pixel coordinates (coord::pixel) in a fragment function and a kernel, on textures of four formats
// with one mip level and with several.
// Build: clang -fobjc-arc -framework Metal -framework Foundation test_app_pixels.m -o test_app_pixels
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static NSString *src = @"#include <metal_stdlib>\nusing namespace metal;\n"
"constexpr sampler point(address::clamp_to_edge, filter::nearest, coord::pixel);\n"
"constexpr sampler smooth(address::clamp_to_edge, filter::linear, coord::pixel);\n"
"struct V { float4 p [[position]]; };\n"
"vertex V v(uint i [[vertex_id]]) { return {float4(float2((i << 1) & 2, i & 2) * 2 - 1, 0, 1)}; }\n"
"float read(texture2d<float> t, float2 p, int kind) { \n"
"  return kind == 0 ? t.sample(point, float2(int2(p))).r : kind == 2 ? t.sample(smooth, float2(int2(p)) + 1, level(0)).r : t.sample(point, float2(int2(p)), level(0)).r; }\n"
"fragment float4 f(V i [[stage_in]], texture2d<float> t [[texture(0)]], constant int &kind [[buffer(0)]]) { return read(t, i.p.xy, kind); }\n"
"kernel void k(texture2d<float> t [[texture(0)]], texture2d<float, access::write> o [[texture(1)]], constant int &kind [[buffer(0)]], uint2 p [[thread_position_in_grid]]) { o.write(read(t, float2(p), kind), p); }\n";
int main(void) { @autoreleasepool {
  id<MTLDevice> d = nil; const char *want = getenv("DEVICE");
  for (id<MTLDevice> x in MTLCopyAllDevices()) if (!want || strstr(class_getName([x class]), want)) { d = x; break; }
  if (!d) { puts("no device"); return 2; }
  NSError *e = nil; id<MTLLibrary> l = [d newLibraryWithSource:src options:nil error:&e]; if (!l) { puts(e.description.UTF8String); return 2; }
  MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new]; pd.vertexFunction = [l newFunctionWithName:@"v"]; pd.fragmentFunction = [l newFunctionWithName:@"f"]; pd.colorAttachments[0].pixelFormat = MTLPixelFormatR32Float;
  id<MTLRenderPipelineState> rp = [d newRenderPipelineStateWithDescriptor:pd error:&e]; id<MTLComputePipelineState> kp = [d newComputePipelineStateWithFunction:[l newFunctionWithName:@"k"] error:&e];
  if (!rp || !kp) { puts(e.description.UTF8String); return 2; }
  id<MTLCommandQueue> q = [d newCommandQueue]; const int N = 64; int bad = 0;
  const char *names[] = {"no level given", "level 0", "linear, level 0"};
  const struct { MTLPixelFormat f; int bytes; const char *name; } formats[] = {{MTLPixelFormatR32Float, 4, "R32Float"}, {MTLPixelFormatRGBA16Float, 8, "RGBA16Float"}, {MTLPixelFormatRGBA8Unorm, 4, "RGBA8Unorm"}, {MTLPixelFormatRG16Unorm, 4, "RG16Unorm"}};
  for (int f = 0; f < 4; f++) for (int mips = 1; mips <= 4; mips += 3) for (int kind = 0; kind < 3; kind++) for (int stage = 0; stage < 2; stage++) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:formats[f].f width:N height:N mipmapped:NO]; td.mipmapLevelCount = mips;
    td.usage = MTLTextureUsageShaderRead; id<MTLTexture> t = [d newTextureWithDescriptor:td];
    for (int m = 0; m < mips; m++) { int n = N >> m, k = formats[f].bytes; uint8_t *a = calloc(n * n, k);
      for (int i = 0; i < n * n; i++) { float z = m ? (240 + m) / 255.0f : (i % N * 2 + i / N) / 255.0f; void *to = a + i * k; /* 189 at most in level 0 */
        if (f == 0) memcpy(to, &z, 4); else if (f == 1) memcpy(to, &(_Float16){z}, 2); else if (f == 2) *(uint8_t *)to = lrintf(z * 255); else *(uint16_t *)to = lrintf(z * 65535); }
      [t replaceRegion:MTLRegionMake2D(0, 0, n, n) mipmapLevel:m withBytes:a bytesPerRow:n * k]; free(a); }
    td.pixelFormat = MTLPixelFormatR32Float; td.mipmapLevelCount = 1; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite; id<MTLTexture> o = [d newTextureWithDescriptor:td];
    id<MTLBuffer> b = [d newBufferWithLength:N * N * 4 options:0]; id<MTLCommandBuffer> c = [q commandBuffer];
    if (stage == 0) { MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor new]; r.colorAttachments[0].texture = o; r.colorAttachments[0].loadAction = MTLLoadActionClear; r.colorAttachments[0].storeAction = MTLStoreActionStore;
      id<MTLRenderCommandEncoder> x = [c renderCommandEncoderWithDescriptor:r]; [x setRenderPipelineState:rp]; [x setFragmentTexture:t atIndex:0]; [x setFragmentBytes:&kind length:4 atIndex:0]; [x drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [x endEncoding]; }
    else { id<MTLComputeCommandEncoder> x = [c computeCommandEncoder]; [x setComputePipelineState:kp]; [x setTexture:t atIndex:0]; [x setTexture:o atIndex:1]; [x setBytes:&kind length:4 atIndex:0]; [x dispatchThreads:MTLSizeMake(N, N, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [x endEncoding]; }
    id<MTLBlitCommandEncoder> x = [c blitCommandEncoder]; [x copyFromTexture:o sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(N, N, 1) toBuffer:b destinationOffset:0 destinationBytesPerRow:N * 4 destinationBytesPerImage:N * N * 4]; [x endEncoding]; [c commit]; [c waitUntilCompleted];
    const float *a = b.contents; int wrong = 0, at = -1;
    for (int y = 0; y < N - (kind == 2); y++) for (int i = 0; i < N - (kind == 2); i++) { float ex = (i * 2 + y + (kind == 2 ? 1.5f : 0)) / 255; if (fabsf(a[y * N + i] - ex) > 0.001f) { wrong++; if (at < 0) at = y * N + i; } }
    printf("%s %s, %s, %d mip levels, %s", wrong ? "FAIL" : "PASS", formats[f].name, stage ? "kernel" : "fragment", mips, names[kind]); if (wrong) printf(": %d wrong, first at %d: %g", wrong, at, a[at]); puts(""); bad += wrong != 0; }
  puts(bad ? "FAILED" : "all right"); return bad != 0; } }
