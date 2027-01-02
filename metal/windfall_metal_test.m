/*
 * windfall-metal-test: loads WindfallMetal.bundle, creates its Metal device
 * on WindfallAccelerator and checks buffers, command queues and blits
 * through the ordinary Metal API. Runs as any user once
 * `sudo windfall-amdgpu gfx-init` has started the GPU.
 *
 *   windfall-metal-test [path/to/WindfallMetal.bundle]    (default: the one beside this program)
 *   windfall-metal-test --system    (the device Metal itself lists)
 */
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#include <mach/mach_time.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>
#include "windfall_service.h"

#pragma clang diagnostic ignored "-Wmissing-field-initializers" /* the test tables below */

static int failures = 0;

static void check(BOOL ok, NSString *what) {
    printf("  %s: %s\n", what.UTF8String, ok ? "PASS" : "FAIL");
    failures += !ok;
}

static double now_s(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * tb.numer / tb.denom * 1e-9;
}

static uint8_t pattern(uint64_t i) { return (uint8_t)(i * 7 + 3); }

/* --vram-scan: fills every 256 MiB private buffer the device gives with a
 * hash of each word's index and checks it on the GPU, once written by a
 * kernel and once uploaded from the CPU through a shared buffer (the staged
 * path a mmap'd model takes). Counts wrong words per 8 MiB chunk. */
static NSString *const kScanSource = @
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct ScanParams { uint seed; uint base; };\n"
    "static uint scan_hash(uint x) {\n"
    "    x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16; return x;\n"
    "}\n"
    "kernel void scan_fill(device uint *buf [[buffer(0)]], constant ScanParams &p [[buffer(1)]],\n"
    "                      uint i [[thread_position_in_grid]]) {\n"
    "    buf[i] = scan_hash(p.base + i + p.seed * 0x9e3779b9u);\n"
    "}\n"
    "kernel void scan_check(device const uint *buf [[buffer(0)]], constant ScanParams &p [[buffer(1)]],\n"
    "                       device atomic_uint *bad [[buffer(2)]], uint i [[thread_position_in_grid]]) {\n"
    "    if (buf[i] != scan_hash(p.base + i + p.seed * 0x9e3779b9u))\n"
    "        atomic_fetch_add_explicit(&bad[i >> 21], 1u, memory_order_relaxed);\n"
    "}\n"
    /* aliasing pass: every word holds its own VRAM word address, so a wrong
     * word names the address whose write landed there */
    /* --vram-find: word i starts a match of the 4-word pattern */
    "struct FindParams { uint p0; uint p1; uint p2; uint p3; uint words; uint base; };\n"
    "kernel void find4(device const uint *buf [[buffer(0)]], constant FindParams &p [[buffer(1)]],\n"
    "                  device atomic_uint *hits [[buffer(2)]], device uint *where [[buffer(3)]],\n"
    "                  uint i [[thread_position_in_grid]]) {\n"
    "    if (i + 3 >= p.words || buf[i] != p.p0 || buf[i + 1] != p.p1 || buf[i + 2] != p.p2 || buf[i + 3] != p.p3) return;\n"
    "    uint n = atomic_fetch_add_explicit(hits, 1u, memory_order_relaxed);\n"
    "    if (n < 16) where[n] = p.base + i;\n"
    "}\n"
    "kernel void alias_fill(device uint *buf [[buffer(0)]], constant ScanParams &p [[buffer(1)]],\n"
    "                       uint i [[thread_position_in_grid]]) {\n"
    "    buf[i] = p.base + i;\n"
    "}\n"
    "kernel void alias_check(device const uint *buf [[buffer(0)]], constant ScanParams &p [[buffer(1)]],\n"
    "                        device atomic_uint *bad [[buffer(2)]], device uint *seen [[buffer(3)]],\n"
    "                        uint i [[thread_position_in_grid]]) {\n"
    "    uint v = buf[i];\n"
    "    if (v == p.base + i) return;\n"
    "    atomic_fetch_add_explicit(&bad[i >> 21], 1u, memory_order_relaxed);\n"
    "    uint n = atomic_fetch_add_explicit(&bad[32], 1u, memory_order_relaxed);\n"
    "    if (n < 8) { seen[2 * n] = p.base + i; seen[2 * n + 1] = v; }\n"
    "}\n";
static uint32_t scan_hash(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

static BOOL run(id<MTLCommandQueue> q, void (^encode)(id<MTLBlitCommandEncoder>)) {
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    encode(e);
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted)
        printf("  command buffer status %ld, error %s\n", (long)cb.status, cb.error.description.UTF8String);
    return cb.status == MTLCommandBufferStatusCompleted;
}

static BOOL run_compute(id<MTLCommandQueue> q, void (^encode)(id<MTLComputeCommandEncoder>)) {
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    encode(e);
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted)
        printf("  command buffer status %ld, error %s\n", (long)cb.status, cb.error.description.UTF8String);
    return cb.status == MTLCommandBufferStatusCompleted;
}

static NSString *const kComputeSource = @
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "kernel void vadd(device const float *a [[buffer(0)]], device const float *b [[buffer(1)]],\n"
    "                 device float *c [[buffer(2)]], constant uint &n [[buffer(3)]],\n"
    "                 uint i [[thread_position_in_grid]]) {\n"
    "    if (i < n) c[i] = a[i] + b[i];\n"
    "}\n"
    "struct FarArgs { ulong from[2], to; };\n" /* llama.cpp adds such offsets to a buffer bound at its start */
    "kernel void far_copy(device const uchar *a [[buffer(0)]], device uchar *b [[buffer(1)]], constant FarArgs &k [[buffer(2)]],\n"
    "                     uint i [[thread_position_in_grid]]) {\n"
    "    for (uint j = 0; j < 2; ++j) ((device uint *)(b + k.to))[2 * i + j] = ((device const uint *)(a + k.from[j]))[i];\n"
    "}\n"
    "struct SaxpyParams { float alpha; uint n; };\n"
    "kernel void saxpy(device const float *x [[buffer(0)]], device float *y [[buffer(1)]],\n"
    "                  constant SaxpyParams &p [[buffer(2)]], uint i [[thread_position_in_grid]]) {\n"
    "    if (i < p.n) y[i] = p.alpha * x[i] + y[i];\n"
    "}\n"
    "kernel void grid_size(device uint3 *out [[buffer(0)]], uint3 n [[threads_per_grid]], uint3 g [[threadgroups_per_grid]],\n"
    "                      uint3 p [[thread_position_in_grid]]) {\n"
    "    if (all(p == n - 1)) { out[0] = n; out[1] = g; }\n"
    "}\n"
    "/* float4s 20 bytes apart in threadgroup memory, as MPS's convolutions keep them, shared across quads */\n"
    "kernel void unaligned_tg(device float4 *out [[buffer(0)]], threadgroup float *t [[threadgroup(0)]],\n"
    "                         ushort l [[thread_index_in_threadgroup]]) {\n"
    "    *(threadgroup float4 *)(t + 5 * l) = float4(l * 4, l * 4 + 1, l * 4 + 2, l * 4 + 3);\n"
    "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
    "    const uint n = (l + 1) % 64;\n"
    "    out[2 * l] = float4(t[5 * n], t[5 * n + 1], t[5 * n + 2], t[5 * n + 3]);\n"
    "    const float x = t[5 * l + 1];\n"
    "    out[2 * l + 1] = float4(quad_broadcast(x, 0), quad_broadcast(x, 1), quad_broadcast(x, 2), quad_broadcast(x, 3));\n"
    "}\n"
    "kernel void grid2d(device uint *out [[buffer(0)]], constant uint &w [[buffer(1)]],\n"
    "                   uint2 p [[thread_position_in_grid]]) {\n"
    "    out[p.y * w + p.x] = p.x * 1000 + p.y;\n"
    "}\n"
    "kernel void group_sum(device const uint *in [[buffer(0)]], device uint *out [[buffer(1)]],\n"
    "                      uint i [[thread_position_in_grid]], uint l [[thread_position_in_threadgroup]],\n"
    "                      uint g [[threadgroup_position_in_grid]]) {\n"
    "    threadgroup uint tmp[256];\n"
    "    tmp[l] = in[i];\n"
    "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
    "    for (uint s = 128; s > 0; s >>= 1) {\n"
    "        if (l < s) tmp[l] += tmp[l + s];\n"
    "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
    "    }\n"
    "    if (l == 0) out[g] = tmp[0];\n"
    "}\n"
    "kernel void count_odd(device const float *v [[buffer(0)]], device atomic_uint *count [[buffer(1)]],\n"
    "                      constant uint &n [[buffer(2)]], uint i [[thread_position_in_grid]]) {\n"
    "    if (i < n && (uint(v[i]) & 1)) atomic_fetch_add_explicit(count, 1, memory_order_relaxed);\n"
    "}\n"
    "kernel void simd_ops(device const float *in [[buffer(0)]], device uint *out [[buffer(1)]],\n"
    "                     threadgroup float *shm [[threadgroup(0)]], uint i [[thread_position_in_grid]],\n"
    "                     ushort lane [[thread_index_in_simdgroup]], ushort sg [[simdgroup_index_in_threadgroup]],\n"
    "                     ushort w [[threads_per_simdgroup]], ushort nsg [[simdgroups_per_threadgroup]]) {\n"
    "    float v = in[i];\n"
    "    float s = simd_sum(v);\n"
    "    float mx = simd_max(v);\n"
    "    float dn = simd_shuffle_down(v, 1);\n"
    "    float x = simd_shuffle_xor(v, 16);\n"
    "    float bc = simd_broadcast(v, 5);\n"
    "    uint pf = simd_prefix_exclusive_sum(uint(lane));\n"
    "    simd_vote::vote_t bal = (simd_vote::vote_t)simd_ballot((i & 1) != 0);\n"
    "    if (lane == 0) shm[sg] = s;\n"
    "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
    "    float tot = 0;\n"
    "    for (ushort k = 0; k < nsg; ++k) tot += shm[k];\n"
    "    device uint *o = out + i * 10;\n"
    "    o[0] = as_type<uint>(s); o[1] = as_type<uint>(mx); o[2] = as_type<uint>(dn); o[3] = as_type<uint>(x);\n"
    "    o[4] = as_type<uint>(bc); o[5] = pf; o[6] = uint(bal); o[7] = as_type<uint>(tot); o[8] = w;\n"
    "    o[9] = uint(nsg) | uint(sg) << 8 | uint(lane) << 16;\n"
    "}\n"
    "kernel void simd_matrix(device const float *a [[buffer(0)]], device const half *bh [[buffer(1)]],\n"
    "                        device float *out [[buffer(2)]], threadgroup half *tb [[threadgroup(0)]],\n"
    "                        ushort l [[thread_index_in_threadgroup]], ushort sg [[simdgroup_index_in_threadgroup]],\n"
    "                        ushort lane [[thread_index_in_simdgroup]]) {\n"
    "    tb[l] = bh[l];\n"
    "    tb[l + 64] = bh[l + 64];\n"
    "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
    "    device const float *as = a + sg * 128;\n"
    "    simdgroup_float8x8 ma, mt, md, me, mc = make_filled_simdgroup_matrix<float, 8>(0.5f);\n"
    "    simdgroup_half8x8 mb;\n"
    "    simdgroup_load(ma, as, 16, ulong2(8, 0), false);\n"
    "    simdgroup_load(mt, as, 16, 0, true);\n"
    "    simdgroup_load(mb, tb + sg * 64, 8);\n"
    "    simdgroup_multiply_accumulate(mc, ma, mb, mc);\n"
    "    simdgroup_multiply(md, mt, mc);\n"
    "    simdgroup_multiply(me, mc, simdgroup_float8x8(2.0f));\n"
    "    device float *o = out + sg * 512;\n"
    "    simdgroup_store(mc, o, 8);\n"
    "    simdgroup_store(md, o + 64, 8);\n"
    "    simdgroup_store(md, o + 128, 16, 0, true);\n"
    "    simdgroup_store(me, o + 256, 8);\n"
    "    o[320 + lane * 2] = mc.thread_elements()[0];\n"
    "    o[321 + lane * 2] = mc.thread_elements()[1];\n"
    "}\n"
    "kernel void uses_multisample(texture2d_ms<float> t [[texture(0)]], device float4 *out [[buffer(0)]],\n"
    "                             uint2 p [[thread_position_in_grid]]) {\n"
    "    out[p.x] = t.read(p, 0);\n"
    "}\n";

/* Visible functions a pipeline links (MTLLinkedFunctions), as MPSGraph's convolutions use them */
/* Managed buffers: the CPU's changes reach the GPU by didModifyRange:, the GPU's come back by synchronizeResource:. */
static void managed_checks(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLComputePipelineState> vadd) {
    const uint32_t sizes[2] = {1000, 12u << 20}; /* in the aperture, and above it (48 MiB) */
    for (int i = 0; i < 2; ++i) {
        const uint32_t n = sizes[i];
        id<MTLBuffer> a = [dev newBufferWithLength:n * 4 options:MTLResourceStorageModeManaged];
        id<MTLBuffer> b = [dev newBufferWithLength:n * 4 options:MTLResourceStorageModeManaged];
        id<MTLBuffer> c = [dev newBufferWithLength:n * 4 options:MTLResourceStorageModeManaged];
        if (!a || !b || !c) {
            check(NO, [NSString stringWithFormat:@"allocate three managed buffers of %u floats", n]);
            return;
        }
        float *x = a.contents, *y = b.contents, *z = c.contents;
        for (uint32_t k = 0; k < n; ++k) {
            x[k] = (float)(k & 0xffff);
            y[k] = 1.0f;
            z[k] = -1.0f;
        }
        [a didModifyRange:NSMakeRange(0, n * 4)];
        [b didModifyRange:NSMakeRange(0, n * 4)];
        void (^add)(id<MTLComputeCommandEncoder>) = ^(id<MTLComputeCommandEncoder> e) {
            [e setComputePipelineState:vadd];
            [e setBuffer:a offset:0 atIndex:0];
            [e setBuffer:b offset:0 atIndex:1];
            [e setBuffer:c offset:0 atIndex:2];
            [e setBytes:&n length:4 atIndex:3];
            [e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(100, 1, 1)];
        };
        BOOL ran = run_compute(q, add);
        ran &= run(q, ^(id<MTLBlitCommandEncoder> e) { [e synchronizeResource:c]; });
        NSUInteger wrong = 0;
        for (uint32_t k = 0; k < n; ++k) wrong += z[k] != x[k] + 1.0f;
        check(ran && !wrong, [NSString stringWithFormat:@"managed buffers, %u floats, synchronized in a later command buffer "
                                                        @"(%lu wrong)", n, (unsigned long)wrong]);

        /* Two changes that aren't whole 8-byte words, to a buffer the GPU wrote: what is between them stays the GPU's. */
        z[1] = 100.0f;
        z[n - 2] = 200.0f;
        [c didModifyRange:NSMakeRange(4, 4)];
        [c didModifyRange:NSMakeRange((n - 2) * 4, 4)];
        id<MTLBuffer> d = [dev newBufferWithLength:n * 4 options:MTLResourceStorageModeShared];
        ran = run(q, ^(id<MTLBlitCommandEncoder> e) {
            [e fillBuffer:c range:NSMakeRange(8, 8) value:0]; /* floats 2 and 3 */
        });
        z[n / 2 + 1] = 300.0f;
        [c didModifyRange:NSMakeRange((n / 2 + 1) * 4, 4)];
        ran &= run(q, ^(id<MTLBlitCommandEncoder> e) {
            [e copyFromBuffer:c sourceOffset:0 toBuffer:d destinationOffset:0 size:n * 4];
            [e synchronizeResource:c];
        });
        const float *w = d.contents;
        wrong = 0;
        for (uint32_t k = 0; k < n; ++k) {
            const float want = k == 1 ? 100.0f : k == n - 2 ? 200.0f : k == n / 2 + 1 ? 300.0f : k == 2 || k == 3 ? 0.0f : x[k] + 1.0f;
            wrong += w[k] != want || z[k] != want;
        }
        check(ran && !wrong, [NSString stringWithFormat:@"managed buffers, %u floats, changes by the CPU and the GPU in turn "
                                                        @"(%lu wrong)", n, (unsigned long)wrong]);

        /* The same bytes again and again: they count as changed after the GPU overwrote them, and one other byte is seen. */
        NSUInteger bad[4] = {0};
        float *const got = d.contents;
        for (int round = 0; round < 4; ++round) {
            for (uint32_t k = 0; k < n; ++k) x[k] = (float)(k & 0xffff);
            if (round == 3) x[n / 3] = -7.0f;
            [a didModifyRange:NSMakeRange(0, n * 4)];
            ran &= run(q, ^(id<MTLBlitCommandEncoder> e) {
                [e copyFromBuffer:a sourceOffset:0 toBuffer:d destinationOffset:0 size:n * 4];
                if (round == 1) [e fillBuffer:a range:NSMakeRange(n, 64) value:0xff];
            });
            for (uint32_t k = 0; k < n; ++k) bad[round] += got[k] != x[k];
        }
        check(ran && !bad[0] && !bad[1] && !bad[2] && !bad[3],
              [NSString stringWithFormat:@"managed buffer of %u floats, sent again with the same bytes (%lu, %lu, %lu, %lu wrong)", n,
                                         (unsigned long)bad[0], (unsigned long)bad[1], (unsigned long)bad[2], (unsigned long)bad[3]]);

        /* a result buffer nobody wrote: the GPU writes part of it, the rest is zeros */
        id<MTLBuffer> r = [dev newBufferWithLength:n * 4 options:MTLResourceStorageModeManaged];
        ran = run(q, ^(id<MTLBlitCommandEncoder> e) {
            [e fillBuffer:r range:NSMakeRange(400, 800) value:0x55];
            [e copyFromBuffer:r sourceOffset:0 toBuffer:d destinationOffset:0 size:n * 4];
            [e synchronizeResource:r];
        });
        const uint8_t *g = r.contents, *h = d.contents;
        wrong = 0;
        for (uint32_t k = 0; k < n * 4; ++k) {
            const uint8_t want = k >= 400 && k < 1200 ? 0x55 : 0;
            wrong += g[k] != want || h[k] != want;
        }
        check(ran && r && !wrong, [NSString stringWithFormat:@"managed buffer of %u floats, partly written by the GPU, never by the "
                                                             @"CPU (%lu wrong)", n, (unsigned long)wrong]);
    }
}

/* Shared buffers stay on the card until the app asks for their -contents, whenever that is. */
static void unread_checks(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLComputePipelineState> vadd) {
    const uint32_t sizes[2] = {1000, 12u << 20}; /* in the aperture, and above it (48 MiB) */
    for (int i = 0; i < 2; ++i) {
        const uint32_t n = sizes[i];
        float *init = malloc(n * 4);
        for (uint32_t k = 0; k < n; ++k) init[k] = (float)(k & 0xffff);
        id<MTLBuffer> a = [dev newBufferWithBytes:init length:n * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> c = [dev newBufferWithLength:n * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> d = [dev newBufferWithLength:n * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> part = [dev newBufferWithLength:n * 4 options:MTLResourceStorageModeShared];
        free(init);
        if (!a || !c || !d || !part) {
            check(NO, [NSString stringWithFormat:@"allocate four shared buffers of %u floats", n]);
            return;
        }
        void (^add)(id<MTLBuffer>, id<MTLBuffer>, id<MTLBuffer>) = ^(id<MTLBuffer> x, id<MTLBuffer> y, id<MTLBuffer> z) {
            run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
                [e setComputePipelineState:vadd];
                [e setBuffer:x offset:0 atIndex:0];
                [e setBuffer:y offset:0 atIndex:1];
                [e setBuffer:z offset:0 atIndex:2];
                [e setBytes:&n length:4 atIndex:3];
                [e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(100, 1, 1)];
            });
        };
        add(a, a, c); /* c = 2a */
        add(c, a, d); /* d = 3a, from a c nobody has read */
        const float *w = d.contents;
        NSUInteger wrong = 0;
        for (uint32_t k = 0; k < n; ++k) wrong += w[k] != 3.0f * (float)(k & 0xffff);
        check(!wrong, [NSString stringWithFormat:@"shared buffers, %u floats, first read two command buffers later (%lu wrong)", n,
                                                 (unsigned long)wrong]);
        float *z = c.contents;
        wrong = 0;
        for (uint32_t k = 0; k < n; ++k) wrong += z[k] != 2.0f * (float)(k & 0xffff);
        z[7] = 1000.0f; /* once asked for, both directions work through the old pointer */
        add(c, a, d);
        for (uint32_t k = 0; k < n; ++k) wrong += w[k] != (k == 7 ? 1007.0f : 3.0f * (float)(k & 0xffff));
        check(!wrong, [NSString stringWithFormat:@"shared buffers, %u floats, in step once read (%lu wrong)", n, (unsigned long)wrong]);
        /* the rest of a buffer the GPU wrote part of is still zeros */
        run(q, ^(id<MTLBlitCommandEncoder> e) { [e fillBuffer:part range:NSMakeRange(400, 800) value:0x55]; });
        const uint8_t *g = part.contents;
        wrong = 0;
        for (uint32_t k = 0; k < n * 4; ++k) wrong += g[k] != (k >= 400 && k < 1200 ? 0x55 : 0);
        check(!wrong, [NSString stringWithFormat:@"shared buffer of %u floats, partly written before it is read (%lu wrong)", n,
                                                 (unsigned long)wrong]);
    }
    /* a shared placement heap: the -contents of one buffer show what the GPU wrote through another */
    MTLHeapDescriptor *hd = [[MTLHeapDescriptor alloc] init];
    hd.type = MTLHeapTypePlacement;
    hd.storageMode = MTLStorageModeShared;
    hd.size = 4u << 20;
    id<MTLHeap> heap = [dev newHeapWithDescriptor:hd];
    id<MTLBuffer> h1 = [heap newBufferWithLength:262144 options:MTLResourceStorageModeShared offset:65536];
    id<MTLBuffer> h2 = [heap newBufferWithLength:65536 options:MTLResourceStorageModeShared offset:131072];
    if (!h1 || !h2) {
        check(NO, @"two buffers of a shared placement heap");
        return;
    }
    run(q, ^(id<MTLBlitCommandEncoder> e) { [e fillBuffer:h1 range:NSMakeRange(0, 100000) value:0x11]; });
    run(q, ^(id<MTLBlitCommandEncoder> e) { [e fillBuffer:h2 range:NSMakeRange(0, 1000) value:0x22]; });
    const uint8_t *g = h1.contents;
    NSUInteger wrong = 0;
    for (uint32_t k = 0; k < 262144; ++k) wrong += g[k] != (k >= 65536 && k < 66536 ? 0x22 : k < 100000 ? 0x11 : 0);
    check(!wrong, [NSString stringWithFormat:@"a shared heap's buffers, first read after the GPU wrote both (%lu wrong)", (unsigned long)wrong]);
}

static NSString *const kLinkedKernel = @
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "[[visible]] float outer(float x);\n"
    "kernel void apply(device float *b [[buffer(0)]], uint i [[thread_position_in_grid]]) { b[i] = outer(b[i]); }\n";
static NSString *const kLinkedOuter = @
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "[[visible]] float inner(float x);\n"
    "[[visible]] float outer(float x) { return inner(x) + 4.0f; }\n";
static NSString *const kLinkedInner = @
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "[[visible]] float inner(float x) { return x * 2.0f; }\n"
    "[[stitchable]] float twice(float x) { return x * 2.0f; }\n"
    "[[stitchable]] float plus4(float x) { return x + 4.0f; }\n";

/* outer(x) = plus4(twice(x)), made with a function stitching graph */
static id<MTLFunction> stitched_outer(id<MTLDevice> dev, NSArray *functions, NSError **err) {
    MTLFunctionStitchingInputNode *in = [[MTLFunctionStitchingInputNode alloc] initWithArgumentIndex:0];
    MTLFunctionStitchingFunctionNode *twice =
        [[MTLFunctionStitchingFunctionNode alloc] initWithName:@"twice" arguments:@[ in ] controlDependencies:[NSArray array]];
    MTLFunctionStitchingFunctionNode *plus4 =
        [[MTLFunctionStitchingFunctionNode alloc] initWithName:@"plus4" arguments:@[ twice ] controlDependencies:[NSArray array]];
    MTLStitchedLibraryDescriptor *desc = [MTLStitchedLibraryDescriptor new];
    desc.functions = functions;
    desc.functionGraphs = @[ [[MTLFunctionStitchingGraph alloc] initWithFunctionName:@"outer"
                                                                              nodes:@[ twice ]
                                                                         outputNode:plus4
                                                                         attributes:[NSArray array]] ];
    return [[dev newLibraryWithStitchedDescriptor:desc error:err] newFunctionWithName:@"outer"];
}

/* Integers that LLVM narrows to 2 to 7 bits */
/* llama.cpp waits for its last command buffer only, which may have no work, and then wants the earlier ones completed too. */
static void empty_last_checks(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    const NSUInteger bytes = 64u << 20;
    id<MTLBuffer> a = [dev newBufferWithLength:bytes options:MTLResourceStorageModePrivate];
    id<MTLBuffer> b = [dev newBufferWithLength:bytes options:MTLResourceStorageModePrivate];
    if (!a || !b) return check(NO, @"allocate two 64 MiB private buffers");
    unsigned early = 0;
    for (int round = 0; round < 8; ++round) {
        id<MTLCommandBuffer> work = [q commandBuffer], last = [q commandBuffer];
        id<MTLBlitCommandEncoder> x = [work blitCommandEncoder];
        for (int i = 0; i < 16; ++i) [x copyFromBuffer:i & 1 ? b : a sourceOffset:0 toBuffer:i & 1 ? a : b destinationOffset:0 size:bytes];
        [x endEncoding];
        [work commit];
        [last commit];
        [last waitUntilCompleted];
        early += work.status != MTLCommandBufferStatusCompleted || last.status != MTLCommandBufferStatusCompleted;
        [work waitUntilCompleted];
    }
    check(!early, [NSString stringWithFormat:@"a command buffer without work is done after the one before it (%u of 8 too early)", early]);
}

static void odd_integer_checks(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void odd(device uint *b [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
        "    const uint x = i * 0x9e3779b9u + 1u;\n"
        "    b[i * 4] = ((x & 1u) << 1) | ((x >> 1) & 1u);\n"
        "    b[i * 4 + 1] = ((x & 1u) << 6) | ((x & 2u) << 4) | ((x & 4u) << 2) | (x & 8u) | ((x >> 2) & 4u) | ((x >> 4) & 2u) | ((x >> 6) & 1u);\n"
        "    uint s = 0; switch (x & 3u) { case 0: s = 3; break; case 1: s = 0; break; case 2: s = 2; break; default: s = 1; }\n"
        "    b[i * 4 + 2] = s; b[i * 4 + 3] = uint(int(x << 26) >> 26) + (((x >> 7) & 63u) == 33u ? 5u : 0u); }\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    id<MTLComputePipelineState> p = lib ? [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"odd"] error:&err] : nil;
    const uint32_t n = 4096;
    id<MTLBuffer> b = [dev newBufferWithLength:n * 16ul options:MTLResourceStorageModeShared];
    const BOOL ran = p && run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
        [e setComputePipelineState:p];
        [e setBuffer:b offset:0 atIndex:0];
        [e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    });
    uint32_t wrong = 0;
    const uint32_t *v = b.contents;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t x = i * 0x9e3779b9u + 1u, turned[] = {3, 0, 2, 1};
        uint32_t two = 0, seven = 0;
        for (unsigned k = 0; k < 2; ++k) two |= (x >> k & 1u) << (1 - k);
        for (unsigned k = 0; k < 7; ++k) seven |= (x >> k & 1u) << (6 - k);
        wrong += v[i * 4] != two || v[i * 4 + 1] != seven || v[i * 4 + 2] != turned[x & 3u] ||
                 v[i * 4 + 3] != (uint32_t)((int32_t)(x << 26) >> 26) + ((x >> 7 & 63u) == 33u ? 5u : 0u);
    }
    check(ran && !wrong, [NSString stringWithFormat:@"integers narrower than a byte (%u of %u wrong)%s", wrong, n, p ? "" : err.description.UTF8String]);
}

/* The order of bytes and bits turned around by hand, which LLVM makes llvm.bswap and llvm.bitreverse of */
static void turned_order_checks(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void turned(device ulong *b [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
        "    const uint x = i * 0x9e3779b9u + 1u; const ushort h = ushort(x >> 7); ulong l = ulong(x) << 32 | (x ^ 0x5bd1e995u);\n"
        "    b[i * 5] = (x << 24) | ((x << 8) & 0xff0000u) | ((x >> 8) & 0xff00u) | (x >> 24);\n"
        "    b[i * 5 + 1] = ushort((h << 8) | (h >> 8)); b[i * 5 + 4] = reverse_bits(l);\n"
        "    ulong s = l; s = (s & 0x00000000fffffffful) << 32 | s >> 32; s = (s & 0x0000ffff0000fffful) << 16 | ((s >> 16) & 0x0000ffff0000fffful);\n"
        "    b[i * 5 + 2] = (s & 0x00ff00ff00ff00fful) << 8 | ((s >> 8) & 0x00ff00ff00ff00fful);\n"
        "    uint r = x; r = ((r >> 1) & 0x55555555u) | ((r & 0x55555555u) << 1); r = ((r >> 2) & 0x33333333u) | ((r & 0x33333333u) << 2);\n"
        "    r = ((r >> 4) & 0x0f0f0f0fu) | ((r & 0x0f0f0f0fu) << 4); r = ((r >> 8) & 0x00ff00ffu) | ((r & 0x00ff00ffu) << 8);\n"
        "    b[i * 5 + 3] = (r >> 16) | (r << 16); }\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    id<MTLComputePipelineState> p = lib ? [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"turned"] error:&err] : nil;
    const uint32_t n = 4096;
    id<MTLBuffer> b = [dev newBufferWithLength:n * 40ul options:MTLResourceStorageModeShared];
    const BOOL ran = p && run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
        [e setComputePipelineState:p];
        [e setBuffer:b offset:0 atIndex:0];
        [e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    });
    uint32_t wrong = 0;
    const uint64_t *v = b.contents;
    for (uint32_t i = 0; i < n; ++i, v += 5) {
        const uint32_t x = i * 0x9e3779b9u + 1u;
        const uint64_t l = (uint64_t)x << 32 | (x ^ 0x5bd1e995u);
        uint64_t bits = 0;
        for (unsigned k = 0; k < 64; ++k) bits |= (l >> k & 1u) << (63 - k);
        wrong += v[0] != __builtin_bswap32(x) || v[1] != __builtin_bswap16((uint16_t)(x >> 7)) || v[2] != __builtin_bswap64(l) ||
                 v[3] != (uint32_t)bits || v[4] != bits;
    }
    check(ran && !wrong, [NSString stringWithFormat:@"bytes and bits turned around (%u of %u wrong)%s", wrong, n, p ? "" : err.description.UTF8String]);
}

/* A constant table read at run-time indices: words, single bytes and past the first 4 KB */
static void constant_table_checks(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    enum { WORDS = 2048 };
    NSMutableString *src = [NSMutableString stringWithString:@"#include <metal_stdlib>\nusing namespace metal;\nconstant uint table[2048] = {"];
    for (uint32_t i = 0; i < WORDS; ++i) [src appendFormat:@"%uu,", i * 0x9e3779b9u ^ i >> 3];
    [src appendString:@"};\nkernel void look(device uint *b [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
        "    const uint at = (i * 2654435761u) >> 21; constant uchar *bytes = (constant uchar *)table;\n"
        "    b[i * 2] = table[at]; b[i * 2 + 1] = bytes[(i * 7u) & 8191u] | uint(bytes[at * 4u + 3u]) << 8; }\n"];
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    id<MTLComputePipelineState> p = lib ? [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"look"] error:&err] : nil;
    const uint32_t n = 65536;
    id<MTLBuffer> b = [dev newBufferWithLength:n * 8ul options:MTLResourceStorageModeShared];
    const BOOL ran = p && run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
        [e setComputePipelineState:p];
        [e setBuffer:b offset:0 atIndex:0];
        [e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    });
    uint32_t wrong = 0;
    const uint32_t *v = b.contents;
#define TABLE(w) ((w) * 0x9e3779b9u ^ (w) >> 3)
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t at = (i * 2654435761u) >> 21, byte = (i * 7u) & 8191u;
        wrong += v[i * 2] != TABLE(at) || v[i * 2 + 1] != ((TABLE(byte / 4) >> byte % 4 * 8 & 255u) | (TABLE(at) >> 24) << 8);
    }
