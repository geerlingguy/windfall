// SPDX-License-Identifier: MIT
// mul_mm_gcn: ggml's matrix multiplication (src0 quantized, src1 float) for GCN's 64-lane waves, in place of the
// simdgroup_matrix kernels Apple's GPUs want. The threadgroup unpacks a BM x BK tile of src0 and a BN x BK tile of src1
// into threadgroup memory as floats, k first, so that each thread's TM rows and TN columns are neighbours there; each
// thread then keeps its own TM x TN sums in registers, one multiply-add per sum and k. BM * BN = NT * TM * TN.
#include <metal_stdlib>
using namespace metal;

#ifndef BM // ggml_metal_library_get_pipeline_mul_mm has BM, BN and NT too
#ifndef MUL_MM_GCN_BM
#define MUL_MM_GCN_BM 128
#endif
#define BM MUL_MM_GCN_BM
#define BN 64
#define BK 16
#define NT BM
#define TM 8
#define TN 8
#endif
#define UNROLL _Pragma("clang loop unroll(full)") for

struct mm_args { // ggml_metal_kargs_mul_mm
    int ne00, ne02;
    ulong nb01, nb02, nb03;
    int ne12;
    ulong nb10, nb11, nb12, nb13;
    int ne0, ne1;
    short r2, r3;
};

// One thread's share of a row's BK values: VA of them from k0 on, in the block at p
#define VA (BM * BK / NT)
#define VB (BN * BK / NT)

struct q4_K {
    enum { BYTES = 144 };
    uint w0, s0, s1, s2;
    void head(device const uchar *p) {
        device const uint *w = (device const uint *)p;
        w0 = w[0], s0 = w[1], s1 = w[2], s2 = w[3];
    }
    void fetch(device const uchar *p, uint k, thread uint *x) { // k: 0..255, a multiple of VA
        device const uint *q = (device const uint *)(p + 16 + 32 * (k / 64) + k % 32);
        UNROLL (int i = 0; i < VA / 4; i++) x[i] = q[i];
    }
    void unpack(thread const uint *w, uint k, thread float *v) {
        const uint j = k / 32, b = 8 * (j & 3);
        const uint lo = (j < 4 ? s0 : s1) >> b, hi = s2 >> b; // scales[j], scales[j + 4 if j >= 4]
        const uint mn = s1 >> b;
        const uint sc = j < 4 ? lo & 63 : (hi & 15) | ((s0 >> b & 0xc0) >> 2);
        const uint ml = j < 4 ? mn & 63 : (hi >> 4 & 15) | ((s1 >> b & 0xc0) >> 2);
        const float2 d = float2(as_type<half2>(w0));
        const float dl = d.x * float(sc), m = d.y * float(ml);
        UNROLL (int i = 0; i < VA / 4; i++) {
            const uint x = (w[i] >> (j & 1 ? 4 : 0)) & 0x0f0f0f0f;
            UNROLL (int n = 0; n < 4; n++) v[4 * i + n] = dl * float((x >> 8 * n) & 0xff) - m;
        }
    }
};

struct q6_K {
    enum { BYTES = 210 };
    float d;
    void head(device const uchar *p) { d = float(*(device const half *)(p + 208)); }
    // ql[128], qh[64], scales[16]: 128 values share 64 bytes of ql (32 low nibbles, then high) and 32 of qh
    void fetch(device const uchar *p, uint k, thread uint *x) {
        const uint g = k / 128, r = k % 128, col = r % 32, row = r / 32;
        device const uint *l = (device const uint *)(p + 64 * g + 32 * (row & 1) + col);
        device const uint *h = (device const uint *)(p + 128 + 32 * g + col);
        UNROLL (int i = 0; i < VA / 4; i++)
            x[i] = ((l[i] >> (row & 2 ? 4 : 0)) & 0x0f0f0f0f) | (((h[i] >> 2 * row) & 0x03030303) << 4);
        x[VA / 4] = uint(int(*(device const char *)(p + 192 + k / 16)));
    }
    void unpack(thread const uint *x, uint k, thread float *v) {
        const float s = d * float(int(x[VA / 4])), m = 32.0f * s;
        UNROLL (int i = 0; i < VA / 4; i++) UNROLL (int n = 0; n < 4; n++) v[4 * i + n] = s * float((x[i] >> 8 * n) & 0xff) - m;
    }
};

