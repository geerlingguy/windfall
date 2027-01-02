// SPDX-License-Identifier: GPL-3.0-or-later
// test_app_large: textures of 1 GiB until there are no more. Metal gives none then, and what the app does afterwards still works.
// (WebGL in Safari ended for every page when a command buffer used one that the card had no room for.)
//   clang -O2 -fobjc-arc -framework Metal -framework Foundation test_app_large.m
#import <Metal/Metal.h>
static id<MTLTexture> make(id<MTLDevice> d, NSUInteger size) {
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:size height:size mipmapped:NO];
    t.usage = MTLTextureUsageRenderTarget;
    t.storageMode = MTLStorageModePrivate;
    return [d newTextureWithDescriptor:t];
}
static BOOL clear(id<MTLCommandQueue> q, id<MTLTexture> t) {
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor new];
    p.colorAttachments[0].texture = t;
    p.colorAttachments[0].loadAction = MTLLoadActionClear;
    p.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> b = [q commandBuffer];
    [[b renderCommandEncoderWithDescriptor:p] endEncoding];
    [b commit];
    [b waitUntilCompleted];
    if (b.error) printf("  %s\n", b.error.localizedDescription.UTF8String);
    return b.status == MTLCommandBufferStatusCompleted;
}
int main(void) {
    @autoreleasepool {
        id<MTLDevice> d = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> q = [d newCommandQueue];
        printf("device: %s\n", d.name.UTF8String);
        int bad = 0;
        @autoreleasepool {
            NSMutableArray *all = [NSMutableArray array];
            id<MTLTexture> t;
            while (all.count < 16 && (t = make(d, 16384))) {
                [all addObject:t];
                if (!clear(q, t)) bad++;
            }
            printf("%s %lu textures of 1 GiB, %d of them unusable\n", bad ? "FAIL" : "ok  ", all.count, bad);
        }
        const BOOL after = clear(q, make(d, 256));
        printf("%s a small one afterwards\n", after ? "ok  " : "FAIL");
        return bad || !after;
    }
}