#undef TABLE
    check(ran && !wrong, [NSString stringWithFormat:@"constant table of 8 KB (%u of %u wrong)%s", wrong, n, p ? "" : err.description.UTF8String]);
}

static uint32_t to_bfloat(float f) { /* the nearest one, the even one halfway */
    uint32_t u;
    memcpy(&u, &f, 4);
    return (u + 0x7fffu + (u >> 16 & 1u)) >> 16;
}

/* bfloat: every value widened, floats rounded to it, and sums and products */
/* As llama.cpp fills its inputs: a buffer per value, gone once its copy into private memory has completed */
static void small_upload_checks(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    enum { kRounds = 40, kUploads = 12, kMost = 20480 };
    id<MTLBuffer> priv = [dev newBufferWithLength:kUploads * kMost options:MTLResourceStorageModePrivate];
    id<MTLBuffer> back = [dev newBufferWithLength:kUploads * kMost options:MTLResourceStorageModeShared];
    static const NSUInteger sizes[] = {4, 8, 512, 12288, kMost};
    static uint32_t data[kMost / 4];
    NSUInteger wrong = 0;
    BOOL ok = YES;
    for (uint32_t r = 0; r < kRounds; ++r) {
        @autoreleasepool {
            for (uint32_t u = 0; u < kUploads; ++u) {
                const NSUInteger n = sizes[(r + u) % 5];
                @autoreleasepool {
                    for (NSUInteger i = 0; i < n / 4; ++i) data[i] = (r << 20 | u << 14) + (uint32_t)i;
                    id<MTLBuffer> src = [dev newBufferWithBytes:data length:n options:MTLResourceStorageModeShared];
                    dispatch_semaphore_t done = dispatch_semaphore_create(0);
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
                    [e copyFromBuffer:src sourceOffset:0 toBuffer:priv destinationOffset:u * kMost size:n];
                    [e endEncoding];
                    [cb addCompletedHandler:^(id<MTLCommandBuffer> c) { dispatch_semaphore_signal(done); }];
                    [cb commit];
                    ok &= !dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
                    ok &= cb.status == MTLCommandBufferStatusCompleted;
                }
            }
            ok &= run(q, ^(id<MTLBlitCommandEncoder> e) {
                [e copyFromBuffer:priv sourceOffset:0 toBuffer:back destinationOffset:0 size:kUploads * kMost];
            });
            const uint32_t *w = back.contents;
            for (uint32_t u = 0; u < kUploads; ++u)
                for (NSUInteger i = 0; i < sizes[(r + u) % 5] / 4; ++i)
                    wrong += w[u * (kMost / 4) + i] != (r << 20 | u << 14) + (uint32_t)i;
        }
    }
    check(ok && !wrong, [NSString stringWithFormat:@"480 small uploads into private memory (%lu wrong words)", (unsigned long)wrong]);

    /* llama.cpp waits only for the last one, and expects the older ones to have completed */
    id<MTLBuffer> large = [dev newBufferWithLength:64u << 20 options:MTLResourceStorageModePrivate];
    id<MTLBuffer> word = [dev newBufferWithBytes:data length:4 options:MTLResourceStorageModeShared];
    NSUInteger early = 0;
    for (uint32_t r = 0; r < 10; ++r) {
        id<MTLCommandBuffer> slow = [q commandBuffer], quick = [q commandBuffer];
        id<MTLBlitCommandEncoder> e = [slow blitCommandEncoder];
        for (uint32_t i = 0; i < 32; ++i) [e fillBuffer:large range:NSMakeRange(0, large.length) value:(uint8_t)i];
        [e endEncoding];
        [slow commit];
        e = [quick blitCommandEncoder];
        [e copyFromBuffer:word sourceOffset:0 toBuffer:priv destinationOffset:0 size:4];
        [e endEncoding];
        [quick commit];
        [quick waitUntilCompleted];
        early += slow.status != MTLCommandBufferStatusCompleted;
    }
    check(!early, [NSString stringWithFormat:@"a small upload completes after the work before it (%lu of 10 too early)", (unsigned long)early]);
}

/* Halves below 2^-14, as the scales of Q4_K weights are in language models: doubled, and as the result of a division */
static void small_half_checks(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void small(device const half *in [[buffer(0)]], device half2 *out [[buffer(1)]], uint i [[thread_position_in_grid]]) {\n"
        "    out[i] = half2(in[i] * 2.0h, in[i * 2] / 2.0h); }\n";
    enum { kCount = 1024 };
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    id<MTLComputePipelineState> p = lib ? [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"small"] error:&err] : nil;
    id<MTLBuffer> in = [dev newBufferWithLength:kCount * 4 options:MTLResourceStorageModeShared];
    id<MTLBuffer> out = [dev newBufferWithLength:kCount * 4 options:MTLResourceStorageModeShared];
    for (uint32_t i = 0; i < kCount * 2; ++i) ((uint16_t *)in.contents)[i] = (uint16_t)i;
    const BOOL ran = p && run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
        [e setComputePipelineState:p];
        [e setBuffer:in offset:0 atIndex:0];
        [e setBuffer:out offset:0 atIndex:1];
        [e dispatchThreads:MTLSizeMake(kCount, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    });
    uint32_t doubled = 0, halved = 0;
    const uint16_t *v = out.contents;
    for (uint32_t i = 0; i < kCount; ++i) doubled += v[i * 2] != i * 2, halved += v[i * 2 + 1] != i;
    check(ran && !(doubled | halved), [NSString stringWithFormat:@"the smallest halves (of %u: %u doubled, %u halved wrong)%s", kCount, doubled, halved,
                                                                 p ? "" : err.description.UTF8String]);
}

static void bfloat_checks(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void bf(device const bfloat *in [[buffer(0)]], device uint *b [[buffer(1)]], device bfloat4 *four [[buffer(2)]], uint i [[thread_position_in_grid]]) {\n"
        "    const bfloat x = in[i], y = as_type<bfloat>(ushort(0x3f80u + (i * 37u & 1023u))), z = as_type<bfloat>(ushort(0x4000u + (i >> 3 & 511u)));\n"
        "    b[i * 4] = as_type<uint>(float(x));\n"
        "    b[i * 4 + 1] = as_type<ushort>(bfloat(as_type<float>(0x3f000000u + i * 997u)));\n"
        "    b[i * 4 + 2] = as_type<ushort>(bfloat(y + z)) | uint(as_type<ushort>(bfloat(y * z))) << 16;\n"
        "    b[i * 4 + 3] = uint(y < z) | uint(as_type<ushort>(-y)) << 16;\n"
        "    four[i] = bfloat4(float4(y, z, 1.5f, 0.0f) * 3.0f); }\n"
        "kernel void bfm(device const bfloat *in [[buffer(0)]], device float *f [[buffer(1)]], device bfloat *b [[buffer(2)]],\n"
        "                threadgroup bfloat *t [[threadgroup(0)]], ushort i [[thread_index_in_threadgroup]]) {\n"
        "    t[i * 2] = in[64 + i * 2];\n"
        "    t[i * 2 + 1] = in[65 + i * 2];\n"
        "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
        "    simdgroup_bfloat8x8 x, y, z, w = make_filled_simdgroup_matrix<bfloat, 8>(bfloat(3.0f));\n"
        "    simdgroup_float8x8 s = make_filled_simdgroup_matrix<float, 8>(0.5f);\n"
        "    simdgroup_load(x, in, 8);\n"
        "    simdgroup_load(y, t, 8);\n"
        "    simdgroup_multiply_accumulate(s, x, y, s);\n"
        "    simdgroup_multiply(z, y, w);\n"
        "    simdgroup_store(s, f, 8);\n"
        "    simdgroup_store(z, b, 8); }\n";
    NSError *err = nil;
    MTLCompileOptions *options = [MTLCompileOptions new];
    options.languageVersion = MTLLanguageVersion3_1;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:options error:&err];
    id<MTLComputePipelineState> p = lib ? [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"bf"] error:&err] : nil;
    const uint32_t n = 65536;
    id<MTLBuffer> in = [dev newBufferWithLength:n * 2ul options:MTLResourceStorageModeShared];
    id<MTLBuffer> b = [dev newBufferWithLength:n * 16ul options:MTLResourceStorageModeShared];
    id<MTLBuffer> four = [dev newBufferWithLength:n * 8ul options:MTLResourceStorageModeShared];
    for (uint32_t i = 0; i < n; ++i) ((uint16_t *)in.contents)[i] = (uint16_t)i;
    const BOOL ran = p && run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
        [e setComputePipelineState:p];
        [e setBuffer:in offset:0 atIndex:0];
        [e setBuffer:b offset:0 atIndex:1];
        [e setBuffer:four offset:0 atIndex:2];
        [e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    });
    uint32_t widened = 0, rounded = 0, math = 0, vectors = 0;
    const uint32_t *v = b.contents;
    const uint16_t *w = four.contents;
    for (uint32_t i = 0; i < n; ++i, v += 4, w += 4) {
        float x, y, z, f;
        const uint32_t yb = 0x3f80u + (i * 37u & 1023u), zb = 0x4000u + (i >> 3 & 511u), xw = i << 16, yw = yb << 16, zw = zb << 16, fb = 0x3f000000u + i * 997u;
        memcpy(&x, &xw, 4); memcpy(&y, &yw, 4); memcpy(&z, &zw, 4); memcpy(&f, &fb, 4);
        const BOOL tiny = !(i & 0x7f80u); /* a GPU may make zeros of the smallest numbers */
        widened += isnan(x) ? (v[0] & 0x7fffffffu) <= 0x7f800000u : v[0] != xw && !(tiny && !(v[0] & 0x7fffffffu));
        rounded += v[1] != to_bfloat(f);
        math += v[2] != (to_bfloat(y + z) | to_bfloat(y * z) << 16) || v[3] != ((uint32_t)(y < z) | (yb | 0x8000u) << 16);
        vectors += w[0] != to_bfloat(y * 3.0f) || w[1] != to_bfloat(z * 3.0f) || w[2] != to_bfloat(4.5f) || w[3];
    }
    check(ran && !(widened | rounded | math | vectors), [NSString stringWithFormat:@"bfloat (of %u: %u widened, %u rounded, %u sums and products, %u vectors wrong)%s",
                                                         n, widened, rounded, math, vectors, p ? "" : err.description.UTF8String]);

    /* simdgroup_matrix of bfloat, as ggml multiplies BF16 and FP4 weights. Small whole numbers: every result is exact */
    p = lib ? [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"bfm"] error:&err] : nil;
    int m[128];
    for (uint32_t i = 0; i < 128; ++i) ((uint16_t *)in.contents)[i] = (uint16_t)to_bfloat((float)(m[i] = (int)(arc4random() % 7) - 3));
    const BOOL multiplied = p && run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
        [e setComputePipelineState:p];
        [e setBuffer:in offset:0 atIndex:0];
        [e setBuffer:b offset:0 atIndex:1];
        [e setBuffer:four offset:0 atIndex:2];
        [e setThreadgroupMemoryLength:128 atIndex:0];
        [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    });
    uint32_t wrong = 0;
    for (uint32_t i = 0; i < 64; ++i) {
        int xy = 0, rows = 0;
        for (uint32_t k = 0; k < 8; ++k) {
            xy += m[i / 8 * 8 + k] * m[64 + k * 8 + i % 8];
            rows += m[64 + i / 8 * 8 + k];
        }
        wrong += ((const float *)b.contents)[i] != (float)xy + 0.5f || ((const uint16_t *)four.contents)[i] != to_bfloat(3.0f * (float)rows);
    }
    check(multiplied && !wrong, [NSString stringWithFormat:@"simdgroup_matrix 8x8 of bfloat (%u of 64 wrong)%s", wrong, p ? "" : err.description.UTF8String]);
}
/* More acceleration structures at once than the driver has blocks of memory (4096), as a scene with many objects needs. Each has a
 * triangle at a distance of its own, which a ray through its instance has to find. */
