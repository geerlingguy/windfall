// SPDX-License-Identifier: MIT
// Functions for test_app_reflection.m: one of each kind of argument that a pipeline's reflection describes.
#include <metal_stdlib>
using namespace metal;

enum class Mode : uint { off, on };
enum Small : uchar { a, b };
struct Light {
    float3 color;
    packed_float3 at;
    float reach;
    half4 tint;
};
struct Frame {
    float4x4 view;
    float3x3 normal;
    half3x4 narrow;
    Light lights[4];
    float weights[7];
    float4 grid[2][3];
    Light one;
    int2 i2; uint3 u3; short s; ushort4 us4; char c; uchar2 uc2; bool flag; bool4 flags;
    long l; ulong2 ul2;
    Mode mode; Small small;
    packed_half3 ph; packed_uchar4 pu; packed_int2 pi;
    uchar bytes[16];
};
struct Inner {
    texture2d<float> wrapped [[id(0)]];
    float scale [[id(1)]];
};
struct Scene {
    texture2d<float> color [[id(0)]];
    depth2d<float> depth [[id(1)]];
    sampler smp [[id(2)]];
    constant Light *lights [[id(3)]];
    device float4 *points [[id(4)]];
    texture2d<half, access::write> out [[id(5)]];
    float4 value [[id(6)]];
    array<texture2d<float>, 3> many [[id(10)]];
    array<constant uint *, 2> lists [[id(20)]];
    Inner inner [[id(30)]];
    Light plain [[id(40)]];
    float weights [[id(50)]] [3];
    Light group [[id(60)]] [2];
    array<sampler, 2> smps [[id(80)]];
    array<float2, 3> pairs [[id(90)]];
    atomic_uint hits [[id(100)]];
};
struct Loose { /* no [[id(n)]] */
    device Light *lights;
    texturecube<float> sky;
    uint count;
    float tail[5];
    Light group[2];
    uint after;
};
constant bool with_extra [[function_constant(0)]];
constant int count [[function_constant(1)]];

struct In {
    float3 position [[attribute(0)]];
    float2 uv [[attribute(1)]];
    float4 late [[attribute(4)]];
};
struct Out {
    float4 position [[position]];
    float2 uv;
};
vertex Out refl_vertex(In in [[stage_in]], constant Frame &frame [[buffer(3)]], constant float4x4 *bones [[buffer(5)]],
                       texture2d<float> height [[texture(2)]], constant float4 &unused [[buffer(6)]],
                       uint id [[vertex_id]]) {
    Out o;
    o.position = frame.view * bones[id & 3] * float4(in.position + in.late.xyz, 1) + height.read(uint2(0));
    o.position.xyz += frame.lights[id & 3].color * frame.weights[id % 7] + frame.grid[id & 1][id % 3].xyz;
    o.uv = in.uv;
    return o;
}
fragment float4 refl_fragment(Out in [[stage_in]], constant Scene &scene [[buffer(0)]], device Loose &loose [[buffer(1)]],
                              constant Frame *frames [[buffer(2)]], constant float &extra [[buffer(4), function_constant(with_extra)]],
                              texture2d<float> plain [[texture(0)]], texture2d_array<half> layers [[texture(1)]],
                              texturecube_array<float> cubes [[texture(2)]], texture3d<uint> volume [[texture(3)]],
                              texture2d_ms<float> ms [[texture(4)]], depth2d_array<float> shadow [[texture(5)]],
                              texture1d<float> line [[texture(6)]], texture_buffer<int> texels [[texture(7)]],
                              array<texture2d<float>, 4> four [[texture(8)]], depthcube<float> cube [[texture(12)]],
                              texture2d<short, access::read> shorts [[texture(13)]],
                              sampler s0 [[sampler(0)]], sampler s3 [[sampler(3)]], array<sampler, 2> two [[sampler(5)]]) {
    float4 c = plain.sample(s0, in.uv) + scene.color.sample(scene.smp, in.uv) * scene.value;
    c += float4(layers.sample(s3, in.uv, 0)) + cubes.sample(s0, float3(in.uv, 1), 0) + float4(volume.read(uint3(0)));
    c += ms.read(uint2(0), 0) + shadow.sample_compare(s0, in.uv, 0, 0.5) + line.sample(s0, in.uv.x) + float4(texels.read(0u));
    c += four[1].sample(two[1], in.uv) + cube.sample(s0, float3(in.uv, 1)) + float4(shorts.read(uint2(0)));
    c += scene.depth.sample(s0, in.uv) + scene.points[0] + float4(scene.lights[1].color, 1) + scene.many[2].sample(s0, in.uv);
    c += float4(scene.lists[1][0]) + scene.inner.wrapped.sample(s0, in.uv) * scene.inner.scale + float4(scene.plain.color, 0);
    c += scene.weights[1] + float4(scene.group[1].color, 0) + scene.color.sample(scene.smps[1], in.uv) + scene.pairs[2].xyxy;
    c += float4(loose.lights[loose.count].color, 0) + loose.sky.sample(s0, float3(1)) + frames[1].view[0];
    loose.count = 1;
    if (with_extra) c += extra;
    return c;
}
struct Cell { float2 speed; atomic_uint hits; };
kernel void refl_kernel(device Cell *cells [[buffer(0)]], const device float *in [[buffer(1)]], device half3 *out [[buffer(2)]],
                        constant uint2 &size [[buffer(3)]], constant float4 (&table [[buffer(4)]])[8],
                        device atomic_int *sum [[buffer(5)]], constant packed_float3 *packed [[buffer(6)]],
                        constant bool &on [[buffer(7)]], device void *raw [[buffer(8)]], constant Mode &mode [[buffer(9)]],
                        texture2d<float, access::write> image [[texture(0)]], texture2d<uint, access::read_write> both [[texture(1)]],
                        texture3d<half, access::write> deep [[texture(2)]],
                        threadgroup float4 *local [[threadgroup(0)]], threadgroup Light &shared [[threadgroup(2)]],
                        threadgroup ushort &tiny [[threadgroup(3)]],
                        uint2 at [[thread_position_in_grid]]) {
    local[0] = table[at.x & 7];
    shared.reach = in[at.x];
    tiny = ushort(at.y);
    atomic_fetch_add_explicit(&cells[at.x].hits, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(sum, count, memory_order_relaxed);
    out[at.x] = half3(float3(packed[at.y]) + shared.reach + float(size.x) + float(on) + float(mode == Mode::on));
    ((device float4 *)raw)[at.x] = local[0];
    image.write(cells[at.x].speed.xyxy, at);
    both.write(both.read(at) + 1, at);
    deep.write(half4(1), uint3(at, 0));
}
