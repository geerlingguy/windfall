// SPDX-License-Identifier: MIT
// Which of the driver's buffers are read back while MPSGraph and MPS filters run, and who first calls their -contents.
// Runs on the Pi against the installed bundle; hooks the driver's class in this process only.
// clang -fobjc-arc -O1 -g mps_readback.m -framework Foundation -framework Metal -framework MetalPerformanceShaders \
//     -framework MetalPerformanceShadersGraph -o mps_readback
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#import <MetalPerformanceShadersGraph/MetalPerformanceShadersGraph.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <os/lock.h>
typedef struct { char key[200]; uint64_t bytes, count, buffers; } Row;
typedef struct { void *b; uint64_t back, n, len; unsigned long opt; int heap; char who[64]; uint64_t backBefore; } Rec;
static Row rows[400]; static int nrows; static Rec recs[60000]; static int nrecs;
static os_unfair_lock L = OS_UNFAIR_LOCK_INIT;
static IMP oContents, oWrote, oDealloc; static Class C;
static const char *phase = "start";
static uint64_t iv(id b, const char *n, int sz) { Ivar v = class_getInstanceVariable(C, n); if (!v) return 0;
    uint8_t *p = (uint8_t *)(__bridge void *)b + ivar_getOffset(v); uint64_t r = 0; memcpy(&r, p, sz); return r; }
static Rec *rec(void *p, id b) { for (int i = nrecs - 1; i >= 0; --i) if (recs[i].b == p) return &recs[i];
    if (nrecs == 60000) return &recs[0];
    Rec *r = &recs[nrecs++]; memset(r, 0, sizeof *r); r->b = p; r->len = iv(b, "_length", 8); r->opt = (unsigned long)iv(b, "_options", 8);
    r->heap = iv(b, "_heapOwner", 8) != 0; if (iv(b, "_placed", 1)) r->heap = 2; return r; }
static void flush(Rec *r) { char k[200];
    snprintf(k, sizeof k, "%-10s mode %lu heap %d contents:%s", phase, (r->opt >> 4) & 15, r->heap, r->who[0] ? r->who : "never");
    int i = 0; while (i < nrows && strcmp(rows[i].key, k)) ++i; if (i == 400) return; if (i == nrows) strcpy(rows[nrows++].key, k);
    rows[i].bytes += r->back; rows[i].count += r->n; rows[i].buffers++; }
static void flush_all(void) { os_unfair_lock_lock(&L); for (int i = 0; i < nrecs; ++i) if (recs[i].b) { flush(&recs[i]); recs[i].back = recs[i].n = 0; } os_unfair_lock_unlock(&L); }
static void *myContents(id s, SEL c) { void *ra = __builtin_return_address(0); Dl_info d = {0}; dladdr(ra, &d);
    os_unfair_lock_lock(&L); Rec *r = rec((__bridge void *)s, s);
    if (!r->who[0]) { const char *f = d.dli_fname ? strrchr(d.dli_fname, '/') : NULL; snprintf(r->who, sizeof r->who, "%s%s", f ? f + 1 : "?", r->back ? " (after a readback)" : ""); }
    os_unfair_lock_unlock(&L); return ((void *(*)(id, SEL))oContents)(s, c); }
static void myWrote(id s, SEL c, uint64_t a, uint64_t e) { os_unfair_lock_lock(&L); Rec *r = rec((__bridge void *)s, s); if (e > a) { r->back += e - a; r->n++; } os_unfair_lock_unlock(&L);
    ((void (*)(id, SEL, uint64_t, uint64_t))oWrote)(s, c, a, e); }
static void myDealloc(__unsafe_unretained id s, SEL c) { void *p = (__bridge void *)s; os_unfair_lock_lock(&L);
    for (int i = nrecs - 1; i >= 0; --i) if (recs[i].b == p) { flush(&recs[i]); recs[i] = recs[--nrecs]; break; }
    os_unfair_lock_unlock(&L); ((void (*)(__unsafe_unretained id, SEL))oDealloc)(s, c); }
static IMP swap(SEL s, IMP n) { return method_setImplementation(class_getInstanceMethod(C, s), n); }