static void many_structures_checks(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    if (!dev.supportsRaytracing) return;
    enum { N = 4500 };
    static NSString *const src = @
        "#include <metal_stdlib>\nusing namespace metal; using namespace metal::raytracing;\n"
        "kernel void many(instance_acceleration_structure s [[buffer(0)]], device float *out [[buffer(1)]], uint i [[thread_position_in_grid]]) {\n"
        "    ray r; r.origin = float3(float(i) * 4.0f + 0.25f, 0.25f, 0.0f); r.direction = float3(0, 0, 1); r.min_distance = 0.0f; r.max_distance = 1e9f;\n"
        "    intersector<triangle_data, instancing> x; auto h = x.intersect(r, s);\n"
        "    out[i] = h.type == intersection_type::triangle && h.instance_id == i ? h.distance : -1.0f; }\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    id<MTLComputePipelineState> p = lib ? [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"many"] error:&err] : nil;
    id<MTLBuffer> vertices = [dev newBufferWithLength:N * 36ul options:MTLResourceStorageModeShared];
    id<MTLBuffer> instances = [dev newBufferWithLength:N * sizeof(MTLAccelerationStructureInstanceDescriptor) options:MTLResourceStorageModeShared];
    id<MTLBuffer> out = [dev newBufferWithLength:N * 4ul options:MTLResourceStorageModeShared];
    float *v = vertices.contents;
    MTLAccelerationStructureInstanceDescriptor *in = instances.contents;
    NSMutableArray *all = [NSMutableArray array];
    id<MTLBuffer> scratch = nil;
    BOOL ok = p != nil;
    for (uint32_t first = 0; ok && first < N; first += 500) @autoreleasepool {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLAccelerationStructureCommandEncoder> e = [cb accelerationStructureCommandEncoder];
        for (uint32_t i = first; ok && i < first + 500; ++i) {
            const float corners[9] = {0, 0, 1.0f + i, 1, 0, 1.0f + i, 0, 1, 1.0f + i};
            memcpy(v + 9 * i, corners, sizeof corners);
            MTLAccelerationStructureTriangleGeometryDescriptor *g = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
            g.vertexBuffer = vertices, g.vertexBufferOffset = i * 36ul, g.vertexStride = 12, g.triangleCount = 1, g.opaque = YES;
            MTLPrimitiveAccelerationStructureDescriptor *d = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
            d.geometryDescriptors = @[g];
            const MTLAccelerationStructureSizes size = [dev accelerationStructureSizesWithDescriptor:d];
            if (!scratch) scratch = [dev newBufferWithLength:MAX(size.buildScratchBufferSize, 256ul) options:MTLResourceStorageModePrivate];
            id<MTLAccelerationStructure> a = [dev newAccelerationStructureWithSize:size.accelerationStructureSize];
            if (!(ok = a != nil)) break;
            [all addObject:a];
            [e buildAccelerationStructure:a descriptor:d scratchBuffer:scratch scratchBufferOffset:0];
            memset(&in[i], 0, sizeof in[i]);
            for (int k = 0; k < 3; ++k) in[i].transformationMatrix.columns[k].elements[k] = 1;
            in[i].transformationMatrix.columns[3].elements[0] = 4.0f * i;
            in[i].options = MTLAccelerationStructureInstanceOptionOpaque, in[i].mask = 0xff, in[i].accelerationStructureIndex = i;
        }
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        ok = ok && cb.status == MTLCommandBufferStatusCompleted;
    }
    uint32_t wrong = N;
    if (ok) {
        MTLInstanceAccelerationStructureDescriptor *d = [MTLInstanceAccelerationStructureDescriptor descriptor];
        d.instancedAccelerationStructures = all, d.instanceCount = N, d.instanceDescriptorBuffer = instances;
        const MTLAccelerationStructureSizes size = [dev accelerationStructureSizesWithDescriptor:d];
        id<MTLAccelerationStructure> top = [dev newAccelerationStructureWithSize:size.accelerationStructureSize];
        id<MTLBuffer> room = [dev newBufferWithLength:MAX(size.buildScratchBufferSize, 256ul) options:MTLResourceStorageModePrivate];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLAccelerationStructureCommandEncoder> e = [cb accelerationStructureCommandEncoder];
        [e buildAccelerationStructure:top descriptor:d scratchBuffer:room scratchBufferOffset:0];
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        ok = cb.status == MTLCommandBufferStatusCompleted && run_compute(q, ^(id<MTLComputeCommandEncoder> c) {
            [c setComputePipelineState:p];
            [c setAccelerationStructure:top atBufferIndex:0];
            for (id<MTLAccelerationStructure> a in all) [c useResource:a usage:MTLResourceUsageRead];
            [c setBuffer:out offset:0 atIndex:1];
            [c dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        });
        const float *f = out.contents;
        for (uint32_t i = wrong = 0; i < N; ++i) wrong += !(fabsf(f[i] - (1.0f + i)) <= 0.01f);
    }
    check(ok && !wrong, [NSString stringWithFormat:@"%u acceleration structures at once (%lu made, %u rays wrong)%s", N, (unsigned long)all.count, wrong,
                         p ? "" : err.description.UTF8String]);
}

/* A buffer of several watched pieces (WindfallBuffer's _pieces): between 60 command buffers the CPU, a system call and the
 * GPU change words of it, sometimes after many that change nothing */
static void large_shared_checks(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void sums(device const uint *in [[buffer(0)]], device uint *out [[buffer(1)]], uint i [[thread_position_in_grid]]) {\n"
        "    uint s = 0; for (uint k = 0; k < 16384; ++k) s = s * 5u + in[i * 16384u + k]; out[i] = s; }\n"
        "kernel void put(device uint *b [[buffer(0)]], constant uint2 &at [[buffer(1)]]) { b[at.x] = at.y; }\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    id<MTLComputePipelineState> sums = lib ? [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"sums"] error:&err] : nil;
    id<MTLComputePipelineState> put = lib ? [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"put"] error:&err] : nil;
    enum { BLOCK = 16384, BLOCKS = 1100 }; /* 68.75 MiB: the last piece isn't a whole one */
    id<MTLBuffer> in = [dev newBufferWithLength:BLOCKS * BLOCK * 4ul options:MTLResourceStorageModeShared];
    id<MTLBuffer> out = [dev newBufferWithLength:BLOCKS * 4ul options:MTLResourceStorageModeShared];
    uint32_t *const v = in.contents, *const mine = malloc(BLOCKS * BLOCK * 4ul);
    for (uint32_t i = 0; i < BLOCKS * BLOCK; ++i) v[i] = mine[i] = i * 2654435761u;
    const int zero = open("/dev/zero", O_RDONLY);
    uint32_t wrong = 0, lost = 0;
    BOOL ran = sums && put;
    for (uint32_t round = 0; round < 60 && ran; ++round) {
        const uint32_t at = (round * 7368787u) % (BLOCKS * BLOCK);
        const uint32_t kind = round < 12 ? 0 : round % 8; /* 0 and 4 to 7: nothing changes */
        if (kind == 1) v[at] = mine[at] = round;
        if (kind == 2) ran = read(zero, v + at, 4) == 4, mine[at] = 0;
        ran = ran && run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
            if (kind == 3) {
                const uint32_t where[2] = {at, round};
                [e setComputePipelineState:put];
                [e setBuffer:in offset:0 atIndex:0];
                [e setBytes:where length:sizeof where atIndex:1];
                [e dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
                [e memoryBarrierWithScope:MTLBarrierScopeBuffers];
            }
            [e setComputePipelineState:sums];
            [e setBuffer:in offset:0 atIndex:0];
            [e setBuffer:out offset:0 atIndex:1];
            [e dispatchThreads:MTLSizeMake(BLOCKS, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        });
        if (kind == 3) mine[at] = round;
        lost += v[at] != mine[at];
        const uint32_t *const got = out.contents;
        for (uint32_t b = 0; b < BLOCKS; ++b) {
            uint32_t s = 0;
            for (uint32_t k = 0; k < BLOCK; ++k) s = s * 5u + mine[b * BLOCK + k];
            wrong += got[b] != s;
        }
    }
    close(zero);
    check(ran && !wrong && !lost, [NSString stringWithFormat:@"69 MiB shared buffer, 60 command buffers (%u sums wrong, %u words lost)%s", wrong, lost,
                                                             sums && put ? "" : err.description.UTF8String]);
    free(mine);
}

/* An indirect command buffer that the CPU fills: a chain of kernels, run again with another input and grid, in part, after a
 * reset, and with the encoder's pipeline and buffers */
static void indirect_command_checks(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void step(device const uint *in [[buffer(0)]], device uint *out [[buffer(1)]], constant uint &add [[buffer(2)]],\n"
        "                 uint i [[thread_position_in_grid]]) { out[i] = in[i] * 3u + add; }\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    MTLComputePipelineDescriptor *pd = [MTLComputePipelineDescriptor new];
    pd.computeFunction = [lib newFunctionWithName:@"step"];
    pd.supportIndirectCommandBuffers = YES;
    id<MTLComputePipelineState> p = lib ? [dev newComputePipelineStateWithDescriptor:pd options:0 reflection:nil error:&err] : nil;
    /* a program that didn't ask must hear NO, or it may put a kernel with textures into commands, which hold only buffers */
    pd.supportIndirectCommandBuffers = NO;
    id<MTLComputePipelineState> plain = lib ? [dev newComputePipelineStateWithDescriptor:pd options:0 reflection:nil error:&err] : nil;
    id<MTLComputePipelineState> direct = lib ? [dev newComputePipelineStateWithFunction:pd.computeFunction error:&err] : nil;
    check(p.supportIndirectCommandBuffers && plain && !plain.supportIndirectCommandBuffers && direct && !direct.supportIndirectCommandBuffers,
          @"pipelines support indirect command buffers only when asked to");
    enum { N = 4096, STEPS = 5 };
    MTLIndirectCommandBufferDescriptor *desc = [MTLIndirectCommandBufferDescriptor new];
    desc.commandTypes = MTLIndirectCommandTypeConcurrentDispatch | MTLIndirectCommandTypeConcurrentDispatchThreads;
    desc.inheritBuffers = desc.inheritPipelineState = NO;
    desc.maxKernelBufferBindCount = 31;
    id<MTLIndirectCommandBuffer> icb = [dev newIndirectCommandBufferWithDescriptor:desc maxCommandCount:STEPS options:0];
    desc.inheritBuffers = desc.inheritPipelineState = YES;
    id<MTLIndirectCommandBuffer> bare = [dev newIndirectCommandBufferWithDescriptor:desc maxCommandCount:1 options:0];
    if (!p || !icb || !bare || icb.size != STEPS) {
        check(NO, [NSString stringWithFormat:@"indirect command buffer: %s", err ? err.description.UTF8String : "none made"]);
        return;
    }
    id<MTLBuffer> b[STEPS + 1], add = [dev newBufferWithLength:STEPS * 256 options:MTLResourceStorageModeShared];
    for (int i = 0; i <= STEPS; ++i) b[i] = [dev newBufferWithLength:2 * N * 4 options:MTLResourceStorageModeShared];
    uint32_t *const first = b[0].contents;
    for (uint32_t i = 0; i < 2 * N; ++i) first[i] = i * 2654435761u;
    for (int i = 0; i < STEPS; ++i) {
        ((uint32_t *)add.contents)[i * 64] = i * 7 + 1;
        id<MTLIndirectComputeCommand> c = [icb indirectComputeCommandAtIndex:i];
        [c setComputePipelineState:p];
        [c setKernelBuffer:b[i] offset:0 atIndex:0];
        [c setKernelBuffer:b[i + 1] offset:0 atIndex:1];
        [c setKernelBuffer:add offset:i * 256 atIndex:2];
        [c concurrentDispatchThreadgroups:MTLSizeMake(N / 64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [c setBarrier];
    }
    const id<MTLBuffer> input = b[0], last = b[STEPS];
    uint32_t wrong[4] = {0};
    BOOL ran = run_compute(q, ^(id<MTLComputeCommandEncoder> e) { [e executeCommandsInBuffer:icb withRange:NSMakeRange(0, STEPS)]; });
    for (uint32_t i = 0; i < N; ++i) {
        uint32_t x = first[i];
        for (uint32_t k = 0; k < STEPS; ++k) x = x * 3u + k * 7 + 1;
        wrong[0] += ((uint32_t *)last.contents)[i] != x;
    }
    /* the first command gets another input, another constant and a grid that isn't whole threadgroups */
    [[icb indirectComputeCommandAtIndex:0] setKernelBuffer:b[0] offset:N * 4 atIndex:0];
    [[icb indirectComputeCommandAtIndex:0] concurrentDispatchThreads:MTLSizeMake(100, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    ((uint32_t *)add.contents)[0] = 1000;
    ran &= run_compute(q, ^(id<MTLComputeCommandEncoder> e) { [e executeCommandsInBuffer:icb withRange:NSMakeRange(0, STEPS)]; });
    for (uint32_t i = 0; i < N; ++i) {
        uint32_t x = i < 100 ? first[N + i] * 3u + 1000 : first[i] * 3u + 1;
        for (uint32_t k = 1; k < STEPS; ++k) x = x * 3u + k * 7 + 1;
        wrong[1] += ((uint32_t *)last.contents)[i] != x;
    }
    /* only commands 3 and 4, and 3 was reset */
    memset(last.contents, 0, N * 4);
    [icb resetWithRange:NSMakeRange(3, 1)];
    memset(b[4].contents, 1, N * 4);
    ran &= run_compute(q, ^(id<MTLComputeCommandEncoder> e) { [e executeCommandsInBuffer:icb withRange:NSMakeRange(3, 2)]; });
    for (uint32_t i = 0; i < N; ++i) wrong[2] += ((uint32_t *)last.contents)[i] != 0x01010101u * 3u + 29;
    [[bare indirectComputeCommandAtIndex:0] concurrentDispatchThreadgroups:MTLSizeMake(N / 64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    ran &= run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
        const uint32_t five = 5;
        [e setComputePipelineState:p];
        [e setBuffer:input offset:0 atIndex:0];
        [e setBuffer:last offset:0 atIndex:1];
        [e setBytes:&five length:4 atIndex:2];
        [e executeCommandsInBuffer:bare withRange:NSMakeRange(0, 1)];
    });
    for (uint32_t i = 0; i < N; ++i) wrong[3] += ((uint32_t *)last.contents)[i] != first[i] * 3u + 5;
    check(ran && !(wrong[0] | wrong[1] | wrong[2] | wrong[3]), [NSString stringWithFormat:
        @"indirect command buffers (of %d: %u wrong, %u after changes, %u after a reset, %u with the encoder's state)", N, wrong[0], wrong[1], wrong[2], wrong[3]]);
}

/* Indirect dispatches: threadgroup counts that a kernel of the same encoder writes, at an offset that isn't a multiple of 8,
 * in private memory, zero, and from the CPU */
static void indirect_dispatch_checks(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void counts(device uint *args [[buffer(0)]], constant uint4 &c [[buffer(1)]]) {\n"
        "    args[c.w] = c.x; args[c.w + 1] = c.y; args[c.w + 2] = c.z; }\n"
        "kernel void mark(device uint *out [[buffer(0)]], constant uint &add [[buffer(1)]], uint3 at [[thread_position_in_grid]],\n"
        "                 uint3 n [[threads_per_grid]]) { out[at.x + n.x * (at.y + n.y * at.z)] += add + n.y; }\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    id<MTLComputePipelineState> counts = lib ? [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"counts"] error:&err] : nil;
    id<MTLComputePipelineState> mark = lib ? [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"mark"] error:&err] : nil;
    enum { WORDS = 8192 };
    static const uint32_t groups[4][3] = {{5, 3, 2}, {0, 7, 1}, {17, 2, 1}, {9, 1, 4}};
    id<MTLBuffer> args[3] = {[dev newBufferWithLength:64 options:MTLResourceStorageModeShared],
                             [dev newBufferWithLength:64 options:MTLResourceStorageModePrivate],
                             [dev newBufferWithLength:64 options:MTLResourceStorageModeShared]};
    const id<MTLBuffer> shared = args[0], hidden = args[1], ours = args[2];
    memcpy((uint32_t *)ours.contents + 3, groups[3], 12);
    id<MTLBuffer> out = [dev newBufferWithLength:4 * WORDS * 4 options:MTLResourceStorageModeShared];
    const BOOL ran = counts && mark && run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
        for (uint32_t k = 0; k < 4; ++k) {
            const id<MTLBuffer> from = k == 3 ? ours : k == 2 ? hidden : shared;
            const uint32_t word = k == 3 ? 3 : k * 4 + 1, c[4] = {groups[k][0], groups[k][1], groups[k][2], word}, add = k * 100 + 1;
            if (k < 3) {
                [e setComputePipelineState:counts];
                [e setBuffer:from offset:0 atIndex:0];
                [e setBytes:c length:sizeof c atIndex:1];
                [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            }
            [e setComputePipelineState:mark];
            [e setBuffer:out offset:k * WORDS * 4 atIndex:0];
            [e setBytes:&add length:4 atIndex:1];
            [e dispatchThreadgroupsWithIndirectBuffer:from indirectBufferOffset:word * 4 threadsPerThreadgroup:MTLSizeMake(32, 2, 1)];
        }
    });
    uint32_t wrong[4] = {0};
    for (uint32_t k = 0; k < 4; ++k) {
        const uint32_t threads = groups[k][0] * groups[k][1] * groups[k][2] * 64;
        const uint32_t *const v = (const uint32_t *)out.contents + k * WORDS;
        for (uint32_t i = 0; i < WORDS; ++i) wrong[k] += v[i] != (i < threads ? k * 100 + 1 + groups[k][1] * 2 : 0);
    }
    check(ran && !(wrong[0] | wrong[1] | wrong[2] | wrong[3]), [NSString stringWithFormat:
        @"indirect dispatch (of %d: %u wrong, %u with no threadgroups, %u from private memory, %u from the CPU)%s", WORDS, wrong[0], wrong[1],
        wrong[2], wrong[3], counts && mark ? "" : err.description.UTF8String]);
}

/* Windfall's own windfall_matmul16x8 (metal/llama.cpp/nvidia.metal), in a second product added to the first */
static void warp_matmul_checks(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    NSString *src = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "__attribute__((noinline)) float4 windfall_matmul16x8(float4 s, half4 a, half4 b, half4 c) { return s + simd_sum(float4(a * c + b * c)); }\n"
        "kernel void matmul(device const half4 *a [[buffer(0)]], device const half4 *b [[buffer(1)]], device float4 *c [[buffer(2)]], uint i [[thread_position_in_grid]]) {\n"
        "    const float4 s = windfall_matmul16x8(float4(float(i & 31u)), a[i * 4], a[i * 4 + 1], b[i * 2]);\n"
        "    c[i] = windfall_matmul16x8(s, a[i * 4 + 2], a[i * 4 + 3], b[i * 2 + 1]); }\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    id<MTLComputePipelineState> p = lib ? [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"matmul"] error:&err] : nil;
    if (!p && strstr(err.description.UTF8String ?: "", "matrix instructions"))
        return; /* not an Nvidia card */
    enum { WARPS = 64, N = WARPS * 32 };
    id<MTLBuffer> a = [dev newBufferWithLength:N * 32 options:MTLResourceStorageModeShared];
    id<MTLBuffer> b = [dev newBufferWithLength:N * 16 options:MTLResourceStorageModeShared];
    id<MTLBuffer> c = [dev newBufferWithLength:N * 16 options:MTLResourceStorageModeShared];
    __fp16 *x = a.contents, *y = b.contents;
    for (uint32_t i = 0; i < N * 16; ++i) x[i] = (__fp16)((int)((i * 2654435761u) >> 27) - 16); /* small whole numbers */
    for (uint32_t i = 0; i < N * 8; ++i) y[i] = (__fp16)((int)((i * 2246822519u) >> 27) - 15);
    const BOOL ran = p && run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
        [e setComputePipelineState:p];
        [e setBuffer:a offset:0 atIndex:0];
        [e setBuffer:b offset:0 atIndex:1];
        [e setBuffer:c offset:0 atIndex:2];
        [e dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    });
    uint32_t wrong = 0;
    float off = 0;
    const float *v = c.contents;
    for (uint32_t i = 0; i < N; ++i)
        for (uint32_t j = 0; j < 4; ++j) {
            const uint32_t warp = i / 32 * 32, row = i % 32 / 4 + j / 2 * 8, col = i % 4 * 2 + j % 2;
            float want = (float)(i % 32);
            for (uint32_t k = 0; k < 32; ++k) { /* the thread and the place in it that hold value k of the row and of the column */
                const uint32_t pair = k % 16 / 2, half = pair / 4, at = pair % 4;
                want += (float)x[(warp + row % 8 * 4 + at) * 16 + k / 16 * 8 + half * 4 + row / 8 * 2 + k % 2] *
                        (float)y[(warp + col * 4 + at) * 8 + k / 16 * 4 + half * 2 + k % 2];
            }
            const float d = fabsf(v[i * 4 + j] - want);
            if (d < 0.01f) off = fmaxf(off, d);
            else ++wrong;
        }
    check(ran && !wrong, [NSString stringWithFormat:@"16x16 by 16x8 matrix instructions (%u of %u wrong, the others at most %g off)%s", wrong,
                          N * 4, off, p ? "" : err.description.UTF8String]);
}

/* Windfall's own windfall_matmul16 (metal/llama.cpp/mul_mm_wmma.metal): each choice of the 16 threads that hold the inputs */
static void wave_matmul_checks(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    NSString *src = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "__attribute__((noinline)) float4 windfall_matmul16(float4 s, half4 a, half4 b, half4 c, half4 d, half4 e, half4 f, half4 g, half4 h, uint n) {\n"
        "    return s + simd_sum(float4(a * e + b * f + c * g + d * h) * n); }\n"
        "kernel void matmul(device const half4 *a [[buffer(0)]], device const half4 *b [[buffer(1)]], device float4 *c [[buffer(2)]], uint i [[thread_position_in_grid]]) {\n"
        "    const half4 a0 = a[i * 4], a1 = a[i * 4 + 1], a2 = a[i * 4 + 2], a3 = a[i * 4 + 3], b0 = b[i * 4], b1 = b[i * 4 + 1], b2 = b[i * 4 + 2], b3 = b[i * 4 + 3];\n"
        "#define P(n) c[i * 16 + n] = windfall_matmul16(float4(float(i & 63u)), a0, a1, a2, a3, b0, b1, b2, b3, n);\n"
        "    P(0) P(1) P(2) P(3) P(4) P(5) P(6) P(7) P(8) P(9) P(10) P(11) P(12) P(13) P(14) P(15) }\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    id<MTLComputePipelineState> p = lib ? [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"matmul"] error:&err] : nil;
    if (!p && strstr(err.description.UTF8String ?: "", "matrix instructions")) {
        printf("  matrix instructions: skipped, not on this card yet\n");
        return;
    }
    enum { WAVES = 64, N = WAVES * 64 };
    id<MTLBuffer> a = [dev newBufferWithLength:N * 32 options:MTLResourceStorageModeShared];
    id<MTLBuffer> b = [dev newBufferWithLength:N * 32 options:MTLResourceStorageModeShared];
    id<MTLBuffer> c = [dev newBufferWithLength:N * 256 options:MTLResourceStorageModeShared];
    __fp16 *x = a.contents, *y = b.contents;
    for (uint32_t i = 0; i < N * 16; ++i) { /* small whole numbers */
        x[i] = (__fp16)((int)((i * 2654435761u) >> 27) - 16);
        y[i] = (__fp16)((int)((i * 2246822519u) >> 27) - 15);
    }
    const BOOL ran = p && run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
        [e setComputePipelineState:p];
        [e setBuffer:a offset:0 atIndex:0];
        [e setBuffer:b offset:0 atIndex:1];
        [e setBuffer:c offset:0 atIndex:2];
        [e dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    });
    /* the card cuts bits off its sums: a result can be a little off even for whole numbers */
    uint32_t wrong = 0, group[4] = {0}; /* by 16 threads of the wave */
    float off = 0;
    const float *v = c.contents;
    for (uint32_t i = 0; i < N; ++i)
        for (uint32_t pick = 0; pick < 16; ++pick)
            for (uint32_t j = 0; j < 4; ++j) {
                const uint32_t wave = i / 64 * 64, t = i % 64, row = t / 16 + 4 * j;
                const __fp16 *r = x + (wave + (pick & 3) * 16 + row) * 16, *s = y + (wave + (pick >> 2) * 16 + t % 16) * 16;
                float want = (float)t;
                for (uint32_t k = 0; k < 16; ++k) want += (float)r[k] * (float)s[k];
                const float d = fabsf(v[(i * 16 + pick) * 4 + j] - want);
                if (d < 0.01f) off = fmaxf(off, d);
                else ++wrong, ++group[t / 16];
            }
    check(ran && !wrong, [NSString stringWithFormat:@"16x16 matrix instructions (%u of %u wrong: %u %u %u %u, the others at most %g off)%s", wrong, N * 64,
                          group[0], group[1], group[2], group[3], off,
                          p ? "" : err.description.UTF8String]);
}

static void linked_function_checks(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("Linked visible functions:\n");
    NSError *err = nil;
    id<MTLLibrary> kl = [dev newLibraryWithSource:kLinkedKernel options:nil error:&err];
    id<MTLLibrary> ol = kl ? [dev newLibraryWithSource:kLinkedOuter options:nil error:&err] : nil;
    id<MTLLibrary> il = ol ? [dev newLibraryWithSource:kLinkedInner options:nil error:&err] : nil;
    check(il != nil, [NSString stringWithFormat:@"compile%s%s", il ? "" : ": ", il ? "" : err.description.UTF8String]);
    if (!il) return;
    id<MTLFunction> outer = [ol newFunctionWithName:@"outer"], inner = [il newFunctionWithName:@"inner"];
    for (int kind = 0; kind < 3; ++kind) {
        static const char *const names[] = {"functions, one calling another", "privateFunctions", "a stitched function"};
        err = nil;
        MTLLinkedFunctions *linked = [MTLLinkedFunctions new];
        if (kind == 0) linked.functions = @[ outer, inner ];
        if (kind == 1) linked.privateFunctions = @[ inner, outer ];
        if (kind == 2) {
            id<MTLFunction> f = stitched_outer(
                dev, @[ [il newFunctionWithName:@"twice"], [il newFunctionWithName:@"plus4"] ], &err);
            if (!f) {
                check(NO, [NSString stringWithFormat:@"stitch a function: %s", err ? err.description.UTF8String : "nil"]);
                continue;
            }
            linked.functions = @[ f ];
        }
        MTLComputePipelineDescriptor *desc = [MTLComputePipelineDescriptor new];
        desc.computeFunction = [kl newFunctionWithName:@"apply"];
        desc.linkedFunctions = linked;
        id<MTLComputePipelineState> p = [dev newComputePipelineStateWithDescriptor:desc options:0 reflection:NULL
                                                                            error:&err];
        const uint32_t n = 1000;
        id<MTLBuffer> b = [dev newBufferWithLength:n * 4 options:MTLResourceStorageModeShared];
        float *v = b.contents;
        for (uint32_t i = 0; i < n; ++i) v[i] = (float)i;
        /* 32 threads: a variant compiled after the pipeline was made */
        const BOOL ran = p && run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
            [e setComputePipelineState:p];
            [e setBuffer:b offset:0 atIndex:0];
            [e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        });
        uint32_t wrong = 0;
        for (uint32_t i = 0; i < n; ++i) wrong += v[i] != (float)i * 2.0f + 4.0f;
        check(ran && !wrong, [NSString stringWithFormat:@"%s (%u of %u wrong)%s%s", names[kind], wrong, n, p ? "" : ": ",
                                                        p ? "" : err.description.UTF8String]);
    }
}

/* Binary archives as Blender uses them: one for each pipeline, in a file, which the next start asks for */
static void archive_checks(id<MTLDevice> dev) {
    printf("Binary archives:\n");
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:@"kernel void one(device int *b [[buffer(0)]]) { b[0] = 1; }\n"
                                                    "kernel void two(device int *b [[buffer(0)]]) { b[0] = 2; }\n" options:nil error:&err];
    MTLComputePipelineDescriptor *one = [MTLComputePipelineDescriptor new], *two = [MTLComputePipelineDescriptor new];
    one.computeFunction = [lib newFunctionWithName:@"one"];
    two.computeFunction = [lib newFunctionWithName:@"two"];
    NSURL *file = [NSURL fileURLWithPath:[NSTemporaryDirectory() stringByAppendingPathComponent:@"windfall-test-archive.bin"]];
    [[NSFileManager defaultManager] removeItemAtURL:file error:NULL];
    MTLBinaryArchiveDescriptor *desc = [MTLBinaryArchiveDescriptor new];
    id<MTLBinaryArchive> made = [dev newBinaryArchiveWithDescriptor:desc error:&err];
    const BOOL empty = [made serializeToURL:file error:&err];
    const BOOL saved = [made addComputePipelineFunctionsWithDescriptor:one error:&err] && [made serializeToURL:file error:&err];
    check(made && !empty && saved, @"an archive with one pipeline is saved, an empty one isn't");
    desc.url = file;
    id<MTLBinaryArchive> loaded = [dev newBinaryArchiveWithDescriptor:desc error:&err];
    one.binaryArchives = two.binaryArchives = loaded ? @[ loaded ] : @[];
    const MTLPipelineOption miss = (MTLPipelineOption)4; /* MTLPipelineOptionFailOnBinaryArchiveMiss */
    id<MTLComputePipelineState> in = [dev newComputePipelineStateWithDescriptor:one options:miss reflection:NULL error:&err];
    err = nil;
    id<MTLComputePipelineState> out = [dev newComputePipelineStateWithDescriptor:two options:miss reflection:NULL error:&err];
    check(loaded && in && !out && err, @"loaded again, it has that pipeline and not another one");
    [[NSFileManager defaultManager] removeItemAtURL:file error:NULL];
    err = nil;
    check(![dev newBinaryArchiveWithDescriptor:desc error:&err] && err, @"a file that isn't there is an error");
}

/* More than 65536 threadgroups in y or z: GFX12 counts them in 16 bits. Every thread writes its own word once. */
static void many_groups_checks(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void mark(device atomic_uint *b [[buffer(0)]], uint3 at [[thread_position_in_grid]], uint3 n [[threads_per_grid]],\n"
        "                 uint3 g [[threadgroup_position_in_grid]], uint3 t [[threads_per_threadgroup]]) {\n"
        "    const uint i = at.x + n.x * (at.y + n.y * at.z);\n"
        "    atomic_fetch_add_explicit(&b[i], (i ^ (g.y + g.z * 3u + t.y * 5u + t.z * 7u)) + 1u, memory_order_relaxed); }\n";
    printf("Many threadgroups:\n");
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    id<MTLComputePipelineState> p = lib ? [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"mark"] error:&err] : nil;
    const MTLSize grid[] = {{4, 65536, 1}, {4, 200001, 1}, {2, 3, 140001}, {4, 131072, 2}}, local[] = {{4, 1, 1}, {4, 2, 1}, {2, 2, 2}, {4, 1, 1}};
    for (int k = 0; k < 4; ++k) {
        const uint32_t X = (uint32_t)grid[k].width, Y = (uint32_t)grid[k].height, Z = (uint32_t)grid[k].depth, n = X * Y * Z;
        const uint32_t ly = (uint32_t)local[k].height, lz = (uint32_t)local[k].depth;
        id<MTLBuffer> b = [dev newBufferWithLength:n * 4ul options:MTLResourceStorageModeShared];
        uint32_t *v = b.contents, wrong = 0;
        memset(v, 0, n * 4ul);
        const MTLSize size = grid[k], tg = local[k];
        const BOOL ran = p && run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
            [e setComputePipelineState:p];
            [e setBuffer:b offset:0 atIndex:0];
            [e dispatchThreads:size threadsPerThreadgroup:tg];
        });
        for (uint32_t i = 0; i < n; ++i) {
            const uint32_t y = i / X % Y, z = i / X / Y, gy = y / ly, gz = z / lz;
            const uint32_t ty = Y - gy * ly < ly ? Y - gy * ly : ly, tz = Z - gz * lz < lz ? Z - gz * lz : lz;
            wrong += v[i] != (i ^ (gy + gz * 3u + ty * 5u + tz * 7u)) + 1u;
        }
        check(ran && !wrong, [NSString stringWithFormat:@"%ux%ux%u threads in groups of %ux%ux%u (%u of %u wrong)%s", X, Y, Z,
                                                        (uint32_t)tg.width, ly, lz, wrong, n, p ? "" : err.description.UTF8String]);
    }
}