struct q8_0 {
    enum { BYTES = 272 }; // 8 blocks of 32 values, 34 bytes each
    void head(device const uchar *) {}
    void fetch(device const uchar *p, uint k, thread uint *x) {
        p += 34 * (k / 32);
        device const uint *q = (device const uint *)(p + 2 + k % 32);
        UNROLL (int i = 0; i < VA / 4; i++) x[i] = q[i] ^ 0x80808080;
        x[VA / 4] = uint(*(device const ushort *)p);
    }
    void unpack(thread const uint *x, uint k, thread float *v) {
        const float d = as_type<half2>(x[VA / 4]).x, m = 128.0f * d;
        UNROLL (int i = 0; i < VA / 4; i++) UNROLL (int n = 0; n < 4; n++) v[4 * i + n] = d * float((x[i] >> 8 * n) & 0xff) - m;
    }
};

// The sums, and all that touches them, are written out: Metal's compiler leaves some of these loops rolled whatever the
// pragma says, and an array indexed at run time costs the card a branch per access.
#if TM == 4
#define ROWS(X, j) X(j, 0)
#elif TM == 8
#define ROWS(X, j) X(j, 0) X(j, 1)
#elif TM == 16
#define ROWS(X, j) X(j, 0) X(j, 1) X(j, 2) X(j, 3)
#endif
#define SUMS4(X, j) ROWS(X, j) ROWS(X, j + 1) ROWS(X, j + 2) ROWS(X, j + 3)
#if TN == 4
#define SUMS(X) SUMS4(X, 0)
#elif TN == 8
#define SUMS(X) SUMS4(X, 0) SUMS4(X, 4)
#endif
typedef float4 acc_t[TN][TM / 4];

// One value of k: adds src0's TM rows times src1's TN columns to the thread's sums
static inline __attribute__((always_inline)) void step1(thread acc_t &acc, threadgroup const float *a, threadgroup const float *b) {
    float4 va[4], vb[2];
#define LOADA(j, i) va[i] = *(threadgroup const float4 *)(a + 4 * (i));
    ROWS(LOADA, 0)
    vb[0] = *(threadgroup const float4 *)b;
#if TN == 8
    vb[1] = *(threadgroup const float4 *)(b + 4);
#endif
#define MADD(j, i) acc[j][i] += va[i] * vb[(j) / 4][(j) % 4];
    SUMS(MADD)
}

static inline __attribute__((always_inline)) void step(thread acc_t &acc, threadgroup const float *a, threadgroup const float *b) {
    step1(acc, a, b);
    step1(acc, a + BM, b + BN);
    step1(acc, a + 2 * BM, b + 2 * BN);
    step1(acc, a + 3 * BM, b + 3 * BN);
}

// This thread's VB values of src1, 4 at a time
#define FETCH1(i) nb[i] = float4(*(device const packed_float4 *)(y + 4 * (i)));
#define PUT4(i) sb[(kb + 4 * (i)) * BN + lb] = vb[i].x; sb[(kb + 4 * (i) + 1) * BN + lb] = vb[i].y; \
    sb[(kb + 4 * (i) + 2) * BN + lb] = vb[i].z; sb[(kb + 4 * (i) + 3) * BN + lb] = vb[i].w;
#if VB == 4
#define FETCHB FETCH1(0)
#define PUTB PUT4(0)
#elif VB == 8
#define FETCHB FETCH1(0) FETCH1(1)
#define PUTB PUT4(0) PUT4(1)
#elif VB == 16
#define FETCHB FETCH1(0) FETCH1(1) FETCH1(2) FETCH1(3)
#define PUTB PUT4(0) PUT4(1) PUT4(2) PUT4(3)
#endif