int main(int argc, char **argv) { @autoreleasepool {
    id<MTLDevice> dev = nil;
    for (id<MTLDevice> d in MTLCopyAllDevices()) { printf("device: %s\n", d.name.UTF8String); if ([NSStringFromClass([d class]) containsString:@"PectinPolaris"]) dev = d; }
    if (!dev) { printf("no RX device\n"); return 1; }
    C = objc_getClass("PectinPolarisBuffer");
    oContents = swap(@selector(contents), (IMP)myContents);
    oWrote = swap(sel_registerName("gpuWroteFrom:to:"), (IMP)myWrote);
    oDealloc = swap(sel_registerName("dealloc"), (IMP)myDealloc);
    id<MTLCommandQueue> q = [dev newCommandQueue];
    const int S = 256; NSArray *shape = @[@1, @(S), @(S), @3];
    const NSUInteger inBytes = S * S * 3 * 4;
    MPSGraph *g = [MPSGraph new];
    MPSGraphTensor *in = [g placeholderWithShape:shape dataType:MPSDataTypeFloat32 name:@"in"], *x = in;
    int ch = 3;
    for (int i = 0; i < 6; ++i) {
        const int out = 16 << (i / 2);
        MPSGraphConvolution2DOpDescriptor *cd = [MPSGraphConvolution2DOpDescriptor descriptorWithStrideInX:i == 2 ? 2 : 1 strideInY:i == 2 ? 2 : 1 dilationRateInX:1 dilationRateInY:1 groups:1
            paddingStyle:MPSGraphPaddingStyleTF_SAME dataLayout:MPSGraphTensorNamedDataLayoutNHWC weightsLayout:MPSGraphTensorNamedDataLayoutHWIO];
        NSMutableData *w = [NSMutableData dataWithLength:3 * 3 * ch * out * 4]; float *f = w.mutableBytes; for (int k = 0; k < 9 * ch * out; ++k) f[k] = 0.01f * ((k * 7) % 13 - 6);
        x = [g convolution2DWithSourceTensor:x weightsTensor:[g constantWithData:w shape:@[@3, @3, @(ch), @(out)] dataType:MPSDataTypeFloat32] descriptor:cd name:nil];
        x = [g reLUWithTensor:x name:nil]; ch = out;
    }
    x = [g resizeTensor:x size:@[@(S), @(S)] mode:MPSGraphResizeBilinear centerResult:YES alignCorners:NO layout:MPSGraphTensorNamedDataLayoutNHWC name:nil];
    for (int mode = 0; mode < 2; ++mode) {
        id<MTLBuffer> ib = [dev newBufferWithLength:inBytes options:mode ? MTLResourceStorageModeManaged : MTLResourceStorageModeShared];
        float *p = ib.contents; for (NSUInteger k = 0; k < inBytes / 4; ++k) p[k] = (k % 255) / 255.0f;
        if (mode) [ib didModifyRange:NSMakeRange(0, inBytes)];
        for (int api = 0; api < 3; ++api) {
            static const char *names[2][3] = {{"sh-run", "sh-encode", "sh-exec"}, {"mg-run", "mg-encode", "mg-exec"}};
            phase = names[mode][api];
            const double t0 = CFAbsoluteTimeGetCurrent();
            @autoreleasepool {
                MPSGraphTensorData *td = [[MPSGraphTensorData alloc] initWithMTLBuffer:ib shape:shape dataType:MPSDataTypeFloat32];
                MPSGraphExecutable *ex = nil;
                if (api == 2) ex = [g compileWithDevice:[MPSGraphDevice deviceWithMTLDevice:dev] feeds:@{in: [[MPSGraphShapedType alloc] initWithShape:shape dataType:MPSDataTypeFloat32]} targetTensors:@[x] targetOperations:nil compilationDescriptor:nil];
                for (int it = 0; it < 5; ++it) @autoreleasepool {
                    MPSGraphTensorData *r = nil;
                    if (api == 0) r = [g runWithMTLCommandQueue:q feeds:@{in: td} targetTensors:@[x] targetOperations:nil][x];
                    else if (api == 1) { MPSCommandBuffer *cb = [MPSCommandBuffer commandBufferFromCommandQueue:q];
                        r = [g encodeToCommandBuffer:cb feeds:@{in: td} targetTensors:@[x] targetOperations:nil executionDescriptor:nil][x]; [cb commit]; [cb waitUntilCompleted]; }
                    else r = [ex runWithMTLCommandQueue:q inputsArray:@[td] resultsArray:nil executionDescriptor:nil][0];
                    if (it == 4) { float *o = malloc(S * S * ch * 4); [r.mpsndarray readBytes:o strideBytes:nil]; double sum = 0; for (int k = 0; k < S * S * ch; ++k) sum += o[k];
                        printf("%s: sum %.4f\n", phase, sum); free(o); }
                }
            }
            printf("%s: %.2f s\n", phase, CFAbsoluteTimeGetCurrent() - t0);
            flush_all(); fflush(stdout);
        }
    }
    phase = "blur";
    @autoreleasepool {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:1024 height:1024 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite; td.storageMode = MTLStorageModeManaged;
        id<MTLTexture> a = [dev newTextureWithDescriptor:td], b = [dev newTextureWithDescriptor:td];
        MPSImageGaussianBlur *gb = [[MPSImageGaussianBlur alloc] initWithDevice:dev sigma:8];
        for (int i = 0; i < 5 && a && b && gb; ++i) { id<MTLCommandBuffer> cb = [q commandBuffer]; [gb encodeToCommandBuffer:cb sourceTexture:a destinationTexture:b]; [cb commit]; [cb waitUntilCompleted]; }
    }
    flush_all();
    printf("==== readbacks: phase, storage mode (0 shared, 1 managed), heap (0 none, 1 budget, 2 placed), first -contents caller\n");
    for (int i = 0; i < nrows; ++i) printf("%9.2f MiB in %5llu  %5llu buffers  %s\n", rows[i].bytes / 1048576.0, rows[i].count, rows[i].buffers, rows[i].key);
} return 0; }
