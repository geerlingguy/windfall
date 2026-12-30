// SPDX-License-Identifier: MIT
// [[stencil]]: each of the 256 values in a pixel of its own, with one sample and with four, alone and with [[depth]].
// clang -O2 -fobjc-arc -framework Metal -framework Foundation test_app_stencil.m -o test_app_stencil
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>

static NSString *const source =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "struct S { float4 c [[color(0)]]; uint s [[stencil]]; };"
     "struct D { float4 c [[color(0)]]; float z [[depth(any)]]; uint s [[stencil]]; };"
     "vertex float4 all(uint i [[vertex_id]]) { return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0.125, 1); }"
     "static uint value(float4 p) { return uint(p.y) * 16 + uint(p.x); }"
     "fragment S alone(float4 p [[position]]) { return {float4(1), value(p)}; }"
     "fragment D both(float4 p [[position]]) { return {float4(1), (value(p) + 0.5) / 512, value(p)}; }"
     "kernel void one(texture2d<uint> t [[texture(0)]], device uint *b [[buffer(0)]], uint2 p [[thread_position_in_grid]]) { b[p.y * 16 + p.x] = t.read(p).x; }"
     "kernel void four(texture2d_ms<uint> t [[texture(0)]], device uint *b [[buffer(0)]], uint2 p [[thread_position_in_grid]]) {"
     " uint v = t.read(p, 0).x; for (uint i = 1; i < 4; i++) v |= (t.read(p, i).x ^ (v & 255)) << 8; b[p.y * 16 + p.x] = v; }";

int main(void) {
    @autoreleasepool {
        NSString *want = [NSProcessInfo.processInfo.environment objectForKey:@"DEVICE"]; // a part of the device's class
        id<MTLDevice> d = MTLCreateSystemDefaultDevice();
        for (id<MTLDevice> x in MTLCopyAllDevices())
            if (want && [NSStringFromClass([(NSObject *)x class]) containsString:want]) d = x;
        printf("%s, %s\n", d.name.UTF8String, NSStringFromClass([(NSObject *)d class]).UTF8String);
        NSError *e = nil;
        id<MTLLibrary> l = [d newLibraryWithSource:source options:nil error:&e];
        if (!l) return printf("FAIL %s\n", e.description.UTF8String), 1;
        id<MTLCommandQueue> q = [d newCommandQueue];
        id<MTLBuffer> out = [d newBufferWithLength:1024 options:0];
        int failed = 0;
        for (int way = 0; way < 16; way++) {
            const NSUInteger samples = way & 1 ? 4 : 1;
            const BOOL both = way & 2, half = way & 4, masked = way & 8; // half: only the nearer 128 values pass
            const MTLPixelFormat formats[3] = {MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, MTLPixelFormatStencil8};
            id<MTLTexture> t[3];
            for (int i = 0; i < 3; i++) {
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:formats[i] width:16 height:16 mipmapped:NO];
                td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                td.storageMode = MTLStorageModePrivate;
                if (samples > 1) td.textureType = MTLTextureType2DMultisample, td.sampleCount = samples;
                t[i] = [d newTextureWithDescriptor:td];
            }
            MTLRenderPipelineDescriptor *r = [MTLRenderPipelineDescriptor new];
            r.vertexFunction = [l newFunctionWithName:@"all"];
            r.fragmentFunction = [l newFunctionWithName:both ? @"both" : @"alone"];
            r.rasterSampleCount = samples;
            r.colorAttachments[0].pixelFormat = formats[0];
            r.depthAttachmentPixelFormat = formats[1];
            r.stencilAttachmentPixelFormat = formats[2];
            id<MTLRenderPipelineState> s = [d newRenderPipelineStateWithDescriptor:r error:&e];
            id<MTLComputePipelineState> k = [d newComputePipelineStateWithFunction:[l newFunctionWithName:samples > 1 ? @"four" : @"one"] error:&e];
            if (!s || !k) { printf("FAIL %d: %s\n", way, e.description.UTF8String); failed++; continue; }
            MTLDepthStencilDescriptor *z = [MTLDepthStencilDescriptor new];
            z.depthWriteEnabled = both;
            z.depthCompareFunction = half ? MTLCompareFunctionLess : MTLCompareFunctionAlways;
            MTLStencilDescriptor *f = [MTLStencilDescriptor new];
            f.depthStencilPassOperation = MTLStencilOperationReplace;
            f.writeMask = masked ? 0x5a : 0xff;
            z.frontFaceStencil = z.backFaceStencil = f;
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
            pass.colorAttachments[0].texture = t[0];
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.depthAttachment.texture = t[1];
            pass.depthAttachment.loadAction = MTLLoadActionClear;
            pass.depthAttachment.clearDepth = 0.25;
            pass.stencilAttachment.texture = t[2];
            pass.stencilAttachment.loadAction = MTLLoadActionClear;
            pass.stencilAttachment.storeAction = MTLStoreActionStore;
            pass.stencilAttachment.clearStencil = 0xa5;
            id<MTLCommandBuffer> c = [q commandBuffer];
            id<MTLRenderCommandEncoder> en = [c renderCommandEncoderWithDescriptor:pass];
            [en setRenderPipelineState:s];
            [en setDepthStencilState:[d newDepthStencilStateWithDescriptor:z]];
            [en drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [en endEncoding];
            id<MTLComputeCommandEncoder> co = [c computeCommandEncoder];
            [co setComputePipelineState:k];
            [co setTexture:t[2] atIndex:0];
            [co setBuffer:out offset:0 atIndex:0];
            [co dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
            [co endEncoding];
            memset(out.contents, 0xee, 1024);
            [c commit];
            [c waitUntilCompleted];
            int wrong = 0, first = -1;
            for (unsigned v = 0; v < 256; v++) {
                const BOOL drawn = !(both && half) || v < 128;
                const unsigned should = ((drawn ? v : 0xa5) & (masked ? 0x5a : 0xff)) | (masked ? 0xa5 : 0);
                if (((const unsigned *)out.contents)[v] != should && !wrong++) first = (int)v;
            }
            failed += wrong || c.status != MTLCommandBufferStatusCompleted;
            printf("%s %d: %lu samples%s%s%s: %d of 256 wrong", wrong ? "FAIL" : "PASS", way, (unsigned long)samples, both ? ", with depth" : "",
                   half ? ", compared" : "", masked ? ", masked" : "", wrong);
            if (wrong) printf(", first %d: %08x", first, ((const unsigned *)out.contents)[first]);
            printf("%s\n", c.error ? c.error.description.UTF8String : "");
        }
        return failed != 0;
    }
}
