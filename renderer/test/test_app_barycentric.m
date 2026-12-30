// SPDX-License-Identifier: MIT
// [[barycentric_coord]] against the same weights as a varying: each vertex of a triangle has a corner of its own in its data.
// clang -O2 -fobjc-arc -framework Metal -framework Foundation test_app_barycentric.m -o test_app_barycentric
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

enum { SIDE = 128, TRIANGLES = 40 };
static NSString *const source =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "struct V { packed_float4 at; packed_float3 corner; };"
     "struct O { float4 at [[position]]; float3 smooth [[user(a)]]; float3 straight [[user(b), center_no_perspective]]; };"
     "struct F { float4 a [[color(0)]], b [[color(1)]]; };"
     "vertex O vert(const device V *v [[buffer(0)]], uint i [[vertex_id]]) { return {float4(v[i].at), v[i].corner, v[i].corner}; }"
     "fragment F smooth_(O o [[stage_in]], float3 w [[barycentric_coord]]) { return {float4(w, 1), float4(o.smooth, 1)}; }"
     "fragment F straight(O o [[stage_in]], float3 w [[barycentric_coord, center_no_perspective]]) {"
     " return {float4(w, 1), float4(o.straight, 1)}; }";
struct vertex { float at[4], corner[3]; };

int main(void) {
    @autoreleasepool {
        id<MTLDevice> d = MTLCreateSystemDefaultDevice();
        printf("%s, barycentric coordinates: %s\n", d.name.UTF8String, d.supportsShaderBarycentricCoordinates ? "yes" : "no");
        NSError *e = nil;
        id<MTLLibrary> l = [d newLibraryWithSource:source options:nil error:&e];
        if (!l) return printf("FAIL %s\n", e.description.UTF8String), 1;
        id<MTLBuffer> v = [d newBufferWithLength:TRIANGLES * 3 * sizeof(struct vertex) options:0];
        id<MTLBuffer> index = [d newBufferWithLength:TRIANGLES * 3 * 4 options:0];
        struct vertex *p = v.contents;
        srand48(1);
        for (int i = 0; i < TRIANGLES * 3; i++) {
            const float w = 0.5f + 3 * (float)drand48(); // far from flat, so that perspective matters
            p[i] = (struct vertex){{w * (2 * (float)drand48() - 1), w * (2 * (float)drand48() - 1), w * 0.5f, w}, {i % 3 == 0, i % 3 == 1, i % 3 == 2}};
            ((uint32_t *)index.contents)[i] = (uint32_t)((TRIANGLES - 1 - i / 3) * 3 + i % 3);
        }
        MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:SIDE height:SIDE mipmapped:NO];
        t.usage = MTLTextureUsageRenderTarget;
        t.storageMode = MTLStorageModePrivate;
        id<MTLTexture> target[2] = {[d newTextureWithDescriptor:t], [d newTextureWithDescriptor:t]};
        id<MTLBuffer> out = [d newBufferWithLength:2 * SIDE * SIDE * 16 options:0];
        id<MTLCommandQueue> q = [d newCommandQueue];
        int failed = 0;
        for (int way = 0; way < 4; way++) {
            MTLRenderPipelineDescriptor *r = [MTLRenderPipelineDescriptor new];
            r.vertexFunction = [l newFunctionWithName:@"vert"];
            r.fragmentFunction = [l newFunctionWithName:way & 1 ? @"straight" : @"smooth_"];
            r.colorAttachments[0].pixelFormat = r.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA32Float;
            id<MTLRenderPipelineState> s = [d newRenderPipelineStateWithDescriptor:r error:&e];
            if (!s) return printf("FAIL %s\n", e.description.UTF8String), 1;
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
            for (int i = 0; i < 2; i++) {
                pass.colorAttachments[i].texture = target[i];
                pass.colorAttachments[i].loadAction = MTLLoadActionClear;
                pass.colorAttachments[i].clearColor = MTLClearColorMake(0, 0, 0, 0);
                pass.colorAttachments[i].storeAction = MTLStoreActionStore;
            }
            id<MTLCommandBuffer> c = [q commandBuffer];
            id<MTLRenderCommandEncoder> en = [c renderCommandEncoderWithDescriptor:pass];
            [en setRenderPipelineState:s];
            [en setVertexBuffer:v offset:0 atIndex:0];
            if (way & 2) [en drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:TRIANGLES * 3 indexType:MTLIndexTypeUInt32 indexBuffer:index indexBufferOffset:0];
            else [en drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:TRIANGLES * 3];
            [en endEncoding];
            id<MTLBlitCommandEncoder> b = [c blitCommandEncoder];
            for (int i = 0; i < 2; i++)
                [b copyFromTexture:target[i] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(SIDE, SIDE, 1)
                          toBuffer:out destinationOffset:(NSUInteger)i * SIDE * SIDE * 16 destinationBytesPerRow:SIDE * 16 destinationBytesPerImage:SIDE * SIDE * 16];
            [b endEncoding];
            [c commit];
            [c waitUntilCompleted];
            const float *got = out.contents, *want = got + 4 * SIDE * SIDE;
            int drawn = 0, wrong = 0;
            float worst = 0;
            for (int i = 0; i < SIDE * SIDE; i++) {
                if (want[4 * i + 3] != 1) continue;
                drawn++;
                float off = 0;
                for (int k = 0; k < 3; k++) off = fmaxf(off, fabsf(got[4 * i + k] - want[4 * i + k]));
                worst = fmaxf(worst, off);
                wrong += !(off < 0.002f);
            }
            const BOOL ok = c.status == MTLCommandBufferStatusCompleted && drawn > SIDE && !wrong;
            failed += !ok;
            printf("%s %s, %s: %d of %d pixels wrong, at most %g off\n", ok ? "PASS" : "FAIL", way & 1 ? "without perspective" : "with perspective",
                   way & 2 ? "indexed" : "in order", wrong, drawn, worst);
        }
        return failed != 0;
    }
}
