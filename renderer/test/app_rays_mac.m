/*
 * SPDX-License-Identifier: MIT
 * Ray tracing through Metal itself: the scenes and shaders of test_app_rays.c on a Mac's own device, or on Windfall's in an app.
 * On an Apple GPU it checks the test, and what Windfall takes for Metal's rules.
 *   clang -O2 -fobjc-arc -I../metal app_rays_mac.m -framework Foundation -framework Metal -o app_rays_mac
 *   ./app_rays_mac app_rays.metal SEED ROUNDS     (or a .metallib of it; ROUNDS 0 measures the speed only)
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "malum_app_proto.h"
#define ARENA_BYTES (32u << 20)

static uint8_t req[1 << 16];
static uint32_t len;
static void *add(uint32_t type, size_t n) {
    struct ma_cmd *c = memset(req + len, 0, n);
    *c = (struct ma_cmd){type, (uint32_t)n};
    len += (uint32_t)((n + 7) & ~7ul);
    return c;
}
static uint32_t rnd(uint32_t n) { return (uint32_t)(((uint64_t)rand() * n) / ((uint64_t)RAND_MAX + 1)); }
static uint64_t rays_id(uint32_t shape);
#define RAYS_ID(shape) rays_id(shape)
#include "app_rays.h"

static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static id<MTLBuffer> all, scratch;
static id<MTLLibrary> lib;
static id<MTLAccelerationStructure> shapes[SHAPES], top;
static uint64_t rays_id(uint32_t shape) {
    const MTLResourceID r = shapes[shape].gpuResourceID;
    uint64_t v;
    memcpy(&v, &r, 8);
    return v;
}
static int finish(id<MTLCommandBuffer> c, const char *what) {
    [c commit];
    [c waitUntilCompleted];
    if (c.status == MTLCommandBufferStatusCompleted) return 0;
    printf("%s: status %lu, %s\n", what, (unsigned long)c.status, c.error.localizedDescription.UTF8String);
    return 1;
}
static double took(id<MTLCommandBuffer> c) { return (c.GPUEndTime - c.GPUStartTime) * 1e3; }

/* the commands' geometries as Metal's descriptors */
static MTLPrimitiveAccelerationStructureDescriptor *primitives(const struct ma_rays_build *b) {
    MTLPrimitiveAccelerationStructureDescriptor *d = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
    NSMutableArray *list = [NSMutableArray array];
    const struct ma_rays_geometry *g = (const void *)(b + 1);
    for (uint32_t i = 0; i < b->count; i++, g++) {
        MTLAccelerationStructureGeometryDescriptor *any;
        if (g->boxes) {
            MTLAccelerationStructureBoundingBoxGeometryDescriptor *x = [MTLAccelerationStructureBoundingBoxGeometryDescriptor descriptor];
            x.boundingBoxBuffer = all, x.boundingBoxBufferOffset = g->vertices.offset;
            x.boundingBoxStride = g->stride, x.boundingBoxCount = g->count;
            any = x;
        } else {
            MTLAccelerationStructureTriangleGeometryDescriptor *t = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
            t.vertexBuffer = all, t.vertexBufferOffset = g->vertices.offset, t.vertexFormat = (MTLAttributeFormat)g->format;
            t.vertexStride = g->stride ? g->stride : g->format == 27 ? 8 : 12, t.triangleCount = g->count;
            if (g->indices.id) t.indexBuffer = all, t.indexBufferOffset = g->indices.offset;
            t.indexType = g->index_wide ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16;
            if (g->transform.id) t.transformationMatrixBuffer = all, t.transformationMatrixBufferOffset = g->transform.offset;
            any = t;
        }
        if (g->data.id) any.primitiveDataBuffer = all, any.primitiveDataBufferOffset = g->data.offset;
        if (g->data.id) any.primitiveDataElementSize = g->data_size, any.primitiveDataStride = g->data_stride ? g->data_stride : g->data_size;
        any.opaque = g->opaque;
        any.intersectionFunctionTableOffset = g->table_offset;
        [list addObject:any];
    }
    if (!b->count) { /* Metal wants a geometry, but it may be empty */
        MTLAccelerationStructureTriangleGeometryDescriptor *t = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
        t.vertexBuffer = all, t.vertexStride = 12, t.triangleCount = 0;
        [list addObject:t];
    }
    d.geometryDescriptors = list;
    return d;
}
static id<MTLAccelerationStructure> built(MTLAccelerationStructureDescriptor *d, int pack) {
    const MTLAccelerationStructureSizes z = [dev accelerationStructureSizesWithDescriptor:d];
    id<MTLAccelerationStructure> a = [dev newAccelerationStructureWithSize:z.accelerationStructureSize];
    if (!a) return printf("no acceleration structure of %lu bytes\n", (unsigned long)z.accelerationStructureSize), nil;
    if (scratch.length < z.buildScratchBufferSize) scratch = [dev newBufferWithLength:z.buildScratchBufferSize options:MTLResourceStorageModePrivate];
    id<MTLBuffer> bytes = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> c = [queue commandBuffer];
    id<MTLAccelerationStructureCommandEncoder> e = [c accelerationStructureCommandEncoder];
    [e buildAccelerationStructure:a descriptor:d scratchBuffer:scratch scratchBufferOffset:0];
    if (pack) [e writeCompactedAccelerationStructureSize:a toBuffer:bytes offset:4];
    [e endEncoding];
    if (finish(c, "a build")) return nil;
    if (!pack) return a;
    const uint32_t small = ((uint32_t *)bytes.contents)[1];
    if (!small || small > a.size) return printf("compacted to %u bytes from %lu\n", small, (unsigned long)a.size), nil;
    id<MTLAccelerationStructure> to = [dev newAccelerationStructureWithSize:small];
    c = [queue commandBuffer];
    e = [c accelerationStructureCommandEncoder];
    [e copyAndCompactAccelerationStructure:a toAccelerationStructure:to];
    [e endEncoding];
    return finish(c, "a copy") ? nil : to;
}
static MTLInstanceAccelerationStructureDescriptor *described(uint8_t *mem, uint32_t type) {
    len = 0;
    instances(mem, TOP, type);
    const struct ma_rays_build *b = (const void *)req;
    MTLInstanceAccelerationStructureDescriptor *d = [MTLInstanceAccelerationStructureDescriptor descriptor];
    d.instanceDescriptorBuffer = all, d.instanceDescriptorBufferOffset = AT_INSTANCES, d.instanceCount = INSTANCES;
    d.instanceDescriptorType = (MTLAccelerationStructureInstanceDescriptorType)type;
    d.instanceDescriptorStride = b->stride ? b->stride : 64;
    if (type != 3) {
        NSMutableArray *list = [NSMutableArray array];
        for (uint32_t i = 0; i < SHAPES; i++) [list addObject:shapes[SHAPES - 1 - i]];
        d.instancedAccelerationStructures = list;
    }
    return d;
}
static id<MTLComputePipelineState> kernel(NSString *name) {
    static NSMutableDictionary *made;
    if (!made) made = [NSMutableDictionary dictionary];
    if (made[name]) return made[name];
    NSError *e = nil;
    MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
    d.computeFunction = [lib newFunctionWithName:name];
    if ([name isEqual:@"judged"]) {
        d.linkedFunctions = [MTLLinkedFunctions linkedFunctions];
        d.linkedFunctions.functions = @[[lib newFunctionWithName:@"even"], [lib newFunctionWithName:@"ball"]];
    }
    id<MTLComputePipelineState> p = [dev newComputePipelineStateWithDescriptor:d options:0 reflection:nil error:&e];
    if (!p) printf("%s: %s\n", name.UTF8String, e.localizedDescription.UTF8String);
    else made[name] = p;
    return p;
}
/* triangles are at even places, spheres at odd ones */
static id<MTLIntersectionFunctionTable> table(void) {
    MTLIntersectionFunctionTableDescriptor *d = [MTLIntersectionFunctionTableDescriptor intersectionFunctionTableDescriptor];
    d.functionCount = TABLE_ENTRIES;
    id<MTLIntersectionFunctionTable> t = [kernel(@"judged") newIntersectionFunctionTableWithDescriptor:d];
    for (uint32_t i = 0; i < TABLE_ENTRIES; i++)
        [t setFunction:[kernel(@"judged") functionHandleWithFunction:[lib newFunctionWithName:i & 1 ? @"ball" : @"even"]] atIndex:i];
    [t setBuffer:all offset:AT_SPHERES atIndex:0];
    if (!t) printf("no intersection function table\n");
    return t;
}
static id<MTLComputeCommandEncoder> shoot(id<MTLCommandBuffer> c, NSString *name) {
    id<MTLComputeCommandEncoder> e = [c computeCommandEncoder];
    [e setComputePipelineState:kernel(name)];
    [e setBuffer:all offset:AT_RAYS atIndex:2];
    [e setBuffer:all offset:AT_HITS atIndex:3];
    [e setBuffer:all offset:AT_SETTINGS atIndex:4];
    [e setBuffer:all offset:AT_SPHERES atIndex:5];
    for (uint32_t i = 0; i < SHAPES; i++) [e useResource:shapes[i] usage:MTLResourceUsageRead];
    memset((uint8_t *)all.contents + AT_HITS, 0, RAYS * sizeof(struct hit));
    return e;
}
static int fire(id<MTLCommandBuffer> c, id<MTLComputeCommandEncoder> e, const char *what) {
    [e dispatchThreads:MTLSizeMake(RAYS, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    [e endEncoding];
    return finish(c, what);
}
static uint32_t soup_or_mesh(uint32_t i) { return i & 1 ? MESH : SOUP; }

static int in_arguments(uint8_t *mem) {
    id<MTLArgumentEncoder> a = [[lib newFunctionWithName:@"scene"] newArgumentEncoderWithBufferIndex:0];
    id<MTLBuffer> scene = [dev newBufferWithLength:a.encodedLength options:MTLResourceStorageModeShared];
    if (!a || !scene) return puts("no argument encoder"), 1;
    [a setArgumentBuffer:scene offset:0];
    [a setAccelerationStructure:top atIndex:0];
    [a setBuffer:all offset:AT_HITS atIndex:1];
    aim(mem, 8);
    id<MTLCommandBuffer> c = [queue commandBuffer];
    id<MTLComputeCommandEncoder> e = shoot(c, @"scene");
    [e setBuffer:scene offset:0 atIndex:0];
    [e useResource:top usage:MTLResourceUsageRead];
    [e useResource:all usage:MTLResourceUsageRead | MTLResourceUsageWrite];
    if (fire(c, e, "an argument buffer") || check("an argument buffer", mem, NULL, &plain, NO_NUMBERS)) return 1;
    for (uint32_t i = 0; i < RAYS; i++)
        if (((struct hit *)(mem + AT_HITS))[i].instance != INSTANCES) return puts("another number of instances"), 1;
    return 0;
}
static int in_fragments(void) {
    enum { PIXELS = 64 };
    MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
    p.vertexFunction = [lib newFunctionWithName:@"sky"], p.fragmentFunction = [lib newFunctionWithName:@"ground"];
    p.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    NSError *error = nil;
    id<MTLRenderPipelineState> pipe = [dev newRenderPipelineStateWithDescriptor:p error:&error];
    if (!pipe) return printf("ground: %s\n", error.localizedDescription.UTF8String), 1;
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:PIXELS height:PIXELS mipmapped:NO];
    t.usage = MTLTextureUsageRenderTarget, t.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [dev newTextureWithDescriptor:t];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target, pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> c = [queue commandBuffer];
    id<MTLRenderCommandEncoder> e = [c renderCommandEncoderWithDescriptor:pass];
    [e setRenderPipelineState:pipe];
    [e setFragmentAccelerationStructure:top atBufferIndex:1];
    for (uint32_t i = 0; i < SHAPES; i++) [e useResource:shapes[i] usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    id<MTLBlitCommandEncoder> b = [c blitCommandEncoder];
    [b copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(PIXELS, PIXELS, 1)
              toBuffer:all destinationOffset:AT_TEXELS destinationBytesPerRow:PIXELS * 4 destinationBytesPerImage:PIXELS * PIXELS * 4];
    [b endEncoding];
    if (finish(c, "a picture")) return 1;
    unsigned wrong = 0, hits = 0;
    for (uint32_t i = 0; i < PIXELS * PIXELS; i++) {
        const uint8_t *g = (uint8_t *)all.contents + AT_TEXELS + 4 * i;
        const struct ray r = {{(((float)(i % PIXELS) + 0.5f) / PIXELS * 2 - 1) * 4, (1 - ((float)(i / PIXELS) + 0.5f) / PIXELS * 2) * 4, 20}, 0, {0, 0, -1}, INFINITY};
        const struct found w = search(&r, ~0u, &plain, 0, NULL);
        hits += w.h.type != 0;
        if (!w.close && (w.h.type ? g[0] != w.h.instance + 1 || g[1] != 255 * w.h.front || g[2] : g[0] || g[1] || g[2] != 255)) wrong++;
    }
    if (wrong || hits < 100) printf("%u of %u pixels are wrong, %u hits\n", wrong, PIXELS * PIXELS, hits);
    return wrong || hits < 100;
}
/* a million triangles, and a million rays straight at them: the time of a build and of the rays */
static int speed(void) {
    enum { N = 708, SHOTS = 1 << 20 };
    const uint32_t count = 2 * (N - 1) * (N - 1);
    id<MTLBuffer> v = [dev newBufferWithLength:N * N * 12 options:MTLResourceStorageModeShared],
                  x = [dev newBufferWithLength:count * 12 options:MTLResourceStorageModeShared],
                  r = [dev newBufferWithLength:SHOTS * sizeof(struct ray) options:MTLResourceStorageModeShared],
                  h = [dev newBufferWithLength:SHOTS * sizeof(struct hit) options:MTLResourceStorageModeShared];
    if (!v || !x || !r || !h) return puts("no memory for the speed test"), 1;
    float *at = v.contents;
    uint32_t *index = x.contents;
    for (uint32_t i = 0; i < N * N; i++) at[3 * i] = i % N, at[3 * i + 1] = i / N, at[3 * i + 2] = f(0, 4);
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t q = i / 2 / (N - 1) * N + i / 2 % (N - 1), c[2][3] = {{q, q + 1, q + N}, {q + N, q + 1, q + N + 1}};
        memcpy(index + 3 * i, c[i & 1], 12);
    }
    struct ray *to = r.contents;
    for (uint32_t i = 0; i < SHOTS; i++) /* a camera above the middle, 1024 by 1024 */
        to[i] = (struct ray){{N / 2, N / 2, 500}, 0, {((i & 1023) / 1024.0f - 0.5f) * 1.3f, ((i >> 10) / 1024.0f - 0.5f) * 1.3f, -1}, INFINITY};
    MTLAccelerationStructureTriangleGeometryDescriptor *t = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
    t.vertexBuffer = v, t.vertexStride = 12, t.indexBuffer = x, t.indexType = MTLIndexTypeUInt32, t.triangleCount = count, t.opaque = YES;
    MTLPrimitiveAccelerationStructureDescriptor *d = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
    d.geometryDescriptors = @[t];
    const NSTimeInterval from = [NSDate timeIntervalSinceReferenceDate];
    id<MTLAccelerationStructure> a = built(d, 0);
    if (!a) return 1;
    printf("speed: %u triangles built in %.1f ms\n", count, ([NSDate timeIntervalSinceReferenceDate] - from) * 1e3);
    *(uint32_t *)((uint8_t *)all.contents + AT_SETTINGS) = 0;
    /* once, and nine times in one command buffer: the difference is without the copies of the app's memory that Windfall makes for each */
    double best[2] = {1e9, 1e9};
    for (int i = 0; i < 10; i++) {
        id<MTLCommandBuffer> c = [queue commandBuffer];
        id<MTLComputeCommandEncoder> e = [c computeCommandEncoder];
        [e setComputePipelineState:kernel(@"closest")];
        [e setAccelerationStructure:a atBufferIndex:0];
        [e setAccelerationStructure:a atBufferIndex:1];
        [e setBuffer:r offset:0 atIndex:2];
        [e setBuffer:h offset:0 atIndex:3];
        [e setBuffer:all offset:AT_SETTINGS atIndex:4];
        for (int k = 0; k < (i & 1 ? 9 : 1); k++) [e dispatchThreads:MTLSizeMake(SHOTS, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [e endEncoding];
        if (finish(c, "the speed test")) return 1;
        best[i & 1] = fmin(best[i & 1], took(c));
    }
    uint32_t hits = 0;
    for (uint32_t i = 0; i < SHOTS; i++) hits += ((struct hit *)h.contents)[i].type == 1;
    const double each = (best[1] - best[0]) / 8;
    printf("speed: %u rays in %.2f ms, or %.2f ms without copying memory, %.0f million a second; %u hit\n", SHOTS, best[0], each, SHOTS / each / 1e3, hits);
    return hits != SHOTS;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 4) return fprintf(stderr, "usage: %s app_rays.metal SEED ROUNDS\n", argv[0]), 2;
        setvbuf(stdout, NULL, _IOLBF, 0);
        const int seed = atoi(argv[2]), rounds = atoi(argv[3]);
        srand((unsigned)seed);
        dev = MTLCreateSystemDefaultDevice();
        printf("device: %s, ray tracing %d, from render %d\n", dev.name.UTF8String, dev.supportsRaytracing, dev.supportsRaytracingFromRender);
        if (!dev.supportsRaytracing) return 3;
        NSError *error = nil;
        NSString *path = @(argv[1]);
        if ([path hasSuffix:@".metallib"]) lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:path] error:&error];
        else {
            MTLCompileOptions *o = [MTLCompileOptions new];
            o.languageVersion = MTLLanguageVersion3_1;
            lib = [dev newLibraryWithSource:[NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:nil] options:o error:&error];
        }
        if (!lib) return printf("no library: %s\n", error.localizedDescription.UTF8String), 1;
        queue = [dev newCommandQueue];
        all = [dev newBufferWithLength:ARENA_BYTES options:MTLResourceStorageModeShared];
        uint8_t *mem = all.contents;
        for (NSString *name in @[@"closest", @"settings", @"query", @"scene", @"judged"])
            if (!kernel(name)) return 1;
        id<MTLIntersectionFunctionTable> functions = table();
        if (!functions) return 1;
        int rc = speed();
        if (!rounds) return rc;

        at_geometry = AT_GEOMETRY;
        soup(mem), balls(mem), mesh(mem), small(mem);
        for (uint32_t at = 0; at < len && !rc;) {
            const struct ma_rays_build *b = (const void *)(req + at);
            if (b->h.type == MA_RAYS_BUILD) rc |= !(shapes[b->id - AS] = built(primitives(b), b->id == AS + SOUP));
            at += (b->h.len + 7) & ~7u;
        }
        int failed = 0; /* the rounds go on after wrong rays, so that one rule Metal has differently doesn't hide the rest */
        struct settings *w = (void *)(mem + AT_SETTINGS), now;
        for (int round = 0; round < rounds && !rc; round++) @autoreleasepool {
            aim(mem, 4);
            *(uint32_t *)w = 1;
            id<MTLCommandBuffer> c = [queue commandBuffer];
            id<MTLComputeCommandEncoder> e = shoot(c, @"closest");
            [e setAccelerationStructure:shapes[SOUP] atBufferIndex:0];
            [e setAccelerationStructure:shapes[MESH] atBufferIndex:1];
            if ((rc = fire(c, e, "two structures"))) break;
            failed += check("two structures", mem, soup_or_mesh, &plain, 0);

            const uint32_t type = (uint32_t)round % 3 == 2 ? 3 : (uint32_t)round % 3;
            scatter(type);
            for (int k = 0; k < 3 && !rc; k++) {
                NSString *const what = @[@"an intersector", @"a query", @"functions in a table"][(NSUInteger)k];
                aim(mem, 8);
                now = *w = round ? (struct settings){rnd(2), rnd(3), rnd(4) ? 0 : 1u << rnd(2), rnd(3) ? 0 : 1 + rnd(2), rnd(3) ? 0 : 1 + rnd(2),
                                                     rnd(3) ? 255 : rnd(256), !rnd(5)} : plain;
                if (!k) rc = !(top = built(described(mem, type), round & 1));
                if (rc) break;
                c = [queue commandBuffer];
                e = shoot(c, @[@"settings", @"query", @"judged"][(NSUInteger)k]);
                [e setAccelerationStructure:top atBufferIndex:0];
                if (k == 2) [e setIntersectionFunctionTable:functions atBufferIndex:6];
                if ((rc = fire(c, e, what.UTF8String))) break;
                if (!check(what.UTF8String, mem, NULL, &now, TRANSFORMS | (k ? QUERY : 0) | (k == 1 ? OBJECT_RAY : 0))) continue;
                failed++;
                printf("   round %d, winding %u, cull %u, geometry %u, opacity %u, forced %u, mask %x, any %u\n", round, now.winding,
                       now.cull, now.geometry_cull, now.opacity_cull, now.opacity, now.mask, now.any);
            }
        }
        for (uint32_t i = 0; i < RAYS && !rc; i++) /* of a query's misses; app_rays.metal reads only the distance then */
            if (!((struct hit *)(mem + AT_HITS))[i].type) {
                printf("a miss: distance %g, the ray's tmax %g\n", ((struct hit *)(mem + AT_HITS))[i].t, ((struct ray *)(mem + AT_RAYS))[i].tmax);
                break;
            }
        rc = rc || in_arguments(mem);
        rc = in_fragments() || rc;
        printf("seed %d, rays through Metal: %s\n", seed, rc || failed ? "FAIL" : "PASS");
        return rc || failed;
    }
}