template <typename Q>
kernel void kernel_mul_mm_gcn(constant mm_args &args [[buffer(0)]], device const uchar *src0 [[buffer(1)]],
                       device const uchar *src1 [[buffer(2)]], device float *dst [[buffer(3)]],
                       uint3 tg [[threadgroup_position_in_grid]], uint ti [[thread_index_in_threadgroup]]) {
    threadgroup float sa[BK * BM], sb[BK * BN];
    const uint t = ti;
    const int im = int(tg.z), r0 = int(tg.y) * BM, r1 = int(tg.x) * BN;
    const int i12 = im % args.ne12, i13 = im / args.ne12;
    const uint la = t % BM, lb = t % BN;                     // the src0 row and src1 row this thread unpacks
    const uint ka = t / BM * VA, kb = t / BN * VB;           // from which k in the tile
    const int ra = min(r0 + int(la), args.ne0 - 1), rb = min(r1 + int(lb), args.ne1 - 1);
    device const uchar *x = src0 + args.nb01 * ulong(ra) + args.nb02 * ulong(i12 / args.r2) + args.nb03 * ulong(i13 / args.r3);
    device const float *y = (device const float *)(src1 + args.nb11 * ulong(rb) + args.nb12 * ulong(i12) + args.nb13 * ulong(i13)) + kb;
    const uint ta = t % (BM / TM) * TM, tb = t / (BM / TM) * TN;

    acc_t acc;
#define ZERO(j, i) acc[j][i] = 0.0f;
    SUMS(ZERO)
    // Each step's data is fetched while the step before it is computed, so that its latency is hidden.
    Q q, qn;
    uint xa[VA / 4 + 1], na[VA / 4 + 1];
    float4 vb[4], nb[4];
    qn.head(x);
    qn.fetch(x, ka, na);
    FETCHB
    for (int k = 0; k < args.ne00; k += BK) {
        const uint kb256 = uint(k) % 256;
        q = qn;
        UNROLL (int i = 0; i < VA / 4 + 1; i++) xa[i] = na[i];
        vb[0] = nb[0], vb[1] = nb[1], vb[2] = nb[2], vb[3] = nb[3];
        float va[VA];
        q.unpack(xa, kb256 + ka, va);
        threadgroup_barrier(mem_flags::mem_threadgroup);
        UNROLL (int i = 0; i < VA; i++) sa[(ka + i) * BM + la] = va[i];
        PUTB
        threadgroup_barrier(mem_flags::mem_threadgroup);
        y += BK;
        if (k + BK < args.ne00) {
            if (kb256 + BK == 256) {
                x += Q::BYTES;
                qn.head(x);
            }
            qn.fetch(x, (kb256 + BK) % 256 + ka, na);
            FETCHB
        }
        // by hand: Metal's compiler leaves this loop rolled, whatever the pragma says
        step(acc, sa + ta, sb + tb);
        step(acc, sa + ta + 4 * BM, sb + tb + 4 * BN);
#if BK > 8
        step(acc, sa + ta + 8 * BM, sb + tb + 8 * BN);
        step(acc, sa + ta + 12 * BM, sb + tb + 12 * BN);
#endif
#if BK > 16
        step(acc, sa + ta + 16 * BM, sb + tb + 16 * BN);
        step(acc, sa + ta + 20 * BM, sb + tb + 20 * BN);
        step(acc, sa + ta + 24 * BM, sb + tb + 24 * BN);
        step(acc, sa + ta + 28 * BM, sb + tb + 28 * BN);
#endif
    }
    device float *out = dst + ulong(im) * ulong(args.ne1) * ulong(args.ne0);
    out += ulong(r1 + tb) * ulong(args.ne0) + r0 + ta;
    if (r0 + ta + TM <= args.ne0 && r1 + tb + TN <= args.ne1) {
#define STORE(j, i) *(device packed_float4 *)(out + ulong(j) * ulong(args.ne0) + 4 * (i)) = acc[j][i];
        SUMS(STORE)
    } else { // the matrix's edge
#define STORE1(j, i, n) if (r0 + ta + 4 * (i) + n < args.ne0) out[ulong(j) * ulong(args.ne0) + 4 * (i) + n] = acc[j][i][n];
#define STOREE(j, i) if (r1 + tb + j < args.ne1) { STORE1(j, i, 0) STORE1(j, i, 1) STORE1(j, i, 2) STORE1(j, i, 3) }
        SUMS(STOREE)
    }
}

typedef decltype(kernel_mul_mm_gcn<q4_K>) mm_t;
template [[host_name("kernel_mul_mm_gcn_q4_K_f32")]] kernel mm_t kernel_mul_mm_gcn<q4_K>;
template [[host_name("kernel_mul_mm_gcn_q6_K_f32")]] kernel mm_t kernel_mul_mm_gcn<q6_K>;
template [[host_name("kernel_mul_mm_gcn_q8_0_f32")]] kernel mm_t kernel_mul_mm_gcn<q8_0>;
