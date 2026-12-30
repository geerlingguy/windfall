/*
 * SPDX-License-Identifier: MIT
 * The rules behind air-exact.patch, asked of Metal itself: a Mac's own device, or Windfall's in an app. Unpacked bytes and 16-bit
 * fields are the nearest floats, sinpi and tanpi are close and have their zeros and poles, a sampler's lowest level is kept in
 * steps of 1/64, and a sum over the SIMD group before a discard counts the pixels that are left. Those behind air-edges.patch: quad
 * operations at a target's edge, and a 1D array filled with 0 bytes per row. And samplers that come and go, for mesa-samplers.patch. It also says how far a linear depth
 * comparison is from weights in steps of 1/256 of a texel and a result in steps of 1/4080, which the renderer leaves to the card,
 * and how far BC5 texels are from the exact steps between their two ends, and from weights in steps of 1/64, as Apple has them.
 *   clang -O2 -fobjc-arc app_exact_mac.m -framework Foundation -framework Metal -o app_exact_mac && ./app_exact_mac
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static NSString *const source = @""
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct Out { float4 u8, s8, u16, pi, at; };\n"
    "kernel void numbers(device Out *o [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
    "    const float x = float(int(i) - 32768) / 4096;\n"
    "    o[i].u8 = unpack_unorm4x8_to_float(i | i << 16), o[i].s8 = unpack_snorm4x8_to_float(i | i << 16);\n"
    "    o[i].u16 = float4(unpack_unorm2x16_to_float(i | i << 16).x, unpack_snorm2x16_to_float(i | i << 16).x, 0, 0);\n"
    "    o[i].pi = float4(precise::sinpi(x), precise::tanpi(x), fast::sinpi(x), fast::tanpi(x));\n"
    "    const float2 v = float2(int(i & 255) - 128, int(i >> 8) - 128) / 16;\n"
    "    o[i].at = float4(precise::atan2(v.y, v.x), fast::atan2(v.y, v.x), 0, 0);\n"
    "}\n"
    "kernel void compared(device float *o [[buffer(0)]], depth2d<float> t [[texture(0)]], uint i [[thread_position_in_grid]]) {\n"
    "    constexpr sampler s(filter::linear, compare_func::less, address::clamp_to_edge);\n"
    "    o[i] = t.sample_compare(s, float2((i % 256) + 0.5f, (i / 256) + 0.5f) / 256, 0.5f, level(0));\n"
    "}\n"
    "kernel void blocks(device float4 *o [[buffer(0)]], texture2d<float> u [[texture(0)]], texture2d<float> s [[texture(1)]],\n"
    "                   uint2 p [[thread_position_in_grid]]) {\n"
    "    constexpr sampler n(coord::pixel);\n"
    "    o[p.y * 1024 + p.x] = float4(u.read(p).rg, s.read(p).rg);\n"
    "    o[p.y * 1024 + p.x + 65536] = float4(u.sample(n, float2(p) + 0.5f, level(0)).rg, s.sample(n, float2(p) + 0.5f, level(0)).rg);\n"
    "}\n"
    /* the same kernel with three samplers in four orders */
    "#define CHOSEN(n) kernel void chosen##n(device float4 *o [[buffer(0)]], constant uint &i [[buffer(1)]], texture2d<float> t [[texture(0)]]) {\\\n"
    "    constexpr sampler a(mip_filter::nearest, lod_clamp(float(n % 4), 15.0f)), b(mip_filter::nearest, lod_clamp(float((n + 1) % 4), 15.0f)),\\\n"
    "                      c(mip_filter::nearest, lod_clamp(float((n + 2) % 4), 15.0f));\\\n"
    "    const float2 p(0.5f);\\\n"
    "    o[i] = float4(t.sample(a, p, level(0)).r, t.sample(b, p, level(0)).r, t.sample(c, p, level(0)).r, 0);\\\n"
    "}\n"
    "CHOSEN(0) CHOSEN(1) CHOSEN(2) CHOSEN(3)\n"
    "vertex float4 corner(uint i [[vertex_id]]) { return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1); }\n"
    "fragment float4 left(float4 p [[position]]) {\n"
    "    const float n = simd_sum(1.0f);\n"
    "    if (uint(p.x) & 1) discard_fragment();\n"
    "    return float4(n / 255, simd_sum(1.0f) / 255, 0, 1);\n"
    "}\n"
    "fragment float4 edges(float4 p [[position]]) {\n"
    "    const float x = uint(p.x) + 64 * uint(p.y);\n"
    "    return float4(quad_shuffle_rotate_up(x, ushort(1)), quad_shuffle_and_fill_down(x, x + 10000, ushort(2)), 0, 1);\n"
    "}\n"
    "kernel void lines(device float4 *o [[buffer(0)]], texture1d_array<float> t [[texture(0)]], uint i [[thread_position_in_grid]]) {\n"
    "    constexpr sampler s(filter::nearest);\n"
    "    o[i] = t.sample(s, (i % 4 + 0.5f) / 4, i / 4);\n"
    "}\n"
    "fragment float4 level_of(texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return t.sample(s, float2(0.5)); }\n";

