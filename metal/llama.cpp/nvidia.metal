// SPDX-License-Identifier: MIT
// ggml's matrix multiplication for Nvidia's cards: matrix times matrix and flash attention with their matrix instruction
// (HMMA), through Windfall's own function windfall_matmul16x8, and matrix times vector for q4_K, q6_K and q8_0,
// and for the experts of a mixture with iq2_xxs, iq2_xs, iq2_s and iq3_xxs. Matrix times
// matrix also for Intel's from Battlemage on, through windfall_matmul8x16.
// Windfall believes the alignment of vectors in kernels with _windfall in their name, and reads them whole. An Nvidia card stops
// at one that isn't aligned: ggml-metal-device.patch uses these kernels only when the rows start at multiples of 16 bytes.
#include "common.h"
#include "dequantize.h"

#ifdef GGML_METAL_NVIDIA

// sum + a * b for a 16 x 16 piece a and a 16 x 8 piece b, which the 32 threads of a SIMD-group work out together. Thread
// l has, with q = l / 4 and c = l % 4 * 2:
// - a0: row q, columns c and c + 1, row q + 8, columns c and c + 1; a1: the same with columns c + 8 and c + 9
// - b: column q, rows c, c + 1, c + 8 and c + 9
// - sum: row q, columns c and c + 1, row q + 8, columns c and c + 1
// All 32 threads have to call it. Windfall knows the function by its name and puts the instruction in place of the body,
// which only keeps Metal's compiler from leaving out an input.
__attribute__((noinline))
float4 windfall_matmul16x8(float4 sum, half4 a0, half4 a1, half4 b) {
    return sum + simd_sum(float4(a0*b + a1*b));
}

// Written out, because Metal's compiler leaves such loops rolled and indexes the arrays at run time
#define NV_EACH2(X) X(0) X(1)
#define NV_EACH4(X) X(0) X(1) X(2) X(3)
#define NV_EACH8(X) NV_EACH4(X) X(4) X(5) X(6) X(7)
#define NV_EACH16(X) NV_EACH8(X) X(8) X(9) X(10) X(11) X(12) X(13) X(14) X(15)

// 2 words at a multiple of 2 bytes
static inline uint2 nv_words2(device const char * p) { return as_type<uint2>(ushort4(*(device const packed_ushort4 *) p)); }

// A row's 16 weights from k on, a multiple of 16: fetch reads them, get makes them 16-bit floats, NV_WEIGHT times too large, so
// that small ones keep their precision. The matrix instruction doesn't care about the order of k, only that both sides have the
// same: get's pairs are 0 and 2, 1 and 3, 4 and 6 and so on. That spares bytes a trip: two of them are put behind an exponent
// at once, which makes them floats without a conversion.
#define NV_WEIGHT 64.0f
#define NV_HALF2(x) half2(half(x), half(x))

template<typename block_q, short nl, void (*dequantize_func)(device const block_q *, short, thread half4x4 &)>
struct nv_weights { // all types
    half4x4 v;
    void fetch(device const char * row, int k) {
        half4x4 t; // in the thread's own address space, unlike v
        dequantize_func((device const block_q *) row + k/(16*nl), short(k/16%nl), t);
        v = t;
    }
    void get(thread uint4 * p) const {
#define NV_PAIR(i, a, b) as_type<uint>(half2(v[i].a, v[i].b)*half(NV_WEIGHT))
#define NV_GET(i) p[i] = uint4(NV_PAIR((2*i), x, z), NV_PAIR((2*i), y, w), NV_PAIR((2*i + 1), x, z), NV_PAIR((2*i + 1), y, w));
        NV_EACH2(NV_GET)
    }
};

struct nv_weights_q4_K { // each 32 have their own scale and offset
    uint4 head, w;
    short j;
    void fetch(device const char * row, int k) {
        device const uint4 * x = (device const uint4 *) (row + k/256*144);
        j = k/32%8;
        head = x[0];
        w = x[1 + j/2*2 + k/16%2];
    }
    void get(thread uint4 * p) const {
        const int b = 8*(j & 3);
        const uint s0 = head.y >> b, s1 = head.z >> b, s2 = head.w >> b;
        const uint sc = j < 4 ? s0 & 63 : (s2 & 15) | ((s0 >> 2) & 48);
        const uint mn = j < 4 ? s1 & 63 : ((s2 >> 4) & 15) | ((s1 >> 2) & 48);
        const float s = NV_WEIGHT*as_type<half2>(head.x).x*float(sc);
        const half2 scale = NV_HALF2(s), offset = NV_HALF2(-16.0f*s - NV_WEIGHT*as_type<half2>(head.x).y*float(mn));
        const int left = j & 1 ? 2 : 6, right = j & 1 ? 6 : 2;
#define NV_Q4(x) as_type<uint>(fma(as_type<half2>(((x) & 0x03c003c0u) | 0x4c004c00u), scale, offset)) // 16 + q
#define NV_GETQ4(i) p[i] = uint4(NV_Q4(w[2*i] << left), NV_Q4(w[2*i] >> right), NV_Q4(w[2*i + 1] << left), NV_Q4(w[2*i + 1] >> right));
        NV_EACH2(NV_GETQ4)
    }
};

struct nv_weights_q5_K { // as q4_K, with a fifth bit of each weight elsewhere
    uint4 head, h, w;
    short j;
    void fetch(device const char * row, int k) {
        device const uint4 * x = (device const uint4 *) (row + k/256*176);
        j = k/32%8;
        head = x[0];
        h = x[1 + k/16%2];
        w = x[3 + j/2*2 + k/16%2];
    }
    void get(thread uint4 * p) const {
        const int b = 8*(j & 3);
        const uint s0 = head.y >> b, s1 = head.z >> b, s2 = head.w >> b;
        const uint sc = j < 4 ? s0 & 63 : (s2 & 15) | ((s0 >> 2) & 48);
        const uint mn = j < 4 ? s1 & 63 : ((s2 >> 4) & 15) | ((s1 >> 2) & 48);
        const half2 scale = NV_HALF2(NV_WEIGHT*as_type<half2>(head.x).x*float(sc)), offset = NV_HALF2(-NV_WEIGHT*as_type<half2>(head.x).y*float(mn));
        const int shift = 4*(j & 1);
#define NV_Q5(q, t) as_type<uint>(fma(as_type<half2>((((q) & 0x000f000fu) << 5) | (((t) & 0x00010001u) << 9) | 0x50005000u) - NV_HALF2(32.0f), scale, offset)) // 32 + q
#define NV_GETQ5(i) { const uint q0 = w[2*i] >> shift, q1 = w[2*i + 1] >> shift, t0 = h[2*i] >> j, t1 = h[2*i + 1] >> j; \
        p[i] = uint4(NV_Q5(q0, t0), NV_Q5(q0 >> 8, t0 >> 8), NV_Q5(q1, t1), NV_Q5(q1 >> 8, t1 >> 8)); }
        NV_EACH2(NV_GETQ5)
    }
};

// iq4's table of 16 values, as a polynomial of q - 8 that is less than 0.44 away from each, so that rounding gives them exactly.
// A table would be a read from memory for each weight. x: 2 times 4 bits, from bits 6 and 22 on
static inline half2 nv_iq4(uint x) {
    const half2 t = as_type<half2>((x & 0x03c003c0u) | 0x4c004c00u) - NV_HALF2(24.0f); // 16 + q
    half2 r = fma(t, NV_HALF2(0.0015878677368164062f), NV_HALF2(0.08203125f));
    r = fma(r, t, NV_HALF2(-0.0168304443359375f));
    r = fma(r, t, NV_HALF2(11.4375f));
    return rint(fma(r, t, NV_HALF2(1.435546875f)));
}

// What nv_weights_iq4_xs and nv_weights_iq4_nl have in common: the 4 bits of weight i are in byte i, from bit shift on
#define NV_IQ4(x) as_type<uint>(nv_iq4(x)*scale)
#define NV_GETIQ4(i) p[i] = uint4(NV_IQ4(w[2*i] << left), NV_IQ4(w[2*i] >> right), NV_IQ4(w[2*i + 1] << left), NV_IQ4(w[2*i + 1] >> right));
#define NV_WEIGHTS_IQ4 \
    uint4 w; \
    float d; \
    short shift; \
    void get(thread uint4 * p) const { \
        const half2 scale = NV_HALF2(NV_WEIGHT*d); \
        const int left = shift ? 2 : 6, right = shift ? 6 : 2; \
        NV_EACH2(NV_GETIQ4) \
    }

// scales: a block's d and its scales' upper 2 bits, and the lower 4
static inline float nv_iq4_xs_scale(uint2 scales, int j) {
    const uint s = ((scales.y >> 4*j) & 15) | (((scales.x >> (16 + 2*j)) & 3) << 4);
    return float(as_type<half2>(scales.x).x)*(float(s) - 32.0f);
}

struct nv_weights_iq4_xs { // 136 bytes for 256 weights, each 32 have their own scale
    NV_WEIGHTS_IQ4
    void fetch(device const char * row, int k) {
        device const uint2 * x = (device const uint2 *) (row + k/256*136);
        const int j = k/32%8;
        w = uint4(x[1 + 2*j], x[2 + 2*j]);
        d = nv_iq4_xs_scale(x[0], j);
        shift = k/16%2;
    }
};

struct nv_weights_iq4_nl { // 18 bytes for 32 weights
    NV_WEIGHTS_IQ4
    void fetch(device const char * row, int k) {
        device const char * x = row + k/32*18;
        w = uint4(nv_words2(x + 2), nv_words2(x + 10));
        d = *(device const half *) x;
        shift = k/16%2;
    }
};

struct nv_weights_q6_K { // each 16 have their own scale
    uint2 l[2], h[2];
    half d;
    char sc;
    short j;
    void fetch(device const char * row, int k) {
        device const char * x = row + k/256*210;
        j = k/32%8;
#define NV_FETCHQ6(i) l[i] = nv_words2(x + j/4*64 + k%64 + 8*i); h[i] = nv_words2(x + 128 + j/4*32 + k%32 + 8*i);
        NV_EACH2(NV_FETCHQ6)
        sc = x[192 + k/16%16];
        d = *(device const half *) (x + 208);
    }
    void get(thread uint4 * p) const {
        const int low = j & 2 ? 4 : 0, high = 2*(j & 3);
        const half2 scale = NV_HALF2(NV_WEIGHT*d*float(sc));
#define NV_Q6(x) as_type<uint>((as_type<half2>((x) | 0x54005400u) - NV_HALF2(96.0f))*scale) // 64 + 32 + q
#define NV_BITS6(i, j) const uint v##j = ((l[i][j] >> low) & 0x0f0f0f0fu) | (((h[i][j] >> high) & 0x03030303u) << 4);
#define NV_GETQ6(i) { NV_BITS6(i, 0) NV_BITS6(i, 1) \
        p[i] = uint4(NV_Q6((v0 & 0x00ff00ffu) << 4), NV_Q6((v0 >> 4) & 0x03f003f0u), \
                     NV_Q6((v1 & 0x00ff00ffu) << 4), NV_Q6((v1 >> 4) & 0x03f003f0u)); }
        NV_EACH2(NV_GETQ6)
    }
};

struct nv_weights_q8_0 {
    uint2 w[2];
    half d;
    void fetch(device const char * row, int k) {
        device const char * x = row + k/32*34;
        d = *(device const half *) x;
#define NV_FETCHQ8(i) w[i] = nv_words2(x + 2 + k%32 + 8*i);
        NV_EACH2(NV_FETCHQ8)
    }
    void get(thread uint4 * p) const {
        const half2 scale = NV_HALF2(NV_WEIGHT*d);
#define NV_Q8(x) as_type<uint>((as_type<half2>((((x) & 0x03fc03fcu) ^ 0x02000200u) | 0x5c005c00u) - NV_HALF2(384.0f))*scale) // 256 + 128 + q
#define NV_GETQ8(i) p[i] = uint4(NV_Q8(w[i].x << 2), NV_Q8(w[i].x >> 6), NV_Q8(w[i].y << 2), NV_Q8(w[i].y >> 6));
        NV_EACH2(NV_GETQ8)
    }
};

// Weights and activations are rounded to 16-bit floats, the sums are 32-bit.
// A threadgroup of 4 SIMD-groups multiplies HMMA_M rows of src0 by HMMA_N of src1, 32 values at a time. Each thread puts 16
// of two rows of src0 and of one of src1 into threadgroup memory, as its readers want them. Each SIMD-group then has 64 rows of src0 and half of those
// of src1, so that every value put there is read twice, and used 4 or 8 times.
#define HMMA_M 128
#define HMMA_N 64
#define HMMA_A(X, ib) X(0, ib) X(1, ib) X(2, ib) X(3, ib)
#define HMMA_ALL(X) HMMA_A(X, 0) HMMA_A(X, 1) HMMA_A(X, 2) HMMA_A(X, 3)
#define HMMA_ZERO(ia, ib) sum[ib][ia] = 0.0f;
#define HMMA_MADD(ia, ib) sum[ib][ia] = windfall_matmul16x8(sum[ib][ia], as_type<half4>(a[ia].xy), as_type<half4>(a[ia].zw), b[ib]);

