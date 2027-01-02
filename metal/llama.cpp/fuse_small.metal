// SPDX-License-Identifier: MIT
// Chains of small operations in one kernel each, for models that make thousands of them per token, such as Qwen4
// (GGML_METAL_FUSE_SMALL=1). Alone, each costs a card more to start than to run.
#include "common.h"
#include "dequantize.h"

// mixed = scale * sum over the streams h of x[h] * sigmoid(W[h] * silu(s * lo)). W has n_lo values in each of 4*n_embd rows. A
// SIMD-group works out one value of mixed, from 4 rows of W, in pieces of 16 values.
template<typename block_q, short nl, void (*dequantize_func)(device const block_q *, short, thread float4x4 &)>
kernel void kernel_hc_up_pre(
        constant ggml_metal_kargs_hc_up_pre & args,
        device const char * w,
        device const char * lo,
        device const char * x,
        device       char * dst,
        uint3  tgpig[[threadgroup_position_in_grid]],
        ushort tiisg[[thread_index_in_simdgroup]],
        ushort sgitg[[simdgroup_index_in_threadgroup]],
        ushort3  ntg[[threads_per_threadgroup]]) {
    const int i  = (int) tgpig.x*ntg.y + sgitg;
    const int it = tgpig.y;
    if (i >= args.n_embd) {
        return;
    }

    const int n = args.n_lo/16;
    device const float4x4 * y = (device const float4x4 *) (lo + it*args.nb_lo1);

    float4 g = 0.0f;
    for (int j = tiisg; j < 4*n; j += 32) {
        const int h = j/n, m = j%n;

        float4x4 a;
        dequantize_func((device const block_q *) (w + (i + h*args.n_embd)*args.nb_w1) + m/nl, short(m%nl), a);

        const float4x4 b = y[m];
        float sum = 0.0f;
        FOR_UNROLL (short c = 0; c < 4; ++c) {
            const float4 v = args.scale_lo*b[c];
            sum += dot(a[c], v/(1.0f + exp(-v)));
        }
        g += select(float4(0.0f), float4(sum), int4(h) == int4(0, 1, 2, 3));
    }
    g = simd_sum(g);

    // one stream in each of 4 threads
    float r = 0.0f;
    if (tiisg < 4) {
        r = *((device const float *) (x + it*args.nb_x2 + tiisg*args.nb_x1) + i)/(1.0f + exp(-g[tiisg]));
    }
    r = simd_sum(r);
    if (tiisg == 0) {
        *((device float *) (dst + it*args.nb_d1) + i) = args.scale*r;
    }
}

typedef decltype(kernel_hc_up_pre<float4x4, 1, dequantize_f32>) hc_up_pre_t;
#define HC_UP_PRE(type, block, nl) template [[host_name("kernel_hc_up_pre_" #type)]] kernel hc_up_pre_t kernel_hc_up_pre<block, nl, dequantize_##type>;
HC_UP_PRE(f32,     float4x4,      1)
HC_UP_PRE(f16,     half4x4,       1)
#if defined(GGML_METAL_HAS_BF16)
HC_UP_PRE(bf16,    bfloat4x4,     1)
#endif
HC_UP_PRE(q4_0,    block_q4_0,    2)
HC_UP_PRE(q5_0,    block_q5_0,    2)
HC_UP_PRE(q8_0,    block_q8_0,    2)
HC_UP_PRE(q2_K,    block_q2_K,    QK_NL)
HC_UP_PRE(q3_K,    block_q3_K,    QK_NL)
HC_UP_PRE(q4_K,    block_q4_K,    QK_NL)
HC_UP_PRE(q5_K,    block_q5_K,    QK_NL)
HC_UP_PRE(q6_K,    block_q6_K,    QK_NL)
HC_UP_PRE(iq2_xxs, block_iq2_xxs, QK_NL)
HC_UP_PRE(iq2_xs,  block_iq2_xs,  QK_NL)
HC_UP_PRE(iq2_s,   block_iq2_s,   QK_NL)
HC_UP_PRE(iq3_xxs, block_iq3_xxs, QK_NL)
HC_UP_PRE(iq3_s,   block_iq3_s,   QK_NL)
HC_UP_PRE(iq4_nl,  block_iq4_nl,  2)
HC_UP_PRE(iq4_xs,  block_iq4_xs,  QK_NL)