static int failed;
static void say(const char *what, long wrong, long of) {
    printf("%s: %ld of %ld wrong: %s\n", what, wrong, of, wrong ? "FAIL" : "PASS");
    failed |= wrong != 0;
}
static double steps(float got, double want) { /* how far off, in steps of the wanted float */
    return want ? fabs(got - want) / fabs(nextafterf((float)want, INFINITY) - (float)want) : got ? INFINITY : 0;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) return fprintf(stderr, "no Metal device\n"), 2;
        printf("device: %s\n", dev.name.UTF8String);
        NSError *error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:source options:nil error:&error];
        if (!lib) return fprintf(stderr, "%s\n", error.description.UTF8String), 2;
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        id<MTLBuffer> out = [dev newBufferWithLength:65536 * 80 options:MTLResourceStorageModeShared];
        id<MTLBuffer> sums = [dev newBufferWithLength:65536 * 4 options:MTLResourceStorageModeShared];
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:2 height:2 mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> depth = [dev newTextureWithDescriptor:dd];
        id<MTLBuffer> four = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared];
        float *f = four.contents;
        f[0] = 1, f[1] = 0, f[64] = 0, f[65] = 1; /* 0.5 is less than two of the four texels */
        MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:48 mipmapped:NO];
        cd.usage = MTLTextureUsageRenderTarget, cd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> target = [dev newTextureWithDescriptor:cd];
        MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:YES];
        md.usage = MTLTextureUsageShaderRead, md.storageMode = MTLStorageModeShared;
        id<MTLTexture> mips = [dev newTextureWithDescriptor:md];
        for (uint32_t l = 0; l < 4; l++) {
            uint8_t t[256];
            memset(t, (int)(10 + l), sizeof t);
            [mips replaceRegion:MTLRegionMake2D(0, 0, 8 >> l, 8 >> l) mipmapLevel:l withBytes:t bytesPerRow:(8 >> l) * 4];
        }

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        [b copyFromBuffer:four sourceOffset:0 sourceBytesPerRow:256 sourceBytesPerImage:512 sourceSize:MTLSizeMake(2, 2, 1)
                toTexture:depth destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [b endEncoding];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        for (NSString *name in @[@"numbers", @"compared"]) {
            id<MTLComputePipelineState> p = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:name] error:&error];
            if (!p) return fprintf(stderr, "%s\n", error.description.UTF8String), 2;
            [e setComputePipelineState:p];
            [e setBuffer:[name isEqual:@"numbers"] ? out : sums offset:0 atIndex:0];
            [e setTexture:depth atIndex:0];
            [e dispatchThreads:MTLSizeMake(65536, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        }
        /* 4,096 blocks of 4 x 4 texels, which have all eight steps between two ends */
        id<MTLTexture> bc[2] = {0};
        id<MTLBuffer> texels = [dev newBufferWithLength:2 * 65536 * 16 options:MTLResourceStorageModeShared];
        static uint8_t block[4096][16];
        for (uint32_t i = 0, seed = 1; i < 4096; i++)
            for (int c = 0; c < 2; c++) {
                uint8_t *q = block[i] + 8 * c;
                for (int k = 0; k < 2; k++) seed = seed * 1103515245 + 12345, q[k] = (uint8_t)(seed >> 16);
                uint64_t codes = 0;
                for (int t = 0; t < 16; t++) codes |= (uint64_t)(t & 7) << 3 * t;
                memcpy(q + 2, &codes, 6);
            }
        if (dev.supportsBCTextureCompression) {
            for (int k = 0; k < 2; k++) {
                MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:k ? MTLPixelFormatBC5_RGSnorm : MTLPixelFormatBC5_RGUnorm
                                                                                             width:1024 height:64 mipmapped:NO];
                t.usage = MTLTextureUsageShaderRead, t.storageMode = MTLStorageModeShared;
                bc[k] = [dev newTextureWithDescriptor:t];
                [bc[k] replaceRegion:MTLRegionMake2D(0, 0, 1024, 64) mipmapLevel:0 withBytes:block bytesPerRow:4096];
                [e setTexture:bc[k] atIndex:(NSUInteger)k];
            }
            id<MTLComputePipelineState> p = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"blocks"] error:&error];
            if (!p) return fprintf(stderr, "%s\n", error.description.UTF8String), 2;
            [e setComputePipelineState:p];
            [e setBuffer:texels offset:0 atIndex:0];
            [e dispatchThreads:MTLSizeMake(1024, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        }
        [e endEncoding];
        static const float low[3] = {0, 2.505f, 2.52f};
        id<MTLBuffer> pixels = [dev newBufferWithLength:3 * 256 * 48 options:MTLResourceStorageModeShared];
        for (int i = 0; i < 3; i++) { /* the discard, then the two samplers */
            MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
            rd.vertexFunction = [lib newFunctionWithName:@"corner"], rd.fragmentFunction = [lib newFunctionWithName:i ? @"level_of" : @"left"];
            rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:rd error:&error];
            if (!p) return fprintf(stderr, "%s\n", error.description.UTF8String), 2;
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.mipFilter = MTLSamplerMipFilterNearest, sd.lodMinClamp = low[i];
            MTLRenderPassDescriptor *pd = [MTLRenderPassDescriptor renderPassDescriptor];
            pd.colorAttachments[0].texture = target, pd.colorAttachments[0].loadAction = MTLLoadActionClear;
            pd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> r = [cb renderCommandEncoderWithDescriptor:pd];
            [r setRenderPipelineState:p];
            [r setFragmentTexture:mips atIndex:0];
            [r setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
            [r drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [r endEncoding];
            b = [cb blitCommandEncoder];
            [b copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(64, 48, 1)
                      toBuffer:pixels destinationOffset:(NSUInteger)i * 256 * 48 destinationBytesPerRow:256 destinationBytesPerImage:256 * 48];
            [b endEncoding];
        }
        /* a target whose last column and row have half a quad each */
        cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:7 height:5 mipmapped:NO];
        cd.usage = MTLTextureUsageRenderTarget, cd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> odd = [dev newTextureWithDescriptor:cd];
        id<MTLBuffer> cut = [dev newBufferWithLength:256 * 5 options:MTLResourceStorageModeShared];
        MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
        rd.vertexFunction = [lib newFunctionWithName:@"corner"], rd.fragmentFunction = [lib newFunctionWithName:@"edges"];
        rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
        id<MTLRenderPipelineState> rp = [dev newRenderPipelineStateWithDescriptor:rd error:&error];
        if (!rp) return fprintf(stderr, "%s\n", error.description.UTF8String), 2;
        MTLRenderPassDescriptor *pd = [MTLRenderPassDescriptor renderPassDescriptor];
        pd.colorAttachments[0].texture = odd, pd.colorAttachments[0].loadAction = MTLLoadActionClear;
        pd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> r = [cb renderCommandEncoderWithDescriptor:pd];
        [r setRenderPipelineState:rp];
        [r drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [r endEncoding];
        /* two lines of four texels, each from the buffer with 0 bytes per row */
        MTLTextureDescriptor *ld = [MTLTextureDescriptor new];
        ld.textureType = MTLTextureType1DArray, ld.pixelFormat = MTLPixelFormatRGBA32Float, ld.width = 4, ld.arrayLength = 2;
        ld.usage = MTLTextureUsageShaderRead, ld.storageMode = MTLStorageModePrivate;
        id<MTLTexture> line = [dev newTextureWithDescriptor:ld];
        id<MTLBuffer> given = [dev newBufferWithLength:128 options:MTLResourceStorageModeShared];
        id<MTLBuffer> sampled = [dev newBufferWithLength:128 options:MTLResourceStorageModeShared];
        for (int i = 0; i < 32; i++) ((float *)given.contents)[i] = i + 1;
        b = [cb blitCommandEncoder];
        [b copyFromTexture:odd sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(7, 5, 1)
                  toBuffer:cut destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:256 * 5];
        for (NSUInteger i = 0; i < 2; i++)
            [b copyFromBuffer:given sourceOffset:64 * i sourceBytesPerRow:0 sourceBytesPerImage:0 sourceSize:MTLSizeMake(4, 1, 1)
                    toTexture:line destinationSlice:i destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [b endEncoding];
        e = [cb computeCommandEncoder];
        id<MTLComputePipelineState> lp = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"lines"] error:&error];
        if (!lp) return fprintf(stderr, "%s\n", error.description.UTF8String), 2;
        [e setComputePipelineState:lp];
        [e setBuffer:sampled offset:0 atIndex:0];
        [e setTexture:line atIndex:0];
        [e dispatchThreads:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.error) return fprintf(stderr, "%s\n", cb.error.description.UTF8String), 2;

        const float(*o)[5][4] = (void *)out.contents;
        long u8 = 0, s8 = 0, u16 = 0, s16 = 0, zeros = 0, poles[2] = {0};
        double worst[6] = {0};
        for (int i = 0; i < 65536; i++) {
            for (int c = 0; c < 2; c++) {
                const int v = i >> 8 * c & 255, s = (int8_t)v;
                u8 += o[i][0][c] != (float)(v / 255.), s8 += o[i][1][c] != (float)(s < -127 ? -1. : s / 127.);
            }
            const int s = (int16_t)i, k = i - 32768;
            u16 += o[i][2][0] != (float)(i / 65535.), s16 += o[i][2][1] != (float)(s < -32767 ? -1. : s / 32767.);
            const double x = M_PI * (k / 4096.);
            for (int c = 0; c < 4; c += 2) {
                if (k % 4096 == 0) zeros += o[i][3][c] != 0 || o[i][3][c + 1] != 0;
                else if (k % 2048 == 0) poles[c / 2] += !isinf(o[i][3][c + 1]) || fabs(o[i][3][c]) != 1;
                else worst[c] = fmax(worst[c], steps(o[i][3][c], sin(x))), worst[c + 1] = fmax(worst[c + 1], steps(o[i][3][c + 1], tan(x)));
            }
            for (int c = 0; c < 2; c++) {
                const double want = atan2(((i >> 8) - 128) / 16., ((i & 255) - 128) / 16.);
                worst[4 + c] = fmax(worst[4 + c], steps(o[i][4][c], want));
            }
        }
        say("unpacked unsigned bytes, the nearest floats", u8, 131072);
        say("unpacked signed bytes", s8, 131072);
        say("unpacked unsigned 16-bit fields", u16, 65536);
        say("unpacked signed 16-bit fields", s16, 65536);
        say("zeros of sinpi and tanpi", zeros, 34);
        say("poles of tanpi", poles[0], 16);
        printf("poles that fast tanpi misses: %ld of 16\n", poles[1]);
        printf("the most steps off: sinpi %.2f, fast %.2f; tanpi %.2f, fast %.2f; atan2 %.2f, fast %.2f\n", worst[0], worst[2], worst[1],
               worst[3], worst[4], worst[5]);

        const uint8_t(*p)[48][64][4] = (void *)pixels.contents;
        long counts = 0, first = 0;
        for (int y = 0; y < 48; y++)
            for (int x = 0; x < 64; x++) {
                const uint8_t *t = p[0][y][x];
                if (!(x & 1)) counts += !t[1] || t[0] != t[1], first = t[0] > first ? t[0] : first;
            }
        say("a sum before a discard counts the pixels that are left", counts, 1536);
        printf("the largest such sum: %ld\n", first);
        say("a lowest level of 2.505 reads level 2", p[1][24][32][0] != 12, 1);
        say("a lowest level of 2.52 reads level 3", p[2][24][32][0] != 13, 1);

        long turned = 0, filled = 0;
        for (int y = 0; y < 5; y++)
            for (int x = 0; x < 7; x++) {
                const float *t = (const float *)((const uint8_t *)cut.contents + 256 * y) + 4 * x;
                const int lane = (x & 1) + 2 * (y & 1), from = (lane + 3) & 3, base = (x & ~1) + 64 * (y & ~1);
                turned += t[0] != base + (from & 1) + 64 * (from >> 1);
                filled += t[1] != base + (x & 1) + 64 * (lane >> 1 ^ 1) + (lane > 1 ? 10000 : 0);
            }
        say("quad rotations over quads that the target's edge cuts", turned, 35);
        say("quad fills over them", filled, 35);
        say("two lines of a 1D array, filled with 0 bytes per row", memcmp(given.contents, sampled.contents, 128) != 0, 1);

        /* a pipeline for each dispatch, gone before the next one: a driver may find the next one's samplers at the same addresses */
        id<MTLBuffer> levels = [dev newBufferWithLength:1024 * 16 options:MTLResourceStorageModeShared];
        long stale = 0;
        for (uint32_t i = 0; i < 1024; i++) @autoreleasepool {
            NSString *name = [NSString stringWithFormat:@"chosen%u", i * 3 % 4];
            id<MTLComputePipelineState> chosen = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:name] error:&error];
            if (!chosen) return fprintf(stderr, "%s\n", error.description.UTF8String), 2;
            id<MTLCommandBuffer> one = [queue commandBuffer];
            id<MTLComputeCommandEncoder> c = [one computeCommandEncoder];
            [c setComputePipelineState:chosen];
            [c setBuffer:levels offset:0 atIndex:0];
            [c setBytes:&i length:4 atIndex:1];
            [c setTexture:mips atIndex:0];
            [c dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [c endEncoding];
            [one commit];
            [one waitUntilCompleted];
        }
        for (uint32_t i = 0; i < 1024; i++)
            for (uint32_t k = 0; k < 3; k++)
                stale += fabsf(((const float *)levels.contents)[4 * i + k] * 255 - (10 + (i * 3 + k) % 4)) > 0.01f;
        say("samplers that a new pipeline has are the ones that it uses", stale, 3072);

        const float *g = sums.contents;
        long off = 0;
        double most = 0;
        for (int i = 0; i < 65536; i++) {
            /* the place in texels, less a half, in steps of 1/256 (a half rounds up) */
            const int x = (int)floor(((i % 256) + 0.5) * 2 + 0.5) - 128, y = (int)floor(((i / 256) + 0.5) * 2 + 0.5) - 128;
            const int a = x < 0 ? 0 : x > 256 ? 256 : x, c = y < 0 ? 0 : y > 256 ? 256 : y;
            const double w = (256 - a) * (256 - c) + a * c, want = floor(w * 4080 / 65536 + 0.5) / 4080;
            off += g[i] != (float)want, most = fmax(most, fabs(g[i] - want));
        }
        printf("linear depth comparisons by the rule of 1/256 and 1/4080: %ld of 65536 differ, by up to %g\n", off, most);

        const float(*z)[4] = (void *)texels.contents;
        for (int how = 0; bc[0] && how < 2; how++)
            for (int k = 0; k < 2; k++) {
                static const int seventh[8] = {0, 9, 18, 27, 37, 46, 55, 64}, fifth[6] = {0, 13, 26, 38, 51, 64};
                double far = 0, got = 0, exact = 0, apart = 0;
                int from = 0, to = 0, code = 0;
                for (int i = 0; i < 65536; i++) {
                    const int x = i % 1024, y = i / 1024, n = (y & 3) * 4 + (x & 3), v = n & 7;
                    for (int c = 0; c < 2; c++) {
                        const uint8_t *q = block[y / 4 * 256 + x / 4] + 8 * c;
                        const int a = k ? (int8_t)q[0] : q[0], b1 = k ? (int8_t)q[1] : q[1];
                        const double m = k ? 127 : 255, l = fmax(a / m, -1), h = fmax(b1 / m, -1);
                        const double want = v < 2 ? v ? h : l : a > b1 ? ((8 - v) * l + (v - 1) * h) / 7
                                          : v == 6 ? (k ? -1 : 0) : v == 7 ? 1 : ((6 - v) * l + (v - 1) * h) / 5;
                        const float g1 = z[i + how * 65536][2 * k + c];
                        const int w = v < 2 ? v * 64 : a > b1 ? seventh[v - 1] : v < 6 ? fifth[v - 1] : 0;
                        apart = fmax(apart, fabs(g1 - (a <= b1 && v > 5 ? want : fmax((a * (64 - w) + b1 * w) / (64 * m), -1))));
                        if (fabs(g1 - want) > far) far = fabs(g1 - want), got = g1, exact = want, from = a, to = b1, code = v;
                    }
                }
                printf("BC5 %s, %s: at most %.6f off (ends %d and %d, step %d: %.6f, exactly %.6f), and %.6f from steps of 1/64\n", k ? "signed" : "unsigned",
                       how ? "sampled" : "read", far, from, to, code, got, exact, apart);
            }
        return failed;
    }
}