template<typename weights>
kernel void kernel_mul_mm_hmma(
        constant ggml_metal_kargs_mul_mm & args,
        device const char * src0,
        device const char * src1,
        device       char * dst,
        uint3  tgpig[[threadgroup_position_in_grid]],
        ushort tiitg[[thread_index_in_threadgroup]],
        ushort sgitg[[simdgroup_index_in_threadgroup]],
        ushort tiisg[[thread_index_in_simdgroup]]) {
    // For each row two times 16 values, as pairs. Two of each: one is written while SIMD-groups may still read the other.
    threadgroup uint4 sa[2*HMMA_M*4];
    threadgroup uint4 sb[2*HMMA_N*4];

    const int t  = tiitg, l = tiisg;
    const int im = tgpig.z, r0 = tgpig.y*HMMA_M, r1 = tgpig.x*HMMA_N;
    const int i12 = im%args.ne12, i13 = im/args.ne12;
    const int tb = t%64, kb = t/64; // which row of src1 and which 16 of each 32 values
    const int ta = tb/8*16 + tb%8;  // which row of src0, the other is 8 behind it

    device const char * x = src0 + args.nb02*(i12/args.r2) + args.nb03*(i13/args.r3);
    device const char * x0 = x + args.nb01*min(r0 + ta, args.ne0 - 1), * x1 = x + args.nb01*min(r0 + ta + 8, args.ne0 - 1);
    device const float4 * y = (device const float4 *) (src1
        + args.nb11*min(r1 + tb, args.ne1 - 1) + args.nb12*i12 + args.nb13*i13) + 4*kb;

    // where this thread's values go, and where its pieces are
    threadgroup uint4 * wa = sa + 8*tb + 4*kb, * wb = sb + 4*tb + 2*kb;
    threadgroup const uint4 * pa = sa + 8*(sgitg%2*32 + l/4) + l%4;
    threadgroup const uint2 * pb = (threadgroup const uint2 *) (sb + 4*(sgitg/2*32 + l/4)) + l%4;

    float4 sum[4][4];
    HMMA_ALL(HMMA_ZERO)

    // each step's values are fetched while the step before is worked out
    weights an0, an1;
    float4 bn[4];
#define HMMA_FETCHB(i) bn[i] = y[k/4 + i];
    int k = 0;
    an0.fetch(x0, k + 16*kb);
    an1.fetch(x1, k + 16*kb);
    NV_EACH4(HMMA_FETCHB)
    while (true) {
        const int o = k/32%2;
        uint4 v0[2], v1[2];
        an0.get(v0);
        an1.get(v1);
        threadgroup uint4 * va = wa + o*(HMMA_M*4), * vb = wb + o*(HMMA_N*4);
#define HMMA_PUTA(i) va[2*i] = uint4(v0[i].x, v1[i].x, v0[i].y, v1[i].y), va[2*i + 1] = uint4(v0[i].z, v1[i].z, v0[i].w, v1[i].w);
#define HMMA_PAIR(i, a, b) as_type<uint>(half2(half(bn[i].a), half(bn[i].b)))
#define HMMA_PUTB(i) vb[i] = uint4(HMMA_PAIR((2*i), x, z), HMMA_PAIR((2*i), y, w), HMMA_PAIR((2*i + 1), x, z), HMMA_PAIR((2*i + 1), y, w));
        NV_EACH2(HMMA_PUTA)
        NV_EACH2(HMMA_PUTB)
        k += 32;
        const bool more = k < args.ne00;
        if (more) {
            an0.fetch(x0, k + 16*kb);
            an1.fetch(x1, k + 16*kb);
            NV_EACH4(HMMA_FETCHB)
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
        threadgroup const uint4 * qa = pa + o*(HMMA_M*4);
        threadgroup const uint2 * qb = pb + o*(HMMA_N*8);
#define HMMA_GETA(i) a[i] = qa[64*i + 4*u];
#define HMMA_GETB(i) b[i] = as_type<half4>(qb[64*i + 4*u]);
#define HMMA_HALF(n) { const int u = n; uint4 a[4]; half4 b[4]; NV_EACH4(HMMA_GETA) NV_EACH4(HMMA_GETB) HMMA_ALL(HMMA_MADD) }
        NV_EACH2(HMMA_HALF)
        if (!more) {
            break;
        }
    }
#define HMMA_UNSCALE(ia, ib) sum[ib][ia] *= 1.0f/NV_WEIGHT;
    HMMA_ALL(HMMA_UNSCALE)

    const int row = r0 + sgitg%2*64 + l/4, col = r1 + sgitg/2*32 + l%4*2;
    device float * d = (device float *) dst + (ulong) im*args.ne1*args.ne0 + (ulong) col*args.ne0 + row;
    if (r0 + HMMA_M <= args.ne0 && r1 + HMMA_N <= args.ne1) {
#define HMMA_STORE(ia, ib) { device float * e = d + (ulong) 8*ib*args.ne0 + 16*ia; \
        e[0] = sum[ib][ia].x; e[args.ne0] = sum[ib][ia].y; e[8] = sum[ib][ia].z; e[args.ne0 + 8] = sum[ib][ia].w; }
        HMMA_ALL(HMMA_STORE)
    } else { // the matrix's edge
#define HMMA_STORE1(ia, ib, r, c, n) if (row + 16*ia + r < args.ne0 && col + 8*ib + c < args.ne1) \
        d[(ulong) (8*ib + c)*args.ne0 + 16*ia + r] = sum[ib][ia][n];
#define HMMA_STOREE(ia, ib) HMMA_STORE1(ia, ib, 0, 0, 0) HMMA_STORE1(ia, ib, 0, 1, 1) HMMA_STORE1(ia, ib, 8, 0, 2) HMMA_STORE1(ia, ib, 8, 1, 3)
        HMMA_ALL(HMMA_STOREE)
    }
}

// Flash attention with F16 keys and values: one head's 32 queries in one SIMD-group, 64 keys at a time. Neither bias,
// softcap, sinks nor a padded cache. Sums s and o are laid out as windfall_matmul16x8's: thread 4*q + c/2 has queries
// 16*g + q and 16*g + q + 8, of each 8 keys or columns c and c + 1. As a piece of the next product's a that is right already.
constant bool FC_nv_fa_has_mask [[function_constant(FC_FLASH_ATTN_EXT + 0)]];
static_assert(OP_FLASH_ATTN_EXT_NCPSG == 64, "the pass over the mask's blocks counts in 64 keys");

template<short DK> // head size of keys and values, up to 128
kernel void kernel_flash_attn_ext_hmma(
        constant ggml_metal_kargs_flash_attn_ext & args,
        device const char * src0,
        device const char * k,
        device const char * v,
        device const char * mask,
        device const char * sinks,
        device const char * pad,
        device const char * blk,
        device       char * dst,
        uint3  tgpig[[threadgroup_position_in_grid]],
        ushort tiitg[[thread_index_in_threadgroup]]) {
    threadgroup uint4 sq[DK/8*32]; // the queries, which each thread keeps here for itself

    const int t = tiitg, q = t/4, c = t%4*2, iq1 = tgpig.x*32, iq2 = tgpig.y, iq3 = tgpig.z;

    src0 += iq2*args.nb02 + iq3*args.nb03;
#define FA_QUERY(g, r) ((device const float *) (src0 + min(iq1 + 16*g + q + r, args.ne01 - 1)*args.nb01))
#define FA_PAIR(p, i) as_type<uint>(half2(half(p[i]), half(p[i + 1])))
    for (short g = 0; g < 2; g++) {
        device const float * a = FA_QUERY(g, 0);
        device const float * b = FA_QUERY(g, 8);
        for (short i = 0; i < DK/16; i++) {
            const int j = 16*i + c;
            sq[(2*i + g)*32 + t] = uint4(FA_PAIR(a, j), FA_PAIR(b, j), FA_PAIR(a, j + 8), FA_PAIR(b, j + 8));
        }
    }

    const uint64_t ikv2 = iq2/(args.ne02/args.ne_12_2), ikv3 = iq3/(args.ne03/args.ne_12_3);
    k += ikv2*args.nb12 + ikv3*args.nb13 + q*args.nb11 + 2*c;
    v += ikv2*args.nb22 + ikv3*args.nb23 + c*args.nb21 + 2*q;
    mask += (iq2%args.ne32)*args.nb32 + (iq3%args.ne33)*args.nb33;
    blk += (((iq3%args.ne33)*args.ne32 + (iq2%args.ne32))*((args.ne01 + 31)/32) + iq1/32)*((args.ne11 + 63)/64);

#define FA_G(X, i) X(0, i) X(1, i)
#define FA_KEYS(X) FA_G(X, 0) FA_G(X, 1) FA_G(X, 2) FA_G(X, 3) FA_G(X, 4) FA_G(X, 5) FA_G(X, 6) FA_G(X, 7)
#define FA_COLS2(X, i) if (DK > 8*(i)) { X(i) X((i) + 1) }
#define FA_COLS(X) FA_COLS2(X, 0) FA_COLS2(X, 2) FA_COLS2(X, 4) FA_COLS2(X, 6) FA_COLS2(X, 8) FA_COLS2(X, 10) FA_COLS2(X, 12) FA_COLS2(X, 14)
    float4 o[16][2]; // sums of values, up to the factor 1/S
#define FA_O0(d) o[d][0] = 0.0f; o[d][1] = 0.0f;
    FA_COLS(FA_O0)
    float2 S[2] = { 0.0f, 0.0f }, M[2] = { -FLT_MAX/2, -FLT_MAX/2 };

    for (int ic = 0; ic < args.ne11; ic += 64) {
        const char blk_cur = FC_nv_fa_has_mask ? blk[ic/64] : char(2); // 0: all masked, 2: nothing masked
        if (blk_cur == 0) {
            continue;
        }

        // s = Q*K^T
        float4 s[8][2];
#define FA_S0(g, i) s[i][g] = 0.0f;
        FA_KEYS(FA_S0)
        for (short p = 0; p < DK/16; p++) {
            const uint4 a0 = sq[2*p*32 + t], a1 = sq[(2*p + 1)*32 + t];
#define FA_QK(i) { \
            device const packed_uint2 * kt = (device const packed_uint2 *) (k + (ic + 8*i)*args.nb11 + 32*p); \
            const half4 b = as_type<half4>(uint2(kt[0].x, kt[2].x)); \
            s[i][0] = windfall_matmul16x8(s[i][0], as_type<half4>(a0.xy), as_type<half4>(a0.zw), b); \
            s[i][1] = windfall_matmul16x8(s[i][1], as_type<half4>(a1.xy), as_type<half4>(a1.zw), b); }
            FA_QK(0) FA_QK(1) FA_QK(2) FA_QK(3) FA_QK(4) FA_QK(5) FA_QK(6) FA_QK(7)
        }

#define FA_SCALE(g, i) s[i][g] *= args.scale;
        FA_KEYS(FA_SCALE)
        if (blk_cur != 2) {
#define FA_MASK2(g, i, r) float2(*(device const packed_half2 *) (mask + min(iq1 + 16*g + q + r, args.ne01 - 1)*args.nb31 + (ic + 8*i + c)*2))
#define FA_MASK(g, i) s[i][g] += float4(FA_MASK2(g, i, 0), FA_MASK2(g, i, 8));
            FA_KEYS(FA_MASK)
        }

        // softmax so far: each new maximum scales what is there down. A query's keys are in 4 threads.
        float2 ms[2];
#define FA_MAX(g) { \
            float4 m4 = max(max(max(s[0][g], s[1][g]), max(s[2][g], s[3][g])), max(max(s[4][g], s[5][g]), max(s[6][g], s[7][g]))); \
            const float2 m = max(M[g], quad_max(float2(max(m4.x, m4.y), max(m4.z, m4.w)))); \
            ms[g] = exp(M[g] - m); \
            M[g]  = m; }
        FA_MAX(0) FA_MAX(1)
#define FA_EXP(g, i) s[i][g] = exp(s[i][g] - M[g].xxyy);
        FA_KEYS(FA_EXP)
#define FA_SUM(g) { \
            const float4 s4 = s[0][g] + s[1][g] + s[2][g] + s[3][g] + s[4][g] + s[5][g] + s[6][g] + s[7][g]; \
            S[g] = S[g]*ms[g] + quad_sum(float2(s4.x + s4.y, s4.z + s4.w)); }
        FA_SUM(0) FA_SUM(1)
#define FA_RESCALE(d) o[d][0] *= ms[0].xxyy; o[d][1] *= ms[1].xxyy;
        FA_COLS(FA_RESCALE)

        // o += s*V
#define FA_V(j, d) *(device const half *) (vt + (j)*args.nb21 + 16*(d))
#define FA_PV(d) { \
            const half4 b = half4(FA_V(0, d), FA_V(1, d), FA_V(8, d), FA_V(9, d)); \
            o[d][0] = windfall_matmul16x8(o[d][0], a0, a1, b); \
            o[d][1] = windfall_matmul16x8(o[d][1], a2, a3, b); }
#define FA_VALUES(i) { \
            device const char * vt = v + (ic + 16*i)*args.nb21; \
            const half4 a0 = half4(s[2*i][0]), a1 = half4(s[2*i + 1][0]), a2 = half4(s[2*i][1]), a3 = half4(s[2*i + 1][1]); \
            FA_COLS(FA_PV) }
        FA_VALUES(0) FA_VALUES(1) FA_VALUES(2) FA_VALUES(3)
    }

    S[0] = select(1.0f/S[0], float2(0.0f), S[0] == 0.0f);
    S[1] = select(1.0f/S[1], float2(0.0f), S[1] == 0.0f);
    device float * d = (device float *) dst + ((ulong) iq3*args.ne2*args.ne1 + iq2)*DK + c;
#define FA_STORE1(i, g, r, x0, x1) { const int row = iq1 + 16*g + q + r; \
        if (row < args.ne01) { device float * e = d + (ulong) row*args.ne1*DK + 8*(i); e[0] = x0; e[1] = x1; } }
#define FA_STORE(i) { \
        const float4 o0 = o[i][0]*S[0].xxyy, o1 = o[i][1]*S[1].xxyy; \
        FA_STORE1(i, 0, 0, o0.x, o0.y) FA_STORE1(i, 0, 8, o0.z, o0.w) FA_STORE1(i, 1, 0, o1.x, o1.y) FA_STORE1(i, 1, 8, o1.z, o1.w) }
    FA_COLS(FA_STORE)
}

typedef decltype(kernel_flash_attn_ext_hmma<64>) flash_attn_ext_hmma_t;
template [[host_name("kernel_flash_attn_ext_windfall_f16_dk64_dv64")]]   kernel flash_attn_ext_hmma_t kernel_flash_attn_ext_hmma<64>;
template [[host_name("kernel_flash_attn_ext_windfall_f16_dk80_dv80")]]   kernel flash_attn_ext_hmma_t kernel_flash_attn_ext_hmma<80>;
template [[host_name("kernel_flash_attn_ext_windfall_f16_dk96_dv96")]]   kernel flash_attn_ext_hmma_t kernel_flash_attn_ext_hmma<96>;
template [[host_name("kernel_flash_attn_ext_windfall_f16_dk112_dv112")]] kernel flash_attn_ext_hmma_t kernel_flash_attn_ext_hmma<112>;
template [[host_name("kernel_flash_attn_ext_windfall_f16_dk128_dv128")]] kernel flash_attn_ext_hmma_t kernel_flash_attn_ext_hmma<128>;

// Flash attention for one query at a time, as when a model writes, with F16 keys and values: FA_VEC_NSG SIMD-groups for each head,
// 32 keys in each at a time. Thread 8*y + x has values 8*x to 8*x + 7, of each 64, of keys 4*n + y. Its key is 4*x + y. The
// stock kernel spreads a head over 32 threadgroups, which another dispatch adds up.
constant bool FC_nv_fv_has_mask [[function_constant(FC_FLASH_ATTN_EXT_VEC + 0)]];
#define FA_VEC_NSG 8

