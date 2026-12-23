// SPDX-License-Identifier: MIT
// Does a finished command buffer mean finished work? Reads each result right after the wait; checks it against the CPU.
// clang -O2 -fobjc-arc wait_check.m -framework Foundation -framework Metal -o wait_check
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <unistd.h>
static NSString *const kSrc = @"#include <metal_stdlib>\nusing namespace metal;\n"
"struct P { uint seed, rounds; };\n"
"static uint mix(uint x, uint n) { for (uint i = 0; i < n; i++) x = x * 1664525u + 1013904223u + (x >> 13); return x; }\n"
"kernel void buf(device uint *o [[buffer(0)]], constant P &p [[buffer(1)]], uint i [[thread_position_in_grid]]) { o[i] = mix(p.seed + i, p.rounds); }\n"
"kernel void tex(texture2d<uint, access::write> o [[texture(0)]], constant P &p [[buffer(1)]], uint2 g [[thread_position_in_grid]]) {\n"
"  o.write(uint4(mix(p.seed + g.y * 1024u + g.x, p.rounds)), g); }\n"
"kernel void step1(texture2d<uint, access::read> a [[texture(0)]], texture2d<uint, access::write> o [[texture(1)]], uint2 g [[thread_position_in_grid]]) {\n"
"  o.write(uint4(mix(a.read(g).x, 1u)), g); }\n";
typedef struct { uint32_t seed, rounds; } P;
static uint32_t mix(uint32_t x, uint32_t n) { for (uint32_t i = 0; i < n; i++) x = x * 1664525u + 1013904223u + (x >> 13); return x; }
static double now(void) { static mach_timebase_info_data_t t; if (!t.denom) mach_timebase_info(&t); return mach_absolute_time() * 1e-9 * t.numer / t.denom; }
static id<MTLDevice> dev; static id<MTLComputePipelineState> pBuf, pTex, pStep;
enum { N = 1 << 20, W = 1024 };
static long bad, checks;
static void check(const uint32_t *r, uint32_t seed, uint32_t rounds, const char *what) {
    long b = 0; int n = rounds > 20000 ? 64 : 1024;
    for (int k = 0; k < n; k++) { uint32_t i = k < 8 ? N - 1 - k : (uint32_t)(k * 2654435761u) % N; b += r[i] != mix(seed + i, rounds); }
    __sync_fetch_and_add(&checks, n); __sync_fetch_and_add(&bad, b);
    if (b) printf("WRONG %s seed %u rounds %u: %ld of %d\n", what, seed, rounds, b, n);
}
static id<MTLCommandBuffer> enc(id<MTLCommandQueue> q, id<MTLBuffer> b, id<MTLTexture> t, uint32_t seed, uint32_t rounds) {
    id<MTLCommandBuffer> c = [q commandBuffer]; id<MTLComputeCommandEncoder> e = [c computeCommandEncoder]; P p = {seed, rounds};
    [e setComputePipelineState:b ? pBuf : pTex]; [e setBytes:&p length:sizeof p atIndex:1];
    if (b) { [e setBuffer:b offset:0 atIndex:0]; [e dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)]; }
    else { [e setTexture:t atIndex:0]; [e dispatchThreads:MTLSizeMake(W, W, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; }
    [e endEncoding]; return c;
}
static id<MTLTexture> mktex(void) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:W height:W mipmapped:NO];
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite; d.storageMode = MTLStorageModeManaged; return [dev newTextureWithDescriptor:d];
}
static void readtex(id<MTLTexture> t, uint32_t *r) { [t getBytes:r bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, W) mipmapLevel:0]; }
static void *worker(void *a) { @autoreleasepool {
    uint32_t id0 = (uint32_t)(uintptr_t)a; id<MTLCommandQueue> q = [dev newCommandQueue];
    id<MTLBuffer> b = [dev newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
    for (uint32_t i = 0; i < 60; i++) @autoreleasepool {
        uint32_t s = id0 * 1000003u + i * 7919u, r = (i * 37 + id0 * 11) % 5 ? 50 + i : 20000; memset(b.contents, 0xA5, N * 4);
        id<MTLCommandBuffer> c = enc(q, b, nil, s, r); [c commit]; [c waitUntilCompleted]; check(b.contents, s, r, "4 queues");
    } } return NULL; }
int main(void) { @autoreleasepool {
    for (id<MTLDevice> d in MTLCopyAllDevices()) if ([d.name containsString:@"6700"]) dev = d;
    if (!dev) { puts("no RX 6700"); return 2; }
    NSError *e = nil; id<MTLLibrary> l = [dev newLibraryWithSource:kSrc options:nil error:&e]; if (!l) { NSLog(@"%@", e); return 2; }
    pBuf = [dev newComputePipelineStateWithFunction:[l newFunctionWithName:@"buf"] error:&e]; pTex = [dev newComputePipelineStateWithFunction:[l newFunctionWithName:@"tex"] error:&e];
    pStep = [dev newComputePipelineStateWithFunction:[l newFunctionWithName:@"step1"] error:&e]; if (!pBuf || !pTex || !pStep) { NSLog(@"%@", e); return 2; }
    id<MTLCommandQueue> q = [dev newCommandQueue]; id<MTLBuffer> b[2]; id<MTLTexture> t[2]; uint32_t *r = malloc(N * 4);
    for (int i = 0; i < 2; i++) b[i] = [dev newBufferWithLength:N * 4 options:MTLResourceStorageModeShared], t[i] = mktex();
    const uint32_t rounds[] = {1, 100, 1000, 10000, 100000, 1000000};
    for (int tex = 0; tex < 2; tex++) for (int k = 0; k < 6; k++) {
        double wall = 0, gpu = 0; int reps = k < 4 ? 40 : k == 4 ? 10 : 3;
        for (int i = 0; i < reps; i++) @autoreleasepool {
            uint32_t s = 1u + i * 104729u + k; if (!tex) memset(b[0].contents, 0xA5, N * 4);
            id<MTLCommandBuffer> c = enc(q, tex ? nil : b[0], t[0], s, rounds[k]); double t0 = now(); [c commit]; [c waitUntilCompleted]; double t1 = now();
            if (tex) readtex(t[0], r); check(tex ? r : b[0].contents, s, rounds[k], tex ? "texture" : "buffer");
            wall += t1 - t0; gpu += c.GPUEndTime - c.GPUStartTime; }
        printf("%s rounds %7u: wall %9.3f ms, GPU times %9.3f ms\n", tex ? "texture" : "buffer ", rounds[k], wall / reps * 1e3, gpu / reps * 1e3);
    }
    for (int i = 0; i < 40; i++) @autoreleasepool { // two in flight, long then short, waited for in either order
        uint32_t ra = 30000, rb = 10; id<MTLCommandBuffer> a = enc(q, b[0], nil, i, ra), c = enc(q, b[1], nil, i + 9, rb);
        memset(b[0].contents, 0xA5, N * 4); memset(b[1].contents, 0xA5, N * 4); [a commit]; [c commit];
        if (i & 1) { [c waitUntilCompleted]; check(b[1].contents, i + 9, rb, "second of two"); [a waitUntilCompleted]; check(b[0].contents, i, ra, "first of two"); }
        else { [a waitUntilCompleted]; check(b[0].contents, i, ra, "first of two"); [c waitUntilCompleted]; check(b[1].contents, i + 9, rb, "second of two"); } }
    for (int i = 0; i < 40; i++) @autoreleasepool { // a filter chain: 1 + 20 passes, a command buffer each, only the last waited for
        id<MTLCommandBuffer> c = enc(q, nil, t[0], i * 31, 200); [c commit];
        for (int k = 0; k < 20; k++) { c = [q commandBuffer]; id<MTLComputeCommandEncoder> en = [c computeCommandEncoder]; [en setComputePipelineState:pStep];
            [en setTexture:t[k & 1] atIndex:0]; [en setTexture:t[~k & 1] atIndex:1]; [en dispatchThreads:MTLSizeMake(W, W, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [en endEncoding]; [c commit]; }
        [c waitUntilCompleted]; readtex(t[0], r); check(r, i * 31, 220, "chain"); }
    pthread_t th[4]; for (uintptr_t i = 0; i < 4; i++) pthread_create(&th[i], NULL, worker, (void *)(i + 1)); for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
    { // nobody waits: status has to change by itself, and the end time has to exist
        id<MTLCommandBuffer> c = enc(q, nil, t[0], 5, 100000); double t0 = now(); [c commit]; double t1 = now(), t2 = t1;
        while (c.status < MTLCommandBufferStatusCompleted && (t2 = now()) - t1 < 2) usleep(100);
        int done = c.status == MTLCommandBufferStatusCompleted; bad += !done;
        printf("%s status without a wait: commit %.1f ms, %s after %.1f ms\n", done ? "ok   " : "WRONG", (t1 - t0) * 1e3, done ? "completed" : "still not completed", (t2 - t1) * 1e3);
        c = enc(q, nil, t[0], 6, 100000); [c commit]; double s = c.GPUStartTime, e2 = c.GPUEndTime; bad += e2 <= s; // read before any wait
        printf("%s GPU times without a wait: %.1f ms\n", e2 > s ? "ok   " : "WRONG", (e2 - s) * 1e3); [c waitUntilCompleted]; }
    printf("%ld values checked, %ld wrong\n", checks, bad); return bad != 0;
} }