/* Few threadgroups of several SIMD-groups, which an Nvidia card may take apart (paco_nvidia.h, paco_nv_spreads): every thread
 * still knows its place. The one with a barrier can't be taken apart. */
static void few_groups_checks(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "#define PLACE uint3 at [[thread_position_in_grid]], uint3 n [[threads_per_grid]], uint3 g [[threadgroup_position_in_grid]],\\\n"
        "    uint3 l [[thread_position_in_threadgroup]], uint i [[thread_index_in_threadgroup]], uint3 t [[threads_per_threadgroup]],\\\n"
        "    uint s [[simdgroup_index_in_threadgroup]], uint lane [[thread_index_in_simdgroup]]\n"
        "static void put(device uint4 *b, uint sum, uint3 at, uint3 n, uint3 g, uint3 l, uint i, uint3 t, uint s, uint lane) {\n"
        "    b[at.x + n.x * (at.y + n.y * at.z)] = uint4(g.x | g.y << 10 | g.z << 20, l.x | l.y << 10 | l.z << 20,\n"
        "        i | t.x << 11 | t.y << 22, s | lane << 8 | sum << 16); }\n"
        "kernel void apart(device uint4 *b [[buffer(0)]], PLACE) { put(b, simd_sum(i & 63), at, n, g, l, i, t, s, lane); }\n"
        "kernel void alone(device uint4 *b [[buffer(0)]], uint3 at [[thread_position_in_grid]], uint3 n [[threads_per_grid]],\n"
        "    uint3 g [[threadgroup_position_in_grid]], uint3 l [[thread_position_in_threadgroup]],\n"
        "    uint i [[thread_index_in_threadgroup]], uint3 t [[threads_per_threadgroup]]) { put(b, 0, at, n, g, l, i, t, i / 32, i % 32); }\n"
        "kernel void whole(device uint4 *b [[buffer(0)]], threadgroup uint *m [[threadgroup(0)]], PLACE) {\n"
        "    m[i] = i; threadgroup_barrier(mem_flags::mem_threadgroup);\n"
        "    put(b, simd_sum(m[t.x * t.y * t.z - 1 - i] & 63), at, n, g, l, i, t, s, lane); }\n";
    printf("Few threadgroups:\n");
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    const MTLSize grid[] = {{40, 160, 1}, {40, 160, 1}, {130, 7, 3}, {60, 90, 5}, {96, 5, 2}, {4096, 64, 1},
                            /* "alone": SIMD-groups half full, whole, of another shape than 8 threads wide, and partial threadgroups */
                            {40, 160, 1}, {80, 320, 1}, {128, 64, 2}, {60, 90, 5}, {43, 150, 1}};
    const MTLSize local[] = {{8, 32, 1}, {8, 32, 1}, {64, 1, 1}, {16, 8, 4}, {48, 2, 1}, {8, 8, 1},
                             {8, 32, 1}, {8, 32, 1}, {32, 4, 1}, {16, 8, 4}, {8, 32, 1}};
    for (int k = 0; k < 11; ++k) {
        NSString *const name = k == 1 ? @"whole" : k < 6 ? @"apart" : @"alone";
        id<MTLComputePipelineState> p = lib ? [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:name] error:&err] : nil;
        const uint32_t X = (uint32_t)grid[k].width, Y = (uint32_t)grid[k].height, Z = (uint32_t)grid[k].depth, n = X * Y * Z;
        const uint32_t lx = (uint32_t)local[k].width, ly = (uint32_t)local[k].height, lz = (uint32_t)local[k].depth;
        id<MTLBuffer> b = [dev newBufferWithLength:n * 16ul options:MTLResourceStorageModeShared];
        memset(b.contents, 0xff, n * 16ul);
        const MTLSize size = grid[k], tg = local[k];
        const BOOL ran = p && run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
            [e setComputePipelineState:p];
            [e setBuffer:b offset:0 atIndex:0];
            if (k == 1) [e setThreadgroupMemoryLength:1024 atIndex:0];
            [e dispatchThreads:size threadsPerThreadgroup:tg];
        });
        uint32_t wrong = 0;
        for (uint32_t j = 0; j < n; ++j) {
            const uint32_t *v = (const uint32_t *)b.contents + 4 * j, x = j % X, y = j / X % Y, z = j / X / Y;
            const uint32_t gx = x / lx, gy = y / ly, gz = z / lz, px = x % lx, py = y % ly, pz = z % lz;
            const uint32_t tx = MIN(X - gx * lx, lx), ty = MIN(Y - gy * ly, ly), tz = MIN(Z - gz * lz, lz);
            const uint32_t i = px + tx * (py + ty * pz), all = tx * ty * tz;
            uint32_t sum = 0; /* over the SIMD-group, 0 in "alone"; the other kernel reads the threadgroup backwards */
            for (uint32_t w = i & ~31u; k < 6 && w < all && w < (i & ~31u) + 32; ++w) sum += (k == 1 ? all - 1 - w : w) & 63;
            wrong += v[0] != (gx | gy << 10 | gz << 20) || v[1] != (px | py << 10 | pz << 20) ||
                     v[2] != (i | tx << 11 | ty << 22) || v[3] != (i / 32 | (i & 31) << 8 | sum << 16);
        }
        check(ran && !wrong, [NSString stringWithFormat:@"%ux%ux%u threads in groups of %ux%ux%u, %@ (%u of %u wrong)%s", X, Y, Z, lx, ly, lz,
                                                        name, wrong, n, p ? "" : err.description.UTF8String]);
    }
}

/* Small launches in layers: each reads two results of the layer before, at scattered places, so one that starts too early or
 * sees old values shows. The numbers grow by one per layer. Also that the CPU sees the last layer. */
static void dependent_launch_checks(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void layer(device const uint *a [[buffer(0)]], device const uint *b [[buffer(1)]], device uint *out [[buffer(2)]],\n"
        "                  constant uint2 &p [[buffer(3)]], uint i [[thread_position_in_grid]]) {\n"
        "    const uint at = (i * 40503u + p.y) & (p.x - 1); out[i] = min(a[at], b[at]) + 1; }\n";
    enum { kLayers = 1000 };
    printf("Launches that need earlier ones:\n");
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    id<MTLComputePipelineState> pso = lib ? [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"layer"] error:&err] : nil;
    const uint32_t sizes[] = {32, 4096, 262144};
    for (int s = 0; s < 3; ++s)
        for (uint32_t width = 1; width <= 3; ++width) {
            const uint32_t n = sizes[s];
            NSMutableArray<id<MTLBuffer>> *b = [NSMutableArray array]; /* even layers' results, then odd ones' */
            for (uint32_t k = 0; k < 2 * width; ++k) {
                [b addObject:[dev newBufferWithLength:n * 4ul options:MTLResourceStorageModeShared]];
                memset(b[k].contents, 0, n * 4ul);
            }
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoderWithDispatchType:width > 1 ? MTLDispatchTypeConcurrent : MTLDispatchTypeSerial];
            if (pso) [e setComputePipelineState:pso];
            for (uint32_t i = 0; pso && i < kLayers; ++i) {
                if (i && width > 1) [e memoryBarrierWithScope:MTLBarrierScopeBuffers];
                const uint32_t from = (i & 1) * width, to = width - from;
                for (uint32_t k = 0; k < width; ++k) {
                    const uint32_t p[2] = {n, i * 7919u + k * 31u};
                    [e setBuffer:b[from + k] offset:0 atIndex:0];
                    [e setBuffer:b[from + (k + 1) % width] offset:0 atIndex:1];
                    [e setBuffer:b[to + k] offset:0 atIndex:2];
                    [e setBytes:p length:sizeof p atIndex:3];
                    [e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                }
            }
            [e endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            uint32_t wrong = 0;
            for (uint32_t k = 0; k < 2 * width; ++k)
                for (uint32_t i = 0; i < n; ++i) wrong += ((const uint32_t *)b[k].contents)[i] != kLayers - (k >= width);
            check(pso && cb.status == MTLCommandBufferStatusCompleted && !wrong,
                  [NSString stringWithFormat:@"%u layers of %u launches of %u threads (%u of %u wrong)%s", kLayers, width, n, wrong,
                                             2 * width * n, pso ? "" : err.description.UTF8String]);
        }
}

/* A launch that reads what thousands of threadgroups before it added up with atomics, like the histograms of Geekbench's RAW test:
 * on Blackwell the last ones were still on their way when the reader started, if the first launch started it (WINDFALL_CHAIN=1). Two command buffers at
 * a time, so that the second one's commands arrive while the first one's launches run. */
static void late_atomics_checks(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void clear(device uint *h [[buffer(0)]], uint i [[thread_position_in_grid]]) { h[i] = 0; }\n"
        "kernel void count(device const uint *a [[buffer(0)]], device atomic_uint *h [[buffer(1)]], constant uint &seed [[buffer(2)]],\n"
        "                  threadgroup atomic_uint *t [[threadgroup(0)]], uint i [[thread_position_in_grid]], uint l [[thread_index_in_threadgroup]]) {\n"
        "    if (l < 256) atomic_store_explicit(&t[l], 0, memory_order_relaxed);\n"
        "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
        "    atomic_fetch_add_explicit(&t[(a[i & 0xfffff] + seed) & 255], 1, memory_order_relaxed);\n"
        "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
        "    if (l < 256) atomic_fetch_add_explicit(&h[l], atomic_load_explicit(&t[l], memory_order_relaxed), memory_order_relaxed);\n"
        "}\n"
        "kernel void sum(device const uint *h [[buffer(0)]], device uint *o [[buffer(1)]], constant uint &at [[buffer(2)]],\n"
        "                threadgroup uint *t [[threadgroup(0)]], uint i [[thread_position_in_grid]], uint l [[thread_index_in_threadgroup]]) {\n"
        "    t[l] = h[i];\n"
        "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
        "    if (l) return;\n"
        "    uint s = 0;\n"
        "    for (uint k = 0; k < 128; ++k) s += t[k];\n"
        "    o[at * 2 + i / 128] = s;\n"
        "}\n";
    enum { kRounds = 1000, kGroups = 8192 };
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    id<MTLComputePipelineState> p[3] = {nil, nil, nil};
    NSArray<NSString *> *names = @[@"clear", @"count", @"sum"];
    for (int k = 0; lib && k < 3; ++k) p[k] = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:names[k]] error:&err];
    const BOOL built = p[0] && p[1] && p[2];
    id<MTLBuffer> a = [dev newBufferWithLength:4u << 20 options:MTLResourceStorageModeShared];
    id<MTLBuffer> h = [dev newBufferWithLength:1024 options:MTLResourceStorageModePrivate];
    id<MTLBuffer> o = [dev newBufferWithLength:kRounds * 8 options:MTLResourceStorageModeShared];
    for (uint32_t i = 0; i < 1u << 20; ++i) ((uint32_t *)a.contents)[i] = i * 0x9e3779b9u >> 24;
    memset(o.contents, 0, kRounds * 8);
    id<MTLCommandBuffer> cb = nil;
    for (uint32_t i = 0; built && i < kRounds;) {
        cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        for (const uint32_t to = i + 4; i < to; ++i) {
            [e setBuffer:h offset:0 atIndex:0];
            [e setComputePipelineState:p[0]];
            [e dispatchThreadgroups:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [e setComputePipelineState:p[1]];
            [e setBuffer:a offset:0 atIndex:0];
            [e setBuffer:h offset:0 atIndex:1];
            [e setBytes:&i length:4 atIndex:2];
            [e setThreadgroupMemoryLength:1024 atIndex:0];
            [e dispatchThreadgroups:MTLSizeMake(kGroups, 1, 1) threadsPerThreadgroup:MTLSizeMake(512, 1, 1)];
            [e setComputePipelineState:p[2]];
            [e setBuffer:h offset:0 atIndex:0];
            [e setBuffer:o offset:0 atIndex:1];
            [e setBytes:&i length:4 atIndex:2];
            [e setThreadgroupMemoryLength:512 atIndex:0];
            [e dispatchThreadgroups:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
        }
        [e endEncoding];
        [cb commit];
        if (!(i / 4 & 1)) [cb waitUntilCompleted];
    }
    [cb waitUntilCompleted];
    uint32_t wrong = 0;
    for (uint32_t i = 0; i < kRounds; ++i) {
        const uint32_t *s = (const uint32_t *)o.contents + i * 2;
        wrong += s[0] + s[1] != kGroups * 512u;
    }
    check(built && cb.status == MTLCommandBufferStatusCompleted && !wrong,
          [NSString stringWithFormat:@"%u sums of what %u threadgroups counted (%u wrong)%s", kRounds, kGroups, wrong, built ? "" : err.description.UTF8String]);
}

/* A loop that reads buffers into threadgroup memory, waits and computes: an Nvidia card reads the next round's values while it
 * computes this one's (aco/paco_nak.c, read_ahead_loop). One round, many, and one behind which the buffer ends. */
static void read_ahead_checks(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void rounds(device const uint4 *a [[buffer(0)]], device const uint *w [[buffer(1)]], constant uint &n [[buffer(2)]],\n"
        "                   device uint4 *o [[buffer(3)]], threadgroup uint4 *m [[threadgroup(0)]],\n"
        "                   uint i [[thread_position_in_grid]], uint l [[thread_position_in_threadgroup]]) {\n"
        "    uint4 s = 0;\n"
        "    for (uint k = 0; k < n; ++k) {\n"
        "        m[l] = a[k * 128 + l];\n"
        "        const uint x = w[k * 128 + l];\n"
        "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
        "        s = s * 3 + m[(l + 1) % 128] * x + m[l ^ 64] + k;\n"
        "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
        "    }\n"
        "    o[i] = s;\n"
        "}\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    id<MTLComputePipelineState> p = lib ? [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"rounds"] error:&err] : nil;
    const uint32_t rounds[] = {0, 1, 2, 9, 72};
    uint32_t wrong = 0;
    BOOL ran = p != nil;
    for (int t = 0; t < 5 && ran; ++t) {
        const uint32_t n = rounds[t], count = MAX(n, 1u) * 128;
        id<MTLBuffer> a = [dev newBufferWithLength:count * 16ul options:MTLResourceStorageModeShared];
        id<MTLBuffer> w = [dev newBufferWithLength:count * 4ul options:MTLResourceStorageModeShared];
        id<MTLBuffer> o = [dev newBufferWithLength:256 * 16ul options:MTLResourceStorageModeShared];
        uint32_t *va = a.contents, *vw = w.contents;
        for (uint32_t i = 0; i < count * 4; ++i) va[i] = i * 0x9e3779b9u;
        for (uint32_t i = 0; i < count; ++i) vw[i] = i * 0x85ebca6bu + 7u;
        ran = run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
            [e setComputePipelineState:p];
            [e setBuffer:a offset:0 atIndex:0];
            [e setBuffer:w offset:0 atIndex:1];
            [e setBytes:&n length:4 atIndex:2];
            [e setBuffer:o offset:0 atIndex:3];
            [e setThreadgroupMemoryLength:128 * 16 atIndex:0];
            [e dispatchThreads:MTLSizeMake(256, 1, 1) threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
        });
        for (uint32_t j = 0; j < 256 * 4; ++j) {
            const uint32_t l = j / 4 % 128, c = j % 4;
            uint32_t s = 0;
            for (uint32_t k = 0; k < n; ++k)
                s = s * 3 + va[(k * 128 + (l + 1) % 128) * 4 + c] * vw[k * 128 + l] + va[(k * 128 + (l ^ 64)) * 4 + c] + k;
            wrong += ((const uint32_t *)o.contents)[j] != s;
        }
    }
    check(ran && !wrong, [NSString stringWithFormat:@"rounds that read, wait and compute (%u wrong)%s", wrong, p ? "" : err.description.UTF8String]);
}

/* llvm.fshl and llvm.fshr: rotations and shifts across two words */
static void funnel_shift_checks(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void turn(device uint *b [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
        "    const uint x = i * 0x9e3779b9u + 1u, n = i & 31u;\n"
        "    b[i * 3] = rotate(x, n); b[i * 3 + 1] = (x << 13) | (x >> 19); b[i * 3 + 2] = (x >> n) | (x << ((32u - n) & 31u)); }\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    id<MTLComputePipelineState> p = lib ? [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"turn"] error:&err] : nil;
    const uint32_t n = 4096;
    id<MTLBuffer> b = [dev newBufferWithLength:n * 12ul options:MTLResourceStorageModeShared];
    const BOOL ran = p && run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
        [e setComputePipelineState:p];
        [e setBuffer:b offset:0 atIndex:0];
        [e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    });
    uint32_t wrong = 0;
    const uint32_t *v = b.contents;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t x = i * 0x9e3779b9u + 1u, s = i & 31u, r = (32u - s) & 31u;
        wrong += v[i * 3] != (x << s | x >> r) || v[i * 3 + 1] != (x << 13 | x >> 19) || v[i * 3 + 2] != (x >> s | x << r);
    }
    check(ran && !wrong, [NSString stringWithFormat:@"rotations (%u of %u wrong)%s", wrong, n, p ? "" : err.description.UTF8String]);
}

/* Neighboring bytes and halves from every alignment, up to the buffer's last byte: compilers read them as whole words */
static void narrow_load_checks(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "struct block { half d; char q[32]; };\n"
        "kernel void bytes(device const uchar *a [[buffer(0)]], device uint *o [[buffer(1)]], uint i [[thread_position_in_grid]]) {\n"
        "    uint s = 0; for (uint j = 0; j < 8; j++) s = s * 31u + a[i + j];\n"
        "    for (uint j = 0; j < 3; j++) s = s * 37u + a[i + 5 + j];\n"
        "    o[i] = s; }\n"
        "kernel void blocks(device const block *a [[buffer(0)]], device int *o [[buffer(1)]], uint i [[thread_position_in_grid]]) {\n"
        "    int s = 0; for (uint j = 0; j < 32; j++) s = s * 31 + a[i].q[j];\n"
        "    o[i] = s * 31 + int(as_type<ushort>(a[i].d)); }\n"
        "kernel void halves(device const ushort *a [[buffer(0)]], device uint *o [[buffer(1)]], uint i [[thread_position_in_grid]]) {\n"
        "    uint s = 0; for (uint j = 0; j < 7; j++) s = s * 31u + a[i + j];\n"
        "    o[i] = s; }\n"
        /* what another SIMD-group wrote, after having read the old value: a barrier must empty the processor's cache */
        "kernel void swap(device uint *a [[buffer(0)]], device uint *o [[buffer(1)]], uint i [[thread_position_in_grid]],\n"
        "                 uint l [[thread_position_in_threadgroup]]) {\n"
        "    const uint other = i - l + ((l + 32u) & 63u); uint s = a[other];\n"
        "    for (uint k = 0; k < 8; k++) {\n"
        "        threadgroup_barrier(mem_flags::mem_device); a[i] = a[i] + i + k;\n"
        "        threadgroup_barrier(mem_flags::mem_device); s = s * 31u + a[other]; }\n"
        "    o[i] = s; }\n"
        /* llama.cpp and MPS read and write vectors that are only aligned as their elements are */
        "kernel void vectors(device const uint *a [[buffer(0)]], device uint *o [[buffer(1)]], uint i [[thread_position_in_grid]]) {\n"
        "    const uint4 v = *(device const uint4 *)(a + i * 4u + 1u);\n"
        "    const ushort4 h = *(device const ushort4 *)((device const ushort *)a + i * 4u + 1u);\n"
        "    *(device uint4 *)(o + i * 4u + 1u) = v * 31u + uint4(h); if (i == 0) o[0] = 7; }\n"
        /* each byte of a word as a number with a point: Intel's cards take only the lowest one in a single step */
        "kernel void floats(device const uint *a [[buffer(0)]], device uint *o [[buffer(1)]], uint i [[thread_position_in_grid]]) {\n"
        "    const float4 u = float4(as_type<uchar4>(a[i])), s = float4(as_type<char4>(a[i]));\n"
        "    o[i] = uint(dot(u, float4(1, 3, 9, 27)) + dot(s, float4(2, 7, 11, 13)) + 65536.0f); }\n";
    static const char *const names[] = {"bytes", "blocks", "halves", "swap", "vectors", "floats"};
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    const uint32_t size = 64u << 10; /* whole pages: a read past the end finds nothing there */
    for (uint32_t kind = 0; kind < 6; ++kind) {
        id<MTLComputePipelineState> p = lib ? [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@(names[kind])] error:&err] : nil;
        const uint32_t n = kind == 0 ? size - 7 : kind == 1 ? size / 34 : kind == 2 ? size / 2 - 6 : kind == 4 ? size / 4 - 3 : size / 4;
        const uint32_t threads = kind == 4 ? n / 4 : n;
        id<MTLBuffer> a = [dev newBufferWithLength:size options:MTLResourceStorageModeShared];
        id<MTLBuffer> o = [dev newBufferWithLength:n * 4ul options:MTLResourceStorageModeShared];
        uint8_t *v = a.contents, *old = malloc(size);
        for (uint32_t i = 0; i < size; ++i) v[i] = (uint8_t)((i * 0x9e3779b9u) >> 23);
        memcpy(old, v, size);
        const BOOL ran = p && run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
            [e setComputePipelineState:p];
            [e setBuffer:a offset:0 atIndex:0];
            [e setBuffer:o offset:0 atIndex:1];
            [e dispatchThreads:MTLSizeMake(threads, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        });
        uint32_t wrong = 0;
        const uint32_t *got = o.contents;
        for (uint32_t i = 0; i < n; ++i) {
            uint32_t s = 0;
            if (kind == 0) {
                for (uint32_t j = 0; j < 8; ++j) s = s * 31u + old[i + j];
                for (uint32_t j = 0; j < 3; ++j) s = s * 37u + old[i + 5 + j];
            } else if (kind == 1) {
                for (uint32_t j = 0; j < 32; ++j) s = s * 31u + (uint32_t)(int8_t)old[i * 34 + 2 + j];
                s = s * 31u + (old[i * 34] | (uint32_t)old[i * 34 + 1] << 8);
            } else if (kind == 2) {
                for (uint32_t j = 0; j < 7; ++j) s = s * 31u + (old[(i + j) * 2] | (uint32_t)old[(i + j) * 2 + 1] << 8);
            } else if (kind == 4) {
                const uint32_t e = i ? i - 1 : 0;
                uint32_t w;
                uint16_t h;
                memcpy(&w, old + (e + 1) * 4ul, 4);
                memcpy(&h, old + (e + 1) * 2ul, 2);
                s = i ? w * 31u + h : 7;
            } else if (kind == 5) {
                static const uint32_t kPlain[4] = {1, 3, 9, 27}, kSigned[4] = {2, 7, 11, 13};
                s = 65536;
                for (uint32_t j = 0; j < 4; ++j) s += kPlain[j] * old[i * 4 + j] + kSigned[j] * (uint32_t)(int8_t)old[i * 4 + j];
            } else {
                const uint32_t other = (i & ~63u) + (((i & 63u) + 32u) & 63u);
                uint32_t w;
                memcpy(&w, old + other * 4ul, 4);
                s = w;
                for (uint32_t k = 0; k < 8; ++k) s = s * 31u + (w += other + k);
            }
            wrong += got[i] != s;
        }
        free(old);
        check(ran && !wrong, [NSString stringWithFormat:@"%s in a buffer (%u of %u wrong)%s", kind == 3 ? "another SIMD-group's writes" : names[kind],
                              wrong, n, p ? "" : err.description.UTF8String]);
    }
}

/* Threads that count in one place, as Cycles fills its queues: a warp may add once for all of its threads, but every thread
 * still gets a number of its own. In a loop, and with other amounts than 1. */
static void counter_checks(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void fill(device atomic_uint *n [[buffer(0)]], device atomic_uint *seen [[buffer(1)]], uint i [[thread_position_in_grid]]) {\n"
        "    if ((i * 2654435761u) >> 30 == 0u) return;\n"
        "    for (uint k = 0; k <= i % 5u; ++k) {\n"
        "        const uint at = atomic_fetch_add_explicit(&n[k & 1u], 1u + (i & 1u), memory_order_relaxed);\n"
        "        for (uint j = 0; j <= (i & 1u); ++j) atomic_fetch_add_explicit(&seen[(k & 1u) * 262144u + at + j], 1u, memory_order_relaxed); } }\n";
    printf("Threads that count in one place:\n");
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    id<MTLComputePipelineState> p = lib ? [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"fill"] error:&err] : nil;
    const uint32_t threads = 40000;
    id<MTLBuffer> n = [dev newBufferWithLength:8 options:MTLResourceStorageModeShared];
    id<MTLBuffer> seen = [dev newBufferWithLength:2 * 262144 * 4 options:MTLResourceStorageModeShared];
    uint32_t *c = n.contents, *s = seen.contents, want[2] = {0, 0}, wrong = 0;
    memset(c, 0, 8);
    memset(s, 0, 2 * 262144 * 4);
    for (uint32_t i = 0; i < threads; ++i)
        for (uint32_t k = 0; (i * 2654435761u) >> 30 && k <= i % 5; ++k) want[k & 1] += 1 + (i & 1);
    const BOOL ran = p && run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
        [e setComputePipelineState:p];
        [e setBuffer:n offset:0 atIndex:0];
        [e setBuffer:seen offset:0 atIndex:1];
        [e dispatchThreads:MTLSizeMake(threads, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    });
    for (uint32_t k = 0; k < 2; ++k)
        for (uint32_t i = 0; i < 262144; ++i) wrong += s[k * 262144 + i] != (i < want[k]);
    check(ran && c[0] == want[0] && c[1] == want[1] && !wrong,
          [NSString stringWithFormat:@"counted %u and %u of %u and %u, %u numbers wrong%s%s", c[0], c[1], want[0], want[1], wrong,
                                     err ? ": " : "", err ? err.description.UTF8String : ""]);
}