template<short DK> // head size of keys and values, 64 or 128
kernel void kernel_flash_attn_ext_vec_nv(
        constant ggml_metal_kargs_flash_attn_ext_vec & args,
        device const char * src0,
        device const char * k,
        device const char * v,
        device const char * mask,
        device const char * sinks,
        device const char * pad,
        device       char * dst,
        uint3  tgpig[[threadgroup_position_in_grid]],
        ushort tiisg[[thread_index_in_simdgroup]],
        ushort sgitg[[simdgroup_index_in_threadgroup]]) {
    enum { P = DK/64, PN = P*4 }; // a thread's pieces of 8 values, and its pairs
    threadgroup float2 to[FA_VEC_NSG*32*P];
    threadgroup float2 ts[FA_VEC_NSG]; // the largest exponent, and the sum of the weights

    const int l = tiisg, x = l%8, y = l/8, iq1 = tgpig.x, iq2 = tgpig.y, iq3 = tgpig.z;
    const uint64_t ikv2 = iq2/(args.ne02/args.ne_12_2), ikv3 = iq3/(args.ne03/args.ne_12_3);

    device const float4 * q4 = (device const float4 *) (src0 + (ulong) iq1*args.nb01 + iq2*args.nb02 + iq3*args.nb03) + 2*x;
    k += ikv2*args.nb12 + ikv3*args.nb13 + y*args.nb11 + 16*x;
    v += ikv2*args.nb22 + ikv3*args.nb23 + y*args.nb21 + 16*x;
    device const half * m = (device const half *) (mask + (ulong) iq1*args.nb31 + (iq2%args.ne32)*args.nb32 + (iq3%args.ne33)*args.nb33) + 4*x + y;

    float4 q[2*P];
    float2 o[PN]; // sums of values, up to the factor 1/S
    float M = -FLT_MAX/2, S = 0.0f;
#define FV_P(X) X(0) if (P > 1) { X(1) }
#define FV_START(p) q[2*(p)%(2*P)] = q4[16*(p)], q[(2*(p) + 1)%(2*P)] = q4[16*(p) + 1]; \
    o[4*(p)%PN] = 0.0f, o[(4*(p) + 1)%PN] = 0.0f, o[(4*(p) + 2)%PN] = 0.0f, o[(4*(p) + 3)%PN] = 0.0f;
    FV_P(FV_START)

    for (int ic = 32*sgitg; ic < args.ne11; ic += 32*FA_VEC_NSG) {
        uint4 kb[8][P], vb[8][P];
#define FV_FETCHK(n) { device const uint4 * a = (device const uint4 *) (k + (ulong) (ic + 4*n)*args.nb11); kb[n][0] = a[0]; if (P > 1) { kb[n][P - 1] = a[8]; } }
#define FV_FETCHV(n) { device const uint4 * a = (device const uint4 *) (v + (ulong) (ic + 4*n)*args.nb21); vb[n][0] = a[0]; if (P > 1) { vb[n][P - 1] = a[8]; } }
        NV_EACH8(FV_FETCHK)
        NV_EACH8(FV_FETCHV)

        // s = Q*K^T, summed up over the threads with the same y
        float r[8];
#define FV_DOTP(n, p) { const half4 a = as_type<half4>(kb[n][p].xy), b = as_type<half4>(kb[n][p].zw); \
            r[n] += dot(float4(a), q[2*(p)]) + dot(float4(b), q[2*(p) + 1]); }
#define FV_DOT(n) r[n] = 0.0f; FV_DOTP(n, 0) if (P > 1) { FV_DOTP(n, (P - 1)) }
        NV_EACH8(FV_DOT)
#define FV_ADD4(i) r[i] = (x & 4 ? r[i + 4] : r[i]) + simd_shuffle_xor(x & 4 ? r[i] : r[i + 4], 4);
        NV_EACH4(FV_ADD4)
#define FV_ADD2(i) r[i] = (x & 2 ? r[i + 2] : r[i]) + simd_shuffle_xor(x & 2 ? r[i] : r[i + 2], 2);
        NV_EACH2(FV_ADD2)
        float s = ((x & 1 ? r[1] : r[0]) + simd_shuffle_xor(x & 1 ? r[0] : r[1], 1))*args.scale;
        if (FC_nv_fv_has_mask) {
            s += float(m[ic]);
        }

        // softmax so far: each new maximum scales what is there down
        const float most = max(M, simd_max(s)), ms = exp(M - most);
        s = exp(s - most);
        M = most;
        S = S*ms + simd_sum(s);

        // o = o*ms + s*V
        half2 w[8];
#define FV_WEIGHT(n) { const half h = half(simd_shuffle(s, ushort(8*y + n))); w[n] = half2(h, h); }
        NV_EACH8(FV_WEIGHT)
#define FV_SUM(i, p, c) { half2 t = as_type<half2>(vb[0][p].c)*w[0]; \
            t = fma(as_type<half2>(vb[1][p].c), w[1], t); t = fma(as_type<half2>(vb[2][p].c), w[2], t); t = fma(as_type<half2>(vb[3][p].c), w[3], t); \
            t = fma(as_type<half2>(vb[4][p].c), w[4], t); t = fma(as_type<half2>(vb[5][p].c), w[5], t); t = fma(as_type<half2>(vb[6][p].c), w[6], t); \
            t = fma(as_type<half2>(vb[7][p].c), w[7], t); o[4*(p) + i] = o[4*(p) + i]*ms + float2(t); }
#define FV_VALUES(p) FV_SUM(0, ((p)%P), x) FV_SUM(1, ((p)%P), y) FV_SUM(2, ((p)%P), z) FV_SUM(3, ((p)%P), w)
        FV_P(FV_VALUES)
    }

    // over the threads with the same x: thread y keeps pair y of each piece
#define FV_XOR2(a, n) float2(simd_shuffle_xor((a).x, n), simd_shuffle_xor((a).y, n))
#define FV_PUT(p) { const int i = 4*((p)%P); \
        const float2 a0 = o[i], a1 = o[i + 1], a2 = o[i + 2], a3 = o[i + 3]; \
        const float2 k0 = y & 2 ? a2 : a0, k1 = y & 2 ? a3 : a1, g0 = y & 2 ? a0 : a2, g1 = y & 2 ? a1 : a3; \
        const float2 b0 = k0 + FV_XOR2(g0, 16), b1 = k1 + FV_XOR2(g1, 16); \
        const float2 kept = y & 1 ? b1 : b0, given = y & 1 ? b0 : b1; \
        to[(sgitg*32 + l)*P + (p)%P] = kept + FV_XOR2(given, 8); }
    FV_P(FV_PUT)
    if (l == 0) {
        ts[sgitg] = float2(M, S);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (sgitg != 0) {
        return;
    }

    // over the SIMD-groups
    float2 all[FA_VEC_NSG];
#define FV_ALL(g) all[g] = ts[g];
    NV_EACH8(FV_ALL)
    const float most = max(max(max(all[0].x, all[1].x), max(all[2].x, all[3].x)), max(max(all[4].x, all[5].x), max(all[6].x, all[7].x)));
    float total = 0.0f;
    float2 out[P];
#define FV_OUT0(p) out[(p)%P] = 0.0f;
    FV_P(FV_OUT0)
#define FV_OUT(g) { const float f = exp(all[g].x - most); total += all[g].y*f; out[0] += to[(g*32 + l)*P]*f; if (P > 1) { out[P - 1] += to[(g*32 + l)*P + P - 1]*f; } }
    NV_EACH8(FV_OUT)
    const float f = total == 0.0f ? 0.0f : 1.0f/total;
    device float2 * d = (device float2 *) ((device float *) dst + ((ulong) (iq3*args.ne2 + iq1)*args.ne1 + iq2)*DK) + 4*x + y;
    d[0] = out[0]*f;
    if (P > 1) {
        d[32] = out[P - 1]*f;
    }
}

typedef decltype(kernel_flash_attn_ext_vec_nv<64>) flash_attn_ext_vec_nv_t;
template [[host_name("kernel_flash_attn_ext_vec_windfall_f16_dk64_dv64")]]   kernel flash_attn_ext_vec_nv_t kernel_flash_attn_ext_vec_nv<64>;
template [[host_name("kernel_flash_attn_ext_vec_windfall_f16_dk128_dv128")]] kernel flash_attn_ext_vec_nv_t kernel_flash_attn_ext_vec_nv<128>;

// The same for Intel's matrix units (XMX, from Battlemage on): sum + a * b for an 8 x 16 piece a and a 16 x 16 piece b. Thread l
// has, with i = l for xy and l + 32 for zw, and n the component of sum:
// - sum: row 2*n + l/16, column l%16
// - a: row i/8, columns 2*(i%8) and the next
// - b: column l%16, rows 4*p + 2*(l/16) and the next, for its pairs p
__attribute__((noinline))
float4 windfall_matmul8x16(float4 sum, half4 a, half4 b0, half4 b1) {
    return sum + simd_sum(float4(a*b0 + a*b1));
}

// Weights for the matrix units: fetch reads 16 of a row from k on, a multiple of 16, get(h) makes 16-bit floats of the first or
// the last 8, as nv_weights' pairs, NV_WEIGHT times too large. The arithmetic is on 32-bit floats: Jay moves 16-bit values
// between registers for most of what is done to them, and needed up to three times as many instructions.
#define XMX_PAIR2(a, b) as_type<uint>(half2(half(a), half(b)))
#define XMX_PAIRS(f, a, b) uint4(XMX_PAIR2(f(a.x), f(a.z)), XMX_PAIR2(f(a.y), f(a.w)), XMX_PAIR2(f(b.x), f(b.z)), XMX_PAIR2(f(b.y), f(b.w)))

// 8 or 4 bytes from an even address on, where there are at least 4 in front of them, or for back = 0 at least 4 behind them. The card
// reads 32 bits only from a multiple of 4, and 16 bits at a time would be four loads. This is one
template<int back>
static inline uint2 xmx_words2(device const char * p) {
    const bool odd = (ulong) p & 2;
    const uint3 v = uint3(*(device const packed_uint3 *) (p - (odd ? 2 : back)));
    return odd ? uint2(v.x >> 16 | v.y << 16, v.y >> 16 | v.z << 16) : back ? v.yz : v.xy;
}
static inline uint xmx_word(device const char * p) {
    const bool odd = (ulong) p & 2;
    const uint2 v = *(device const uint2 *) (p - (odd ? 2 : 4));
    return odd ? v.x >> 16 | v.y << 16 : v.y;
}

template<typename nv>
struct xmx_weights { // all types
    enum { words = 0 };
    static uint word(int) { return 0; }
    uint4 v[2];
    void fetch(device const char * row, int k) {
        nv n;
        uint4 t[2]; // in the thread's own address space, unlike v
        n.fetch(row, k);
        n.get(t);
        v[0] = t[0];
        v[1] = t[1];
    }
    uint4 get(int h, threadgroup const uint * table) const { return h ? v[1] : v[0]; }
};

// Whose weights are a byte each, or part of one, times s, plus offset
#define XMX_LINEAR(x) fma(float(x), s, offset)
struct xmx_weights_q4_K {
    enum { words = 0 };
    static uint word(int) { return 0; }
    uint4 w;
    float s, offset;
    short shift;
    void fetch(device const char * row, int k) {
        device const uint4 * x = (device const uint4 *) (row + k/256*144);
        const int j = k/32%8;
        w = x[1 + j/2*2 + k/16%2];
        scales(x[0], j);
    }
    void scales(uint4 head, int j) {
        const int b = 8*(j & 3);
        const uint s0 = head.y >> b, s1 = head.z >> b, s2 = head.w >> b;
        const uint sc = j < 4 ? s0 & 63 : (s2 & 15) | ((s0 >> 2) & 48);
        const uint mn = j < 4 ? s1 & 63 : ((s2 >> 4) & 15) | ((s1 >> 2) & 48);
        s = NV_WEIGHT*as_type<half2>(head.x).x*float(sc);
        offset = -NV_WEIGHT*as_type<half2>(head.x).y*float(mn);
        shift = 4*(j & 1);
    }
    uint4 get(int h, threadgroup const uint * table) const {
        const uint2 v = ((h ? w.zw : w.xy) >> shift) & 0x0f0f0f0fu;
        const uchar4 a = as_type<uchar4>(v.x), b = as_type<uchar4>(v.y);
        return XMX_PAIRS(XMX_LINEAR, a, b);
    }
};

struct xmx_weights_q5_K { // as q4_K, with a fifth bit of each weight elsewhere
    enum { words = 0 };
    static uint word(int) { return 0; }
    xmx_weights_q4_K q;
    uint4 t;
    short j;
    void fetch(device const char * row, int k) {
        device const uint4 * x = (device const uint4 *) (row + k/256*176);
        j = k/32%8;
        t = x[1 + k/16%2];
        q.w = x[3 + j/2*2 + k/16%2];
        q.scales(x[0], j);
    }
    uint4 get(int h, threadgroup const uint * table) const {
        const float s = q.s, offset = q.offset;
        const uint2 v = (((h ? q.w.zw : q.w.xy) >> q.shift) & 0x0f0f0f0fu) | ((((h ? t.zw : t.xy) >> j) & 0x01010101u) << 4);
        const uchar4 a = as_type<uchar4>(v.x), b = as_type<uchar4>(v.y);
        return XMX_PAIRS(XMX_LINEAR, a, b);
    }
};

struct xmx_weights_q6_K { // each 16 have their own scale
    enum { words = 0 };
    static uint word(int) { return 0; }
    uint2 l[2], h[2];
    float s;
    short low, high;
    void fetch(device const char * row, int k) {
        device const char * x = row + k/256*210;
        const int j = k/32%8;
#define XMX_FETCHQ6(i) l[i] = xmx_words2<0>(x + j/4*64 + k%64 + 8*i); h[i] = xmx_words2<0>(x + 128 + j/4*32 + k%32 + 8*i);
        NV_EACH2(XMX_FETCHQ6)
        s = NV_WEIGHT*float(*(device const half *) (x + 208))*float(x[192 + k/16%16]);
        low = j & 2 ? 4 : 0;
        high = 2*(j & 3);
    }
    uint4 get(int i, threadgroup const uint * table) const {
        const float offset = -32.0f*s;
        const uint2 v = (((i ? l[1] : l[0]) >> low) & 0x0f0f0f0fu) | ((((i ? h[1] : h[0]) >> high) & 0x03030303u) << 4);
        const uchar4 a = as_type<uchar4>(v.x), b = as_type<uchar4>(v.y);
        return XMX_PAIRS(XMX_LINEAR, a, b);
    }
};

#define XMX_SCALED(x) float(x)*s
struct xmx_weights_q8_0 {
    enum { words = 0 };
    static uint word(int) { return 0; }
    uint2 w[2];
    float s;
    void fetch(device const char * row, int k) {
        device const char * x = row + k/32*34;
        s = NV_WEIGHT*float(*(device const half *) x);
#define XMX_FETCHQ8(i) w[i] = xmx_words2<4>(x + 2 + k%32 + 8*i);
        NV_EACH2(XMX_FETCHQ8)
    }
    uint4 get(int h, threadgroup const uint * table) const {
        const uint2 v = h ? w[1] : w[0];
        const char4 a = as_type<char4>(v.x), b = as_type<char4>(v.y);
        return XMX_PAIRS(XMX_SCALED, a, b);
    }
};

// As nv_iq4. 1536 more leaves the 11 bits before the point and 13 behind it, which are cut off
static inline float xmx_iq4(uint q, float s, float offset) {
    const float t = float(q) - 8.0f;
    float r = fma(t, 0.0015878677368164062f, 0.08203125f);
    r = fma(r, t, -0.0168304443359375f);
    r = fma(r, t, 11.4375f);
    r = as_type<float>(as_type<uint>(fma(r, t, 1537.935546875f)) & 0xffffe000u);
    return fma(r, s, offset);
}

#define XMX_IQ4(x) xmx_iq4(x, s, offset)
#define XMX_WEIGHTS_IQ4 \
    uint4 w; \
    float s; \
    short shift; \
    uint4 get(int h, threadgroup const uint * table) const { \
        const float offset = -1536.0f*s; \
        const uint2 v = ((h ? w.zw : w.xy) >> shift) & 0x0f0f0f0fu; \
        const uchar4 a = as_type<uchar4>(v.x), b = as_type<uchar4>(v.y); \
        return XMX_PAIRS(XMX_IQ4, a, b); \
    }

struct xmx_weights_iq4_xs {
    enum { words = 0 };
    static uint word(int) { return 0; }
    XMX_WEIGHTS_IQ4
    void fetch(device const char * row, int k) {
        device const uint2 * x = (device const uint2 *) (row + k/256*136);
        const int j = k/32%8;
        w = uint4(x[1 + 2*j], x[2 + 2*j]);
        s = NV_WEIGHT*nv_iq4_xs_scale(x[0], j);
        shift = k/16%2*4;
    }
};