// dst[h] = x * scale * sigmoid(scale_in * inject[h]) + residual[h]
kernel void kernel_hc_inject_post(
        constant ggml_metal_kargs_hc_inject_post & args,
        device const char * x,
        device const char * residual,
        device const char * inject,
        device       char * dst,
        uint3  tgpig[[threadgroup_position_in_grid]],
        ushort tiisg[[thread_index_in_simdgroup]],
        ushort sgitg[[simdgroup_index_in_threadgroup]],
        ushort3  ntg[[threads_per_threadgroup]]) {
    const int it = tgpig.y;
    const int i  = ((int) tgpig.x*ntg.y + sgitg)*32 + tiisg;
    if (i >= args.n_embd) {
        return;
    }

    const float4 p = args.scale/(1.0f + exp(-args.scale_in*(*(device const packed_float4 *) (inject + it*args.nb_i1))));
    const float xv = *((device const float *) (x + it*args.nb_x1) + i);
    FOR_UNROLL (short h = 0; h < 4; ++h) {
        *((device float *) (dst + it*args.nb_d2 + h*args.nb_d1) + i) = xv*p[h] + *((device const float *) (residual + it*args.nb_r2 + h*args.nb_r1) + i);
    }
}

// dst = a + b * sigmoid(gate), with one gate for each row
kernel void kernel_gated_add(
        constant ggml_metal_kargs_gated_add & args,
        device const char * a,
        device const char * b,
        device const char * gate,
        device       char * dst,
        uint3 tgpig[[threadgroup_position_in_grid]],
        uint3 tpitg[[thread_position_in_threadgroup]],
        uint3   ntg[[threads_per_threadgroup]]) {
    const int i = tgpig.x*ntg.x + tpitg.x, it = tgpig.y;
    if (i >= args.ne0) {
        return;
    }

    const float g = 1.0f/(1.0f + exp(-*(device const float *) (gate + it*args.nb_g1)));
    *((device float *) (dst + it*args.nb_d1) + i) = *((device const float *) (a + it*args.nb_a1) + i) + *((device const float *) (b + it*args.nb_b1) + i)*g;
}

// dst = softplus(a + bias) * scale, where bias and scale are one row for all
kernel void kernel_softplus_gate(
        constant ggml_metal_kargs_softplus_gate & args,
        device const char  * a,
        device const float * bias,
        device const float * scale,
        device       char  * dst,
        uint3 tgpig[[threadgroup_position_in_grid]],
        uint3 tpitg[[thread_position_in_threadgroup]],
        uint3   ntg[[threads_per_threadgroup]]) {
    const int i = tgpig.x*ntg.x + tpitg.x, it = tgpig.y;
    if (i >= args.ne0) {
        return;
    }

    const float x = *((device const float *) (a + it*args.nb_a1) + i) + bias[i];
    // log(1 + e) loses small values of e, so take its series there
    const float e = exp(x);
    const float y = x > 20.0f ? x : e < 1e-3f ? e*(1.0f - e*(0.5f - e/3.0f)) : log(1.0f + e);
    *((device float *) (dst + it*args.nb_d1) + i) = y*scale[i];
}

// dst = a * sigmoid(gate), all of one shape
kernel void kernel_gated_mul(
        constant ggml_metal_kargs_gated_mul & args,
        device const char * a,
        device const char * gate,
        device       char * dst,
        uint3 tgpig[[threadgroup_position_in_grid]],
        uint3 tpitg[[thread_position_in_threadgroup]],
        uint3   ntg[[threads_per_threadgroup]]) {
    const int i = tgpig.x*ntg.x + tpitg.x;
    if (i >= args.ne0) {
        return;
    }

    device const float * pa = (device const float *) (a    + tgpig.y*args.nb_a1 + tgpig.z*args.nb_a2) + i;
    device const float * pg = (device const float *) (gate + tgpig.y*args.nb_g1 + tgpig.z*args.nb_g2) + i;
    *((device float *) (dst + tgpig.y*args.nb_d1 + tgpig.z*args.nb_d2) + i) = *pa/(1.0f + exp(-*pg));
}