/* Private arrays, most of them too large for registers, with the whole GPU busy. */
static void private_array_checks(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    const uint32_t most = strstr(dev.name.UTF8String, "Intel") ? 1900 : 2560; /* Intel's cards have 2048 words for each thread */
    NSString *const src = [NSString stringWithFormat:@"#include <metal_stdlib>\nusing namespace metal;\n"
        "template <int N> static uint walk(uint i) {\n"
        "    uint a[N];\n"
        "    for (int k = 0; k < N; ++k) a[k] = i * 31u + uint(k);\n"
        "    for (int r = 0; r < 200; ++r) { const uint at = (i + uint(r) * 7u) %% N; a[at] += a[(at + 13u) %% N] ^ uint(r); }\n"
        "    uint s = 0; for (int k = 0; k < N; ++k) s = s * 33u + a[k]; return s; }\n"
        "kernel void small(device uint *b [[buffer(0)]], uint i [[thread_position_in_grid]]) { b[i] = walk<96>(i); }\n"
        "kernel void medium(device uint *b [[buffer(0)]], uint i [[thread_position_in_grid]]) { b[i] = walk<256>(i); }\n"
        "kernel void large(device uint *b [[buffer(0)]], uint i [[thread_position_in_grid]]) { b[i] = walk<700>(i); }\n"
        "kernel void huge(device uint *b [[buffer(0)]], uint i [[thread_position_in_grid]]) { b[i] = walk<%u>(i); }\n"
        "struct record { uint w[20]; };\n" /* each thread at another place */
        "kernel void records(device uint *b [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
        "    record a[64];\n"
        "    for (uint k = 0; k < 64; ++k) for (uint w = 0; w < 20; ++w) a[k].w[w] = (i + 3 * k) * (w + 1);\n"
        "    uint s = 0;\n"
        "    for (uint r = 0; r < 40; ++r) {\n"
        "        thread record &x = a[(i * 5 + r * 11) %% 64];\n"
        "        s = s * 31 + (x.w[1] ^ x.w[2] ^ x.w[3]) + x.w[6] * x.w[7] + x.w[17];\n"
        "        thread record &y = a[(i + r * 7) %% 64];\n"
        "        y.w[2] += s; y.w[3] ^= r; y.w[4] = s >> 3; y.w[9] = r; y.w[10] = s; y.w[19] += 1;\n"
        "    }\n"
        "    for (uint k = 0; k < 64; ++k) for (uint w = 0; w < 20; ++w) s = s * 33 + a[k].w[w];\n"
        "    b[i] = s; }\n", most];
    printf("Private arrays:\n");
    NSError *err = nil;
    /* First a small array alone, while there is scratch memory for the most waves: that hung a Radeon Pro W5500 */
    id<MTLLibrary> first = [dev newLibraryWithSource:[src stringByAppendingString:@"kernel void few(device uint *b [[buffer(0)]], uint i [[thread_position_in_grid]]) { b[i] = walk<160>(i); }\n"]
                                             options:nil error:&err];
    id<MTLComputePipelineState> few = first ? [dev newComputePipelineStateWithFunction:[first newFunctionWithName:@"few"] error:&err] : nil;
    for (uint32_t group = 64; few && group >= 32; group /= 2) {
        enum { kThreads = 64000, kFew = 160 };
        id<MTLBuffer> b = [dev newBufferWithLength:kThreads * 4ul options:MTLResourceStorageModeShared];
        const BOOL ran = run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
            [e setComputePipelineState:few];
            [e setBuffer:b offset:0 atIndex:0];
            [e dispatchThreadgroups:MTLSizeMake(4000 / group, 1, 1) threadsPerThreadgroup:MTLSizeMake(group, 1, 1)];
            [e dispatchThreadgroups:MTLSizeMake(kThreads / group, 1, 1) threadsPerThreadgroup:MTLSizeMake(group, 1, 1)];
        });
        const uint32_t *v = b.contents;
        uint32_t wrong = 0, a[kFew];
        for (uint32_t i = 0; i < kThreads; i += 97) {
            for (uint32_t j = 0; j < kFew; ++j) a[j] = i * 31u + j;
            for (uint32_t r = 0; r < 200; ++r) { const uint32_t at = (i + r * 7u) % kFew; a[at] += a[(at + 13u) % kFew] ^ r; }
            uint32_t s = 0;
            for (uint32_t j = 0; j < kFew; ++j) s = s * 33u + a[j];
            wrong += v[i] != s;
        }
        check(ran && !wrong, [NSString stringWithFormat:@"private array of %u words in threadgroups of %u (%u wrong)", kFew, group, wrong]);
    }
    if (!few) check(NO, [NSString stringWithFormat:@"a small private array: %s", err.description.UTF8String]);
    /* 300 numbers kept beside an array of 5 KiB: more than the registers hold, so that some are spilled behind it */
    NSMutableString *all = [NSMutableString stringWithString:src];
    [all appendString:@"kernel void spills(device uint *b [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n    uint a[1280];\n"
                       "    for (uint k = 0; k < 1280; ++k) a[k] = i + k;\n   "];
    for (int k = 0; k < 300; ++k) [all appendFormat:@" uint l%d = i + %d;", k, k];
    [all appendString:@"\n    for (uint r = 0; r < 50; ++r) {\n        const uint v = a[(i + r * 3) % 1280] += l0;\n        const uint l300 = l0;\n       "];
    for (int k = 0; k < 300; ++k) [all appendFormat:@" l%d = (l%d * %d) ^ v;", k, k + 1, 2 * k + 3];
    [all appendString:@"\n    }\n    uint s = a[(i + 9) % 1280];\n   "];
    for (int k = 0; k < 300; ++k) [all appendFormat:@" s = s * 31 + l%d;", k];
    [all appendString:@"\n    b[i] = s; }\n"];
    id<MTLLibrary> lib = [dev newLibraryWithSource:all options:nil error:&err];
    id<MTLComputePipelineState> p[4] = {nil, nil, nil, nil};
    static NSString *const names[] = {@"small", @"medium", @"large", @"huge"};
    const uint32_t words[] = {96, 256, 700, most}; /* in registers, the others in scratch memory: up to 640 KiB per wave of 64 threads */
    int count = 0;
    while (count < 4 && lib && (p[count] = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:names[count]] error:&err])) ++count;
    if (count < 4) {
        check(NO, [NSString stringWithFormat:@"kernels with private arrays: %s", err.description.UTF8String]);
        return;
    }
    static const uint32_t sizes[] = {64, 300000}; /* one wave, then more than fit on the card at once */
    for (int t = 0; t < 2 && count; ++t) {
        const uint32_t n = sizes[t];
        id<MTLBuffer> b[4];
        for (int k = 0; k < count; ++k) b[k] = [dev newBufferWithLength:n * 4ul options:MTLResourceStorageModeShared];
        const id<MTLComputePipelineState> *const kernels = p;
        const id<MTLBuffer> *const out = b;
        const BOOL ran = run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
            for (int k = 0; k < 2 * count; ++k) {
                [e setComputePipelineState:kernels[k % count]];
                [e setBuffer:out[k % count] offset:0 atIndex:0];
                [e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            }
        });
        for (int k = 0; k < count; ++k) {
            const uint32_t N = words[k], *v = b[k].contents;
            uint32_t wrong = 0, a[2560];
            for (uint32_t i = 0; i < n; i += t ? 97 : 1) {
                for (uint32_t j = 0; j < N; ++j) a[j] = i * 31u + j;
                for (uint32_t r = 0; r < 200; ++r) { const uint32_t at = (i + r * 7u) % N; a[at] += a[(at + 13u) % N] ^ r; }
                uint32_t s = 0;
                for (uint32_t j = 0; j < N; ++j) s = s * 33u + a[j];
                wrong += v[i] != s;
            }
            check(ran && !wrong, [NSString stringWithFormat:@"private array of %u words, %u threads (%u wrong)", N, n, wrong]);
        }
    }
    id<MTLComputePipelineState> records = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"records"] error:&err];
    const uint32_t n = 100000;
    id<MTLBuffer> b = [dev newBufferWithLength:n * 4ul options:MTLResourceStorageModeShared];
    const BOOL ran = records && run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
        [e setComputePipelineState:records];
        [e setBuffer:b offset:0 atIndex:0];
        [e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    });
    const uint32_t *v = b.contents;
    uint32_t wrong = 0;
    for (uint32_t i = 0; i < n; i += 97) {
        uint32_t a[64][20], s = 0;
        for (uint32_t k = 0; k < 64; ++k) for (uint32_t w = 0; w < 20; ++w) a[k][w] = (i + 3 * k) * (w + 1);
        for (uint32_t r = 0; r < 40; ++r) {
            const uint32_t *x = a[(i * 5 + r * 11) % 64];
            s = s * 31 + (x[1] ^ x[2] ^ x[3]) + x[6] * x[7] + x[17];
            uint32_t *y = a[(i + r * 7) % 64];
            y[2] += s; y[3] ^= r; y[4] = s >> 3; y[9] = r; y[10] = s; y[19] += 1;
        }
        for (uint32_t k = 0; k < 64; ++k) for (uint32_t w = 0; w < 20; ++w) s = s * 33 + a[k][w];
        wrong += v[i] != s;
    }
    check(ran && !wrong, [NSString stringWithFormat:@"private array of 64 records of 20 words, %u threads (%u wrong)", n, wrong]);
    id<MTLComputePipelineState> spills = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"spills"] error:&err];
    const BOOL spilled = spills && run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
        [e setComputePipelineState:spills];
        [e setBuffer:b offset:0 atIndex:0];
        [e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    });
    wrong = 0;
    for (uint32_t i = 0; i < n; i += 97) {
        uint32_t a[1280], l[301], s;
        for (uint32_t k = 0; k < 1280; ++k) a[k] = i + k;
        for (uint32_t k = 0; k < 300; ++k) l[k] = i + k;
        for (uint32_t r = 0; r < 50; ++r) {
            const uint32_t x = a[(i + r * 3) % 1280] += l[0];
            l[300] = l[0];
            for (uint32_t k = 0; k < 300; ++k) l[k] = (l[k + 1] * (2 * k + 3)) ^ x;
        }
        s = a[(i + 9) % 1280];
        for (uint32_t k = 0; k < 300; ++k) s = s * 31 + l[k];
        wrong += v[i] != s;
    }
    check(spilled && !wrong, [NSString stringWithFormat:@"300 numbers beside a private array of 1280 words, %u threads (%u wrong)", n, wrong]);
}

/* Pipelines made on several threads at once, as Blender does. A second run of this test takes them from the cache on disk. */
static void parallel_pipeline_checks(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    enum { COUNT = 12, THREADS = 4096 };
    printf("Pipelines compiled at the same time:\n");
    NSMutableString *src = [NSMutableString stringWithString:@"#include <metal_stdlib>\nusing namespace metal;\n"
        "template <int N> static uint walk(uint i) {\n"
        "    uint a[8] = {i, 1, 2, 3, 4, 5, 6, 7};\n"
        "    for (int r = 0; r < N; ++r) { a[r % 8] = a[r % 8] * 33u + (a[(r * 5 + 1) % 8] ^ uint(r)); }\n"
        "    uint s = 0; for (int k = 0; k < 8; ++k) s = s * 31u + a[k]; return s; }\n"];
    for (int k = 0; k < COUNT; ++k)
        [src appendFormat:@"kernel void walk_%d(device uint *b [[buffer(0)]], uint i [[thread_position_in_grid]]) { b[i] = walk<%d>(i); }\n", k, 40 + k];
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    __strong id<MTLComputePipelineState> pipes[COUNT] = {nil};
    __strong id<MTLComputePipelineState> *const p = pipes;
    id<MTLBuffer> out = [dev newBufferWithLength:COUNT * THREADS * 4ul options:MTLResourceStorageModeShared];
    dispatch_apply(lib ? COUNT : 0, DISPATCH_APPLY_AUTO, ^(size_t k) {
        p[k] = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:[NSString stringWithFormat:@"walk_%zu", k]] error:NULL];
    });
    int made = 0;
    for (int k = 0; k < COUNT; ++k) made += pipes[k] != nil;
    check(made == COUNT, [NSString stringWithFormat:@"%d of %d pipelines", made, COUNT]);
    if (made != COUNT) return;
    const BOOL ran = run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
        for (int k = 0; k < COUNT; ++k) {
            [e setComputePipelineState:p[k]];
            [e setBuffer:out offset:k * THREADS * 4ul atIndex:0];
            [e dispatchThreads:MTLSizeMake(THREADS, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        }
    });
    uint32_t wrong = 0;
    for (uint32_t k = 0; k < COUNT; ++k)
        for (uint32_t i = 0; i < THREADS; ++i) {
            uint32_t a[8] = {i, 1, 2, 3, 4, 5, 6, 7}, s = 0;
            for (uint32_t r = 0; r < 40 + k; ++r) a[r % 8] = a[r % 8] * 33u + (a[(r * 5 + 1) % 8] ^ r);
            for (int j = 0; j < 8; ++j) s = s * 31u + a[j];
            wrong += ((const uint32_t *)out.contents)[k * THREADS + i] != s;
        }
    check(ran && !wrong, [NSString stringWithFormat:@"each runs its own code (%u wrong)", wrong]);
}

/* A crash prints its stack (image and offset; symbolize the bundle's frames
 * with atos -o build/windfall-metal/WindfallMetal.arm64 -l 0) rather than
 * dying silently over ssh. */
/* Textures: every path in and out of them, and kernels that read, write and sample them. */
static NSString *const kTextureSource = @
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "kernel void tex_copy(texture2d<float> in [[texture(0)]], texture2d<float, access::write> out [[texture(1)]],\n"
    "                     uint2 p [[thread_position_in_grid]]) { out.write(in.read(p), p); }\n"
    "kernel void tex_half(texture2d<half, access::write> out [[texture(0)]], uint2 p [[thread_position_in_grid]]) {\n"
    "    out.write(half4(p.x, p.y, 0.5h, -1.0h), p);\n"
    "}\n"
    "kernel void tex_sample(texture2d<float> in [[texture(0)]], sampler s [[sampler(0)]], device float4 *out [[buffer(0)]],\n"
    "                       constant float2 *at [[buffer(1)]], uint i [[thread_position_in_grid]]) {\n"
    "    out[i] = in.sample(s, at[i]);\n"
    "}\n"
    "kernel void tex_layers(texture2d_array<uint, access::write> out [[texture(0)]], uint3 p [[thread_position_in_grid]]) {\n"
    "    out.write(uint4(p.x + 100 * p.y + 10000 * (p.z + 1)), p.xy, p.z);\n"
    "}\n"
    "kernel void tex_twice(texture2d<uint, access::read_write> t [[texture(0)]], uint2 p [[thread_position_in_grid]]) {\n"
    "    t.write(t.read(p) + 1, p);\n"
    "    t.fence();\n"
    "    t.write(t.read(p) + 1, p);\n"
    "}\n"
    "kernel void tex_size(texture2d<float> t [[texture(0)]], device uint *out [[buffer(0)]]) {\n"
    "    out[0] = t.get_width(); out[1] = t.get_height(); out[2] = t.get_num_mip_levels(); out[3] = t.get_width(1);\n"
    "}\n"
    "kernel void tex_level_write(texture2d<uint, access::write> out [[texture(0)]], constant uint &lod [[buffer(0)]],\n"
    "                            uint2 p [[thread_position_in_grid]]) { out.write(uint4(p.x + 100 * p.y + 7), p, lod); }\n"
    "kernel void tex_level_read(texture2d<uint> in [[texture(0)]], constant uint2 &level [[buffer(0)]],\n"
    "                           device uint *out [[buffer(1)]], uint2 p [[thread_position_in_grid]]) {\n"
    "    out[p.x + level.y * p.y] = in.read(p, level.x).x; /* level: its number and width */\n"
    "}\n";