struct xmx_weights_iq4_nl {
    enum { words = 0 };
    static uint word(int) { return 0; }
    XMX_WEIGHTS_IQ4
    void fetch(device const char * row, int k) {
        device const char * x = row + k/32*18;
        w = uint4(xmx_words2<4>(x + 2), xmx_words2<4>(x + 10));
        s = NV_WEIGHT*float(*(device const half *) x);
        shift = k/16%2*4;
    }
};

// The types of 2 and 3 bits: a table has each 8 or 4 weights without their signs, which are bits. Each threadgroup copies it to
// its own memory: threads look at many places of it, which would each be a cache line. Bytes with the lowest 4 bits
// of signs as theirs; none of them is 0
static inline uint xmx_sign(uint bytes, uint signs) {
    const uint b = ((signs & 15)*0x00204081u) & 0x01010101u;
    return (bytes ^ ((b << 8) - b)) + b;
}
static inline uint4 xmx_signed(uint2 bytes, uint signs, float s) {
    const char4 a = as_type<char4>(xmx_sign(bytes.x, signs)), b = as_type<char4>(xmx_sign(bytes.y, signs >> 4));
    return XMX_PAIRS(XMX_SCALED, a, b);
}
#define XMX_EIGHT(i) uint2(table[2*(i)], table[2*(i) + 1])
static inline uint xmx_eighth(uint signs) { return (signs & 127) | ((popcount(signs & 127) & 1) << 7); } // an even number of them is set
static inline float xmx_half(device const char * x) { return NV_WEIGHT*float(*(device const half *) x); }

struct xmx_weights_iq2_xxs { // 66 bytes for 256
    enum { words = 512 };
    static uint word(int i) { return as_type<uint2>(iq2xxs_grid[i/2])[i%2]; }
    uint q, t;
    float s;
    short il;
    void fetch(device const char * row, int k) {
        device const char * x = row + k/256*66;
        const uint2 v = xmx_words2<4>(x + 2 + 8*(k/32%8));
        q = v.x;
        t = v.y;
        s = xmx_half(x)*(0.5f + float(t >> 28))*0.25f;
        il = k/16%2;
    }
    uint4 get(int h, threadgroup const uint * table) const {
        const int i = 2*il + h;
        return xmx_signed(XMX_EIGHT((q >> 8*i) & 255), xmx_eighth(t >> 7*i), s);
    }
};

struct xmx_weights_iq2_xs { // 74 bytes for 256
    enum { words = 1024 };
    static uint word(int i) { return as_type<uint2>(iq2xs_grid[i/2])[i%2]; }
    ushort2 q;
    float s;
    void fetch(device const char * row, int k) {
        device const char * x = row + k/256*74;
        const int j = k/32%8, il = k/16%2;
        q = as_type<ushort2>(xmx_word(x + 2 + 8*j + 4*il));
        s = xmx_half(x)*(0.5f + float((((device const uchar *) x)[66 + j] >> 4*il) & 15))*0.25f;
    }
    uint4 get(int h, threadgroup const uint * table) const {
        const uint v = h ? q.y : q.x;
        return xmx_signed(XMX_EIGHT(v & 511), xmx_eighth(v >> 9), s);
    }
};

struct xmx_weights_iq2_s { // 82 bytes for 256
    enum { words = 2048 };
    static uint word(int i) { return as_type<uint2>(iq2s_grid[i/2])[i%2]; }
    ushort q, signs, qh;
    float s;
    void fetch(device const char * row, int k) {
        device const char * x = row + k/256*82;
        const int j = k/32%8, il = k/16%2;
        q = *(device const ushort *) (x + 2 + 4*j + 2*il);
        signs = *(device const ushort *) (x + 34 + 4*j + 2*il);
        qh = ((device const uchar *) x)[66 + j] >> 4*il;
        s = xmx_half(x)*(0.5f + float((((device const uchar *) x)[74 + j] >> 4*il) & 15))*0.25f;
    }
    uint4 get(int h, threadgroup const uint * table) const {
        return xmx_signed(XMX_EIGHT(((q >> 8*h) & 255) | (((qh >> 2*h) & 3) << 8)), signs >> 8*h, s);
    }
};

struct xmx_weights_iq3_xxs { // 98 bytes for 256
    enum { words = 256 };
    static uint word(int i) { return iq3xxs_grid[i]; }
    uint q, t;
    float s;
    short il;
    void fetch(device const char * row, int k) {
        device const char * x = row + k/256*98;
        const int j = k/32%8;
        il = k/16%2;
        q = xmx_word(x + 2 + 8*j + 4*il);
        t = xmx_word(x + 66 + 4*j);
        s = xmx_half(x)*(0.5f + float(t >> 28))*0.5f;
    }
    uint4 get(int h, threadgroup const uint * table) const {
        const uint v = q >> 16*h;
        return xmx_signed(uint2(table[v & 255], table[(v >> 8) & 255]), xmx_eighth(t >> (14*il + 7*h)), s);
    }
};

struct xmx_weights_iq3_s { // 110 bytes for 256
    enum { words = 512 };
    static uint word(int i) { return iq3s_grid[i]; }
    uint q;
    ushort signs, qh;
    float s;
    void fetch(device const char * row, int k) {
        device const char * x = row + k/256*110;
        const int j = k/32%8, il = k/16%2;
        q = xmx_word(x + 2 + 8*j + 4*il);
        qh = ((device const uchar *) x)[66 + j] >> 4*il;
        signs = *(device const ushort *) (x + 74 + 4*j + 2*il);
        s = xmx_half(x)*(1.0f + 2.0f*float((((device const uchar *) x)[106 + j/2] >> 4*(j%2)) & 15));
    }
    uint4 get(int h, threadgroup const uint * table) const {
        const uint v = q >> 16*h, t = qh >> 2*h;
        return xmx_signed(uint2(table[(v & 255) | ((t & 1) << 8)], table[((v >> 8) & 255) | ((t & 2) << 7)]), signs >> 8*h, s);
    }
};

// What a thread reads for 64 values of a row: 16 weights from k on and 16 from k + 32 on. k is a multiple of 64, or 16 more
template<typename weights>
struct xmx_twice {
    weights w[2];
    void fetch(device const char * row, int k) {
        w[0].fetch(row, k);
        w[1].fetch(row, k + 32);
    }
    uint4 get(int n, int h, threadgroup const uint * table) const { return n ? w[1].get(h, table) : w[0].get(h, table); }
};
template<>
struct xmx_twice<xmx_weights_q4_K> { // both are in the same words, and each block's head is read once
    uint4 head, w;
    short j;
    void fetch(device const char * row, int k) {
        device const uint4 * x = (device const uint4 *) (row + k/256*144);
        j = k/32%8;
        if (j == 0) {
            head = x[0];
        }
        w = x[1 + j + k/16%2];
    }
    uint4 get(int n, int h, threadgroup const uint * table) const {
        xmx_weights_q4_K r;
        r.w = w;
        r.scales(head, j + n);
        return r.get(h, table);
    }
};

// A threadgroup of 32 SIMD-groups multiplies XMX_M rows of src0 by XMX_N of src1, 64 values at a time. Here the weights are b, so
// that a sum's threads have neighbors in dst. Half of the SIMD-groups put weights into threadgroup memory as their readers want
// them, 2 times 16 of a row in each thread, the others activations, 4 of each of 4 rows: each value is read four times or eight.
// A core looks up about one cache line per clock, so neighboring threads read neighboring bytes. Each SIMD-group then has 32 rows
// of each. Half of a thread's registers hold sums, so that there is no room for more at once.
#define XMX_M 256
#define XMX_N 128
#define XMX_ALL(X) X(0, 0) X(1, 0) X(2, 0) X(3, 0) X(0, 1) X(1, 1) X(2, 1) X(3, 1)
#define XMX_ZERO(i, j) sum[j][i] = 0.0f;
#define XMX_MADD(i, j) sum[j][i] = windfall_matmul8x16(sum[j][i], a[i], as_type<half4>(b[j].xy), as_type<half4>(b[j].zw));
#define XMX_TABLE(threads) if (weights::words) { \
        for (int i = tiitg; i < weights::words; i += threads) { st[i] = weights::word(i); } \
        threadgroup_barrier(mem_flags::mem_threadgroup); }
#define XMX_PAIR(v, a, b) as_type<uint>(half2(v.a, v.b))

template<typename weights>
kernel void kernel_mul_mm_xmx(
        constant ggml_metal_kargs_mul_mm & args,
        device const char * src0,
        device const char * src1,
        device       char * dst,
        uint3  tgpig[[threadgroup_position_in_grid]],
        ushort tiitg[[thread_index_in_threadgroup]],
        ushort sgitg[[simdgroup_index_in_threadgroup]],
        ushort tiisg[[thread_index_in_simdgroup]]) {
    // For each row four times 16 values, as pairs
    threadgroup uint4 sb[XMX_M*8];
    threadgroup uint2 sa[XMX_N*16];
    threadgroup uint st[weights::words ? weights::words : 1];
    XMX_TABLE(XMX_M*4)

    const int l = tiisg, s = sgitg/2;
    const int im = tgpig.z, r0 = tgpig.y*XMX_M, r1 = tgpig.x*XMX_N;
    const int i12 = im%args.ne12, i13 = im/args.ne12;
    const bool weigh = sgitg%2 == 0;
    const int tb = s*16 + l/2, kb = l%2;  // which row of src0 and which 16 of each 32 values
    const int ta = s/2*16 + s%2*8 + l/16; // which row of src1. The others are 2, 4 and 6 behind it

    device const char * x = src0 + args.nb01*min(r0 + tb, args.ne0 - 1) + args.nb02*(i12/args.r2) + args.nb03*(i13/args.r3);
    device const char * y = src1 + args.nb11*r1 + args.nb12*i12 + args.nb13*i13 + 16*(l%16);
    const uint first = args.nb11*ta, next = 2*args.nb11, last = args.nb11*(args.ne1 - 1 - r1);

    // where this thread's values go, and where its pieces are
    threadgroup uint4 * wb = sb + 8*tb + 2*kb;
    threadgroup uint2 * wa = sa + 256*(s/2) + 128*(s%2) + l%16/4*32 + l/16*4 + l%4;
    threadgroup const uint4 * pb = sb + 8*(sgitg%8*32 + l%16) + l/16;
    threadgroup const uint  * pa = (threadgroup const uint *) sa + 1024*(sgitg/8) + l;

    float4 sum[2][4];
    XMX_ALL(XMX_ZERO)

    xmx_twice<weights> wn;
    for (int k = 0; k < args.ne00; k += 64) {
        if (weigh) {
            wn.fetch(x, k + 16*kb);
#define XMX_PUTB(n) { const uint4 g0 = wn.get(n, 0, st), g1 = wn.get(n, 1, st); \
                wb[4*n] = uint4(g0.x, g0.z, g1.x, g1.z); wb[4*n + 1] = uint4(g0.y, g0.w, g1.y, g1.w); }
            NV_EACH2(XMX_PUTB)
        } else {
#define XMX_PUTA(q) { const half4 h = half4(*(device const float4 *) (y + min(first + q*next, last) + 4*k)); wa[8*q] = uint2(XMX_PAIR(h, x, z), XMX_PAIR(h, y, w)); }
            NV_EACH4(XMX_PUTA)
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
#define XMX_GETA(i) a[i] = as_type<half4>(uint2(pa[256*i + 64*u], pa[256*i + 64*u + 32]));
#define XMX_STEP(n) { const int u = n; half4 a[4]; const uint4 b[2] = { pb[2*u], pb[128 + 2*u] }; XMX_GETA(0) XMX_GETA(1) XMX_GETA(2) XMX_GETA(3) XMX_ALL(XMX_MADD) }
        NV_EACH4(XMX_STEP)
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }

    const int row = r0 + sgitg%8*32 + l%16, col = r1 + sgitg/8*32 + l/16;
    device float * d = (device float *) dst + (ulong) im*args.ne1*args.ne0 + (ulong) col*args.ne0 + row;
    const bool whole = r0 + XMX_M <= args.ne0 && r1 + XMX_N <= args.ne1; // or the matrix's edge
#define XMX_STORE1(i, j, n) if (whole || (row + 16*j < args.ne0 && col + 8*i + 2*n < args.ne1)) { \
        d[(ulong) (8*i + 2*n)*args.ne0 + 16*j] = sum[j][i][n]*(1.0f/NV_WEIGHT); }
#define XMX_STORE(i, j) XMX_STORE1(i, j, 0) XMX_STORE1(i, j, 1) XMX_STORE1(i, j, 2) XMX_STORE1(i, j, 3)
    XMX_ALL(XMX_STORE)
}

// What the matrix unit wants from a thread of 64 weights of a row, from k on, a multiple of 64: 8 from k + 8*h on, and from each 16 on
template<typename weights>
struct xmx_eights {
    weights w[4];
    void fetch(device const char * row, int k, int) {
#define XMX_FETCH16(u) w[u].fetch(row, k + 16*u);
        NV_EACH4(XMX_FETCH16)
    }
    uint4 get(int u, int h, threadgroup const uint * table) const { return w[u].get(h, table); }
};
template<>
struct xmx_eights<xmx_weights_q4_K> {
    uint4 head;
    uint2 w[2];
    short j;
    void fetch(device const char * row, int k, int h) {
        device const char * x = row + k/256*144;
        j = k/32%8;
        head = *(device const uint4 *) x;
        w[0] = *(device const uint2 *) (x + 16 + 16*j + 8*h);
        w[1] = *(device const uint2 *) (x + 32 + 16*j + 8*h);
    }
    uint4 get(int u, int h, threadgroup const uint * table) const {
        xmx_weights_q4_K r;
        r.w = uint4(w[u%2], w[u%2]);
        r.scales(head, j + u/2);
        return r.get(0, table);
    }
};
template<>
struct xmx_eights<xmx_weights_q8_0> {
    uint2 w[4];
    float s[2];
    void fetch(device const char * row, int k, int h) {
        device const char * x = row + k/32*34;
        s[0] = xmx_half(x);
        s[1] = xmx_half(x + 34);
#define XMX_FETCHQ8_0(u) w[u] = xmx_words2<4>(x + 2 + u/2*34 + u%2*16 + 8*h);
        NV_EACH4(XMX_FETCHQ8_0)
    }
    uint4 get(int u, int h, threadgroup const uint * table) const {
        xmx_weights_q8_0 r;
        r.w[0] = r.w[1] = w[u];
        r.s = s[u/2];
        return r.get(0, table);
    }
};
template<>
struct xmx_eights<xmx_weights_q6_K> {
    uint2 low[4], high[2];
    uint scales;
    float d;
    short j;
    void fetch(device const char * row, int k, int h) {
        device const char * x = row + k/256*210;
        j = k/32%8;
#define XMX_FETCHQ6_L(u) low[u] = xmx_words2<0>(x + j/4*64 + 16*u + 8*h);
#define XMX_FETCHQ6_H(u) high[u] = xmx_words2<0>(x + 128 + j/4*32 + 16*u + 8*h);
        NV_EACH4(XMX_FETCHQ6_L)
        NV_EACH2(XMX_FETCHQ6_H)
        scales = xmx_word(x + 192 + 2*j);
        d = xmx_half(x + 208);
    }
    uint4 get(int u, int h, threadgroup const uint * table) const {
        xmx_weights_q6_K r;
        r.l[0] = r.l[1] = low[u];
        r.h[0] = r.h[1] = high[u%2];
        r.s = d*float(as_type<char4>(scales)[u]);
        r.low = j & 2 ? 4 : 0;
        r.high = 2*((j + u/2) & 3);
        return r.get(0, table);
    }
};
template<>
struct xmx_eights<xmx_weights_iq2_xxs> { // the block's scale is read once, and both groups of 32 are next to each other
    uint2 w[2];
    float d;
    void fetch(device const char * row, int k, int h) {
        device const char * x = row + k/256*66;
        if (k/64%4 == 0) {
            d = xmx_half(x);
        }
        w[0] = xmx_words2<4>(x + 2 + 8*(k/32%8));
        w[1] = xmx_words2<4>(x + 10 + 8*(k/32%8));
    }
    uint4 get(int u, int h, threadgroup const uint * table) const {
        xmx_weights_iq2_xxs r;
        r.q = w[u/2].x;
        r.t = w[u/2].y;
        r.s = d*(0.5f + float(r.t >> 28))*0.25f;
        r.il = u%2;
        return r.get(h, table);
    }
};

