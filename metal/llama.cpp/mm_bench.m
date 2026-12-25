// SPDX-License-Identifier: MIT
// mm_bench: checks and times mul_mm_gcn.metal without llama.cpp.
// usage: mm_bench FILE.metal KERNEL BM BN BK NT TM TN [M K N]   e.g. mm_bench mul_mm_gcn.metal q4_K 64 64 16 128 8 4
// build: clang -O2 -fobjc-arc mm_bench.m -framework Foundation -framework Metal -o mm_bench
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
struct args { int ne00, ne02; uint64_t nb01, nb02, nb03; int ne12; uint64_t nb10, nb11, nb12, nb13; int ne0, ne1; short r2, r3; };
static uint32_t rnd32(void) { static uint32_t x = 2463534242u; x ^= x << 13; x ^= x >> 17; return x ^= x << 5; }
static float half(const uint8_t *p) { __fp16 h; memcpy(&h, p, 2); return h; }
static void dequant(const char *t, const uint8_t *p, float *v) { // 256 values, as ggml-quants.c
    if (!strcmp(t, "q4_K")) {
        const uint8_t *s = p + 4, *q = p + 16;
        for (int j = 0; j < 8; j++) {
            int sc = j < 4 ? s[j] & 63 : (s[j + 4] & 15) | (s[j - 4] >> 6) << 4;
            int m = j < 4 ? s[j + 4] & 63 : s[j + 4] >> 4 | (s[j] >> 6) << 4;
            for (int i = 0; i < 32; i++) {
                int b = q[32 * (j / 2) + i];
                v[32 * j + i] = half(p) * sc * (j & 1 ? b >> 4 : b & 15) - half(p + 2) * m;
            }
        }
    } else if (!strcmp(t, "q6_K")) {
        for (int k = 0; k < 256; k++) {
            int g = k / 128, r = k % 128, c = r % 32, w = r / 32;
            int l = p[64 * g + 32 * (w & 1) + c] >> (w & 2 ? 4 : 0) & 15, h = p[128 + 32 * g + c] >> 2 * w & 3;
            v[k] = half(p + 208) * (int8_t)p[192 + k / 16] * ((l | h << 4) - 32);
        }
    } else
        for (int k = 0; k < 256; k++) v[k] = half(p + 34 * (k / 32)) * (int8_t)p[34 * (k / 32) + 2 + k % 32];
}
int main(int argc, char **argv) { @autoreleasepool {
    if (argc < 9) return 2;
    const char *t = argv[2];
    int BM = atoi(argv[3]), BN = atoi(argv[4]), NT = atoi(argv[6]);
    id<MTLDevice> dev = nil;
    for (id<MTLDevice> d in MTLCopyAllDevices()) if (strstr(d.name.UTF8String, "Radeon")) dev = d;
    if (!dev) { puts("no Radeon"); return 1; }
    NSString *src = [NSString stringWithContentsOfFile:@(argv[1]) encoding:NSUTF8StringEncoding error:nil];
    src = [NSString stringWithFormat:@"#define BM %s\n#define BN %s\n#define BK %s\n#define NT %s\n#define TM %s\n#define TN %s\n%@",
           argv[3], argv[4], argv[5], argv[6], argv[7], argv[8], src];
    NSError *e = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&e];
    if (!lib) { printf("library: %s\n", e.localizedDescription.UTF8String); return 1; }
    id<MTLFunction> fn = [lib newFunctionWithName:[NSString stringWithFormat:@"kernel_mul_mm_gcn_%s_f32", t]];
    id<MTLComputePipelineState> ps = fn ? [dev newComputePipelineStateWithFunction:fn error:&e] : nil;
    if (!ps) { printf("pipeline: %s\n", e.localizedDescription.UTF8String); return 1; }
    if (getenv("MM_AIR")) // the kernel's AIR, for windfall-aco on another machine
        [(NSData *)[(id)ps valueForKey:@"_air"] writeToFile:@(getenv("MM_AIR")) atomically:NO];
    id<MTLCommandQueue> q = [dev newCommandQueue];
    size_t bytes = !strcmp(t, "q4_K") ? 144 : !strcmp(t, "q6_K") ? 210 : 272;
    double worst = 0;
    int dims[2][3] = {{131, 512, 37}, {argc > 11 ? atoi(argv[9]) : 8192, argc > 11 ? atoi(argv[10]) : 3072, argc > 11 ? atoi(argv[11]) : 512}};
    for (int pass = 0; pass < 2; pass++) {
        int M = dims[pass][0], K = dims[pass][1], N = dims[pass][2];
        size_t row = K / 256 * bytes;
        id<MTLBuffer> A = [dev newBufferWithLength:M * row options:MTLResourceStorageModeShared];
        id<MTLBuffer> B = [dev newBufferWithLength:(size_t)N * K * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> D = [dev newBufferWithLength:(size_t)N * M * 4 options:pass ? MTLResourceStorageModePrivate : MTLResourceStorageModeShared];
        uint8_t *a = A.contents; float *b = B.contents;
        for (size_t i = 0; i < M * row; i++) a[i] = (uint8_t)rnd32();
        for (size_t i = 0; i < M * row; i += bytes) { // sane scales
            __fp16 h = 0.01f * (1 + i % 7);
            if (bytes == 144) memcpy(a + i, &h, 2), memcpy(a + i + 2, &h, 2);
            else if (bytes == 210) memcpy(a + i + 208, &h, 2);
            else for (int n = 0; n < 8; n++) memcpy(a + i + 34 * n, &h, 2);
        }
        for (size_t i = 0; i < (size_t)N * K; i++) b[i] = (float)(rnd32() % 2001) / 1000.0f - 1.0f;
        struct args g = {K, 1, row, M * row, M * row, 1, 4, K * 4ull, (uint64_t)N * K * 4, (uint64_t)N * K * 4, M, N, 1, 1};
        int reps = pass ? 20 : 1;
        double best = 1e9;
        for (int rnd = 0; rnd < (pass ? 3 : 1); rnd++) {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
            [c setComputePipelineState:ps];
            [c setBytes:&g length:sizeof g atIndex:0];
            [c setBuffer:A offset:0 atIndex:1]; [c setBuffer:B offset:0 atIndex:2]; [c setBuffer:D offset:0 atIndex:3];
            for (int i = 0; i < reps; i++)
                [c dispatchThreadgroups:MTLSizeMake((N + BN - 1) / BN, (M + BM - 1) / BM, 1) threadsPerThreadgroup:MTLSizeMake(NT, 1, 1)];
            [c endEncoding];
            double t0 = CFAbsoluteTimeGetCurrent();
            [cb commit]; [cb waitUntilCompleted];
            double s = (CFAbsoluteTimeGetCurrent() - t0) / reps;
            if (s < best) best = s;
        }
        if (!pass) {
            float *d = D.contents, *v = malloc(K * 4);
            for (int m = 0; m < M; m++) {
                for (int k = 0; k < K; k += 256) dequant(t, a + m * row + k / 256 * bytes, v + k);
                for (int n = 0; n < N; n++) {
                    double r = 0, mag = 0;
                    for (int k = 0; k < K; k++) r += (double)v[k] * b[n * K + k], mag += fabs((double)v[k] * b[n * K + k]);
                    double err = fabs(d[n * M + m] - r) / mag;
                    if (!(err <= worst)) worst = err;
                }
            }
            free(v);
        } else
            printf("%s BM %s BN %s BK %s NT %s tile %sx%s: %s (worst error %.1e of the sum of magnitudes); %dx%dx%d %.2f ms, %.0f GFLOPS\n", t, argv[3],
                   argv[4], argv[5], argv[6], argv[7], argv[8], worst < 1e-5 ? "correct" : "WRONG", worst, M, K, N, best * 1e3, 2.0 * M * K * N / best / 1e9);
    }
    return worst < 1e-5 ? 0 : 1;
} }