static MTLTextureDescriptor *tex_desc(MTLPixelFormat format, NSUInteger w, NSUInteger h, NSUInteger levels) {
    MTLTextureDescriptor *d = [[MTLTextureDescriptor alloc] init];
    d.textureType = MTLTextureType2D;
    d.pixelFormat = format;
    d.width = w;
    d.height = h;
    d.mipmapLevelCount = levels;
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    d.storageMode = MTLStorageModeManaged;
    return d;
}
static void texture_checks(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("Textures:\n");
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:kTextureSource options:nil error:&err];
    check(lib != nil, [NSString stringWithFormat:@"compile the texture kernels%s", lib ? "" : err.description.UTF8String]);
    if (!lib) return;
    NSMutableDictionary<NSString *, id<MTLComputePipelineState>> *pso = [NSMutableDictionary dictionary];
    for (NSString *name in @[ @"tex_copy", @"tex_half", @"tex_sample", @"tex_layers", @"tex_twice", @"tex_size", @"tex_level_write",
                              @"tex_level_read" ]) {
        id<MTLFunction> fn = [lib newFunctionWithName:name];
        NSError *perr = nil;
        id<MTLComputePipelineState> p = fn ? [dev newComputePipelineStateWithFunction:fn error:&perr] : nil;
        check(p != nil, p ? [NSString stringWithFormat:@"pipeline %@", name]
                          : [NSString stringWithFormat:@"pipeline %@ (%@)", name, perr.localizedDescription]);
        if (p) pso[name] = p; /* without it, the checks that need this kernel fail and the others still run */
    }
    enum { W = 101, H = 37 };
    static uint8_t in[H][W][4], out[H][W][4];
    for (uint32_t i = 0; i < sizeof in; ++i) ((uint8_t *)in)[i] = pattern(i);
    id<MTLTexture> a = [dev newTextureWithDescriptor:tex_desc(MTLPixelFormatRGBA8Unorm, W, H, 1)];
    id<MTLTexture> b = [dev newTextureWithDescriptor:tex_desc(MTLPixelFormatRGBA8Unorm, W, H, 1)];
    check(a && b, @"two 101x37 RGBA8 textures");
    if (!a || !b) return;
    const MTLRegion all = MTLRegionMake2D(0, 0, W, H);
    [a replaceRegion:all mipmapLevel:0 withBytes:in bytesPerRow:W * 4];
    [a getBytes:out bytesPerRow:W * 4 fromRegion:all mipmapLevel:0];
    check(!memcmp(in, out, sizeof in), @"replaceRegion: then getBytes:");

    BOOL ran = pso[@"tex_copy"] && run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
        [e setComputePipelineState:pso[@"tex_copy"]];
        [e setTexture:a atIndex:0];
        [e setTexture:b atIndex:1];
        [e dispatchThreads:MTLSizeMake(W, H, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    });
    memset(out, 0, sizeof out);
    [b getBytes:out bytesPerRow:W * 4 fromRegion:all mipmapLevel:0];
    check(ran && !memcmp(in, out, sizeof in), @"a kernel copies a texture (read, write)");

    /* a region in the middle leaves the texels around it alone */
    static uint32_t patch[5][7];
    memset(patch, 0xab, sizeof patch);
    [b replaceRegion:MTLRegionMake2D(20, 10, 7, 5) mipmapLevel:0 withBytes:patch bytesPerRow:7 * 4];
    [b getBytes:out bytesPerRow:W * 4 fromRegion:all mipmapLevel:0];
    NSUInteger wrong = 0;
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
            for (int c = 0; c < 4; ++c)
                wrong += out[y][x][c] != (x >= 20 && x < 27 && y >= 10 && y < 15 ? 0xab : in[y][x][c]);
    check(!wrong, [NSString stringWithFormat:@"replaceRegion: of a part (%lu wrong)", (unsigned long)wrong]);

    /* buffer -> texture -> texture -> buffer, with row pitches of the app's */
    const NSUInteger pitch = W * 4 + 12;
    id<MTLBuffer> up = [dev newBufferWithLength:pitch * H + 5 options:MTLResourceStorageModeShared];
    id<MTLBuffer> down = [dev newBufferWithLength:pitch * H + 3 options:MTLResourceStorageModeShared];
    for (int y = 0; y < H; ++y) memcpy((uint8_t *)up.contents + 5 + y * pitch, in[H - 1 - y], W * 4);
    memset(down.contents, 0x11, down.length);
    ran = run(q, ^(id<MTLBlitCommandEncoder> e) {
        const MTLOrigin zero = MTLOriginMake(0, 0, 0);
        const MTLSize size = MTLSizeMake(W, H, 1);
        [e copyFromBuffer:up sourceOffset:5 sourceBytesPerRow:pitch sourceBytesPerImage:pitch * H sourceSize:size toTexture:a
            destinationSlice:0 destinationLevel:0 destinationOrigin:zero];
        [e copyFromTexture:a sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:size toTexture:b destinationSlice:0
            destinationLevel:0 destinationOrigin:zero];
        [e copyFromTexture:b sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:size toBuffer:down destinationOffset:3
            destinationBytesPerRow:pitch destinationBytesPerImage:pitch * H];
    });
    wrong = 0;
    for (int y = 0; y < H; ++y) {
        const uint8_t *row = (const uint8_t *)down.contents + 3 + y * pitch;
        wrong += memcmp(row, in[H - 1 - y], W * 4) != 0;
        for (int i = W * 4; i < (int)pitch && y < H - 1; ++i) wrong += row[i] != 0x11;
    }
    check(ran && !wrong, [NSString stringWithFormat:@"blit buffer to texture to texture to buffer (%lu wrong)", (unsigned long)wrong]);

    id<MTLTexture> half = [dev newTextureWithDescriptor:tex_desc(MTLPixelFormatRGBA16Float, W, H, 1)];
    ran = pso[@"tex_half"] && run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
        [e setComputePipelineState:pso[@"tex_half"]];
        [e setTexture:half atIndex:0];
        [e dispatchThreads:MTLSizeMake(W, H, 1) threadsPerThreadgroup:MTLSizeMake(16, 4, 1)];
    });
    static __fp16 hv[H][W][4];
    [half getBytes:hv bytesPerRow:W * 8 fromRegion:all mipmapLevel:0];
    wrong = 0;
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
            wrong += hv[y][x][0] != x || hv[y][x][1] != y || hv[y][x][2] != 0.5f || hv[y][x][3] != -1.0f;
    check(ran && !wrong, [NSString stringWithFormat:@"a kernel writes half4 texels (%lu wrong)", (unsigned long)wrong]);

    /* filtering: exact at texel centers, the mean halfway between them, the edge outside */
    float grid[4][4][4];
    for (int i = 0; i < 64; ++i) ((float *)grid)[i] = i;
    id<MTLTexture> f = [dev newTextureWithDescriptor:tex_desc(MTLPixelFormatRGBA32Float, 4, 4, 1)];
    [f replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:grid bytesPerRow:64];
    MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
    sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> linear = [dev newSamplerStateWithDescriptor:sd];
    static const float at[8] = {0.375f, 0.625f, 0.5f, 0.5f, -1.0f, 0.125f, 0.25f, 0.875f};
    const float want[4] = {(2 * 4 + 1) * 4, (1.5f * 4 + 1.5f) * 4, 0, (3 * 4 + 0.5f) * 4};
    id<MTLBuffer> got = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
    ran = pso[@"tex_sample"] && run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
        [e setComputePipelineState:pso[@"tex_sample"]];
        [e setTexture:f atIndex:0];
        [e setSamplerState:linear atIndex:0];
        [e setBuffer:got offset:0 atIndex:0];
        [e setBytes:at length:sizeof at atIndex:1];
        [e dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
    });
    wrong = 0;
    for (int i = 0; i < 4; ++i)
        for (int c = 0; c < 4; ++c) wrong += fabsf(((const float *)got.contents)[4 * i + c] - (want[i] + c)) > 0.01f;
    check(ran && linear && !wrong, [NSString stringWithFormat:@"linear sampling of RGBA32Float (%lu wrong)", (unsigned long)wrong]);

    /* layers 1-2 of a mipmapped array, through views of level 0 and of level 1, against the layout the blit computes */
    MTLTextureDescriptor *ad = tex_desc(MTLPixelFormatR32Uint, 100, 60, 4);
    ad.textureType = MTLTextureType2DArray;
    ad.arrayLength = 3;
    for (NSUInteger level = 0; level < 2; ++level) {
        const NSUInteger w = 100 >> level, h = 60 >> level, image = w * h * 4;
        id<MTLTexture> array = [dev newTextureWithDescriptor:ad];
        id<MTLTexture> view = [array newTextureViewWithPixelFormat:MTLPixelFormatR32Uint textureType:MTLTextureType2DArray
                                                            levels:NSMakeRange(level, 1) slices:NSMakeRange(1, 2)];
        id<MTLBuffer> layers = [dev newBufferWithLength:image * 2 options:MTLResourceStorageModeShared];
        check(view.width == w && view.height == h, [NSString stringWithFormat:@"a view of level %lu of a mipmapped array",
                                                                              (unsigned long)level]);
        ran = pso[@"tex_layers"] && run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
            [e setComputePipelineState:pso[@"tex_layers"]];
            [e setTexture:view atIndex:0];
            [e dispatchThreads:MTLSizeMake(w, h, 2) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        }) && run(q, ^(id<MTLBlitCommandEncoder> e) {
            for (NSUInteger s = 0; s < 2; ++s)
                [e copyFromTexture:array sourceSlice:1 + s sourceLevel:level sourceOrigin:MTLOriginMake(0, 0, 0)
                              sourceSize:MTLSizeMake(w, h, 1) toBuffer:layers destinationOffset:s * image
                  destinationBytesPerRow:w * 4 destinationBytesPerImage:image];
        });
        wrong = 0;
        for (uint32_t i = 0; i < w * h * 2; ++i)
            wrong += ((const uint32_t *)layers.contents)[i] != i % w + 100 * (i / w % h) + 10000 * (i / (w * h) + 1);
        check(ran && !wrong, [NSString stringWithFormat:@"a kernel writes level %lu, layers 1-2 (%lu wrong)", (unsigned long)level,
                                                        (unsigned long)wrong]);
        for (NSUInteger l = 0; wrong && l < 4; ++l) /* where did they go? */
            for (NSUInteger s = 0; s < 3; ++s) {
                uint32_t row[8] = {0};
                [array getBytes:row bytesPerRow:32 bytesPerImage:32 fromRegion:MTLRegionMake2D(0, 0, 8, 1) mipmapLevel:l slice:s];
                printf("    level %lu layer %lu starts %u %u %u %u\n", (unsigned long)l, (unsigned long)s, row[0], row[1], row[2],
                       row[3]);
            }
    }

    /* every level by its number, in the whole texture and in a view from level 1: the GPU derives the addresses.
     * 66x34 rounds up to other powers of two before halving than after */
    static const uint32_t mip_sizes[2][2] = {{100, 60}, {66, 34}};
    for (int n = 0; n < 2; ++n) {
        const uint32_t w0 = mip_sizes[n][0], h0 = mip_sizes[n][1];
        id<MTLTexture> levels = [dev newTextureWithDescriptor:tex_desc(MTLPixelFormatR32Uint, w0, h0, 4)];
        id<MTLTexture> from1 = [levels newTextureViewWithPixelFormat:MTLPixelFormatR32Uint textureType:MTLTextureType2D
                                                              levels:NSMakeRange(1, 3) slices:NSMakeRange(0, 1)];
        static uint32_t texels[60 * 100];
        for (uint32_t l = 0; l < 4; ++l) {
            for (uint32_t i = 0; i < 6000; ++i) texels[i] = i + 1000000 * (l + 1);
            [levels replaceRegion:MTLRegionMake2D(0, 0, w0 >> l, h0 >> l) mipmapLevel:l withBytes:texels bytesPerRow:(w0 >> l) * 4];
        }
        for (uint32_t l = 0; l < 4; ++l)
            for (uint32_t first = 0; first <= (l ? 1 : 0); ++first) {
                const uint32_t w = w0 >> l, h = h0 >> l;
                const struct { uint32_t lod, width; } at_level = {l - first, w};
                id<MTLTexture> tex = first ? from1 : levels;
                id<MTLBuffer> read = [dev newBufferWithLength:w * h * 4 options:MTLResourceStorageModeShared];
                ran = tex && pso[@"tex_level_read"] && run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
                    [e setComputePipelineState:pso[@"tex_level_read"]];
                    [e setTexture:tex atIndex:0];
                    [e setBytes:&at_level length:sizeof at_level atIndex:0];
                    [e setBuffer:read offset:0 atIndex:1];
                    [e dispatchThreads:MTLSizeMake(w, h, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                });
                wrong = 0;
                for (uint32_t i = 0; i < w * h; ++i) wrong += ((const uint32_t *)read.contents)[i] != i + 1000000 * (l + 1);
                check(ran && !wrong, [NSString stringWithFormat:@"a kernel reads level %u of %ux%u%s (%lu wrong, starts %u)", l, w0, h0,
                                                                first ? " through a view from level 1" : "", (unsigned long)wrong,
                                                                *(const uint32_t *)read.contents]);
            }
        for (uint32_t l = 0; l < 4; ++l)
            for (uint32_t first = 0; first <= (l ? 1 : 0); ++first) {
                const uint32_t w = w0 >> l, h = h0 >> l, lod = l - first;
                id<MTLTexture> tex = first ? from1 : levels;
                memset(texels, 0, sizeof texels);
                [levels replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:l withBytes:texels bytesPerRow:w * 4];
                ran = tex && pso[@"tex_level_write"] && run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
                    [e setComputePipelineState:pso[@"tex_level_write"]];
                    [e setTexture:tex atIndex:0];
                    [e setBytes:&lod length:sizeof lod atIndex:0];
                    [e dispatchThreads:MTLSizeMake(w, h, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                });
                [levels getBytes:texels bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:l];
                wrong = 0;
                for (uint32_t i = 0; i < w * h; ++i) wrong += texels[i] != i % w + 100 * (i / w) + 7;
                check(ran && !wrong, [NSString stringWithFormat:@"a kernel writes level %u of %ux%u%s (%lu wrong, starts %u)", l, w0, h0,
                                                                first ? " through a view from level 1" : "", (unsigned long)wrong,
                                                                texels[0]]);
            }
    }

    /* a texture on a shared buffer, read and written by one kernel */
    const NSUInteger align = [dev minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatR32Uint];
    id<MTLBuffer> lb = [dev newBufferWithLength:align * 17 options:MTLResourceStorageModeShared];
    for (NSUInteger i = 0; i < align * 17 / 4; ++i) ((uint32_t *)lb.contents)[i] = (uint32_t)i;
    id<MTLTexture> lt = [lb newTextureWithDescriptor:tex_desc(MTLPixelFormatR32Uint, 40, 16, 1) offset:align bytesPerRow:align];
    ran = lt && pso[@"tex_twice"] && run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
        [e setComputePipelineState:pso[@"tex_twice"]];
        [e setTexture:lt atIndex:0];
        [e dispatchThreads:MTLSizeMake(40, 16, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    });
    wrong = 0;
    for (NSUInteger i = 0; i < align * 17 / 4; ++i)
        wrong += ((const uint32_t *)lb.contents)[i] != i + (i >= align / 4 && i % (align / 4) < 40 ? 2 : 0);
    check(ran && !wrong, [NSString stringWithFormat:@"read_write of a texture on a shared buffer (%lu wrong)", (unsigned long)wrong]);

    id<MTLTexture> mips = [dev newTextureWithDescriptor:tex_desc(MTLPixelFormatRGBA8Unorm, 100, 60, 5)];
    id<MTLBuffer> sizes = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
    ran = pso[@"tex_size"] && run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
        [e setComputePipelineState:pso[@"tex_size"]];
        [e setTexture:mips atIndex:0];
        [e setBuffer:sizes offset:0 atIndex:0];
        [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    });
    const uint32_t *sz = sizes.contents;
    check(ran && sz[0] == 100 && sz[1] == 60 && sz[2] == 5 && sz[3] == 50,
          [NSString stringWithFormat:@"get_width, get_height, get_num_mip_levels (%u %u %u %u)", sz[0], sz[1], sz[2], sz[3]]);

    /* a private placement heap: a texture and a buffer at one offset share memory */
    MTLHeapDescriptor *hd = [[MTLHeapDescriptor alloc] init];
    hd.type = MTLHeapTypePlacement;
    hd.storageMode = MTLStorageModePrivate;
    hd.size = 4u << 20;
    id<MTLHeap> heap = [dev newHeapWithDescriptor:hd];
    const MTLSizeAndAlign need = [dev heapTextureSizeAndAlignWithDescriptor:tex_desc(MTLPixelFormatR32Uint, 64, 8, 1)];
    id<MTLTexture> ht = [heap newTextureWithDescriptor:tex_desc(MTLPixelFormatR32Uint, 64, 8, 1) offset:need.align];
    id<MTLBuffer> hb = [heap newBufferWithLength:need.size options:MTLResourceStorageModePrivate offset:need.align];
    check(heap && ht && hb, @"a texture and a buffer at one offset of a placement heap");
    if (ht && hb) {
        ran = run(q, ^(id<MTLBlitCommandEncoder> e) { [e fillBuffer:hb range:NSMakeRange(0, need.size) value:0x42]; });
        uint32_t texels[8][64];
        memset(texels, 0, sizeof texels);
        [ht getBytes:texels bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 64, 8) mipmapLevel:0];
        wrong = 0;
        for (int i = 0; i < 512; ++i) wrong += ((const uint32_t *)texels)[i] != 0x42424242;
        check(ran && !wrong, [NSString stringWithFormat:@"they share memory (%lu wrong)", (unsigned long)wrong]);
    }

    /* a shared one, as MPSGraph plans its tensors: two buffers that overlap, written and read in one command buffer,
     * after the CPU wrote through one of them */
    hd.storageMode = MTLStorageModeShared;
    heap = [dev newHeapWithDescriptor:hd];
    id<MTLBuffer> h1 = [heap newBufferWithLength:65536 options:MTLResourceStorageModeShared offset:65536];
    id<MTLBuffer> h2 = [heap newBufferWithLength:65536 options:MTLResourceStorageModeShared offset:65536 + 32768];
    id<MTLBuffer> back = [dev newBufferWithLength:65536 options:MTLResourceStorageModeShared];
    check(h1 && h2 && (uint8_t *)h2.contents == (uint8_t *)h1.contents + 32768, @"overlapping buffers of a shared placement heap");
    if (h1 && h2) {
        memset(h1.contents, 0x11, 65536);
        ran = run(q, ^(id<MTLBlitCommandEncoder> e) {
            [e fillBuffer:h2 range:NSMakeRange(0, 16384) value:0x22];
            [e copyFromBuffer:h1 sourceOffset:0 toBuffer:back destinationOffset:0 size:65536];
        });
        const uint8_t *g = back.contents, *c = h1.contents;
        wrong = 0;
        for (int i = 0; i < 65536; ++i) {
            const uint8_t want = i >= 32768 && i < 49152 ? 0x22 : 0x11;
            wrong += g[i] != want || c[i] != want;
        }
        check(ran && !wrong, [NSString stringWithFormat:@"they share memory, on the GPU and the CPU (%lu wrong)", (unsigned long)wrong]);
        /* the CPU writes the same input again after the GPU overwrote it through the other buffer */
        for (int pass = 0; pass < 2; ++pass) {
            memset(h1.contents, 0x33, 65536);
            ran = run(q, ^(id<MTLBlitCommandEncoder> e) {
                [e copyFromBuffer:h1 sourceOffset:0 toBuffer:back destinationOffset:0 size:65536];
            }) && ran;
            wrong = pass ? wrong : 0;
            for (int i = 0; i < 65536; ++i) wrong += g[i] != 0x33;
            ran = run(q, ^(id<MTLBlitCommandEncoder> e) { [e fillBuffer:h2 range:NSMakeRange(0, 32768) value:0x44]; }) && ran;
        }
        check(ran && !wrong, [NSString stringWithFormat:@"the same input written again reaches the GPU (%lu wrong)", (unsigned long)wrong]);
    }
}

static void on_crash(int sig, siginfo_t *info, void *ctx) {
    (void)ctx;
    char line[160];
    int n = snprintf(line, sizeof line, "\n*** signal %d at address %p; stack:\n", sig, info->si_addr);
    write(2, line, (size_t)n);
    void *frames[48];
    const int count = backtrace(frames, 48);
    for (int i = 0; i < count; ++i) {
        Dl_info d;
        if (dladdr(frames[i], &d) && d.dli_fname) {
            const char *base = strrchr(d.dli_fname, '/');
            n = snprintf(line, sizeof line, "frame %2d %s 0x%lx %s\n", i, base ? base + 1 : d.dli_fname,
                         (unsigned long)((uintptr_t)frames[i] - (uintptr_t)d.dli_fbase), d.dli_sname ? d.dli_sname : "");
        } else {
            n = snprintf(line, sizeof line, "frame %2d %p\n", i, frames[i]);
        }
        write(2, line, (size_t)n);
    }
    _exit(128 + sig);
}


/* --hold SECONDS: the aliasing pass waits this long, GPU idle, between
 * filling and checking (VRAM that loses data over time shows up then). */
static int gScanHold;
/* --bursts: during the hold, a short GPU job every 250 ms (the memory clock
 * then switches up and down, as between llama.cpp's command buffers). */
static int gScanBursts;
/* --staged: the aliasing pass uploads every buffer from the CPU (the staged
 * path a mmap'd model takes: 8 MiB chunks with the GPU idle in between)
 * instead of filling it on the GPU, and checks only after all are written. */
static int gScanStaged;

static NSString *const kPerfSource = @
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "kernel void empty(device uint *out [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
    "    if (i == 0xffffffffu) out[0] = 1;\n"
    "}\n"
    "kernel void read4(device const float4 *a [[buffer(0)]], device float *out [[buffer(1)]],\n"
    "                  constant uint &n [[buffer(2)]], uint i [[thread_position_in_grid]],\n"
    "                  uint total [[threads_per_grid]]) {\n"
    "    float4 s = 0;\n"
    "    for (uint j = i; j < n; j += total) s += a[j];\n"
    "    if (s.x == 12345.0f) out[i & 1023] = s.y + s.z + s.w;\n"
    "}\n"
    "kernel void read4u(device const float4 *a [[buffer(0)]], device float *out [[buffer(1)]],\n"
    "                   constant uint &n [[buffer(2)]], uint i [[thread_position_in_grid]],\n"
    "                   uint total [[threads_per_grid]]) {\n"
    "    float4 s = 0;\n"
    "    for (uint j = i; j < n; j += 4 * total) {\n"
    "        s += a[j];\n"
    "        if (j + total < n) s += a[j + total];\n"
    "        if (j + 2 * total < n) s += a[j + 2 * total];\n"
    "        if (j + 3 * total < n) s += a[j + 3 * total];\n"
    "    }\n"
    "    if (s.x == 12345.0f) out[i & 1023] = s.y + s.z + s.w;\n"
    "}\n"
    "kernel void copy4(device const float4 *a [[buffer(0)]], device float4 *b [[buffer(1)]],\n"
    "                  uint i [[thread_position_in_grid]]) {\n"
    "    b[i] = a[i];\n"
    "}\n"
    /* 32768 multiplications with an addition per thread, on 32 independent values */
    "kernel void fmas(device float *out [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
    "    const float4 m = 1.0f - float4(1, 2, 3, 4) * 1e-6f * float(i & 7), a = 1e-6f * float(i & 3);\n"
    "    float4 v0 = i, v1 = i + 1, v2 = i + 2, v3 = i + 3, v4 = i + 4, v5 = i + 5, v6 = i + 6, v7 = i + 7;\n"
    "    for (int j = 0; j < 256; ++j) {\n"
    "#define F v0 = fma(v0, m, a); v1 = fma(v1, m, a); v2 = fma(v2, m, a); v3 = fma(v3, m, a); \\\n"
    "          v4 = fma(v4, m, a); v5 = fma(v5, m, a); v6 = fma(v6, m, a); v7 = fma(v7, m, a);\n"
    "        F F F F\n"
    "    }\n"
    "    const float4 s = v0 + v1 + v2 + v3 + v4 + v5 + v6 + v7;\n"
    "    if (s.x + s.y + s.z + s.w == 12345.0f) out[i & 1023] = 1;\n"
    "}\n";
/* 2048 of the matrix instructions that only Nvidia cards have, per SIMD-group: 2048 multiplications each */
static NSString *const kPerfMatrixSource = @
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "__attribute__((noinline)) float4 windfall_matmul16x8(float4 sum, half4 a0, half4 a1, half4 b) {\n"
    "    return sum + simd_sum(float4(a0*b + a1*b));\n"
    "}\n"
    "kernel void matrix(device float *out [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
    "    const half4 a = half4(1, 2, 3, 4) * half(i & 7), b = half4(4, 3, 2, 1) * half(i & 3);\n"
    "    float4 v0 = i, v1 = i + 1, v2 = i + 2, v3 = i + 3, v4 = i + 4, v5 = i + 5, v6 = i + 6, v7 = i + 7;\n"
    "    for (int j = 0; j < 256; ++j) {\n"
    "        v0 = windfall_matmul16x8(v0, a, b, a); v1 = windfall_matmul16x8(v1, a, b, a);\n"
    "        v2 = windfall_matmul16x8(v2, a, b, a); v3 = windfall_matmul16x8(v3, a, b, a);\n"
    "        v4 = windfall_matmul16x8(v4, a, b, a); v5 = windfall_matmul16x8(v5, a, b, a);\n"
    "        v6 = windfall_matmul16x8(v6, a, b, a); v7 = windfall_matmul16x8(v7, a, b, a);\n"
    "    }\n"
    "    const float4 s = v0 + v1 + v2 + v3 + v4 + v5 + v6 + v7;\n"
    "    if (s.x + s.y + s.z + s.w == 12345.0f) out[i & 1023] = 1;\n"
    "}\n";

/* --perf: dispatch overhead and VRAM bandwidth, for tuning the driver.
 * Each figure is the best of 3 command buffers. */