// Mixtures of experts: dst's rows in tiles of up to 32 that one expert has, as kernel_mul_mm_id takes them. Most tiles are half
// empty, and every weight is for one tile only. 4 SIMD-groups have 32 rows of src0 each, 64 values at a time. Each thread
// reads what the matrix unit wants from it, of two rows, so that two threads share each cache line. Of src1's rows each puts 16
// values into threadgroup memory, for all four: with little of that, as many threadgroups as a core has threads for fit on it.
#define XMX_ID_M 128
template<typename weights>
kernel void kernel_mul_mm_id_xmx(
        constant ggml_metal_kargs_mul_mm_id & args,
        device const char * src0,
        device const char * src1,
        device const char * htpe,
        device const char * hids,
        device       char * dst,
        uint3  tgpig[[threadgroup_position_in_grid]],
        ushort tiitg[[thread_index_in_threadgroup]],
        ushort sgitg[[simdgroup_index_in_threadgroup]],
        ushort tiisg[[thread_index_in_simdgroup]]) {
    threadgroup uint4 sa[256];
    threadgroup uint st[weights::words ? weights::words : 1];

    // the tile: an expert, its first row in hids, and how many it has
    device const uint * tiles = (device const uint *) htpe;
    if (tgpig.x >= tiles[0]) {
        return;
    }
    const int im = tiles[1 + 3*tgpig.x], n1 = min(int(tiles[3 + 3*tgpig.x]), 32);
    device const int * ids = (device const int *) hids + tiles[2 + 3*tgpig.x];
    const bool upper = n1 > 16;
    XMX_TABLE(XMX_ID_M)

    const int l = tiisg, t = tiitg, r0 = tgpig.y*XMX_ID_M;
    const int h = l/16, row = r0 + sgitg*32 + l%16; // and the 16th behind it
    device const char * x = src0 + args.nb02*im;
    device const char * x0 = x + args.nb01*min(row, args.ne0 - 1), * x1 = x + args.nb01*min(row + 16, args.ne0 - 1);

    // row ya of src1 and the 4th behind it, and which values of each 16: qa, 8 behind, and the same of the next 16
    const int ia = t/32, ua = t/8%4, ya = 8*ia + t%4, qa = t/4%2;
    const int id0 = ids[min(ya, n1 - 1)], id1 = ids[min(ya + 4, n1 - 1)];
    device const float4 * y0 = (device const float4 *) (src1 + args.nb12*(id0/args.ne20) + args.nb11*(id0%args.ne20%args.ne11)) + 4*ua + qa;
    device const float4 * y1 = (device const float4 *) (src1 + args.nb12*(id1/args.ne20) + args.nb11*(id1%args.ne20%args.ne11)) + 4*ua + qa;
    threadgroup uint4 * wa = sa + 64*ua + 16*ia + 4*(t%4) + 2*qa;
    threadgroup const uint2 * pa = (threadgroup const uint2 *) sa + l;

    float4 sum[2][4];
    XMX_ALL(XMX_ZERO)

    xmx_eights<weights> w0, w1;
    for (int k = 0; k < args.ne00; k += 64) {
        w0.fetch(x0, k, h);
        w1.fetch(x1, k, h);
        {
            const half4 a0 = half4(y0[k/4]), a1 = half4(y1[k/4]), a2 = half4(y0[k/4 + 2]), a3 = half4(y1[k/4 + 2]);
            wa[0] = uint4(XMX_PAIR(a0, x, z), XMX_PAIR(a1, x, z), XMX_PAIR(a2, x, z), XMX_PAIR(a3, x, z));
            wa[1] = uint4(XMX_PAIR(a0, y, w), XMX_PAIR(a1, y, w), XMX_PAIR(a2, y, w), XMX_PAIR(a3, y, w));
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
#define XMX_ID_GETA(i) const half4 a##i = as_type<half4>(pa[32*i + 128*u]);
#define XMX_ID_MADD(i, j) sum[j][i] = windfall_matmul8x16(sum[j][i], a##i, as_type<half4>(b##j.xy), as_type<half4>(b##j.zw));
#define XMX_ID_STEP(n) { const int u = n; \
            const uint4 b0 = w0.get(u, h, st), b1 = w1.get(u, h, st); \
            XMX_ID_GETA(0) XMX_ID_GETA(1) \
            XMX_ID_MADD(0, 0) XMX_ID_MADD(1, 0) XMX_ID_MADD(0, 1) XMX_ID_MADD(1, 1) \
            if (upper) { \
                XMX_ID_GETA(2) XMX_ID_GETA(3) \
                XMX_ID_MADD(2, 0) XMX_ID_MADD(3, 0) XMX_ID_MADD(2, 1) XMX_ID_MADD(3, 1) \
            } }
        NV_EACH4(XMX_ID_STEP)
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }

    // a row of dst for each row of ids
#define XMX_ID_STORE1(i, n) { const int y = 8*i + 2*n + l/16; \
        if (y < n1) { \
            device float * d = (device float *) dst + (ulong) ids[y]*args.ne0 + row; \
            if (row < args.ne0) { d[0] = sum[0][i][n]*(1.0f/NV_WEIGHT); } \
            if (row + 16 < args.ne0) { d[16] = sum[1][i][n]*(1.0f/NV_WEIGHT); } \
        } }
#define XMX_ID_STORE(i) XMX_ID_STORE1(i, 0) XMX_ID_STORE1(i, 1) XMX_ID_STORE1(i, 2) XMX_ID_STORE1(i, 3)
    NV_EACH4(XMX_ID_STORE)
}

// Flash attention on Intel's matrix units, for the same cases as kernel_flash_attn_ext_hmma: 32 queries of one head in each
// threadgroup, with a SIMD-group for every 16 columns. At a time each SIMD-group multiplies 8 keys by all queries, and then
// all keys' values in its columns by the result. In both products the queries are the columns, thread l has queries l%16 and
// l%16 + 16: a maximum or sum over the keys needs no other thread of the SIMD-group but l^16.
template<short DK> // head size of keys and values: 64, 128 or 256
kernel void kernel_flash_attn_ext_xmx(
        constant ggml_metal_kargs_flash_attn_ext & args,
        device const char * src0,
        device const char * k,
        device const char * v,
        device const char * mask,
        device const char * sinks,
        device const char * pad,
        device const char * blk,
        device       char * dst,
        uint3  tgpig[[threadgroup_position_in_grid]],
        ushort sgitg[[simdgroup_index_in_threadgroup]],
        ushort tiisg[[thread_index_in_simdgroup]]) {
    constexpr int NSG = DK/16, KEYS = 8*NSG; // keys at a time
    threadgroup uint4  sq[DK*4];     // the queries: 16 columns of 16 of them after each other
    threadgroup uint2  sw[KEYS*8];   // the keys' weights: 8 keys of 16 queries after each other
    threadgroup float2 sm[NSG*32];   // maxima or sums of each SIMD-group

    const int l = tiisg, c = l%16, h = l/16, sg = sgitg, iq1 = tgpig.x*32, iq2 = tgpig.y, iq3 = tgpig.z;

    src0 += iq2*args.nb02 + iq3*args.nb03;
    for (short g = 0; g < 2; g++) { // each SIMD-group has 16 columns
        device const float2 * q = (device const float2 *) (src0 + min(iq1 + 16*g + c, args.ne01 - 1)*args.nb01) + 8*sg + h;
        sq[(2*sg + g)*32 + l] = uint4(as_type<uint>(half2(q[0])), as_type<uint>(half2(q[2])), as_type<uint>(half2(q[4])), as_type<uint>(half2(q[6])));
    }

    const uint64_t ikv2 = iq2/(args.ne02/args.ne_12_2), ikv3 = iq3/(args.ne03/args.ne_12_3);
    const int u = l%8, r = l/8;
    k += ikv2*args.nb12 + ikv3*args.nb13 + 4*u;
    v += ikv2*args.nb22 + ikv3*args.nb23 + 2*(16*sg + r);
    mask += (iq2%args.ne32)*args.nb32 + (iq3%args.ne33)*args.nb33 + iq1*args.nb31;
    blk += (((iq3%args.ne33)*args.ne32 + (iq2%args.ne32))*((args.ne01 + 31)/32) + iq1/32)*((args.ne11 + 63)/64);

    float4 o[2][2]; // columns 2*n + h and 8 more of the values' sums, for both queries
#define XA_EACH(X) X(0, 0) X(1, 0) X(0, 1) X(1, 1)
#define XA_O0(i, g) o[i][g] = 0.0f;
    XA_EACH(XA_O0)
    float2 S = 0.0f, M = -FLT_MAX/2;

    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (int ic = 0; ic < args.ne11; ic += KEYS) {
        const int mine = ic + 8*sg;
        bool any = true, some = false; // keys that aren't masked, keys that are
        if (FC_nv_fa_has_mask) {
            const char b0 = blk[ic/64], b1 = KEYS > 64 && ic + 64 < args.ne11 ? blk[ic/64 + 1] : b0;
            any = b0 != 0 || b1 != 0;
            some = b0 != 2 || b1 != 2;
        }
        if (!any) {
            continue;
        }
        const bool in = KEYS <= 64 || mine < args.ne11; // the cache's length is a multiple of 64

        // s = K*Q^T: key mine + 2*n + h
        float4 s[2] = { 0.0f, 0.0f };
        {
            device const char * k0 = k + (in ? mine + r : 0)*args.nb11;
            device const char * k1 = k0 + (in ? 4*args.nb11 : 0);
            for (short p = 0; p < DK/16; p++) {
                const half4 a = as_type<half4>(uint2(*(device const uint *) (k0 + 32*p), *(device const uint *) (k1 + 32*p)));
                const uint4 b0 = sq[2*p*32 + l], b1 = sq[(2*p + 1)*32 + l];
                s[0] = windfall_matmul8x16(s[0], a, as_type<half4>(b0.xy), as_type<half4>(b0.zw));
                s[1] = windfall_matmul8x16(s[1], a, as_type<half4>(b1.xy), as_type<half4>(b1.zw));
            }
        }
        s[0] *= args.scale;
        s[1] *= args.scale;
        if (some) {
#define XA_MASK1(g, n) s[g][n] += *(device const half *) (mask + min(16*g + c, args.ne01 - 1 - iq1)*args.nb31 + (in ? mine + 2*n + h : 0)*2);
#define XA_MASK(n) XA_MASK1(0, n) XA_MASK1(1, n)
            NV_EACH4(XA_MASK)
        }
        if (!in) {
            s[0] = s[1] = -FLT_MAX;
        }

        // softmax so far: each new maximum scales what is there down
        sm[sg*32 + l] = float2(max(max(s[0].x, s[0].y), max(s[0].z, s[0].w)), max(max(s[1].x, s[1].y), max(s[1].z, s[1].w)));
        threadgroup_barrier(mem_flags::mem_threadgroup);
        float2 m = M;
        for (short g = 0; g < NSG; g++) {
            m = max(m, max(sm[g*32 + c], sm[g*32 + c + 16]));
        }
        const float2 ms = exp(M - m);
        M = m;
        s[0] = exp(s[0] - m.x);
        s[1] = exp(s[1] - m.y);
        S = S*ms + float2(s[0].x + s[0].y + s[0].z + s[0].w, s[1].x + s[1].y + s[1].z + s[1].w);
        sw[(2*sg)*32 + l]     = as_type<uint2>(half4(s[0]));
        sw[(2*sg + 1)*32 + l] = as_type<uint2>(half4(s[1]));
#define XA_RESCALE(i, g) o[i][g] *= ms[g];
        XA_EACH(XA_RESCALE)
        threadgroup_barrier(mem_flags::mem_threadgroup);

        // o += V^T*s
        device const char * vt = v + (ic + u/4*8 + u/2%2*4 + u%2)*args.nb21;
        for (short p = 0; p < NSG/2; p++) { // 16 keys
            const bool there = KEYS <= 64 || ic + 16*p < args.ne11;
            device const char * v0 = vt + (there ? 16*p : 0)*args.nb21, * v1 = v0 + 2*args.nb21;
#define XA_V(d, i) *(device const half *) (d + 2*(i))
            const half4 a0 = half4(XA_V(v0, 0), XA_V(v1, 0), XA_V(v0, 4),  XA_V(v1, 4));
            const half4 a1 = half4(XA_V(v0, 8), XA_V(v1, 8), XA_V(v0, 12), XA_V(v1, 12));
            threadgroup const uint2 * w = sw + 4*p*32 + l;
#define XA_VALUES(g) { const half4 b0 = as_type<half4>(w[32*g]), b1 = as_type<half4>(w[64 + 32*g]); \
                o[0][g] = windfall_matmul8x16(o[0][g], a0, b0, b1); \
                o[1][g] = windfall_matmul8x16(o[1][g], a1, b0, b1); }
            XA_VALUES(0)
            XA_VALUES(1)
        }
    }

    threadgroup_barrier(mem_flags::mem_threadgroup);
    sm[sg*32 + l] = S;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    S = 0.0f;
    for (short g = 0; g < NSG; g++) {
        S += sm[g*32 + c] + sm[g*32 + c + 16];
    }
    S = select(1.0f/S, float2(0.0f), S == 0.0f);
    device float * d = (device float *) dst + ((ulong) iq3*args.ne2*args.ne1 + iq2)*DK + 16*sg + h;
#define XA_STORE1(i, g, n) e[8*i + 2*n] = o[i][g][n]*S[g];
#define XA_STORE(g) { const int row = iq1 + 16*g + c; if (row < args.ne01) { device float * e = d + (ulong) row*args.ne1*DK; \
        XA_STORE1(0, g, 0) XA_STORE1(0, g, 1) XA_STORE1(0, g, 2) XA_STORE1(0, g, 3) \
        XA_STORE1(1, g, 0) XA_STORE1(1, g, 1) XA_STORE1(1, g, 2) XA_STORE1(1, g, 3) } }
    XA_STORE(0)
    XA_STORE(1)
}

typedef decltype(kernel_flash_attn_ext_xmx<64>) flash_attn_ext_xmx_t;
template [[host_name("kernel_flash_attn_ext_windfall_xmx_f16_dk64_dv64")]]   kernel flash_attn_ext_xmx_t kernel_flash_attn_ext_xmx<64>;
template [[host_name("kernel_flash_attn_ext_windfall_xmx_f16_dk128_dv128")]] kernel flash_attn_ext_xmx_t kernel_flash_attn_ext_xmx<128>;
template [[host_name("kernel_flash_attn_ext_windfall_xmx_f16_dk256_dv256")]] kernel flash_attn_ext_xmx_t kernel_flash_attn_ext_xmx<256>;

typedef decltype(kernel_mul_mm_hmma<nv_weights_q4_K>) mul_mm_hmma_t;
typedef decltype(kernel_mul_mm_id_xmx<xmx_weights_q4_K>) mul_mm_id_xmx_t;
#define HMMA_KERNEL(type, ...) \
template [[host_name("kernel_mul_mm_windfall_" #type "_f32")]] kernel mul_mm_hmma_t kernel_mul_mm_hmma<__VA_ARGS__>;
#define XMX_KERNELS(type, ...) \
template [[host_name("kernel_mul_mm_windfall_xmx_" #type "_f32")]] kernel mul_mm_hmma_t kernel_mul_mm_xmx<__VA_ARGS__>; \
template [[host_name("kernel_mul_mm_id_windfall_xmx_" #type "_f32")]] kernel mul_mm_id_xmx_t kernel_mul_mm_id_xmx<__VA_ARGS__>;
#define NV_KERNELS(type, nl) \
HMMA_KERNEL(type, nv_weights<block_##type, nl, dequantize_##type>) \
XMX_KERNELS(type, xmx_weights<nv_weights<block_##type, nl, dequantize_##type>>)
NV_KERNELS(q1_0, 8)
NV_KERNELS(q2_0, 4)
NV_KERNELS(q4_0, 2)
NV_KERNELS(q4_1, 2)
NV_KERNELS(q5_0, 2)
NV_KERNELS(q5_1, 2)
NV_KERNELS(mxfp4, 2)
NV_KERNELS(q2_K, QK_NL)
NV_KERNELS(q3_K, QK_NL)
NV_KERNELS(iq1_s, QK_NL)
NV_KERNELS(iq1_m, QK_NL)
NV_KERNELS(tq2_0, QK_NL)
HMMA_KERNEL(iq2_xxs, nv_weights<block_iq2_xxs, QK_NL, dequantize_iq2_xxs>)
XMX_KERNELS(iq2_xxs, xmx_weights_iq2_xxs)
HMMA_KERNEL(iq2_xs, nv_weights<block_iq2_xs, QK_NL, dequantize_iq2_xs>)
XMX_KERNELS(iq2_xs, xmx_weights_iq2_xs)
HMMA_KERNEL(iq2_s, nv_weights<block_iq2_s, QK_NL, dequantize_iq2_s>)
XMX_KERNELS(iq2_s, xmx_weights_iq2_s)
HMMA_KERNEL(iq3_xxs, nv_weights<block_iq3_xxs, QK_NL, dequantize_iq3_xxs>)
XMX_KERNELS(iq3_xxs, xmx_weights_iq3_xxs)
HMMA_KERNEL(iq3_s, nv_weights<block_iq3_s, QK_NL, dequantize_iq3_s>)
XMX_KERNELS(iq3_s, xmx_weights_iq3_s)
HMMA_KERNEL(q4_K, nv_weights_q4_K)
XMX_KERNELS(q4_K, xmx_weights_q4_K)
HMMA_KERNEL(q5_K, nv_weights_q5_K)
XMX_KERNELS(q5_K, xmx_weights_q5_K)
HMMA_KERNEL(iq4_nl, nv_weights_iq4_nl)
XMX_KERNELS(iq4_nl, xmx_weights_iq4_nl)
HMMA_KERNEL(iq4_xs, nv_weights_iq4_xs)
XMX_KERNELS(iq4_xs, xmx_weights_iq4_xs)
HMMA_KERNEL(q6_K, nv_weights_q6_K)
XMX_KERNELS(q6_K, xmx_weights_q6_K)
HMMA_KERNEL(q8_0, nv_weights_q8_0)
XMX_KERNELS(q8_0, xmx_weights_q8_0)

// Matrix times vector for SIMD-groups of 32, with 16-bit floats, two at a time: weights become them without a conversion, as
// above. q4_K's keep the exponent's 16 on top, and the vector's sum says how much of the result that is. The vector is NV_SHRINK
// times smaller, so that the sums don't overflow.
#define NV_SHRINK 16.0f

// 4*n values of the vector: fetch reads them, get makes them 16-bit floats, in the pairs 0 and 2, 1 and 3, 4 and 6 and so on
template<int n>
struct nv_values {
    float4 f[n];
    half2 v[2*n];
    float sum;
    void fetch(device const float4 * p) {
#define NV_FETCHV(i) if (i < n) { f[i%n] = p[i]; }
        NV_EACH4(NV_FETCHV)
    }
    // zero: a 0 that the compiler doesn't know. It keeps two values together in a register, or it would work with each alone.
    void get(uint zero) {
        sum = 0.0f;
#define NV_GETV(i) if (i < n) { \
            const float4 f4 = f[i%n], a = f4*(1.0f/NV_SHRINK); \
            v[2*(i%n)]     = as_type<half2>(as_type<uint>(half2(half(a.x), half(a.z))) | zero); \
            v[2*(i%n) + 1] = as_type<half2>(as_type<uint>(half2(half(a.y), half(a.w))) | zero); \
            sum += f4.x + f4.y + f4.z + f4.w; }
        NV_EACH4(NV_GETV)
    }
    static bool can_load() { return false; }
    void load(threadgroup const uint4 *, threadgroup const float2 *, int) {} // nv_bytes only
};

// Blocks of 210 and 34 bytes start at any even address, and 8 bytes from there would be 4 loads. So a thread reads the one or
// two aligned 8 bytes that they are in: skip (0, 2, 4 or 6) is where they start, p that many bytes before them.
// The card also spends time on every 128 bytes that a load touches, so neighboring threads should read neighboring bytes.
struct nv_8bytes {
    uint2 a, b;
    void fetch(device const char * p, uint skip) {
        a = *(device const uint2 *) p;
        b = *(device const uint2 *) (p + (skip ? 8 : 0));
    }
    uint2 get(uint skip) const {
        const bool odd = skip & 4;
        const uint x = odd ? a.y : a.x, y = odd ? b.x : a.y, z = odd ? b.y : b.x;
        const uint shift = 8*(skip & 2);
        return uint2(uint(as_type<ulong>(uint2(x, y)) >> shift), uint(as_type<ulong>(uint2(y, z)) >> shift));
    }
};

// A thread's weights of one row: fetch reads them, dot multiplies them with the vector's. A SIMD-group takes blocks blocks at a
// time, of which each thread has vectors pieces of the vector, apart float4s from each other.
#define NV_DOT(r, i, x) r = fma(as_type<half2>(x), y.v[i], r);
static inline float nv_total(half2 r) { return float(r.x) + float(r.y); }

struct nv_row_q4_K { // 144 bytes for 256 weights, each 32 have their own scale and offset. 64 of them, 32 threads for 4 blocks.
    enum { rows = 4, bytes = 144, weights = 256, vectors = 2, apart = 8, blocks = 4, together = 1 };
    typedef nv_values<4> values;
    static int first(int part) { return 16*(part/2) + 4*(part%2); } // float4 of the vector
    static uint skip(int block, int part) { return 0; }
    uint4 w, h;
    void fetch(device const char * x, int part, uint skip) {
        device const uint4 * p = (device const uint4 *) x;
        w = p[1 + part], h = p[0];
    }
    float dot(int part, uint skip, thread const values * y2) const {
        half2 r0 = 0.0f, r1 = 0.0f;
        {
            thread const values & y = y2[0];
#define NV_LOW4(i)  NV_DOT(r0, (2*i), ((w[i] << 6) & 0x03c003c0u) | 0x4c004c00u) NV_DOT(r0, (2*i + 1), ((w[i] >> 2) & 0x03c003c0u) | 0x4c004c00u)
            NV_EACH4(NV_LOW4)
        }
        {
            thread const values & y = y2[1];
#define NV_HIGH4(i) NV_DOT(r1, (2*i), ((w[i] << 2) & 0x03c003c0u) | 0x4c004c00u) NV_DOT(r1, (2*i + 1), ((w[i] >> 6) & 0x03c003c0u) | 0x4c004c00u)
            NV_EACH4(NV_HIGH4)
        }
        const uint shift = part & 2 ? 16 : 0, high = part < 4 ? 0 : 2, mask = part < 4 ? 0x3f3f : 0x3030, low = part < 4 ? 0 : 0x0f0f;
        const uint c = h.w >> shift;
        const uint sc = ((h.y >> shift >> high) & mask) | (c & low), mn = ((h.z >> shift >> high) & mask) | ((c >> 4) & low);
        const float2 dm = float2(as_type<half2>(h.x));
        const float s0 = y2[0].sum, s1 = y2[1].sum;
        return dm.x*(float(sc & 0xff)*(NV_SHRINK*nv_total(r0) - 16.0f*s0) + float((sc >> 8) & 0xff)*(NV_SHRINK*nv_total(r1) - 16.0f*s1))
             - dm.y*(float(mn & 0xff)*s0 + float((mn >> 8) & 0xff)*s1);
    }
};

// n words with 4 bits of weights i and i + 16 in byte i
#define NV_DOTIQ4(r, i, x) r = fma(nv_iq4(x), y.v[i], r);
#define NV_LOWIQ4(i)  NV_DOTIQ4(r, (2*i), w[i] << 6) NV_DOTIQ4(r, (2*i + 1), w[i] >> 2)
#define NV_HIGHIQ4(i) NV_DOTIQ4(r, (2*i), w[i] << 2) NV_DOTIQ4(r, (2*i + 1), w[i] >> 6)

struct nv_row_iq4_xs { // 136 bytes for 256 weights, each 32 have their own scale. 32 of them, 32 threads for 4 blocks.
    enum { rows = 4, bytes = 136, weights = 256, vectors = 2, apart = 4, blocks = 4, together = 2 };
    typedef nv_values<4> values;
    static int first(int part) { return 8*part; }
    static uint skip(int block, int part) { return 0; }
    uint4 w;
    uint2 h;
    void fetch(device const char * x, int part, uint skip) {
        device const uint2 * p = (device const uint2 *) x;
        h = p[0], w = uint4(p[1 + 2*part], p[2 + 2*part]);
    }
    float dot(int part, uint skip, thread const values * y2) const {
        half2 r = 0.0f;
        { thread const values & y = y2[0]; NV_EACH4(NV_LOWIQ4) }
        { thread const values & y = y2[1]; NV_EACH4(NV_HIGHIQ4) }
        return nv_iq4_xs_scale(h, part)*NV_SHRINK*nv_total(r);
    }
};

struct nv_row_iq4_nl { // 18 bytes for 32 weights. 16 of them, 32 threads for 16 blocks.
    enum { rows = 4, bytes = 18, weights = 32, vectors = 2, apart = 4, blocks = 16, together = 2 };
    typedef nv_values<2> values;
    static int first(int part) { return 2*part; }
    static uint skip(int block, int part) { return (18*block + 2)%8; }
    nv_8bytes b;
    half d;
    void fetch(device const char * x, int part, uint skip) {
        b.fetch(x + 2 - skip + 8*part, skip);
        d = *(device const half *) x;
    }
    float dot(int part, uint skip, thread const values * y2) const {
        const uint2 w = b.get(skip);
        half2 r = 0.0f;
        { thread const values & y = y2[0]; NV_EACH2(NV_LOWIQ4) }
        { thread const values & y = y2[1]; NV_EACH2(NV_HIGHIQ4) }
        return float(d)*NV_SHRINK*nv_total(r);
    }
};

struct nv_row_q6_K { // 210 bytes for 256 weights, each 16 have their own scale. 32 of them, 32 threads for 4 blocks.
    enum { rows = 4, bytes = 210, weights = 256, vectors = 4, apart = 8, blocks = 4, together = 1 };
    typedef nv_values<2> values;
    static int first(int part) { return 32*(part/4) + 2*(part%4); }
    static uint skip(int block, int part) { return (210*block)%8; }
    nv_8bytes l, m, h, s;
    half d;
    void fetch(device const char * x, int part, uint skip) {
        device const char * p = x - skip, * q = p + 64*(part/4) + 8*(part%4);
        l.fetch(q, skip);
        m.fetch(q + 32, skip);
        h.fetch(q + 128 - 32*(part/4), skip);
        s.fetch(p + 192 + 8*(part/4), skip);
        d = *(device const half *) (x + 208);
    }
    float dot(int part, uint skip, thread const values * y4) const {
        const uint2 lw = l.get(skip), mw = m.get(skip), hw = h.get(skip), sc = s.get(skip) >> 8*(part%4/2); // its bytes 0 and 2
        float r[4];
        // 64 + 32 + q, and minus 96, which is exact
#define NV_DOT6(i, b) s2 = fma(as_type<half2>(((b) & 0x03f003f0u) | 0x54005400u) - NV_HALF2(96.0f), y.v[i], s2);
#define NV_WORD6(i, f) { const uint t = f(i); NV_DOT6((2*i), t << 4) NV_DOT6((2*i + 1), t >> 4) }
#define NV_BITS(l, h) (((l) & 0x0f0f0f0fu) | ((h) & 0x30303030u))
#define NV_T0(i) NV_BITS(lw[i], hw[i] << 4)
#define NV_T1(i) NV_BITS(mw[i], hw[i] << 2)
#define NV_T2(i) NV_BITS(lw[i] >> 4, hw[i])
#define NV_T3(i) NV_BITS(mw[i] >> 4, hw[i] >> 2)
#define NV_PART6(n) { thread const values & y = y4[n]; half2 s2 = 0.0f; NV_WORD6(0, NV_T##n) NV_WORD6(1, NV_T##n) r[n] = NV_SHRINK*nv_total(s2); }
        NV_EACH4(NV_PART6)
        return float(d)*(float((char) (sc.x & 0xff))*r[0] + float((char) ((sc.x >> 16) & 0xff))*r[1]
             + float((char) (sc.y & 0xff))*r[2] + float((char) ((sc.y >> 16) & 0xff))*r[3]);
    }
};

struct nv_row_q8_0 { // 34 bytes for 32 weights. 8 of them, 32 threads for 8 blocks.
    enum { rows = 8, bytes = 34, weights = 32, vectors = 1, apart = 0, blocks = 8, together = 1 };
    typedef nv_values<2> values;
    static int first(int part) { return 2*part; }
    static uint skip(int block, int part) { return (34*block + 2)%8; }
    nv_8bytes w;
    half d;
    void fetch(device const char * x, int part, uint skip) {
        w.fetch(x + 2 - skip + 8*part, skip);
        d = *(device const half *) x;
    }
    float dot(int part, uint skip, thread const values * y1) const {
        thread const values & y = y1[0];
        const uint2 v = w.get(skip);
        half2 r = 0.0f;
        // 256 + 128 + q, and minus 384, which is exact
#define NV_DOT8(i, b) r = fma(as_type<half2>((((b) & 0x03fc03fcu) ^ 0x02000200u) | 0x5c005c00u) - NV_HALF2(384.0f), y.v[i], r);
#define NV_WORD8(i) NV_DOT8((2*i), v[i] << 2) NV_DOT8((2*i + 1), v[i] >> 6)
        NV_EACH2(NV_WORD8)
        return float(d)*NV_SHRINK*nv_total(r);
    }
};

// For Intel's cards, whose dot product of 4 pairs of bytes is one instruction: as llama.cpp does on CPUs, the vector is rounded to
// 8 bits. Each thread's 16 or 8 values have their own scale, the largest becomes 127. Weights stay the integers that they are.
// used: else the compiler drops an argument that is always the same. windfall_dot4(): sum plus a's unsigned bytes times b's signed ones. windfall_dot4s(): a's are signed too
__attribute__((noinline, used)) int windfall_dot4(int sum, uint a, uint b) {
    const int4 p = int4(as_type<uchar4>(a))*int4(as_type<char4>(b));
    return sum + p.x + p.y + p.z + p.w;
}
__attribute__((noinline, used)) int windfall_dot4s(int sum, uint a, uint b) {
    const int4 p = int4(as_type<char4>(a))*int4(as_type<char4>(b));
    return sum + p.x + p.y + p.z + p.w;
}

// As nv_values: 4*n values of the vector, in their own order
template<int n>
struct nv_bytes {
    float4 f[n];
    uint v[n];
    float unit;
    int sum;
    void fetch(device const float4 * p) {
        NV_EACH4(NV_FETCHV)
    }
    void get(uint) {
        float4 most = 0.0f;
#define NV_MOST(i) if (i < n) { most = max(most, abs(f[i%n])); }
        NV_EACH4(NV_MOST)
        const float2 m2 = max(most.xy, most.zw);
        const float m = max(m2.x, m2.y), scale = m > 0.0f ? 127.0f/m : 0.0f;
        unit = m*(1.0f/127.0f);
        sum = 0;
        // added to 1.5*2^23, a float's last 8 bits are the rounded value
#define NV_GETB(i) if (i < n) { \
            const uint4 b = as_type<uint4>(fma(f[i%n], float4(scale), float4(12582912.0f))); \
            v[i%n] = ((b.x & 255) | ((b.y & 255) << 8)) | (((b.z & 255) | (b.w << 8)) << 16); \
            sum = windfall_dot4(sum, 0x01010101, v[i%n]); }
        NV_EACH4(NV_GETB)
    }
    static bool can_load() { return true; }
    // from threadgroup memory, where the SIMD-groups have put them for each other. at: the first value's place, in float4s
    void load(threadgroup const uint4 * words, threadgroup const float2 * sums, int at) {
        const float2 s = sums[at/4];
        unit = s.x;
        if (n == 4) {
            const uint4 w = words[at/4];
#define NV_LOADB(i) if (i < n) { v[i%n] = w[i]; }
            NV_EACH4(NV_LOADB)
            sum = as_type<int>(s.y);
        } else {
            const uint2 w = ((threadgroup const uint2 *) words)[at/2];
            v[0] = w.x, v[1%n] = w.y;
            sum = windfall_dot4(windfall_dot4(0, 0x01010101, w.x), 0x01010101, w.y);
        }
    }
};
// The scales and offsets of a part's two times 32 weights (h: a block's first 16 bytes), applied to their sums with the vector
static inline float nv_total_K(uint4 h, int part, int r0, int r1, thread const nv_bytes<4> * y2) {
    const uint shift = part & 2 ? 16 : 0, high = part < 4 ? 0 : 2, mask = part < 4 ? 0x3f3f : 0x3030, low = part < 4 ? 0 : 0x0f0f;
    const uint c = h.w >> shift;
    const uint sc = ((h.y >> shift >> high) & mask) | (c & low), mn = ((h.z >> shift >> high) & mask) | ((c >> 4) & low);
    const float2 dm = float2(as_type<half2>(h.x));
    const float2 d = float2(y2[0].unit, y2[1].unit)*float2(int2(sc & 0xff, sc >> 8)*int2(r0, r1));
    const float2 m = float2(y2[0].unit, y2[1].unit)*float2(int2(mn & 0xff, mn >> 8)*int2(y2[0].sum, y2[1].sum));
    return dm.x*(d.x + d.y) - dm.y*(m.x + m.y);
}

struct nv_row8_q4_K { // as nv_row_q4_K
    enum { rows = 4, bytes = 144, weights = 256, vectors = 2, apart = 8, blocks = 4, together = 4 };
    typedef nv_bytes<4> values;
    static int first(int part) { return 16*(part/2) + 4*(part%2); }
    static uint skip(int block, int part) { return 0; }
    uint4 w, h;
    void fetch(device const char * x, int part, uint skip) {
        device const uint4 * p = (device const uint4 *) x;
        w = p[1 + part], h = p[0];
    }
    float dot(int part, uint skip, thread const values * y2) const {
        int r0 = 0, r1 = 0;
#define NV_BYTES4 0x0f0f0f0fu
#define NV_ROW4(i) r0 = windfall_dot4(r0, w[i] & NV_BYTES4, y2[0].v[i]), r1 = windfall_dot4(r1, (w[i] >> 4) & NV_BYTES4, y2[1].v[i]);
        NV_EACH4(NV_ROW4)
        return nv_total_K(h, part, r0, r1, y2);
    }
};

struct nv_row8_q5_K { // 176 bytes for 256 weights: as q4_K, with a fifth bit of each weight elsewhere
    enum { rows = 4, bytes = 176, weights = 256, vectors = 2, apart = 8, blocks = 4, together = 2 };
    typedef nv_bytes<4> values;
    static int first(int part) { return 16*(part/2) + 4*(part%2); }
    static uint skip(int block, int part) { return 0; }
    uint4 w, t, h;
    void fetch(device const char * x, int part, uint skip) {
        device const uint4 * p = (device const uint4 *) x;
        w = p[3 + part], t = p[1 + part%2], h = p[0];
    }
    float dot(int part, uint skip, thread const values * y2) const {
        int r0 = 0, r1 = 0;
        const uint down = part & 6;
#define NV_ROW5(i) { const uint b = (t[i] >> down) << 4; \
            r0 = windfall_dot4(r0, (w[i] & NV_BYTES4) | (b & 0x10101010u), y2[0].v[i]); \
            r1 = windfall_dot4(r1, ((w[i] >> 4) & NV_BYTES4) | ((b >> 1) & 0x10101010u), y2[1].v[i]); }
        NV_EACH4(NV_ROW5)
        return nv_total_K(h, part, r0, r1, y2);
    }
};

struct nv_row8_q6_K { // as nv_row_q6_K
    enum { rows = 4, bytes = 210, weights = 256, vectors = 4, apart = 8, blocks = 4, together = 1 };
    typedef nv_bytes<2> values;
    static int first(int part) { return 32*(part/4) + 2*(part%4); }
    static uint skip(int block, int part) { return (210*block)%8; }
    nv_8bytes l, m, h, s;
    half d;
    void fetch(device const char * x, int part, uint skip) {
        device const char * p = x - skip, * q = p + 64*(part/4) + 8*(part%4);
        l.fetch(q, skip);
        m.fetch(q + 32, skip);
        h.fetch(q + 128 - 32*(part/4), skip);
        s.fetch(p + 192 + 8*(part/4), skip);
        d = *(device const half *) (x + 208);
    }
    float dot(int part, uint skip, thread const values * y4) const {
        const uint2 lw = l.get(skip), mw = m.get(skip), hw = h.get(skip);
        const uint2 sc = s.get(skip) >> 8*(part%4/2); // its bytes 0 and 2
        int4 r = 0; // of 32 + q
#define NV_ROW6(i) r.x = windfall_dot4(r.x, NV_T0(i), y4[0].v[i]), r.y = windfall_dot4(r.y, NV_T1(i), y4[1].v[i]), \
                   r.z = windfall_dot4(r.z, NV_T2(i), y4[2].v[i]), r.w = windfall_dot4(r.w, NV_T3(i), y4[3].v[i]);
        NV_EACH2(NV_ROW6)
        const int4 k = int4(int2(sc << 24) >> 24, int2(sc << 8) >> 24).xzyw;
        const float4 f = float4(k*(r - 32*int4(y4[0].sum, y4[1].sum, y4[2].sum, y4[3].sum)))*float4(y4[0].unit, y4[1].unit, y4[2].unit, y4[3].unit);
        return float(d)*(f.x + f.y + f.z + f.w);
    }
};

struct nv_row8_q8_0 { // as nv_row_q8_0
    enum { rows = 4, bytes = 34, weights = 32, vectors = 1, apart = 0, blocks = 8, together = 4 };
    typedef nv_bytes<2> values;
    static int first(int part) { return 2*part; }
    static uint skip(int block, int part) { return (34*block + 2)%8; }
    nv_8bytes w;
    half d;
    void fetch(device const char * x, int part, uint skip) {
        w.fetch(x + 2 - skip + 8*part, skip);
        d = *(device const half *) x;
    }
    float dot(int part, uint skip, thread const values * y1) const {
        const uint2 v = w.get(skip);
        return float(d)*y1[0].unit*float(windfall_dot4s(windfall_dot4s(0, v.x, y1[0].v[0]), v.y, y1[0].v[1]));
    }
};

// Adds up each row over the threads, of which those with the same l%n get row l%n. n: rows, 4 or 8. halved: threads 16 to 31 have
// rows of their own
template<int n, bool halved = false>
static inline float nv_reduce(thread float * sum, int l) {
#define NV_HALVE(i, m) sum[i] = (l & m ? sum[(i + m)%n] : sum[i]) + simd_shuffle_xor(l & m ? sum[i] : sum[(i + m)%n], m);
#define NV_HALVE4(i) NV_HALVE(i, 4)
#define NV_HALVE2(i) NV_HALVE(i, 2)
    if (n == 8) {
        NV_EACH4(NV_HALVE4)
    }
    NV_EACH2(NV_HALVE2)
    NV_HALVE(0, 1)
    float s = sum[0];
    if (n == 4) {
        s += simd_shuffle_xor(s, 4);
    }
    s += simd_shuffle_xor(s, 8);
    return halved ? s : s + simd_shuffle_xor(s, 16);
}
template<int n>
static inline void nv_store(thread float * sum, int l, int first_row, int rows, device float * dst) {
    const float s = nv_reduce<n>(sum, l);
    if (l < n && first_row + l < rows) {
        dst[first_row + l] = s;
    }
}

constant short FC_nv_nsg  [[function_constant(FC_MUL_MV + 0)]];
constant short FC_nv_ne12 [[function_constant(FC_MUL_MV + 2)]];
constant short FC_nv_r2   [[function_constant(FC_MUL_MV + 3)]];
constant short FC_nv_r3   [[function_constant(FC_MUL_MV + 4)]];
constant bool  FC_nv_split [[function_constant(FC_MUL_MV + 5)]]; // a threadgroup's SIMD-groups share the columns of the same rows

// steps: 0 is for Intel's cards, whose kernels can also split the columns, so that a matrix with few rows still fills the card: there where a thread has room for 64 words: the vector first, then a few rows at a time
// wide: the threadgroup's SIMD-groups share its rows, each with a piece of their length. Otherwise a matrix of few but long rows
// keeps little of the card busy: with 260 rows of 8192 weights, 33 SIMD-groups would wait for memory 32 times, one after another.
#define NV_MAX_NSG 16
template<typename row_t, int steps, bool wide>
kernel void kernel_mul_mv_windfall(
        constant ggml_metal_kargs_mul_mv & args,
        device const char * src0,
        device const char * src1,
        device       char * dst,
        threadgroup  char * shmem [[threadgroup(0)]],
        uint3  tgpig[[threadgroup_position_in_grid]],
        ushort tiisg[[thread_index_in_simdgroup]],
        ushort sgitg[[simdgroup_index_in_threadgroup]]) {
    const bool split = steps == 0 && FC_nv_split;
    const int l = tiisg, r1 = tgpig.y, im = tgpig.z, first_row = (wide || split ? tgpig.x : tgpig.x*FC_nv_nsg + sgitg)*row_t::rows;
    const uint i12 = im%FC_nv_ne12, i13 = im/FC_nv_ne12;
    const int parts = 32/row_t::blocks, part = l%parts, ib = l/parts, all = args.ne00/row_t::weights;
    // a piece is a multiple of 8 blocks, so that it starts at a multiple of 8 bytes
    const int piece = wide ? (all/8 + FC_nv_nsg - 1)/FC_nv_nsg*8 : all, start = wide ? sgitg*piece : 0, nb = min(piece, all - start);
    device const char * x0 = src0 + (ulong) first_row*args.nb01 + (i12/FC_nv_r2)*args.nb02 + (i13/FC_nv_r3)*args.nb03 + row_t::bytes*(start + ib);
    device const float4 * y0 = (device const float4 *) (src1 + r1*args.nb11 + i12*args.nb12 + i13*args.nb13)
        + row_t::weights/4*(start + ib) + row_t::first(part);
    const uint row = args.nb01, skip = row_t::skip(ib, part); // the same for all rows and steps, as their sizes are multiples of 8
    float sum[row_t::rows];
#define NV_ROW(X, r) if (r < row_t::rows) { X((r%row_t::rows)) }
#define NV_ALLROWS(X) NV_ROW(X, 0) NV_ROW(X, 1) NV_ROW(X, 2) NV_ROW(X, 3) NV_ROW(X, 4) NV_ROW(X, 5) NV_ROW(X, 6) NV_ROW(X, 7)
#define NV_SUM0(r) sum[r] = 0.0f;
    NV_ALLROWS(NV_SUM0)

    if (steps == 0) {
#define NV_SHARED(i) if (i < row_t::vectors) { yc[i%row_t::vectors].load(words, sums, row_t::weights/4*(ib + at) + row_t::first(part) + row_t::apart*i); }
#define NV_VALUES(i) if (i < row_t::vectors) { yc[i%row_t::vectors].fetch(y + row_t::apart*i); yc[i%row_t::vectors].get(l >> 5); }
#define NV_GETROW(r, i) if (i < row_t::together) { xc[i%row_t::together].fetch(x + (r + i)*row, part, skip); }
#define NV_DOTROW(r, i) if (i < row_t::together) { sum[(r + i)%row_t::rows] += xc[i%row_t::together].dot(part, skip, yc); }
#define NV_EACH4R(X, r) X(r, 0) X(r, 1) X(r, 2) X(r, 3)
#define NV_TOGETHER(r) if (r < row_t::rows && r%row_t::together == 0) { row_t xc[row_t::together]; NV_EACH4R(NV_GETROW, r) NV_EACH4R(NV_DOTROW, r) }
        // More than 2 SIMD-groups round the vector together, 16 values in each thread, into threadgroup memory: 3/2 of its size in bytes
        const bool shared = !split && FC_nv_nsg > 2 && row_t::values::can_load();
        threadgroup uint4 * words = (threadgroup uint4 *) shmem;
        threadgroup float2 * sums = (threadgroup float2 *) (shmem + args.ne00);
        if (shared) {
            device const float4 * y = (device const float4 *) (src1 + r1*args.nb11 + i12*args.nb12 + i13*args.nb13);
            for (int i = sgitg*32 + l; i < args.ne00/16; i += FC_nv_nsg*32) {
                nv_bytes<4> b;
                b.fetch(y + 4*i);
                b.get(0);
                words[i] = uint4(b.v[0], b.v[1], b.v[2], b.v[3]);
                sums[i] = float2(b.unit, as_type<float>(b.sum));
            }
            threadgroup_barrier(mem_flags::mem_threadgroup);
        }
        const int each = (nb + row_t::blocks*FC_nv_nsg - 1)/(row_t::blocks*FC_nv_nsg)*row_t::blocks;
        const int end = split ? min(nb, (sgitg + 1)*each) : nb;
        for (int at = split ? sgitg*each : 0; ib + at < end; at += row_t::blocks) {
            device const char * x = x0 + row_t::bytes*at;
            device const float4 * y = y0 + row_t::weights/4*at;
            typename row_t::values yc[row_t::vectors];
            if (shared) {
                NV_EACH4(NV_SHARED)
            } else {
                NV_EACH4(NV_VALUES)
            }
            NV_EACH8(NV_TOGETHER)
        }
        device float * d = (device float *) dst + (ulong) im*args.ne0*args.ne1 + (ulong) r1*args.ne0;
        if (split) {
            threadgroup float parts[NV_MAX_NSG*row_t::rows];
            const float s = nv_reduce<row_t::rows>(sum, l);
            if (l < row_t::rows) {
                parts[sgitg*row_t::rows + l] = s;
            }
            threadgroup_barrier(mem_flags::mem_threadgroup);
            if (sgitg == 0 && l < row_t::rows && first_row + l < args.ne01) {
                float t = 0.0f;
                for (int i = 0; i < FC_nv_nsg; i++) {
                    t += parts[i*row_t::rows + l];
                }
                d[first_row + l] = t;
            }
        } else {
            nv_store<row_t::rows>(sum, l, first_row, args.ne01, d);
        }
        return;
    }
    constexpr int ahead = steps ? steps : 1;

    // steps at once: the data of all of them is asked for before the first waits. A step beyond the row's end reads the first's.
#define NV_FETCHX(s, r) if (r < row_t::rows) { xc[s%ahead][r%row_t::rows].fetch(x + r*row, part, skip); }
#define NV_FETCHY(s, i) if (i < row_t::vectors) { yc[s%ahead][i%row_t::vectors].fetch(y + row_t::apart*i); }
#define NV_EACH4S(X, s) X(s, 0) X(s, 1) X(s, 2) X(s, 3)
#define NV_EACH8S(X, s) NV_EACH4S(X, s) X(s, 4) X(s, 5) X(s, 6) X(s, 7)
#define NV_FETCHSTEP(s) if (s < steps) { \
            const int more = row_t::blocks*s; \
            const bool in = s == 0 || ib + at + more < nb; \
            const int from = in ? at + more : at; \
            ok[s%ahead] = in; \
            device const char * x = x0 + row_t::bytes*from; \
            device const float4 * y = y0 + row_t::weights/4*from; \
            NV_EACH8S(NV_FETCHX, s) \
            NV_EACH4S(NV_FETCHY, s) }
#define NV_GETY(s, i) if (i < row_t::vectors) { yc[s%ahead][i%row_t::vectors].get(l >> 5); }
#define NV_ADDROW(s, r) if (r < row_t::rows) { \
            const float d = xc[s%ahead][r%row_t::rows].dot(part, skip, yc[s%ahead]); \
            sum[r%row_t::rows] += ok[s%ahead] ? d : 0.0f; }
#define NV_ADDSTEP(s) if (s < steps) { NV_EACH4S(NV_GETY, s) NV_EACH8S(NV_ADDROW, s) }
    for (int at = 0; ib + at < nb; at += row_t::blocks*ahead) {
        row_t xc[ahead][row_t::rows];
        typename row_t::values yc[ahead][row_t::vectors];
        bool ok[ahead];
        NV_EACH4(NV_FETCHSTEP)
        if (steps > 1) { // the compiler moves nothing across it
            simdgroup_barrier(mem_flags::mem_none);
        }
        NV_EACH4(NV_ADDSTEP)
    }
    float s = nv_reduce<row_t::rows>(sum, l);
    if (wide) {
        threadgroup float pieces[NV_MAX_NSG*row_t::rows];
        if (l < row_t::rows) {
            pieces[sgitg*row_t::rows + l] = s;
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
        if (sgitg == 0 && l < row_t::rows) {
            for (int g = 1; g < FC_nv_nsg; ++g) {
                s += pieces[g*row_t::rows + l];
            }
        }
    }
    if (l < row_t::rows && first_row + l < args.ne01 && (!wide || sgitg == 0)) {
        ((device float *) dst + (ulong) im*args.ne0*args.ne1 + (ulong) r1*args.ne0)[first_row + l] = s;
    }
}

typedef decltype(kernel_mul_mv_windfall<nv_row_q4_K, 1, false>) mul_mv_windfall_t;
#define NV_KERNEL(type, suffix, steps, wide) \
template [[host_name("kernel_mul_mv_" #type "_f32_windfall" suffix)]] kernel mul_mv_windfall_t kernel_mul_mv_windfall<nv_row_##type, steps, wide>;
NV_KERNEL(q4_K, "", 1, false)
NV_KERNEL(q6_K, "", 1, false)
NV_KERNEL(q8_0, "", 1, false)
NV_KERNEL(q8_0, "_x2", 2, false)
NV_KERNEL(q8_0, "_x4", 4, false)
NV_KERNEL(q8_0, "_wide", 1, true)
#define NV_KERNEL8(type) \
template [[host_name("kernel_mul_mv_" #type "_f32_windfall_xe")]] kernel mul_mv_windfall_t kernel_mul_mv_windfall<nv_row8_##type, 0, false>;
NV_KERNEL8(q4_K)
NV_KERNEL8(q5_K)
NV_KERNEL8(q6_K)
NV_KERNEL8(q8_0)
NV_KERNEL(iq4_xs, "_xe", 0, false)
NV_KERNEL(iq4_nl, "_xe", 0, false)
// The experts of a mixture with 2 and 3 bits per weight, one token at a time. Each 4 or 8 weights are an index into a table of
// small numbers, and a bit each for their signs. The stock kernels copy the table into threadgroup memory and read it byte by byte.

// 8 of the table's bytes times 8 values of the vector, whose signs the lowest 8 bits of s are
static inline half2 nv_dot_table(half2 r, uint2 g, uint s, half2 y0, half2 y1, half2 y2, half2 y3) {
#define NV_SIGNS(a, b) (((s << a) & 0x8000u) | ((s << b) & 0x80000000u))
#define NV_TABLE(b, y, signs) r = fma(as_type<half2>(as_type<uint>(as_type<half2>((((b) & 0x003f003fu) << 4) | 0x54005400u) - NV_HALF2(64.0f)) ^ signs), y, r);
    NV_TABLE(g.x,      y0, NV_SIGNS(15, 29))
    NV_TABLE(g.x >> 8, y1, NV_SIGNS(14, 28))
    NV_TABLE(g.y,      y2, NV_SIGNS(11, 25))
    NV_TABLE(g.y >> 8, y3, NV_SIGNS(10, 24))
    return r;
}
#define NV_TABLE8(r, g, s, y, i) r = nv_dot_table(r, g, s, y.v[4*(i)], y.v[4*(i) + 1], y.v[4*(i) + 2], y.v[4*(i) + 3]);

// the eighth sign makes the number of negative weights even
static inline uint nv_eighth(uint s) {
    s &= 127;
    return s | ((popcount(s) & 1) << 7);
}

static inline uint nv_4bytes(device const char * p) {
    device const ushort * q = (device const ushort *) p;
    return q[0] | (uint) q[1] << 16;
}

// 32 weights, number k of the block at x. low: the lowest 3 bits of x
struct nv_32_iq2_xxs {
    enum { bytes = 66 };
    uint2 w;
    half d;
    void fetch(device const char * x, int k, uint low) {
        const uint skip = (low + 2) % 8;
        nv_8bytes b;
        b.fetch(x + 2 + 8*k - skip, skip);
        w = b.get(skip);
        d = *(device const half *) x;
    }
    float dot(thread const nv_values<4> & a, thread const nv_values<4> & b) const {
        half2 r = 0.0f;
        NV_TABLE8(r, as_type<uint2>(iq2xxs_grid[w.x & 255]),         nv_eighth(w.y),       a, 0)
        NV_TABLE8(r, as_type<uint2>(iq2xxs_grid[(w.x >> 8) & 255]),  nv_eighth(w.y >> 7),  a, 1)
        NV_TABLE8(r, as_type<uint2>(iq2xxs_grid[(w.x >> 16) & 255]), nv_eighth(w.y >> 14), b, 0)
        NV_TABLE8(r, as_type<uint2>(iq2xxs_grid[w.x >> 24]),         nv_eighth(w.y >> 21), b, 1)
        return 0.25f*float(d)*(0.5f + float(w.y >> 28))*nv_total(r);
    }
};

struct nv_32_iq2_xs {
    enum { bytes = 74 };
    uint2 w;
    half d;
    uchar sc;
    void fetch(device const char * x, int k, uint low) {
        const uint skip = (low + 2) % 8;
        nv_8bytes b;
        b.fetch(x + 2 + 8*k - skip, skip);
        w  = b.get(skip);
        d  = *(device const half *) x;
        sc = *(device const uchar *) (x + 66 + k);
    }
    float dot(thread const nv_values<4> & a, thread const nv_values<4> & b) const {
        half2 r0 = 0.0f, r1 = 0.0f;
        NV_TABLE8(r0, as_type<uint2>(iq2xs_grid[w.x & 511]),         nv_eighth(w.x >> 9), a, 0)
        NV_TABLE8(r0, as_type<uint2>(iq2xs_grid[(w.x >> 16) & 511]), nv_eighth(w.x >> 25), a, 1)
        NV_TABLE8(r1, as_type<uint2>(iq2xs_grid[w.y & 511]),         nv_eighth(w.y >> 9), b, 0)
        NV_TABLE8(r1, as_type<uint2>(iq2xs_grid[(w.y >> 16) & 511]), nv_eighth(w.y >> 25), b, 1)
        return 0.25f*float(d)*((0.5f + float(sc & 15))*nv_total(r0) + (0.5f + float(sc >> 4))*nv_total(r1));
    }
};

struct nv_32_iq2_s {
    enum { bytes = 82 };
    uint q, s;
    half d;
    uchar qh, sc;
    void fetch(device const char * x, int k, uint low) {
        q  = nv_4bytes(x + 2 + 4*k);
        s  = nv_4bytes(x + 34 + 4*k);
        d  = *(device const half *) x;
        qh = *(device const uchar *) (x + 66 + k);
        sc = *(device const uchar *) (x + 74 + k);
    }
    float dot(thread const nv_values<4> & a, thread const nv_values<4> & b) const {
        const uint h = qh;
        half2 r0 = 0.0f, r1 = 0.0f;
        NV_TABLE8(r0, as_type<uint2>(iq2s_grid[(q & 255)         | ((h << 8) & 0x300)]), s,       a, 0)
        NV_TABLE8(r0, as_type<uint2>(iq2s_grid[((q >> 8) & 255)  | ((h << 6) & 0x300)]), s >> 8,  a, 1)
        NV_TABLE8(r1, as_type<uint2>(iq2s_grid[((q >> 16) & 255) | ((h << 4) & 0x300)]), s >> 16, b, 0)
        NV_TABLE8(r1, as_type<uint2>(iq2s_grid[(q >> 24)         | ((h << 2) & 0x300)]), s >> 24, b, 1)
        return 0.25f*float(d)*((0.5f + float(sc & 15))*nv_total(r0) + (0.5f + float(sc >> 4))*nv_total(r1));
    }
};

struct nv_32_iq3_xxs {
    enum { bytes = 98 };
    uint2 w;
    uint s;
    half d;
    void fetch(device const char * x, int k, uint low) {
        const uint skip = (low + 2) % 8;
        nv_8bytes b;
        b.fetch(x + 2 + 8*k - skip, skip);
        w = b.get(skip);
        s = nv_4bytes(x + 66 + 4*k);
        d = *(device const half *) x;
    }
    static uint2 table(uint t) { return uint2(iq3xxs_grid[t & 255], iq3xxs_grid[(t >> 8) & 255]); }
    float dot(thread const nv_values<4> & a, thread const nv_values<4> & b) const {
        half2 r = 0.0f;
        NV_TABLE8(r, table(w.x),       nv_eighth(s),       a, 0)
        NV_TABLE8(r, table(w.x >> 16), nv_eighth(s >> 7),  a, 1)
        NV_TABLE8(r, table(w.y),       nv_eighth(s >> 14), b, 0)
        NV_TABLE8(r, table(w.y >> 16), nv_eighth(s >> 21), b, 1)
        return 0.5f*float(d)*(0.5f + float(s >> 28))*nv_total(r);
    }
};

// Each thread takes 32 weights of 4 rows at a time. halved: rows of 512 weights, which are enough for half the threads, so the
// other half takes 4 more rows.
template<typename chunk_t, bool halved>
kernel void kernel_mul_mv_id_windfall(
        constant ggml_metal_kargs_mul_mv_id & args,
        device const char * src0,
        device const char * src1,
        device       char * dst,
        device const char * ids,
        uint3  tgpig[[threadgroup_position_in_grid]],
        ushort tiitg[[thread_index_in_threadgroup]],
        ushort tiisg[[thread_index_in_simdgroup]],
        ushort sgitg[[simdgroup_index_in_threadgroup]],
        ushort3 ntg[[threads_per_threadgroup]]) {
    const int i2 = tgpig.z/args.nei0, i1 = tgpig.z%args.nei0, l = tiisg, lanes = halved ? 16 : 32;
    device float * out = (device float *) dst + (ulong) (i2*args.ne1 + i1)*args.ne0;
    const int id = ((device const int *) (ids + i2*args.nbi1))[i1];
    if (id == -1) {
        for (int i = tiitg; i < args.ne0; i += ntg.x*ntg.y) {
            out[i] = 0.0f;
        }
        return;
    }

    const int first_row = (tgpig.x*FC_nv_nsg + sgitg)*(halved ? 8 : 4) + l/lanes*4;
    const ulong offset = id*args.nb02 + (ulong) first_row*args.nb01;
    device const char * x = src0 + offset;
    device const float4 * y = (device const float4 *) (src1 + (i1%args.ne11)*args.nb11 + i2*args.nb12);
    const uint row = args.nb01, low = offset;

    float sum[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    for (int c = l%lanes; c < args.ne00/32; c += lanes) {
        const int k = c%8;
        const uint at = c/8*chunk_t::bytes;
        chunk_t w[4];
        nv_values<4> a, b;
#define NV_FETCH32(r) w[r].fetch(x + at + r*row, k, (low + at + r*row) % 8);
        NV_EACH4(NV_FETCH32)
        a.fetch(y + 8*c);
        b.fetch(y + 8*c + 4);
        a.get(l >> 5);
        b.get(l >> 5);
#define NV_DOT32(r) sum[r] += NV_SHRINK*w[r].dot(a, b);
        NV_EACH4(NV_DOT32)
    }

    const float s = nv_reduce<4, halved>(sum, l);
    if (l%lanes < 4 && first_row + l%lanes < args.ne01) {
        out[first_row + l%lanes] = s;
    }
}

typedef decltype(kernel_mul_mv_id_windfall<nv_32_iq2_xxs, false>) mul_mv_id_windfall_t;
#define NV_KERNEL_ID(type) \
template [[host_name("kernel_mul_mv_id_" #type "_f32_windfall")]]     kernel mul_mv_id_windfall_t kernel_mul_mv_id_windfall<nv_32_##type, false>; \
template [[host_name("kernel_mul_mv_id_" #type "_f32_windfall_512")]] kernel mul_mv_id_windfall_t kernel_mul_mv_id_windfall<nv_32_##type, true>;
NV_KERNEL_ID(iq2_xxs)
NV_KERNEL_ID(iq2_xs)
NV_KERNEL_ID(iq2_s)
NV_KERNEL_ID(iq3_xxs)
#endif // GGML_METAL_NVIDIA