static int perf(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:kPerfSource options:nil error:&err];
    NSMutableDictionary<NSString *, id<MTLComputePipelineState>> *p = [NSMutableDictionary dictionary];
    for (NSString *n in @[ @"empty", @"read4", @"read4u", @"copy4", @"fmas", @"matrix" ]) {
        if ([n isEqual:@"matrix"]) {
            if (!strstr(dev.name.UTF8String, "NVIDIA")) continue;
            lib = [dev newLibraryWithSource:kPerfMatrixSource options:nil error:&err];
        }
        id<MTLFunction> f = [lib newFunctionWithName:n];
        id<MTLComputePipelineState> ps = f ? [dev newComputePipelineStateWithFunction:f error:&err] : nil;
        if (!ps) {
            printf("%s did not compile: %s\n", n.UTF8String, err.localizedDescription.UTF8String);
            return 1;
        }
        p[n] = ps;
    }
    const NSUInteger size = 256u << 20;
    id<MTLBuffer> a = [dev newBufferWithLength:size options:MTLResourceStorageModePrivate];
    id<MTLBuffer> b = [dev newBufferWithLength:size options:MTLResourceStorageModePrivate];
    id<MTLBuffer> out = [dev newBufferWithLength:4096 options:MTLResourceStorageModePrivate];
    if (!a || !b || !out) {
        printf("no VRAM for the test buffers\n");
        return 1;
    }
    double (^best)(void (^)(id<MTLComputeCommandEncoder>)) = ^double(void (^enc)(id<MTLComputeCommandEncoder>)) {
        double m = 1e9;
        for (int r = 0; r < 4; ++r) { /* the first run compiles the dispatch variant */
            const double t = now_s();
            if (!run_compute(q, enc)) return -1;
            const double dt = now_s() - t;
            if (r && dt < m) m = dt;
        }
        return m;
    };
    printf("\n===== Results =====\n");
    const double one = best(^(id<MTLComputeCommandEncoder> e) {
        [e setComputePipelineState:p[@"empty"]];
        [e setBuffer:out offset:0 atIndex:0];
        [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    });
    printf("PERF command buffer with 1 empty dispatch: %.1f us\n", one * 1e6);
    for (int k = 0; k < 2; ++k) {
        const NSUInteger n = k ? 2000 : 200;
        const double t = best(^(id<MTLComputeCommandEncoder> e) {
            [e setComputePipelineState:p[@"empty"]];
            [e setBuffer:out offset:0 atIndex:0];
            for (NSUInteger i = 0; i < n; ++i)
                [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        });
        printf("PERF %lu empty dispatches in one command buffer: %.2f ms, %.1f us each\n", (unsigned long)n, t * 1e3,
               (t - one) / (n - 1) * 1e6);
    }
    {
        const NSUInteger n = 200;
        const double t = best(^(id<MTLComputeCommandEncoder> e) {
            [e setComputePipelineState:p[@"empty"]];
            [e setBuffer:out offset:0 atIndex:0];
            for (NSUInteger i = 0; i < n; ++i)
                [e dispatchThreadgroups:MTLSizeMake(4096, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
        });
        printf("PERF %lu empty dispatches of 4096x256 threads: %.1f us each\n", (unsigned long)n, (t - one) / n * 1e6);
    }
    const uint32_t n4 = (uint32_t)(size / 16);
    for (NSString *k in @[ @"read4", @"read4u" ])
        for (NSUInteger groups = 36 * 4; groups <= 36 * 64; groups *= 4) {
            const double t = best(^(id<MTLComputeCommandEncoder> e) {
                [e setComputePipelineState:p[k]];
                [e setBuffer:a offset:0 atIndex:0];
                [e setBuffer:out offset:0 atIndex:1];
                [e setBytes:&n4 length:4 atIndex:2];
                for (int i = 0; i < 4; ++i)
                    [e dispatchThreadgroups:MTLSizeMake(groups, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
            });
            printf("PERF %-6s 4 x 256 MiB, %4lu groups of 256: %.1f GB/s\n", k.UTF8String, (unsigned long)groups,
                   4.0 * size / (t - one) / 1e9);
        }
    {
        const double t = best(^(id<MTLComputeCommandEncoder> e) {
            [e setComputePipelineState:p[@"copy4"]];
            [e setBuffer:a offset:0 atIndex:0];
            [e setBuffer:b offset:0 atIndex:1];
            for (int i = 0; i < 4; ++i)
                [e dispatchThreads:MTLSizeMake(n4, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
        });
        printf("PERF copy4 4 x 256 MiB: %.1f GB/s (read + write)\n", 4.0 * 2 * size / (t - one) / 1e9);
    }
    for (NSString *k in @[ @"fmas", @"matrix" ]) {
        if (!p[k]) continue;
        const NSUInteger groups = 4096;
        const double t = best(^(id<MTLComputeCommandEncoder> e) {
            [e setComputePipelineState:p[k]];
            [e setBuffer:out offset:0 atIndex:0];
            [e dispatchThreadgroups:MTLSizeMake(groups, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
        });
        const double each = [k isEqual:@"fmas"] ? 256 * 32768.0 : 8 * 2048 * 2048.0; /* per threadgroup */
        printf("PERF %-6s %.2f trillion multiplications and additions per second\n", k.UTF8String, groups * each * 2 / (t - one) / 1e12);
    }
    return 0;
}

/* --vram-find HEX: looks for 16 bytes (32 hex digits, 4-byte aligned) in
 * every 256 MiB private buffer the device gives, without writing them: what
 * earlier processes left in VRAM stays there. */
static int vram_find(id<MTLDevice> dev, id<MTLCommandQueue> q, const char *hex) {
    uint8_t pat[16];
    if (strlen(hex) != 32) {
        printf("--vram-find wants 32 hex digits\n");
        return 1;
    }
    for (int i = 0; i < 16; ++i) {
        unsigned v = 0;
        sscanf(hex + 2 * i, "%2x", &v);
        pat[i] = (uint8_t)v;
    }
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:kScanSource options:nil error:&err];
    id<MTLFunction> f = [lib newFunctionWithName:@"find4"];
    id<MTLComputePipelineState> find = f ? [dev newComputePipelineStateWithFunction:f error:&err] : nil;
    if (!find) {
        printf("find kernel did not compile: %s\n", err.localizedDescription.UTF8String);
        return 1;
    }
    const NSUInteger size = 256u << 20;
    NSMutableArray<id<MTLBuffer>> *bufs = [NSMutableArray array];
    for (int i = 0; i < 16; ++i) {
        id<MTLBuffer> b = [dev newBufferWithLength:size options:MTLResourceStorageModePrivate];
        if (!b) break;
        [bufs addObject:b];
    }
    id<MTLBuffer> out = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
    printf("\n===== Looking for %s in %lu buffers of 256 MiB =====\n", hex, (unsigned long)bufs.count);
    unsigned total = 0;
    for (id<MTLBuffer> b in bufs) {
        struct { uint32_t p[4], words, base; } params;
        memcpy(params.p, pat, 16);
        params.words = (uint32_t)(size / 4);
        params.base = (uint32_t)b.gpuAddress / 4;
        memset(out.contents, 0, 32 * 4);
        run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
            [e setComputePipelineState:find];
            [e setBuffer:b offset:0 atIndex:0];
            [e setBytes:&params length:sizeof params atIndex:1];
            [e setBuffer:out offset:0 atIndex:2];
            [e setBuffer:out offset:16 * 4 atIndex:3];
            [e dispatchThreads:MTLSizeMake(size / 4, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
        });
        const uint32_t *c = out.contents;
        const uint32_t n = c[0] < 15 ? c[0] : 15; /* where[] starts at word 16, hits at word 0 */
        total += c[0];
        for (uint32_t j = 0; j < n; ++j) printf("  found at VRAM 0x%08x\n", c[16 + j] * 4);
    }
    printf("RESULT: %u match(es)\n", total);
    return 0;
}

static int vram_scan(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:kScanSource options:nil error:&err];
    id<MTLFunction> ff = [lib newFunctionWithName:@"scan_fill"], cf = [lib newFunctionWithName:@"scan_check"];
    id<MTLComputePipelineState> fill = ff ? [dev newComputePipelineStateWithFunction:ff error:&err] : nil;
    id<MTLComputePipelineState> check = cf ? [dev newComputePipelineStateWithFunction:cf error:&err] : nil;
    if (!fill || !check) {
        printf("scan kernels did not compile: %s\n", err.localizedDescription.UTF8String);
        return 1;
    }
    const NSUInteger size = 256u << 20;
    const uint32_t words = (uint32_t)(size / 4);
    NSMutableArray<id<MTLBuffer>> *bufs = [NSMutableArray array];
    for (int i = 0; i < 16; ++i) {
        id<MTLBuffer> b = [dev newBufferWithLength:size options:MTLResourceStorageModePrivate];
        if (!b) break;
        [bufs addObject:b];
    }
    /* the CPU pass needs room for a 256 MiB staged source buffer */
    if (bufs.count) [bufs removeLastObject];
    printf("\n===== VRAM scan: %lu private buffers of 256 MiB =====\n", (unsigned long)bufs.count);
    id<MTLBuffer> bad = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
    uint32_t *host = malloc(size);
    unsigned long totalBad = 0;
    for (int pass = 0; pass < 2 && !gScanHold && !gScanStaged; ++pass) { /* --hold, --staged: only the aliasing pass */
        printf("%s:\n", pass ? "Uploaded from the CPU (staged)" : "Written by the GPU");
        for (NSUInteger k = 0; k < bufs.count; ++k) {
            id<MTLBuffer> b = bufs[k];
            struct { uint32_t seed, base; } params = {(uint32_t)(pass * 7 + 1), (uint32_t)(k * words)};
            const double t0 = now_s();
            BOOL ok;
            if (!pass) {
                ok = run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
                    [e setComputePipelineState:fill];
                    [e setBuffer:b offset:0 atIndex:0];
                    [e setBytes:&params length:sizeof params atIndex:1];
                    [e dispatchThreads:MTLSizeMake(words, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
                });
            } else {
                for (uint32_t i = 0; i < words; ++i) host[i] = scan_hash(params.base + i + params.seed * 0x9e3779b9u);
                @autoreleasepool {
                    id<MTLBuffer> src = [dev newBufferWithBytesNoCopy:host length:size
                                                              options:MTLResourceStorageModeShared deallocator:nil];
                    ok = src && run(q, ^(id<MTLBlitCommandEncoder> e) {
                        [e copyFromBuffer:src sourceOffset:0 toBuffer:b destinationOffset:0 size:size];
                    });
                    src = nil;
                }
            }
            const double t1 = now_s();
            memset(bad.contents, 0, 32 * 4);
            ok = ok && run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
                [e setComputePipelineState:check];
                [e setBuffer:b offset:0 atIndex:0];
                [e setBytes:&params length:sizeof params atIndex:1];
                [e setBuffer:bad offset:0 atIndex:2];
                [e dispatchThreads:MTLSizeMake(words, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
            });
            const uint32_t *c = bad.contents;
            unsigned long n = 0;
            for (int j = 0; j < 32; ++j) n += c[j];
            totalBad += n + !ok;
            printf("  buffer %2lu at GPU address 0x%llx: %s, %lu wrong words (%.0f ms)", (unsigned long)k,
                   (unsigned long long)b.gpuAddress, ok ? "ran" : "FAILED TO RUN", n, (t1 - t0) * 1e3);
            if (n) {
                printf(" in 8 MiB chunks:");
                for (int j = 0; j < 32; ++j)
                    if (c[j]) printf(" %d:%u", j, c[j]);
            }
            printf("\n");
        }
    }
    free(host);

    /* Aliasing: fill every buffer first, then check every buffer, so a write
     * that lands at another address shows up (the passes above check each
     * buffer right after filling it). */
    id<MTLFunction> af = [lib newFunctionWithName:@"alias_fill"], ac = [lib newFunctionWithName:@"alias_check"];
    id<MTLComputePipelineState> afill = af ? [dev newComputePipelineStateWithFunction:af error:&err] : nil;
    id<MTLComputePipelineState> acheck = ac ? [dev newComputePipelineStateWithFunction:ac error:&err] : nil;
    id<MTLBuffer> abad = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
    if (!afill || !acheck) {
        printf("alias kernels did not compile: %s\n", err.localizedDescription.UTF8String);
        return 1;
    }
    printf("Aliasing (every buffer %s with its own word addresses, then every buffer checked):\n",
           gScanStaged ? "uploaded from the CPU" : "filled");
    uint32_t *ahost = gScanStaged ? malloc(size) : NULL;
    for (NSUInteger k = 0; k < bufs.count; ++k) {
        id<MTLBuffer> b = bufs[k];
        struct { uint32_t seed, base; } params = {0, (uint32_t)b.gpuAddress / 4};
        if (ahost) {
            for (uint32_t i = 0; i < words; ++i) ahost[i] = params.base + i;
            @autoreleasepool {
                id<MTLBuffer> src = [dev newBufferWithBytesNoCopy:ahost length:size
                                                          options:MTLResourceStorageModeShared deallocator:nil];
                totalBad += !(src && run(q, ^(id<MTLBlitCommandEncoder> e) {
                    [e copyFromBuffer:src sourceOffset:0 toBuffer:b destinationOffset:0 size:size];
                }));
                src = nil;
            }
            continue;
        }
        totalBad += !run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
            [e setComputePipelineState:afill];
            [e setBuffer:b offset:0 atIndex:0];
            [e setBytes:&params length:sizeof params atIndex:1];
            [e dispatchThreads:MTLSizeMake(words, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
        });
    }
    if (gScanHold > 0 && gScanBursts) {
        printf("  (waiting %d s, with a short GPU job every 250 ms, before checking)\n", gScanHold);
        id<MTLBuffer> scratch = [dev newBufferWithLength:4u << 20 options:MTLResourceStorageModeShared];
        const uint32_t sw = (4u << 20) / 4;
        struct { uint32_t seed, base; } sp = {0, 0};
        for (int t = 0; t < gScanHold * 4 && scratch; ++t) {
            run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
                [e setComputePipelineState:afill];
                [e setBuffer:scratch offset:0 atIndex:0];
                [e setBytes:&sp length:sizeof sp atIndex:1];
                [e dispatchThreads:MTLSizeMake(sw, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
            });
            usleep(250000);
        }
    } else if (gScanHold > 0) {
        printf("  (waiting %d s with the GPU idle before checking)\n", gScanHold);
        sleep((unsigned)gScanHold);
    }
    for (NSUInteger k = 0; k < bufs.count; ++k) {
        id<MTLBuffer> b = bufs[k];
        struct { uint32_t seed, base; } params = {0, (uint32_t)b.gpuAddress / 4};
        memset(abad.contents, 0, 64 * 4);
        const BOOL ok = run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
            [e setComputePipelineState:acheck];
            [e setBuffer:b offset:0 atIndex:0];
            [e setBytes:&params length:sizeof params atIndex:1];
            [e setBuffer:abad offset:0 atIndex:2];
            [e setBuffer:abad offset:40 * 4 atIndex:3];
            [e dispatchThreads:MTLSizeMake(words, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
        });
        const uint32_t *c = abad.contents;
        totalBad += c[32] + !ok;
        printf("  buffer %2lu at VRAM 0x%08x: %s, %u wrong words", (unsigned long)k, (uint32_t)b.gpuAddress,
               ok ? "ran" : "FAILED TO RUN", c[32]);
        if (c[32]) {
            printf(" in 8 MiB chunks:");
            for (int j = 0; j < 32; ++j)
                if (c[j]) printf(" %d:%u", j, c[j]);
            for (uint32_t j = 0; j < c[32] && j < 4; ++j)
                printf("\n    VRAM 0x%08x holds 0x%08x (the word address of 0x%08x)", c[40 + 2 * j] * 4, c[41 + 2 * j],
                       c[41 + 2 * j] * 4);
        }
        printf("\n");
    }
    if (totalBad)
        printf("\nRESULT: VRAM scan found %lu problem(s)\n", totalBad);
    else
        printf("\nRESULT: VRAM scan clean\n");
    return totalBad ? 1 : 0;
}


int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct sigaction sa = {0};
    sa.sa_sigaction = on_crash;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    @autoreleasepool {
        id<MTLDevice> dev = nil;
        if (argc > 1 && !strcmp(argv[1], "--system")) {
            /* The way an app finds it: Metal loads /Library/GPUBundles/
             * WindfallMetal.bundle because the accelerator names it. */
            NSArray<id<MTLDevice>> *all = MTLCopyAllDevices();
            printf("MTLCopyAllDevices: %lu device(s)\n", (unsigned long)all.count);
            for (id<MTLDevice> d in all) {
                printf("  %s (%s)%s\n", d.name.UTF8String, object_getClassName(d),
                       d == MTLCreateSystemDefaultDevice() ? ", the system default" : "");
                if (!strcmp(object_getClassName(d), "WindfallDevice")) dev = d;
            }
            if (!dev) {
                fprintf(stderr, "Metal lists no WindfallDevice (is the bundle in /Library/GPUBundles, the "
                                "kernel the one built after it, and the GPU running?)\n");
                return 1;
            }
        } else {
            NSString *here = NSBundle.mainBundle.executablePath.stringByDeletingLastPathComponent;
            NSString *path = argc > 1 ? @(argv[1]) : [here stringByAppendingPathComponent:@"WindfallMetal.bundle"];
            NSBundle *bundle = [NSBundle bundleWithPath:path];
            NSError *err = nil;
            if (!bundle || ![bundle loadAndReturnError:&err]) {
                fprintf(stderr, "could not load %s: %s\n", path.UTF8String, err.description.UTF8String);
                return 1;
            }
            printf("Plug-in: %s\n", bundle.bundlePath.UTF8String);
            Class cls = NSClassFromString(@"WindfallDevice");
            io_service_t svc = wf_find_accelerator();
            if (!cls || !svc) {
                fprintf(stderr, "no %s\n", cls ? "WindfallAccelerator" : "WindfallDevice class in the bundle");
                return 1;
            }
            /* init takes over what alloc returned, and frees it if the device doesn't start */
            typedef id (*Init)(__attribute__((ns_consumed)) id, SEL, io_service_t) __attribute__((ns_returns_retained));
            dev = ((Init)objc_msgSend)([cls alloc], @selector(initWithAcceleratorPort:), svc);
            if (!dev) {
                fprintf(stderr, "the device did not start (is the GPU running? sudo windfall-amdgpu gfx-init)\n");
                return 1;
            }
        }
        NSError *err = nil;
        printf("Device: %s, working set %llu MiB, max buffer %lu MiB, removable %d, headless %d\n",
               dev.name.UTF8String, (unsigned long long)(dev.recommendedMaxWorkingSetSize >> 20),
               (unsigned long)(dev.maxBufferLength >> 20), dev.isRemovable, dev.isHeadless);
        id<MTLCommandQueue> q = [dev newCommandQueue];
        for (int i = 1; i < argc; ++i)
            if (!strcmp(argv[i], "--hold") && i + 1 < argc) gScanHold = atoi(argv[i + 1]);
            else if (!strcmp(argv[i], "--bursts")) gScanBursts = 1;
            else if (!strcmp(argv[i], "--staged")) gScanStaged = 1;
        for (int i = 1; i < argc; ++i)
            if (!strcmp(argv[i], "--vram-scan")) return vram_scan(dev, q);
        for (int i = 1; i < argc; ++i)
            if (!strcmp(argv[i], "--perf")) return perf(dev, q);
        for (int i = 1; i + 1 < argc; ++i)
            if (!strcmp(argv[i], "--vram-find")) return vram_find(dev, q, argv[i + 1]);

        printf("\n===== Results =====\n");
        printf("Fill, through -[MTLBlitCommandEncoder fillBuffer:range:value:]:\n");
        const NSUInteger span = 128u << 10;
        id<MTLBuffer> buf = [dev newBufferWithLength:span options:MTLResourceStorageModeShared];
        struct { NSUInteger loc, len; uint8_t v; } fills[] = {
            {0, 4096, 0xa5}, {5, 13, 0x3c}, {43, 1, 0xe7}, {14, 1000, 0x81},
            {0, 2, 0x42},    {29, 2, 0x99}, {0, 65536, 0x5e}, {403, 40000, 0x17},
        };
        for (size_t n = 0; n < sizeof fills / sizeof fills[0]; ++n) {
            uint8_t *p = buf.contents;
            for (NSUInteger i = 0; i < span; ++i) p[i] = pattern(i);
            const NSRange range = NSMakeRange(fills[n].loc, fills[n].len);
            const uint8_t value = fills[n].v;
            const BOOL ran = run(q, ^(id<MTLBlitCommandEncoder> e) { [e fillBuffer:buf range:range value:value]; });
            NSUInteger wrong = 0;
            for (NSUInteger i = 0; i < span; ++i) {
                const BOOL in = i >= fills[n].loc && i < fills[n].loc + fills[n].len;
                wrong += p[i] != (in ? fills[n].v : pattern(i));
            }
            check(ran && !wrong, [NSString stringWithFormat:@"fill [%lu, %lu) with 0x%02x (%lu wrong bytes)",
                                                            (unsigned long)fills[n].loc,
                                                            (unsigned long)(fills[n].loc + fills[n].len), fills[n].v,
                                                            (unsigned long)wrong]);
        }

        printf("Copy, through -copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:\n");
        id<MTLBuffer> src = [dev newBufferWithLength:span options:MTLResourceStorageModeShared];
        id<MTLBuffer> dst = [dev newBufferWithLength:span options:MTLResourceStorageModeShared];
        uint8_t *sp = src.contents, *dp = dst.contents;
        for (NSUInteger i = 0; i < span; ++i) sp[i] = (uint8_t)arc4random();
        struct { NSUInteger so, dO, size; } copies[] = {
            {0, 0, 4096}, {1, 0, 100}, {0, 3, 100}, {7, 2, 1}, {5, 6, 3}, {123, 4561, 60000}, {2, 1, 131000},
        };
        uint8_t *want = malloc(span);
        for (size_t n = 0; n < sizeof copies / sizeof copies[0]; ++n) {
            for (NSUInteger i = 0; i < span; ++i) dp[i] = pattern(i);
            memcpy(want, dp, span);
            memcpy(want + copies[n].dO, sp + copies[n].so, copies[n].size);
            const NSUInteger so = copies[n].so, dO = copies[n].dO, size = copies[n].size;
            const BOOL ran = run(q, ^(id<MTLBlitCommandEncoder> e) {
                [e copyFromBuffer:src sourceOffset:so toBuffer:dst destinationOffset:dO size:size];
            });
            NSUInteger wrong = 0;
            for (NSUInteger i = 0; i < span; ++i) wrong += dp[i] != want[i];
            check(ran && !wrong, [NSString stringWithFormat:@"copy %lu bytes from %lu to %lu (%lu wrong bytes)",
                                                            (unsigned long)copies[n].size, (unsigned long)copies[n].so,
                                                            (unsigned long)copies[n].dO, (unsigned long)wrong]);
        }

        printf("Private buffers and command buffer behaviour:\n");
        id<MTLBuffer> priv = [dev newBufferWithBytes:sp length:span options:MTLResourceStorageModePrivate];
        check(priv && priv.contents == NULL, @"private buffer has no CPU contents");
        for (NSUInteger i = 0; i < span; ++i) dp[i] = 0;
        __block BOOL handled = NO;
        id<MTLCommandBuffer> cb = [q commandBuffer];
        __block int awaited = 0; /* what Swift's `await completed()` calls, before the commit and after it */
        void (^await)(id) = ^(id c) { awaited += [c status] == MTLCommandBufferStatusCompleted; };
        SEL async = sel_registerName("__waitUntilCompletedAsync:");
        ((void (*)(id, SEL, id))objc_msgSend)(cb, async, await);
        [cb addCompletedHandler:^(id<MTLCommandBuffer> c) { handled = c.status == MTLCommandBufferStatusCompleted; }];
        id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
        [e copyFromBuffer:priv sourceOffset:0 toBuffer:dst destinationOffset:0 size:span];
        [e fillBuffer:dst range:NSMakeRange(10, 10) value:0xee];
        [e endEncoding];
        [cb commit];
        ((void (*)(id, SEL, id))objc_msgSend)(cb, async, await);
        [cb waitUntilCompleted];
        memcpy(want, sp, span);
        memset(want + 10, 0xee, 10);
        check(cb.status == MTLCommandBufferStatusCompleted && !memcmp(dp, want, span),
              @"copy from a private buffer, then a fill, in one command buffer");
        check(handled, @"completed handler ran with status completed");
        check(awaited == 2, @"waiting for completion without a thread, from before and after the commit");

        small_upload_checks(dev, q);

        printf("Compute, through MTLLibrary, MTLComputePipelineState and MTLComputeCommandEncoder:\n");
        @autoreleasepool {
            double t = now_s();
            id<MTLLibrary> lib = [dev newLibraryWithSource:kComputeSource options:nil error:&err];
            const double libS = now_s() - t;
            check(lib != nil, [NSString stringWithFormat:@"compile Metal source to AIR (%.0f ms)%s%s", libS * 1e3,
                                                         lib ? "" : ": ", lib ? "" : err.description.UTF8String]);
            NSMutableDictionary<NSString *, id<MTLComputePipelineState>> *pso = [NSMutableDictionary dictionary];
            for (NSString *name in @[ @"vadd", @"saxpy", @"grid2d", @"grid_size", @"unaligned_tg", @"group_sum", @"count_odd", @"simd_ops", @"simd_matrix", @"far_copy" ]) {
                id<MTLFunction> fn = [lib newFunctionWithName:name];
                NSError *perr = nil;
                t = now_s();
                id<MTLComputePipelineState> p = fn ? [dev newComputePipelineStateWithFunction:fn error:&perr] : nil;
                const double ps = now_s() - t;
                if (p) pso[name] = p;
                check(p != nil, [NSString stringWithFormat:@"pipeline %@ (%.0f ms, max %lu threads, %lu bytes threadgroup "
                                                           @"memory)%s%s",
                                                           name, ps * 1e3, (unsigned long)p.maxTotalThreadsPerThreadgroup,
                                                           (unsigned long)p.staticThreadgroupMemoryLength, p ? "" : ": ",
                                                           p ? "" : (perr ? perr.localizedDescription.UTF8String
                                                                          : "no function")]);
            }

            const uint32_t n = 100003;
            id<MTLBuffer> a = [dev newBufferWithLength:n * 4 options:MTLResourceStorageModeShared];
            id<MTLBuffer> b = [dev newBufferWithLength:n * 4 options:MTLResourceStorageModeShared];
            id<MTLBuffer> c = [dev newBufferWithLength:n * 4 options:MTLResourceStorageModeShared];
            float *af = a.contents, *bf = b.contents, *cf = c.contents;
            for (uint32_t i = 0; i < n; ++i) {
                af[i] = (float)i * 0.5f;
                bf[i] = (float)(n - i);
                cf[i] = -1.0f;
            }
            if (pso[@"vadd"]) {
                const BOOL ran = run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
                    [e setComputePipelineState:pso[@"vadd"]];
                    [e setBuffer:a offset:0 atIndex:0];
                    [e setBuffer:b offset:0 atIndex:1];
                    [e setBuffer:c offset:0 atIndex:2];
                    [e setBytes:&n length:4 atIndex:3];
                    [e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
                });
                NSUInteger wrong = 0;
                for (uint32_t i = 0; i < n; ++i) wrong += cf[i] != af[i] + bf[i];
                check(ran && !wrong, [NSString stringWithFormat:@"vadd, %u floats, dispatchThreads with a partial "
                                                                @"threadgroup (%lu wrong)", n, (unsigned long)wrong]);
            }
            if (pso[@"saxpy"]) {
                struct { float alpha; uint32_t n; } params = {2.5f, n};
                for (uint32_t i = 0; i < n; ++i) cf[i] = (float)(i % 97);
                const BOOL ran = run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
                    [e setComputePipelineState:pso[@"saxpy"]];
                    [e setBuffer:a offset:0 atIndex:0];
                    [e setBuffer:c offset:0 atIndex:1];
                    [e setBytes:&params length:sizeof params atIndex:2];
                    [e dispatchThreadgroups:MTLSizeMake((n + 127) / 128, 1, 1) threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
                });
                NSUInteger wrong = 0;
                for (uint32_t i = 0; i < n; ++i) wrong += cf[i] != 2.5f * af[i] + (float)(i % 97);
                check(ran && !wrong, [NSString stringWithFormat:@"saxpy with setBytes parameters, dispatchThreadgroups "
                                                                @"(%lu wrong)", (unsigned long)wrong]);
            }
            if (pso[@"vadd"] && pso[@"saxpy"]) {
                for (uint32_t i = 0; i < n; ++i) cf[i] = -1.0f;
                struct { float alpha; uint32_t n; } p1 = {3.0f, n}, p2 = {-0.5f, n};
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
                [e setComputePipelineState:pso[@"vadd"]];
                [e setBuffer:a offset:0 atIndex:0];
                [e setBuffer:b offset:0 atIndex:1];
                [e setBuffer:c offset:0 atIndex:2];
                [e setBytes:&n length:4 atIndex:3];
                [e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [e setComputePipelineState:pso[@"saxpy"]];
                [e setBuffer:a offset:0 atIndex:0];
                [e setBuffer:c offset:0 atIndex:1];
                [e setBytes:&p1 length:sizeof p1 atIndex:2];
                [e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [e setBytes:&p2 length:sizeof p2 atIndex:2];
                [e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [e endEncoding];
                id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
                [bl fillBuffer:b range:NSMakeRange(0, 4096) value:0];
                [bl endEncoding];
                const double t0 = now_s();
                [cb commit];
                [cb waitUntilCompleted];
                const double dt = now_s() - t0;
                NSUInteger wrong = 0;
                for (uint32_t i = 0; i < n; ++i) {
                    const float bi = (float)(n - i);
                    const float want = -0.5f * af[i] + (3.0f * af[i] + (af[i] + bi));
                    wrong += cf[i] != want;
                }
                for (uint32_t i = 0; i < 1024; ++i) wrong += bf[i] != 0.0f;
                for (uint32_t i = 0; i < 1024; ++i) bf[i] = (float)(n - i);
                check(cb.status == MTLCommandBufferStatusCompleted && !wrong,
                      [NSString stringWithFormat:@"one command buffer: vadd, saxpy twice with different setBytes, then a "
                                                 @"fill (%lu wrong, %.1f ms)", (unsigned long)wrong, dt * 1e3]);
            }
            if (pso[@"vadd"]) {
                /* llama.cpp enqueues a command buffer first, then encodes into it */
                for (uint32_t i = 0; i < n; ++i) cf[i] = -1.0f;
                id<MTLCommandBuffer> cb = [q commandBufferWithUnretainedReferences];
                [cb enqueue];
                id<MTLComputeCommandEncoder> e = [cb computeCommandEncoderWithDispatchType:MTLDispatchTypeConcurrent];
                [e setComputePipelineState:pso[@"vadd"]];
                [e setBuffer:a offset:0 atIndex:0];
                [e setBuffer:b offset:0 atIndex:1];
                [e setBuffer:c offset:0 atIndex:2];
                [e setBytes:&n length:4 atIndex:3];
                [e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
                [e endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                NSUInteger wrong = e ? 0 : n;
                for (uint32_t i = 0; i < n; ++i) wrong += cf[i] != af[i] + bf[i];
                check(cb.status == MTLCommandBufferStatusCompleted && !wrong,
                      [NSString stringWithFormat:@"enqueue, then encode a concurrent compute encoder (%lu wrong)",
                                                 (unsigned long)wrong]);
            }
            if (pso[@"grid_size"]) {
                /* dispatchThreads: with partial threadgroups, one that divides evenly, and dispatchThreadgroups: */
                const MTLSize tg = MTLSizeMake(16, 8, 2);
                const uint32_t want[3][6] = {{100, 37, 3, 7, 5, 2}, {64, 16, 4, 4, 2, 2}, {48, 16, 2, 3, 2, 1}};
                for (int i = 0; i < 3; ++i) {
                    id<MTLBuffer> out = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
                    const MTLSize threads = MTLSizeMake(want[i][0], want[i][1], want[i][2]);
                    const MTLSize groups = MTLSizeMake(want[i][3], want[i][4], want[i][5]);
                    const BOOL ran = run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
                        [e setComputePipelineState:pso[@"grid_size"]];
                        [e setBuffer:out offset:0 atIndex:0];
                        if (i < 2) [e dispatchThreads:threads threadsPerThreadgroup:tg];
                        else [e dispatchThreadgroups:groups threadsPerThreadgroup:tg];
                    });
                    const uint32_t *o = out.contents;
                    check(ran && !memcmp(o, want[i], 12) && !memcmp(o + 4, &want[i][3], 12),
                          [NSString stringWithFormat:@"threads_per_grid and threadgroups_per_grid (%u %u %u, %u %u %u)", o[0],
                                                     o[1], o[2], o[4], o[5], o[6]]);
                }
            }
            if (pso[@"unaligned_tg"]) {
                id<MTLBuffer> out = [dev newBufferWithLength:64 * 32 options:MTLResourceStorageModeShared];
                const BOOL ran = run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
                    [e setComputePipelineState:pso[@"unaligned_tg"]];
                    [e setBuffer:out offset:0 atIndex:0];
                    [e setThreadgroupMemoryLength:64 * 20 + 16 atIndex:0];
                    [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                });
                const float *o = out.contents;
                int bad = 0, badQuad = 0;
                for (int l = 0; l < 64; ++l)
                    for (int i = 0; i < 4; ++i) {
                        bad += o[8 * l + i] != ((l + 1) % 64) * 4 + i;
                        badQuad += o[8 * l + 4 + i] != ((l & ~3) + i) * 4 + 1;
                    }
                check(ran && !bad, [NSString stringWithFormat:@"float4s 20 bytes apart in threadgroup memory (%d of 256 wrong)", bad]);
                check(ran && !badQuad, [NSString stringWithFormat:@"quad_broadcast of them (%d of 256 wrong)", badQuad]);
            }
            if (pso[@"grid2d"]) {
                const uint32_t w = 100, h = 37;
                id<MTLBuffer> g = [dev newBufferWithLength:128 * 48 * 4 options:MTLResourceStorageModeShared];
                uint32_t *gp = g.contents;
                for (uint32_t i = 0; i < 128 * 48; ++i) gp[i] = 0xdeadbeef;
                const BOOL ran = run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
                    [e setComputePipelineState:pso[@"grid2d"]];
                    [e setBuffer:g offset:0 atIndex:0];
                    [e setBytes:&w length:4 atIndex:1];
                    [e dispatchThreads:MTLSizeMake(w, h, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
                });
                NSUInteger wrong = 0;
                for (uint32_t i = 0; i < 128 * 48; ++i) {
                    const uint32_t x = i % w, y = i / w;
                    wrong += gp[i] != (i < w * h ? x * 1000 + y : 0xdeadbeef);
                }
                check(ran && !wrong, [NSString stringWithFormat:@"grid2d, %ux%u threads in 16x16 threadgroups, nothing "
                                                                @"written outside the grid (%lu wrong)",
                                                                w, h, (unsigned long)wrong]);
            }
            if (pso[@"group_sum"]) {
                const uint32_t groups = 64;
                id<MTLBuffer> in = [dev newBufferWithLength:groups * 256 * 4 options:MTLResourceStorageModeShared];
                id<MTLBuffer> out = [dev newBufferWithLength:groups * 4 options:MTLResourceStorageModeShared];
                uint32_t *ip = in.contents, *op = out.contents;
                for (uint32_t i = 0; i < groups * 256; ++i) ip[i] = arc4random() & 0xffff;
                const BOOL ran = run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
                    [e setComputePipelineState:pso[@"group_sum"]];
                    [e setBuffer:in offset:0 atIndex:0];
                    [e setBuffer:out offset:0 atIndex:1];
                    [e dispatchThreadgroups:MTLSizeMake(groups, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
                });
                NSUInteger wrong = 0;
                for (uint32_t gi = 0; gi < groups; ++gi) {
                    uint32_t sum = 0;
                    for (uint32_t i = 0; i < 256; ++i) sum += ip[gi * 256 + i];
                    wrong += op[gi] != sum;
                }
                check(ran && !wrong, [NSString stringWithFormat:@"group_sum, threadgroup memory and barriers, %u groups "
                                                                @"(%lu wrong)", groups, (unsigned long)wrong]);
            }
            if (pso[@"count_odd"]) {
                id<MTLBuffer> counter = [dev newBufferWithLength:4 options:MTLResourceStorageModeShared];
                *(uint32_t *)counter.contents = 7;
                uint32_t want = 7;
                for (uint32_t i = 0; i < n; ++i) want += ((uint32_t)bf[i]) & 1;
                const BOOL ran = run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
                    [e setComputePipelineState:pso[@"count_odd"]];
                    [e setBuffer:b offset:0 atIndex:0];
                    [e setBuffer:counter offset:0 atIndex:1];
                    [e setBytes:&n length:4 atIndex:2];
                    [e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                });
                const uint32_t got = *(uint32_t *)counter.contents;
                check(ran && got == want, [NSString stringWithFormat:@"count_odd, device atomics (%u, want %u)", got, want]);
            }
            if (pso[@"simd_ops"]) {
                const uint32_t tg = 128, total = 4 * tg;
                id<MTLBuffer> in = [dev newBufferWithLength:total * 4 options:MTLResourceStorageModeShared];
                id<MTLBuffer> out = [dev newBufferWithLength:total * 40 options:MTLResourceStorageModeShared];
                float *iv = in.contents;
                for (uint32_t i = 0; i < total; ++i) iv[i] = (float)((i * 7) % 13) - 3.0f;
                const BOOL ran = run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
                    [e setComputePipelineState:pso[@"simd_ops"]];
                    [e setBuffer:in offset:0 atIndex:0];
                    [e setBuffer:out offset:0 atIndex:1];
                    [e setThreadgroupMemoryLength:16 atIndex:0];
                    [e dispatchThreads:MTLSizeMake(total, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
                });
                const uint32_t *ov = out.contents;
                static const char *const kWhat[10] = {"simd_sum", "simd_max", "simd_shuffle_down", "simd_shuffle_xor",
                                                      "simd_broadcast", "simd_prefix_exclusive_sum", "simd_ballot",
                                                      "threadgroup buffer", "threads_per_simdgroup", "simdgroup ids"};
                NSUInteger wrong[10] = {0};
                for (uint32_t i = 0; i < total; ++i) {
                    const uint32_t l = i % tg, lane = l % 32, sg = l / 32, base = i - lane, g0 = i - l;
                    float sum = 0, mx = -1e30f, tot = 0;
                    for (uint32_t j = 0; j < 32; ++j) {
                        sum += iv[base + j];
                        if (iv[base + j] > mx) mx = iv[base + j];
                    }
                    for (uint32_t j = 0; j < tg; ++j) tot += iv[g0 + j];
                    union { float f; uint32_t u; } w[10];
                    w[0].f = sum; w[1].f = mx; w[2].f = iv[i + 1]; w[3].f = iv[base + (lane ^ 16)]; w[4].f = iv[base + 5];
                    w[5].u = lane * (lane - 1) / 2; w[6].u = 0xaaaaaaaau; w[7].f = tot; w[8].u = 32;
                    w[9].u = 4u | sg << 8 | lane << 16;
                    for (int k = 0; k < 10; ++k) {
                        if (k == 2 && lane == 31) continue; /* past the SIMD-group: not checked */
                        wrong[k] += ov[i * 10 + k] != w[k].u;
                    }
                }
                for (int k = 0; k < 10; ++k)
                    check(ran && !wrong[k], [NSString stringWithFormat:@"%s, 32-wide SIMD-groups in a 128-thread "
                                                                       @"threadgroup (%lu of %u wrong)", kWhat[k],
                                                                       (unsigned long)wrong[k], total]);
            }
            if (pso[@"simd_matrix"]) {
                /* two SIMD-groups, each with its own matrices; small integers, so every result is exact */
                id<MTLBuffer> ab = [dev newBufferWithLength:256 * 4 options:MTLResourceStorageModeShared];
                id<MTLBuffer> bb = [dev newBufferWithLength:128 * 2 options:MTLResourceStorageModeShared];
                id<MTLBuffer> ob = [dev newBufferWithLength:1024 * 4 options:MTLResourceStorageModeShared];
                float *av = ab.contents, *ov = ob.contents;
                __fp16 *bv = bb.contents;
                for (uint32_t i = 0; i < 256; ++i) av[i] = (float)((int)(arc4random() % 7) - 3);
                for (uint32_t i = 0; i < 128; ++i) bv[i] = (__fp16)((int)(arc4random() % 5) - 2);
                for (uint32_t i = 0; i < 1024; ++i) ov[i] = -1234.0f;
                const BOOL ran = run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
                    [e setComputePipelineState:pso[@"simd_matrix"]];
                    [e setBuffer:ab offset:0 atIndex:0];
                    [e setBuffer:bb offset:0 atIndex:1];
                    [e setBuffer:ob offset:0 atIndex:2];
                    [e setThreadgroupMemoryLength:256 atIndex:0];
                    [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                });
                static const char *const kWhat[5] = {
                    "load (device, origin, rows of 16) x half load (threadgroup) + filled, store",
                    "transposed load, multiply", "transposed store into rows of 16 (other columns untouched)",
                    "multiply by a diagonal matrix", "thread_elements() layout (Apple's)"};
                NSUInteger wrong[5] = {0};
                for (uint32_t sg = 0; sg < 2; ++sg) {
                    const float *A = av + sg * 128;   /* 8 rows x 16 columns */
                    const __fp16 *B = bv + sg * 64;
                    const float *o = ov + sg * 512;
                    float mc[64], md[64];
                    for (int r = 0; r < 8; ++r)
                        for (int c = 0; c < 8; ++c) {
                            float s = 0.5f;
                            for (int k = 0; k < 8; ++k) s += A[r * 16 + 8 + k] * (float)B[k * 8 + c];
                            mc[r * 8 + c] = s;
                        }
                    for (int r = 0; r < 8; ++r)
                        for (int c = 0; c < 8; ++c) {
                            float s = 0;
                            for (int k = 0; k < 8; ++k) s += A[k * 16 + r] * mc[k * 8 + c];
                            md[r * 8 + c] = s;
                        }
                    for (int i = 0; i < 64; ++i) {
                        const int r = i / 8, c = i % 8;
                        wrong[0] += o[i] != mc[i];
                        wrong[1] += o[64 + i] != md[i];
                        wrong[2] += o[128 + r * 16 + c] != md[c * 8 + r] || o[128 + r * 16 + 8 + c] != -1234.0f;
                        wrong[3] += o[256 + i] != 2.0f * mc[i];
                    }
                    for (int lane = 0; lane < 32; ++lane) {
                        const int r = ((lane >> 4) & 1) * 4 + ((lane >> 1) & 3);
                        const int c = ((lane >> 3) & 1) * 4 + (lane & 1) * 2;
                        wrong[4] += o[320 + lane * 2] != mc[r * 8 + c] || o[321 + lane * 2] != mc[r * 8 + c + 1];
                    }
                }
                for (int k = 0; k < 5; ++k)
                    check(ran && !wrong[k], [NSString stringWithFormat:@"simdgroup_matrix 8x8: %s (%lu wrong)",
                                                                       kWhat[k], (unsigned long)wrong[k]]);
            }
            {
                /* newBufferWithBytesNoCopy: odd lengths and an odd address, as llama.cpp's staging buffers */
                const NSUInteger len = 40003;
                uint8_t *srcMem = malloc(len + 16), *dstMem = malloc(len + 16);
                uint8_t *src = srcMem + 3, *dst = dstMem + 5;
                for (NSUInteger i = 0; i < len; ++i) src[i] = pattern(i + 11);
                memset(dst, 0xee, len);
                __block int freed = 0;
                BOOL ran = NO, contentsOk = NO;
                NSUInteger wrong = 0;
                @autoreleasepool { /* the command buffer holds the buffers until the pool drains */
                id<MTLBuffer> bs = [dev newBufferWithBytesNoCopy:src length:len options:MTLResourceStorageModeShared
                                                     deallocator:^(void *ptr, NSUInteger n) { (void)ptr; (void)n; ++freed; }];
                id<MTLBuffer> bd = [dev newBufferWithBytesNoCopy:dst length:len options:MTLResourceStorageModeShared
                                                     deallocator:nil];
                id<MTLBuffer> mid = [dev newBufferWithLength:len options:MTLResourceStorageModePrivate];
                ran = bs && bd && mid && run(q, ^(id<MTLBlitCommandEncoder> e) {
                    [e copyFromBuffer:bs sourceOffset:0 toBuffer:mid destinationOffset:0 size:len];
                    [e copyFromBuffer:mid sourceOffset:0 toBuffer:bd destinationOffset:0 size:len];
                });
                for (NSUInteger i = 0; i < len; ++i) wrong += dst[i] != src[i];
                contentsOk = bs.contents == src && bd.contents == dst;
                bs = nil;
                bd = nil;
                mid = nil;
                }
                check(ran && !wrong && contentsOk && freed == 1,
                      [NSString stringWithFormat:@"newBufferWithBytesNoCopy: %lu bytes at an odd address through a "
                                                 @"private buffer and back (%lu wrong, deallocator ran %d times)",
                                                 (unsigned long)len, (unsigned long)wrong, freed]);
                free(srcMem);
                free(dstMem);
            }
            if (pso[@"vadd"]) {
                const uint32_t big = 8u << 20;
                id<MTLBuffer> x = [dev newBufferWithLength:big * 4 options:MTLResourceStorageModePrivate];
                id<MTLBuffer> y = [dev newBufferWithLength:big * 4 options:MTLResourceStorageModePrivate];
                id<MTLBuffer> z = [dev newBufferWithLength:big * 4 options:MTLResourceStorageModePrivate];
                if (x && y && z) {
                    t = now_s();
                    run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
                        [e setComputePipelineState:pso[@"vadd"]];
                        [e setBuffer:x offset:0 atIndex:0];
                        [e setBuffer:y offset:0 atIndex:1];
                        [e setBuffer:z offset:0 atIndex:2];
                        [e setBytes:&big length:4 atIndex:3];
                        [e dispatchThreads:MTLSizeMake(big, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
                    });
                    const double s = now_s() - t;
                    printf("  vadd of 8M floats in VRAM: %.2f ms (%.1f GB/s of loads and stores)\n", s * 1e3,
                           3.0 * 4 * big / s / 1e9);
                }
            }
            printf("VRAM beyond the CPU's 256 MiB aperture (%llu MiB in all):\n",
                   (unsigned long long)(dev.recommendedMaxWorkingSetSize >> 20));
            @autoreleasepool {
                /* 1 GiB of private buffers: more than the aperture holds */
                const NSUInteger quarter = 256u << 20, len = 40u << 20, at = (200u << 20) + 3;
                NSMutableArray<id<MTLBuffer>> *huge = [NSMutableArray array];
                for (int i = 0; i < 4; ++i) {
                    id<MTLBuffer> h = [dev newBufferWithLength:quarter options:MTLResourceStorageModePrivate];
                    if (h) [huge addObject:h];
                }
                check(huge.count == 4, [NSString stringWithFormat:@"allocate 4 private buffers of 256 MiB (got %lu)",
                                                                  (unsigned long)huge.count]);
                uint8_t *pat = malloc(len);
                for (NSUInteger i = 0; i < len; ++i) pat[i] = pattern(i * 13 + 5);
                t = now_s();
                id<MTLBuffer> src = [dev newBufferWithBytes:pat length:len options:MTLResourceStorageModePrivate];
                const double upS = now_s() - t;
                id<MTLBuffer> out = [dev newBufferWithLength:len options:MTLResourceStorageModeShared];
                if (huge.count == 4 && src && out) {
                    memset(out.contents, 0, len);
                    t = now_s();
                    const BOOL ran = run(q, ^(id<MTLBlitCommandEncoder> e) {
                        [e fillBuffer:huge[3] range:NSMakeRange(0, quarter) value:0x6b];
                        [e copyFromBuffer:src sourceOffset:0 toBuffer:huge[3] destinationOffset:at size:len];
                        [e copyFromBuffer:huge[3] sourceOffset:at toBuffer:out destinationOffset:0 size:len];
                    });
                    const double rtS = now_s() - t;
                    check(ran && !memcmp(out.contents, pat, len),
                          [NSString stringWithFormat:@"40 MiB uploaded to a private buffer, copied to an odd offset "
                                                     @"200 MiB into the 4th 256 MiB buffer and back to a shared buffer "
                                                     @"(upload %.0f MB/s, fill + copies + readback %.0f ms)",
                                                     len / upS / 1e6, rtS * 1e3]);
                } else {
                    check(NO, @"allocate the 40 MiB buffers");
                }
                free(pat);
                /* read-only client memory, as llama.cpp's mmap'd model file */
                const NSUInteger roLen = 20u << 20;
                uint8_t *ro = mmap(NULL, roLen, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
                if (ro != MAP_FAILED) {
                    for (NSUInteger i = 0; i < roLen; ++i) ro[i] = pattern(i * 3 + 1);
                    mprotect(ro, roLen, PROT_READ);
                    id<MTLBuffer> rb = [dev newBufferWithBytesNoCopy:ro length:roLen options:MTLResourceStorageModeShared
                                                         deallocator:nil];
                    id<MTLBuffer> back = [dev newBufferWithLength:roLen options:MTLResourceStorageModeShared];
                    memset(back.contents, 0, roLen);
                    const BOOL ran = rb && back && huge.count == 4 && run(q, ^(id<MTLBlitCommandEncoder> e) {
                        [e copyFromBuffer:rb sourceOffset:0 toBuffer:huge[1] destinationOffset:4096 size:roLen];
                        [e copyFromBuffer:huge[1] sourceOffset:4096 toBuffer:back destinationOffset:0 size:roLen];
                    });
                    check(ran && !memcmp(back.contents, ro, roLen),
                          @"read-only newBufferWithBytesNoCopy: memory (20 MiB) through a private buffer and back");
                    rb = nil;
                    back = nil;
                    munmap(ro, roLen);
                }
                /* small uploads, then a small readback at the same place in VRAM, as llama.cpp's set and get tensor */
                {
                    enum { kSmall = 4096, kSets = 4, kRounds = 5000 };
                    id<MTLBuffer> priv = [dev newBufferWithLength:kSmall * kSets options:MTLResourceStorageModePrivate];
                    uint32_t *w = malloc(kSmall), stale = 0, wrong = 0;
                    for (uint32_t n = 0; priv && w && n < kRounds; ++n) @autoreleasepool {
                        for (uint32_t i = 0; i <= kSets; ++i) @autoreleasepool { /* the last one reads the first back */
                            for (uint32_t j = 0; j < kSmall / 4; ++j) w[j] = i < kSets ? scan_hash(n * 8 + i) + j : 0;
                            id<MTLBuffer> c = [dev newBufferWithBytesNoCopy:w length:kSmall
                                                                    options:MTLResourceStorageModeShared deallocator:nil];
                            run(q, ^(id<MTLBlitCommandEncoder> e) {
                                if (i < kSets) [e copyFromBuffer:c sourceOffset:0 toBuffer:priv destinationOffset:i * kSmall size:kSmall];
                                else [e copyFromBuffer:priv sourceOffset:0 toBuffer:c destinationOffset:0 size:kSmall];
                            });
                        }
                        uint32_t bad = 0, old = 0;
                        for (uint32_t j = 0; j < kSmall / 4; ++j) {
                            bad += w[j] != scan_hash(n * 8) + j;
                            old += w[j] == scan_hash(n * 8 + kSets - 1) + j;
                        }
                        wrong += bad != 0;
                        stale += old != 0;
                    }
                    if (wrong) printf("  %u of %u readbacks wrong, %u with bytes of the last upload\n", wrong, kRounds, stale);
                    check(priv && w && !wrong, @"4 KiB readbacks after 4 KiB uploads");
                    free(w);
                }
                /* over 4 GiB in one fill, as llama.cpp clears a large KV cache */
                [huge removeAllObjects];
                const NSUInteger over = (4ull << 30) + 4096;
                id<MTLBuffer> vast = dev.recommendedMaxWorkingSetSize > over + (1ull << 30)
                                         ? [dev newBufferWithLength:over options:MTLResourceStorageModePrivate] : nil;
                id<MTLBuffer> probe = [dev newBufferWithLength:12 options:MTLResourceStorageModeShared];
                if (vast && probe) {
                    const BOOL ran = run(q, ^(id<MTLBlitCommandEncoder> e) {
                        [e fillBuffer:vast range:NSMakeRange(0, over) value:0x6b];
                        [e fillBuffer:vast range:NSMakeRange(0, over) value:0x3c];
                        [e copyFromBuffer:vast sourceOffset:0 toBuffer:probe destinationOffset:0 size:4];
                        [e copyFromBuffer:vast sourceOffset:over / 2 toBuffer:probe destinationOffset:4 size:4];
                        [e copyFromBuffer:vast sourceOffset:over - 4 toBuffer:probe destinationOffset:8 size:4];
                    });
                    const uint32_t *w = probe.contents;
                    check(ran && w[0] == 0x3c3c3c3c && w[1] == 0x3c3c3c3c && w[2] == 0x3c3c3c3c,
                          @"fill 4 GiB + 4 KiB of a private buffer in one call");
                    if (pso[@"far_copy"]) {
                        /* a kernel reads at 0 and at 4 GiB, and writes 2 KiB behind that */
                        const struct { uint64_t from[2], to; } k = {{0, 4ull << 30}, (4ull << 30) + 2048};
                        id<MTLBuffer> back = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared];
                        BOOL far = run(q, ^(id<MTLBlitCommandEncoder> e) {
                            [e fillBuffer:vast range:NSMakeRange(0, 256) value:0x11];
                            [e fillBuffer:vast range:NSMakeRange(k.from[1], 256) value:0x22];
                        });
                        id<MTLCommandBuffer> cb = [q commandBuffer];
                        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
                        [e setComputePipelineState:pso[@"far_copy"]];
                        [e setBuffer:vast offset:0 atIndex:0];
                        [e setBuffer:vast offset:0 atIndex:1];
                        [e setBytes:&k length:sizeof k atIndex:2];
                        [e dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                        [e endEncoding];
                        [cb commit];
                        [cb waitUntilCompleted];
                        far &= cb.status == MTLCommandBufferStatusCompleted && run(q, ^(id<MTLBlitCommandEncoder> b) {
                            [b copyFromBuffer:vast sourceOffset:k.to toBuffer:back destinationOffset:0 size:512];
                        });
                        const uint32_t *f = back.contents;
                        for (uint32_t j = 0; j < 128; ++j) far &= f[j] == (j & 1 ? 0x22222222u : 0x11111111u);
                        check(far, @"a kernel reads and writes over 4 GiB into a buffer");
                    }
                } else {
                    printf("  fill over 4 GiB: skipped, not enough VRAM\n");
                }
            }
            if (pso[@"vadd"]) {
                /* shared buffers larger than 32 MiB live above the aperture too */
                const uint32_t m = 12u << 20; /* 48 MiB per buffer */
                id<MTLBuffer> a2 = [dev newBufferWithLength:m * 4 options:MTLResourceStorageModeShared];
                id<MTLBuffer> b2 = [dev newBufferWithLength:m * 4 options:MTLResourceStorageModeShared];
                id<MTLBuffer> c2 = [dev newBufferWithLength:m * 4 options:MTLResourceStorageModeShared];
                if (a2 && b2 && c2) {
                    float *x = a2.contents, *y = b2.contents, *z = c2.contents;
                    for (uint32_t i = 0; i < m; ++i) {
                        x[i] = (float)(i & 0xffff);
                        y[i] = (float)(i >> 16);
                        z[i] = -1.0f;
                    }
                    t = now_s();
                    const BOOL ran = run_compute(q, ^(id<MTLComputeCommandEncoder> e) {
                        [e setComputePipelineState:pso[@"vadd"]];
                        [e setBuffer:a2 offset:0 atIndex:0];
                        [e setBuffer:b2 offset:0 atIndex:1];
                        [e setBuffer:c2 offset:0 atIndex:2];
                        [e setBytes:&m length:4 atIndex:3];
                        [e dispatchThreads:MTLSizeMake(m, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
                    });
                    const double s = now_s() - t;
                    NSUInteger wrong = 0;
                    for (uint32_t i = 0; i < m; ++i) wrong += z[i] != x[i] + y[i];
                    check(ran && !wrong, [NSString stringWithFormat:@"vadd on three 48 MiB shared buffers, uploaded "
                                                                    @"and read back through staging (%lu wrong, %.0f ms)",
                                                                    (unsigned long)wrong, s * 1e3]);
                } else {
                    check(NO, @"allocate three 48 MiB shared buffers");
                }
            }
            if (pso[@"vadd"]) managed_checks(dev, q, pso[@"vadd"]);
            if (pso[@"vadd"]) unread_checks(dev, q, pso[@"vadd"]);
            id<MTLFunction> tex = [lib newFunctionWithName:@"uses_multisample"];
            NSError *perr = nil;
            id<MTLComputePipelineState> bad = tex ? [dev newComputePipelineStateWithFunction:tex error:&perr] : nil;
            check(tex && !bad && perr, [NSString stringWithFormat:@"a kernel with a multisample texture is refused with an error (%s)",
                                                                  perr ? perr.localizedDescription.UTF8String : "none"]);
        }

        @autoreleasepool {
            texture_checks(dev, q);
            empty_last_checks(dev, q);
            odd_integer_checks(dev, q);
            turned_order_checks(dev, q);
            constant_table_checks(dev, q);
            small_half_checks(dev, q);
            bfloat_checks(dev, q);
            wave_matmul_checks(dev, q);
            warp_matmul_checks(dev, q);
            large_shared_checks(dev, q);
            many_structures_checks(dev, q);
            indirect_command_checks(dev, q);
            indirect_dispatch_checks(dev, q);
            linked_function_checks(dev, q);
            archive_checks(dev);
            many_groups_checks(dev, q);
            few_groups_checks(dev, q);
            read_ahead_checks(dev, q);
            dependent_launch_checks(dev, q);
            late_atomics_checks(dev, q);
            private_array_checks(dev, q);
            counter_checks(dev, q);
            parallel_pipeline_checks(dev, q);
            funnel_shift_checks(dev, q);
            narrow_load_checks(dev, q);
        }

        printf("Throughput (includes moving host copies over PCIe):\n");
        const NSUInteger big = 64u << 20;
        id<MTLBuffer> a = [dev newBufferWithLength:big options:MTLResourceStorageModePrivate];
        id<MTLBuffer> b = [dev newBufferWithLength:big options:MTLResourceStorageModePrivate];
        if (a && b) {
            double t = now_s();
            run(q, ^(id<MTLBlitCommandEncoder> x) { [x fillBuffer:a range:NSMakeRange(0, big) value:0x5a]; });
            const double fillS = now_s() - t;
            t = now_s();
            run(q, ^(id<MTLBlitCommandEncoder> x) {
                [x copyFromBuffer:a sourceOffset:0 toBuffer:b destinationOffset:0 size:big];
            });
            const double copyS = now_s() - t;
            printf("  fill 64 MiB of VRAM: %.2f ms (%.0f MB/s); copy 64 MiB VRAM to VRAM: %.2f ms (%.0f MB/s)\n",
                   fillS * 1e3, big / fillS / 1e6, copyS * 1e3, big / copyS / 1e6);
        } else {
            check(NO, @"allocate two 64 MiB private buffers");
        }
        free(want);
        if (failures)
            printf("\nRESULT: %d check(s) failed\n", failures);
        else
            printf("\nRESULT: all checks passed, Metal blits and compute kernels ran on the %s.\n", dev.name.UTF8String);
        return failures ? 1 : 0;
    }
}
