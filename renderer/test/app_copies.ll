; SPDX-License-Identifier: MIT
; The shaders of test_app_copies.c, as Apple's Metal front end emits them (AIR), a module each: the
; script splits this file at the ";;;" lines and puts what is above the first one before every part. In Metal:
;   kernel void add(device uint *b [[buffer(0)]], constant uint4 &c [[buffer(1)]], uint i [[thread_position_in_grid]]) { b[i] = b[i] * c.y + c.x + i; }
;   vertex float4 corner(const device float4 *v [[buffer(0)]], uint i [[vertex_id]]) { return v[i]; }
;   kernel void staged(uint v [[stage_in]], device uint *b [[buffer(0)]], uint i [[thread_position_in_grid]],
;                      uint n [[threads_per_threadgroup]]) { b[i] = v * 16 + n; }
;   struct Shaded { float4 at [[position]]; float4 color [[flat]]; float clip [[clip_distance]] [1]; };
;   vertex Shaded shade(const device float4 *v [[buffer(0)]], uint i [[vertex_id]]) { return {v[i], float4((i + 1) * 0.25), {v[i].x}}; }
;   fragment float4 tint(Shaded in [[stage_in]]) { return in.color; }
;   fragment float4 plain(constant float4 &c [[buffer(0)]]) { return c; }
;   struct Set { constant float4 *a [[id(0)]], *b [[id(1)]]; };
;   fragment float4 member(constant Set &s [[buffer(at)]]) { return *s.b; } with at 25, known only from the static initializer
;   struct In { float4 p [[attribute(0)]]; };
;   vertex float4 fetch(In v [[stage_in]]) { return v.p; }
;   struct Node { device Node *next; uint value, seen; };
;   kernel void chain(device Node *constant *heads [[buffer(0)]], device uint *o [[buffer(1)]], uint i [[thread_position_in_grid]]) {
;     uint sum = heads[i] ? 0 : 7; for (device Node *p = heads[i]; p; p = p->next) p->seen = sum = sum * 10 + p->value; o[i] = sum; }
; kept: threads 0 to 3 keep a generic pointer, into threadgroup memory for even ones and to the device word k[i + 8] for odd ones, in k[i];
;   after a barrier each adds 10 to what its right neighbor's pointer reaches, and o[i] is what that held, plus 100 if it is threadgroup memory
;   vertex float4 moved(In v [[stage_in]], constant Set &s [[buffer(25)]]) { return v.p + *s.b; } with a scope for the optimiser
;   struct Halves { float4 at [[position]]; half4 color; half2 pair; half one; };
;   vertex Halves narrow(const device float4 *v [[buffer(0)]], uint i [[vertex_id]]) {
;     half w = v[i].w; return {v[i], half4(0.2, 0.4, 0.6, 0.8) * w, half2(0.2, 0.6) * w, w}; }
;   fragment half4 narrower(Halves in [[stage_in]]) { return half4(in.color.w, in.pair.y, in.one, in.color.y); }
;   fragment half4 fade(Halves in [[stage_in]], half4 under [[color(0)]]) { return under * 0.5h + in.color; }
;   kernel void deep(device uint4 *b [[buffer(0)]], uint3 g [[thread_position_in_grid]], uint3 l [[thread_position_in_threadgroup]],
;                    uint n [[thread_index_in_threadgroup]], uint3 s [[threads_per_threadgroup]]) {
;                    b[g.x + 6 * (g.y + 4 * g.z)] = uint4(l.x | l.y << 8 | l.z << 16, n, s.x | s.y << 8 | s.z << 16, 1); }
;   kernel void punned(device uint *b [[buffer(0)]], uint i [[thread_position_in_grid]]) { thread ulong s[2]; uint j = b[i] & 1;
;                      s[j] = 0xdeadbeefcafebabe; s[j ^ 1] = 0x0123456789abcdef; *(thread float *)&s[j] = float(b[i]);
;                      b[i] = uint(s[j]) + uint(s[j] >> 32) + uint(s[j ^ 1]); }
;   kernel void unordered(device float *b [[buffer(0)]], constant float4 &c [[buffer(1)]], uint i [[thread_position_in_grid]]) {
;     b[i + 64] = isordered(c.x, b[i]) + 2 * isunordered(c.x, b[i]) + 4 * isordered(c.y, b[i]) + 8 * isunordered(c.y, b[i]); }
;   struct Two { half4 a [[color(0)]]; half4 b [[color(1)]]; };
;   fragment Two fades(Halves in [[stage_in]], half4 under [[color(1)]]) { return {under, under * 0.5h + in.color}; }
;   fragment Two trade(Halves in [[stage_in]], half4 a [[color(0)]], half4 b [[color(1)]]) { return {b, a * 0.5h + in.color}; }
; high: b[i] += value, with i = at.y + at.z and value = 1000003 * (group.y + group.z) + 1009 * (groups.y + groups.z) + threads.y + threads.z
; copy: u.write(t.read(uint2(0)), uint2(0)) of a read_write t and a write-only u, for their swizzles
; calls: halves(b, 3.0f) and halves(b, *b), declared as void halves(device float *, float), where the function that is linked is
;   float halves(device float *b, half2 h, uint) { return *b = helper(h.x + h.y); } with helper adding 1
; pick: v[i] with z = 0 and w = the value for v[i].z in a switch over 0 to 3 without a default: 1, 3, 5 or 8
; place, again: v[i] with z = v[i].z * v[i].w + 0.1 and w = 1, and a color, for which again uses the product too
;   kernel void exact(device float4 *b [[buffer(0)]], uint i [[thread_position_in_grid]]) { b[i * 2] = unpack_unorm4x8_to_float(i * 66051);
;     b[i * 2 + 1] = float4(unpack_snorm2x16_to_float(i * 66051), precise::sinpi(i / 128.0f), precise::tanpi(i / 128.0f)); }
;   fragment float4 left(float4 p [[position]]) { float n = simd_sum(1.0f); if (uint(p.x) & 1) discard_fragment();
;     return float4(n / 255, simd_sum(1.0f) / 255, 0, 1); }
; answers has no Metal source: b[0 to 7] are comparisons of the floats b[16] and b[17], b[8] the mip levels of a written texture, b[9] entry b[18] of a constant table
;   struct Px { half4 c [[color(0)]]; };
;   kernel void tile(imageblock<Px> t, ushort2 p [[thread_position_in_threadgroup]]) { Px v = t.read(p); v.c.rgb *= 0.5; t.write(v, p); }
;   struct Raw { uint c; };
;   kernel void alias(imageblock<Raw, imageblock_layout_explicit> t [[alias_implicit_imageblock]], ushort2 p [[thread_position_in_threadgroup]]) {
;     t.data(p)->c += p.x + 256 * p.y; }
;   kernel void slots(array<texture2d<uint>, N> in [[texture(N)]], array<texture2d<uint, access::write>, N> out [[texture(0)]],
;                     device uint &b [[buffer(0)]]) { out[b].write(in[b].read(uint2(0)) * 3, uint2(0)); } with N 64, known only from the static initializer
;   kernel void far(texture2d<uint> none [[texture(127)]], texture2d<uint> in [[texture(64)]], texture2d<uint, access::write> out [[texture(100)]]) {
;     out.write(in.read(uint2(0)) + uint4(out.get_num_mip_levels() * 1000, 0, 0, 0), uint2(0)); }
; gaps has none: on int texels, b[0 to 2] a signed minimum's and maximum's old values and the value after, b[3 to 6] a 2 x 2 block read at
; the right edge of the texture in slot 20, b[7] the bits of 0xffff and 0x0f0f interleaved, b[8 to 13] a SIMD group's copy of a 3 x 2 tile of
; b[20 on], 4 elements a row, from its second column on, b[14] whether that copy's event is null, b[15] whether the null event is
; product has none either: C += A * B by matmul2d<{11, 13, dynamic k, transposed B}, execution_simdgroups<2>> on tensors, with A 5 x 11
; at b[0], B 13 x 5 at b[64] and C 13 x 11 at b[132]; then A * B in a cooperative tensor, each element stored by its coordinates at b[280]
;   fragment float4 detail(float4 p [[position]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
;     return float4(t.calculate_clamped_lod(s, p.xy * 4) / 8, t.calculate_unclamped_lod(s, p.xy * 4) / 8, 0, 1); }
;   kernel void cubic(device float *b [[buffer(0)]], texture2d<float> t [[texture(0)]], uint i [[thread_position_in_grid]]) {
;     constexpr sampler s(filter::bicubic, address::clamp_to_edge);
;     b[i] = t.sample(s, float2(b[i], b[i + 4])).x; }
;   pixels: the same with constexpr sampler s(coord::pixel, address::clamp_to_edge)
;   kernel void row(texture_buffer<uint> t [[texture(0)]], texture_buffer<uint, access::write> u [[texture(1)]],
;                   uint i [[thread_position_in_grid]]) { u.write(t.read(i) + t.get_width(), i); }
;   struct Corner { float2 at [[attribute(0)]]; };
;   struct Patch { patch_control_point<Corner> cp; float c [[attribute(1)]], down [[attribute(2)]]; };
;   [[patch(quad, 2)]] vertex Shaded patch(Patch v [[stage_in]], float2 uv [[position_in_patch]], uint p [[patch_id]], uint i [[instance_id]]) {
;     return {float4(mix(v.cp[0].at, v.cp[1].at, uv) - float2(0, v.down), 0, 1), float4(v.c, i * 16 + p, 0, 1)}; }
;   fragment float4 band(Shaded in [[stage_in]], uint p [[primitive_id]]) { return float4(in.color.xy, p, 1) / float4(255, 255, 255, 1); }
;   struct Commands { command_buffer c; compute_pipeline_state p; };
;   kernel void encode(constant Commands &to [[buffer(0)]], device uint *data [[buffer(1)]], constant uint4 *k [[buffer(2)]],
;                      device ulong *id [[buffer(30)]], uint i [[thread_position_in_grid]]) {
;     compute_command c(to.c, i);
;     if (i == 2) { c.reset(); *id = *id == the ID of to.c ? 1 : 2; return; }
;     c.set_compute_pipeline_state(to.p); c.set_kernel_buffer(data + i * 64, 0); c.set_kernel_buffer(k + i, 1);
;     c.concurrent_dispatch_threads(uint3(i * 10 + 5, 1, 1), uint3(4, 1, 1)); }
;   struct Herd { uint o; };
;   [[object]] void herd(object_data Herd &h [[payload]], mesh_grid_properties g, constant uint *count [[buffer(0)]],
;                        uint o [[threadgroup_position_in_grid]]) { h.o = o; g.set_threadgroups_per_grid(uint3(count[o], 1, 1)); }
;   struct Leaf { uint id [[primitive_id]]; };
;   [[mesh]] void leaf(mesh<Shaded, Leaf, 4, 2, topology::triangle> out, object_data const Herd &h [[payload]],
;                      uint m [[threadgroup_position_in_grid]], uint i [[thread_index_in_threadgroup]]) {
;     out.set_vertex(i, {float4(h.o * 0.5f - 1 + (i & 1) * 0.5f, 1 - m - (i >> 1), 0, 1), float4(100 + h.o, m, 0, 1)});
;     out.set_index(i, i);
;     if (i > 1) return;
;     out.set_index(4 + i, 1 + i); out.set_primitive(i, {9 + h.o}); if (i == 0) out.set_primitive_count(2); }
;   struct Spread { float4 at [[position]]; uint layer [[render_target_array_index]], viewport [[viewport_array_index]]; };
;   vertex Spread spread(In v [[stage_in]], uint i [[instance_id]]) { return {v.p, i % 3, i / 3}; }
;   kernel void pairs(device float *b [[buffer(0)]], array<texture2d<float>, 100> t [[texture(0)]]) {
;     constexpr sampler edge(address::clamp_to_edge), zero(address::clamp_to_zero); float e = 0, z = 0;
;     for (int i = 0; i < 100; i++) e += t[i].sample(edge, float2(3, .5)).x * (i + 1);
;     for (int i = 0; i < 8; i++) z += t[i].sample(zero, float2(3, .5)).x * (i + 1); b[0] = e; b[1] = z; }
; handles has no source that Metal's compiler would turn into this: b[i] = texel (0, 0) of the texture whose ID is at h[1] for an even
;   i or h[3] for an odd one, plus 1000 or 2000, through a struct of the texture and the number that a function returns
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

!air.version = !{!30}
!air.language_version = !{!31}
!30 = !{i32 2, i32 9, i32 0}
!31 = !{!"Metal", i32 4, i32 0, i32 0}

;   struct Sums { device uint *b [[id(0), raster_order_group(0)]]; };
;   fragment void ordered(float4 p [[position]], constant Sums &s [[buffer(25)]]) { uint i = uint(p.y) * 64 + uint(p.x); s.b[i] = s.b[i] * 3 + 1; }
;   matrices: arrays of simdgroup matrices in a thread's memory, of which it has two elements each: stored and loaded at an index,
;   cleared and copied, by byte offsets, and one of them walked by a pointer (o[i] is an element of each)
;   fetched: b[i] = list[i & 1][i & 1] plus the red of a texel, with constant uint *list[2] = {c, d} and the texture and its sampler in locals beside it
;   walk: kernel void walk(device uint *b [[buffer(0)]], constant uint4 &c [[buffer(at)]], uint i [[thread_position_in_grid]]) { b[i] = (&c)[i].x; } with at 1, the same way
;;; add
define void @add(ptr addrspace(1) %b, ptr addrspace(2) %c, i32 %i) {
  %x = getelementptr inbounds i32, ptr addrspace(1) %b, i32 %i
  %old = load i32, ptr addrspace(1) %x, align 4
  %k = load <4 x i32>, ptr addrspace(2) %c, align 16
  %plus = extractelement <4 x i32> %k, i64 0
  %times = extractelement <4 x i32> %k, i64 1
  %m = mul i32 %old, %times
  %p = add i32 %m, %plus
  %n = add i32 %p, %i
  store i32 %n, ptr addrspace(1) %x, align 4
  ret void
}
!air.kernel = !{!0}
!0 = !{ptr @add, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b"}
!4 = !{i32 1, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"uint4", !"air.arg_name", !"c"}
!5 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}

;;; corner
define <4 x float> @corner(ptr addrspace(1) %v, i32 %i) {
  %x = getelementptr inbounds <4 x float>, ptr addrspace(1) %v, i32 %i
  %p = load <4 x float>, ptr addrspace(1) %x, align 16
  ret <4 x float> %p
}
!air.vertex = !{!10}
!10 = !{ptr @corner, !11, !13}
!11 = !{!12}
!12 = !{!"air.position", !"air.arg_type_name", !"float4"}
!13 = !{!14, !15}
!14 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"v"}
!15 = !{i32 1, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}

;;; plain
define <4 x float> @plain(ptr addrspace(2) %c) {
  %x = load <4 x float>, ptr addrspace(2) %c, align 16
  ret <4 x float> %x
}
!air.fragment = !{!20}
!20 = !{ptr @plain, !21, !23}
!21 = !{!22}
!22 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!23 = !{!24}
!24 = !{i32 0, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"c"}

;;; member
@_ZL2at = internal unnamed_addr addrspace(2) global i32 undef, align 4
@llvm.global_ctors = appending global [1 x { i32, ptr, ptr }] [{ i32, ptr, ptr } { i32 65535, ptr @_GLOBAL__sub_I_member.metal, ptr null }]
define internal void @_GLOBAL__sub_I_member.metal() section "air.static_init" {
  store i32 25, ptr addrspace(2) @_ZL2at, align 4
  ret void
}
%struct.Set = type { ptr addrspace(2), ptr addrspace(2) }
define <4 x float> @member(ptr addrspace(2) %s) {
  %at = getelementptr inbounds %struct.Set, ptr addrspace(2) %s, i32 0, i32 1
  %b = load ptr addrspace(2), ptr addrspace(2) %at, align 8
  %x = load <4 x float>, ptr addrspace(2) %b, align 16
  ret <4 x float> %x
}
!air.fragment = !{!40}
!40 = !{ptr @member, !41, !43}
!41 = !{!42}
!42 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!43 = !{!44}
!44 = !{i32 0, !"air.indirect_buffer", !"air.buffer_size", i32 16, !"air.location_index", ptr addrspace(2) @_ZL2at, i32 1, !"air.read", !"air.address_space", i32 2, !"air.struct_type_info", !45, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"Set", !"air.arg_name", !"s"}
!45 = !{i32 0, i32 8, i32 0, !"float4", !"a", !"air.indirect_argument", !46, i32 8, i32 8, i32 0, !"float4", !"b", !"air.indirect_argument", !47}
!46 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"a"}
!47 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"b"}

;;; answers
@table = internal unnamed_addr addrspace(2) constant [4 x i32] [i32 11, i32 22, i32 33, i32 44], align 4
define void @answers(ptr addrspace(1) %b, ptr addrspace(1) %t) {
  %px = getelementptr inbounds i32, ptr addrspace(1) %b, i32 16
  %py = getelementptr inbounds i32, ptr addrspace(1) %b, i32 17
  %x = load float, ptr addrspace(1) %px, align 4
  %y = load float, ptr addrspace(1) %py, align 4
  %c0 = fcmp ueq float %x, %y
  %z0 = zext i1 %c0 to i32
  %p0 = getelementptr inbounds i32, ptr addrspace(1) %b, i32 0
  store i32 %z0, ptr addrspace(1) %p0, align 4
  %c1 = fcmp one float %x, %y
  %z1 = zext i1 %c1 to i32
  %p1 = getelementptr inbounds i32, ptr addrspace(1) %b, i32 1
  store i32 %z1, ptr addrspace(1) %p1, align 4
  %c2 = fcmp ugt float %x, %y
  %z2 = zext i1 %c2 to i32
  %p2 = getelementptr inbounds i32, ptr addrspace(1) %b, i32 2
  store i32 %z2, ptr addrspace(1) %p2, align 4
  %c3 = fcmp uge float %x, %y
  %z3 = zext i1 %c3 to i32
  %p3 = getelementptr inbounds i32, ptr addrspace(1) %b, i32 3
  store i32 %z3, ptr addrspace(1) %p3, align 4
  %c4 = fcmp ult float %x, %y
  %z4 = zext i1 %c4 to i32
  %p4 = getelementptr inbounds i32, ptr addrspace(1) %b, i32 4
  store i32 %z4, ptr addrspace(1) %p4, align 4
  %c5 = fcmp ule float %x, %y
  %z5 = zext i1 %c5 to i32
  %p5 = getelementptr inbounds i32, ptr addrspace(1) %b, i32 5
  store i32 %z5, ptr addrspace(1) %p5, align 4
  %c6 = fcmp olt float %x, %y
  %z6 = zext i1 %c6 to i32
  %p6 = getelementptr inbounds i32, ptr addrspace(1) %b, i32 6
  store i32 %z6, ptr addrspace(1) %p6, align 4
  %c7 = fcmp une float %x, %y
  %z7 = zext i1 %c7 to i32
  %p7 = getelementptr inbounds i32, ptr addrspace(1) %b, i32 7
  store i32 %z7, ptr addrspace(1) %p7, align 4
  %n = tail call i32 @air.get_num_mip_levels_texture_2d(ptr addrspace(1) %t)
  %p8 = getelementptr inbounds i32, ptr addrspace(1) %b, i32 8
  store i32 %n, ptr addrspace(1) %p8, align 4
  %pi = getelementptr inbounds i32, ptr addrspace(1) %b, i32 18
  %i = load i32, ptr addrspace(1) %pi, align 4
  %pe = getelementptr inbounds [4 x i32], ptr addrspace(2) @table, i32 0, i32 %i
  %e = load i32, ptr addrspace(2) %pe, align 4
  %p9 = getelementptr inbounds i32, ptr addrspace(1) %b, i32 9
  store i32 %e, ptr addrspace(1) %p9, align 4
  ret void
}
declare i32 @air.get_num_mip_levels_texture_2d(ptr addrspace(1))
!air.kernel = !{!50}
!50 = !{ptr @answers, !51, !52}
!51 = !{}
!52 = !{!53, !54}
!53 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b"}
!54 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<float, write>", !"air.arg_name", !"t"}

;;; detail
define <4 x float> @detail(<4 x float> %p, ptr addrspace(1) %t, ptr addrspace(2) %s) {
  %xy = shufflevector <4 x float> %p, <4 x float> undef, <2 x i32> <i32 0, i32 1>
  %at = fmul fast <2 x float> %xy, <float 4.0, float 4.0>
  %c = tail call fast float @air.calculate_clamped_lod_texture_2d(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x float> %at, i32 0)
  %u = tail call fast float @air.calculate_unclamped_lod_texture_2d(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x float> %at, i32 0)
  %c8 = fmul fast float %c, 1.250000e-01
  %u8 = fmul fast float %u, 1.250000e-01
  %r = insertelement <4 x float> <float undef, float undef, float 0.0, float 1.0>, float %c8, i64 0
  %rg = insertelement <4 x float> %r, float %u8, i64 1
  ret <4 x float> %rg
}
declare float @air.calculate_clamped_lod_texture_2d(ptr addrspace(1), ptr addrspace(2), <2 x float>, i32)
declare float @air.calculate_unclamped_lod_texture_2d(ptr addrspace(1), ptr addrspace(2), <2 x float>, i32)
!air.fragment = !{!60}
!60 = !{ptr @detail, !61, !63}
!61 = !{!62}
!62 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!63 = !{!64, !65, !66}
!64 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"p"}
!65 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"t"}
!66 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"s"}
;;; texel
define <4 x float> @texel(<4 x float> %p, ptr addrspace(1) %t, ptr addrspace(2) %s) {
  %r = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x float> <float 0.5, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)
  %c = extractvalue { <4 x float>, i8 } %r, 0
  ret <4 x float> %c
}
declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)
!air.fragment = !{!70}
!70 = !{ptr @texel, !71, !73}
!71 = !{!72}
!72 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!73 = !{!74, !75, !76}
!74 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"p"}
!75 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"t"}
!76 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"s"}
;;; stencil
define void @stencil(ptr addrspace(1) %b, ptr addrspace(1) %t) {
  %r = tail call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1) %t, <2 x i32> <i32 1, i32 1>, i32 0)
  %c = extractvalue { <4 x i32>, i8 } %r, 0
  %s = extractelement <4 x i32> %c, i64 0
  store i32 %s, ptr addrspace(1) %b, align 4
  ret void
}
declare { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1), <2 x i32>, i32)
!air.kernel = !{!80}
!80 = !{ptr @stencil, !81, !82}
!81 = !{}
!82 = !{!83, !84}
!83 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b"}
!84 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<uint, read>", !"air.arg_name", !"t"}

;;; staged
define void @staged(i32 %v, ptr addrspace(1) %b, i32 %i, i32 %n) {
  %x = mul i32 %v, 16
  %y = add i32 %x, %n
  %k = zext i32 %i to i64
  %p = getelementptr inbounds i32, ptr addrspace(1) %b, i64 %k
  store i32 %y, ptr addrspace(1) %p, align 4
  ret void
}
!air.kernel = !{!90}
!90 = !{ptr @staged, !91, !92}
!91 = !{}
!92 = !{!93, !94, !95, !96}
!93 = !{i32 0, !"air.stage_in", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"uint", !"air.arg_name", !"v"}
!94 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b"}
!95 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
!96 = !{i32 3, !"air.threads_per_threadgroup", !"air.arg_type_name", !"uint", !"air.arg_name", !"n"}

;;; shade
%shaded = type <{ <4 x float>, <4 x float>, [1 x float] }>
define %shaded @shade(ptr addrspace(1) %v, i32 %i) {
  %x = getelementptr inbounds <4 x float>, ptr addrspace(1) %v, i32 %i
  %p = load <4 x float>, ptr addrspace(1) %x, align 16
  %n = add i32 %i, 1
  %f = tail call float @air.convert.f.f32.u.i32(i32 %n)
  %q = fmul float %f, 0.25
  %c1 = insertelement <4 x float> undef, float %q, i32 0
  %c = shufflevector <4 x float> %c1, <4 x float> undef, <4 x i32> zeroinitializer
  %d = extractelement <4 x float> %p, i32 0
  %r0 = insertvalue %shaded undef, <4 x float> %p, 0
  %r1 = insertvalue %shaded %r0, <4 x float> %c, 1
  %r2 = insertvalue %shaded %r1, float %d, 2, 0
  ret %shaded %r2
}
declare float @air.convert.f.f32.u.i32(i32)
!air.vertex = !{!100}
!100 = !{ptr @shade, !101, !105}
!101 = !{!102, !103, !104}
!102 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"at"}
!103 = !{!"air.vertex_output", !"generated(5colorDv4_f)", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!104 = !{!"air.clip_distance", !"air.clip_distance_array_size", i32 1, !"air.arg_type_name", !"float", !"air.arg_name", !"clip"}
!105 = !{!106, !107}
!106 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"v"}
!107 = !{i32 1, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}

;;; tint
define <4 x float> @tint(<4 x float> %p, <4 x float> %c) {
  ret <4 x float> %c
}
!air.fragment = !{!110}
!110 = !{ptr @tint, !111, !113}
!111 = !{!112}
!112 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!113 = !{!114, !115}
!114 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"at"}
!115 = !{i32 1, !"air.fragment_input", !"generated(5colorDv4_f)", !"air.flat", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}

;;; ordered
%struct.Sums = type { ptr addrspace(1) }
define void @ordered(<4 x float> %p, ptr addrspace(2) %s) {
  %at = getelementptr inbounds %struct.Sums, ptr addrspace(2) %s, i32 0, i32 0
  %b = load ptr addrspace(1), ptr addrspace(2) %at, align 8
  %xf = extractelement <4 x float> %p, i64 0
  %yf = extractelement <4 x float> %p, i64 1
  %x = tail call i32 @air.convert.u.i32.f.f32(float %xf)
  %y = tail call i32 @air.convert.u.i32.f.f32(float %yf)
  %r = mul i32 %y, 64
  %i = add i32 %r, %x
  %k = zext i32 %i to i64
  %q = getelementptr inbounds i32, ptr addrspace(1) %b, i64 %k
  %v = load i32, ptr addrspace(1) %q, align 4
  %t = mul i32 %v, 3
  %n = add i32 %t, 1
  store i32 %n, ptr addrspace(1) %q, align 4
  ret void
}
declare i32 @air.convert.u.i32.f.f32(float)
!air.fragment = !{!100}
!100 = !{ptr @ordered, !101, !102}
!101 = !{}
!102 = !{!103, !104}
!103 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"p"}
!104 = !{i32 1, !"air.indirect_buffer", !"air.buffer_size", i32 8, !"air.location_index", i32 25, i32 1, !"air.read", !"air.address_space", i32 2, !"air.struct_type_info", !105, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"Sums", !"air.arg_name", !"s"}
!105 = !{i32 0, i32 8, i32 0, !"uint", !"b", !"air.indirect_argument", !106}
!106 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.raster_order_group", i32 0, !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b"}

;;; cubic
@__air_sampler_state = internal addrspace(2) constant [2 x i64] [i64 34901797601023049, i64 0], align 8
define void @cubic(ptr addrspace(1) %b, ptr addrspace(1) %t, i32 %i) {
  %px = getelementptr inbounds float, ptr addrspace(1) %b, i32 %i
  %j = add i32 %i, 4
  %py = getelementptr inbounds float, ptr addrspace(1) %b, i32 %j
  %x = load float, ptr addrspace(1) %px, align 4
  %y = load float, ptr addrspace(1) %py, align 4
  %c = insertelement <2 x float> undef, float %x, i32 0
  %at = insertelement <2 x float> %c, float %y, i32 1
  %s = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) @__air_sampler_state, <2 x float> %at, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v = extractvalue { <4 x float>, i8 } %s, 0
  %r = extractelement <4 x float> %v, i32 0
  store float %r, ptr addrspace(1) %px, align 4
  ret void
}
declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)
!air.kernel = !{!90}
!air.sampler_states = !{!96}
!90 = !{ptr @cubic, !91, !92}
!91 = !{}
!92 = !{!93, !94, !95}
!93 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"b"}
!94 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"t"}
!95 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
!96 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state}

;;; pixels
@__air_sampler_state = internal addrspace(2) constant [2 x i64] [i64 34901797601050697, i64 0], align 8
define void @pixels(ptr addrspace(1) %b, ptr addrspace(1) %t, i32 %i) {
  %px = getelementptr inbounds float, ptr addrspace(1) %b, i32 %i
  %j = add i32 %i, 4
  %py = getelementptr inbounds float, ptr addrspace(1) %b, i32 %j
  %x = load float, ptr addrspace(1) %px, align 4
  %y = load float, ptr addrspace(1) %py, align 4
  %c = insertelement <2 x float> undef, float %x, i32 0
  %at = insertelement <2 x float> %c, float %y, i32 1
  %s = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) @__air_sampler_state, <2 x float> %at, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v = extractvalue { <4 x float>, i8 } %s, 0
  %r = extractelement <4 x float> %v, i32 0
  store float %r, ptr addrspace(1) %px, align 4
  ret void
}
declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)
!air.kernel = !{!612}
!air.sampler_states = !{!618}
!612 = !{ptr @pixels, !613, !614}
!613 = !{}
!614 = !{!615, !616, !617}
!615 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"b"}
!616 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"t"}
!617 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
!618 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state}

;;; row
@__air_sampler_state = internal addrspace(2) constant [2 x i64] [i64 -8646911284551352256, i64 0], align 8
define void @row(ptr addrspace(1) %t, ptr addrspace(1) %u, i32 %i) {
  %r = tail call { <4 x i32>, i8 } @air.read_texture_buffer_1d.u.v4i32(ptr addrspace(1) %t, ptr addrspace(2) @__air_sampler_state, i32 %i, i32 1)
  %v = extractvalue { <4 x i32>, i8 } %r, 0
  %w = tail call i32 @air.get_width_texture_buffer_1d(ptr addrspace(1) %t)
  %a = insertelement <4 x i32> undef, i32 %w, i32 0
  %b = shufflevector <4 x i32> %a, <4 x i32> undef, <4 x i32> zeroinitializer
  %s = add <4 x i32> %v, %b
  tail call void @air.write_texture_buffer_1d.u.v4i32(ptr addrspace(1) %u, i32 %i, <4 x i32> %s, i32 2)
  ret void
}
declare { <4 x i32>, i8 } @air.read_texture_buffer_1d.u.v4i32(ptr addrspace(1), ptr addrspace(2), i32, i32)
declare i32 @air.get_width_texture_buffer_1d(ptr addrspace(1))
declare void @air.write_texture_buffer_1d.u.v4i32(ptr addrspace(1), i32, <4 x i32>, i32)
!air.kernel = !{!100}
!air.sampler_states = !{!106}
!100 = !{ptr @row, !101, !102}
!101 = !{}
!102 = !{!103, !104, !105}
!103 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture_buffer<uint, read>", !"air.arg_name", !"t"}
!104 = !{i32 1, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.write", !"air.arg_type_name", !"texture_buffer<uint, write>", !"air.arg_name", !"u"}
!105 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
!106 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state}

;;; tile
%"struct.metal::_imageblock_base" = type { ptr addrspace(4) }
define void @tile(%"struct.metal::_imageblock_base" %t, <2 x i16> %p) {
  %v = tail call <4 x half> @air.load.implicit_imageblock.v4f16(i32 0, <2 x i16> %p, i32 0, i16 0)
  %w = fmul <4 x half> %v, <half 0xH3800, half 0xH3800, half 0xH3800, half 0xH3C00>
  tail call void @air.store.implicit_imageblock.v4f16(<4 x half> %w, i32 0, <2 x i16> %p, i32 0, i16 0)
  ret void
}
declare <4 x half> @air.load.implicit_imageblock.v4f16(i32, <2 x i16>, i32, i16)
declare void @air.store.implicit_imageblock.v4f16(<4 x half>, i32, <2 x i16>, i32, i16)
!air.kernel = !{!90}
!90 = !{ptr @tile, !91, !92}
!91 = !{}
!92 = !{!93, !94}
!93 = !{i32 0, !"air.imageblock", !"implicit", !"air.struct_type_info", !95, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"imageblock<Px, layout_implicit>", !"air.arg_name", !"t"}
!94 = !{i32 1, !"air.thread_position_in_threadgroup", !"air.arg_type_name", !"ushort2", !"air.arg_name", !"p"}
!95 = !{i32 0, i32 8, i32 0, !"half4", !"c", !"air.render_target", i32 0}
;;; alias
%"struct.metal::_imageblock_base" = type { ptr addrspace(4) }
define void @alias(%"struct.metal::_imageblock_base" %t, <2 x i16> %p) {
  %d = tail call ptr addrspace(4) @air.imageblock_data(<2 x i16> %p, i32 0, i16 0)
  %v = load i32, ptr addrspace(4) %d, align 4
  %x = extractelement <2 x i16> %p, i32 0
  %y = extractelement <2 x i16> %p, i32 1
  %xx = zext i16 %x to i32
  %yy = zext i16 %y to i32
  %yh = shl i32 %yy, 8
  %a = add i32 %xx, %yh
  %w = add i32 %v, %a
  store i32 %w, ptr addrspace(4) %d, align 4
  ret void
}
declare ptr addrspace(4) @air.imageblock_data(<2 x i16>, i32, i16)
!air.kernel = !{!90}
!90 = !{ptr @alias, !91, !92}
!91 = !{}
!92 = !{!93, !94}
!93 = !{i32 0, !"air.imageblock", !"explicit", !"air.imageblock_data_size", i32 4, !"air.struct_type_info", !95, !"air.alias_implicit_imageblock", !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"imageblock<Raw, layout_explicit>", !"air.arg_name", !"t"}
!94 = !{i32 1, !"air.thread_position_in_threadgroup", !"air.arg_type_name", !"ushort2", !"air.arg_name", !"p"}
!95 = !{i32 0, i32 4, i32 0, !"uint", !"c"}

;;; product
@accumulate = internal constant { i32, i32, i32, i8, i8, i8, i32 } { i32 11, i32 13, i32 -1, i8 0, i8 1, i8 0, i32 1 }
@multiply = internal constant { i32, i32, i32, i8, i8, i8, i32 } { i32 11, i32 13, i32 -1, i8 0, i8 1, i8 0, i32 0 }
define internal i64 @bytes() {
  %n = call i32 @air.get_simdgroup_size.i32()
  %t = shl i32 %n, 1
  %z = call i64 @__tensorops_impl_matmul2d_op_cooperative_tensor_data_size(i32 2, i32 11, i32 13, i32 -1, i8 0, i8 1, i8 0, i32 0, i32 268435488, i32 268435488, i32 268435488, i32 %t)
  ret i64 %z
}
define void @product(ptr addrspace(1) %b) {
entry:
  %size = call i16 @air.get_descriptor_size_tensor(i16 2, i16 4)
  %wide = zext i16 %size to i64
  %own = call i64 @bytes()
  %ta = alloca i8, i64 %wide, align 8
  %tb = alloca i8, i64 %wide, align 8
  %tc = alloca i8, i64 %wide, align 8
  %part = alloca i8, i64 %own, align 4
  %e = alloca <2 x i32>, align 4
  %s = alloca <2 x i32>, align 4
  %at = alloca [2 x i32], align 4
  %tap = getelementptr inbounds float, ptr addrspace(1) %b, i32 0
  store <2 x i32> <i32 5, i32 11>, ptr %e, align 4
  store <2 x i32> <i32 1, i32 5>, ptr %s, align 4
  call void @air.init_strided_private_tensor.i32.global(ptr %ta, i16 2, ptr addrspace(1) %tap, ptr %e, ptr %s, i8 0)
  %tbp = getelementptr inbounds float, ptr addrspace(1) %b, i32 64
  store <2 x i32> <i32 5, i32 13>, ptr %e, align 4
  store <2 x i32> <i32 1, i32 5>, ptr %s, align 4
  call void @air.init_strided_private_tensor.i32.global(ptr %tb, i16 2, ptr addrspace(1) %tbp, ptr %e, ptr %s, i8 0)
  %tcp = getelementptr inbounds float, ptr addrspace(1) %b, i32 132
  store <2 x i32> <i32 13, i32 11>, ptr %e, align 4
  store <2 x i32> <i32 1, i32 13>, ptr %s, align 4
  call void @air.init_strided_private_tensor.i32.global(ptr %tc, i16 2, ptr addrspace(1) %tcp, ptr %e, ptr %s, i8 0)
  %n = call i32 @air.get_simdgroup_size.i32()
  %threads = shl i32 %n, 1
  call void @__tensorops_impl_matmul2d_op_run_dv_f32_dv_f32_dv_f32(ptr @accumulate, ptr %ta, i32 2, ptr %tb, i32 2, ptr %tc, i32 2, i32 %threads)
  call void @__tensorops_impl_matmul2d_op_cooperative_tensor_init(i32 2, i32 11, i32 13, i32 -1, i8 0, i8 1, i8 0, i32 0, ptr %part, i32 268435488, i32 268435488, i32 268435488, i32 %threads)
  call void @__tensorops_impl_matmul2d_op_run_cooperative_dv_f32_dv_f32_f32(ptr @multiply, ptr %ta, i32 2, ptr %tb, i32 2, ptr %part, i32 %threads)
  %count = call i16 @__tensorops_impl_matmul2d_op_cooperative_tensor_num_elements(i32 2, i32 11, i32 13, i32 -1, i8 0, i8 1, i8 0, i32 0, ptr %part, i32 268435488, i32 268435488, i32 %threads)
  br label %loop
loop:
  %i = phi i16 [ 0, %entry ], [ %j, %next ]
  %ok = call i1 @__tensorops_impl_matmul2d_op_cooperative_tensor_is_valid_element(i32 2, i32 11, i32 13, i32 -1, i8 0, i8 1, i8 0, i32 0, ptr %part, i16 %i, i32 268435488, i32 268435488, i32 268435488, i32 %threads)
  br i1 %ok, label %keep, label %next
keep:
  call void @__tensorops_impl_matmul2d_op_cooperative_tensor_get_coordinate(i32 2, i32 11, i32 13, i32 -1, i8 0, i8 1, i8 0, i32 0, ptr %part, i16 %i, ptr %at, i32 536870944, i32 %threads, i32 268435488, i32 268435488, i32 268435488)
  %x = load i32, ptr %at, align 4
  %py = getelementptr inbounds [2 x i32], ptr %at, i64 0, i64 1
  %y = load i32, ptr %py, align 4
  %pe = call ptr @__tensorops_impl_matmul2d_op_cooperative_tensor_get_element_pointer(i32 2, i32 11, i32 13, i32 -1, i8 0, i8 1, i8 0, i32 0, ptr %part, i16 %i, i32 268435488, i32 268435488, i32 268435488)
  %v = load float, ptr %pe, align 4
  %row = mul i32 %y, 13
  %sum = add i32 %row, %x
  %place = add i32 %sum, 280
  %out = getelementptr inbounds float, ptr addrspace(1) %b, i32 %place
  store float %v, ptr addrspace(1) %out, align 4
  br label %next
next:
  %j = add i16 %i, 1
  %more = icmp ult i16 %j, %count
  br i1 %more, label %loop, label %done
done:
  ret void
}
declare i32 @air.get_simdgroup_size.i32()
declare i16 @air.get_descriptor_size_tensor(i16, i16)
declare void @air.init_strided_private_tensor.i32.global(ptr, i16, ptr addrspace(1), ptr, ptr, i8)
declare void @__tensorops_impl_matmul2d_op_run_dv_f32_dv_f32_dv_f32(ptr, ptr, i32, ptr, i32, ptr, i32, i32)
declare void @__tensorops_impl_matmul2d_op_run_cooperative_dv_f32_dv_f32_f32(ptr, ptr, i32, ptr, i32, ptr, i32)
declare i64 @__tensorops_impl_matmul2d_op_cooperative_tensor_data_size(i32, i32, i32, i32, i8, i8, i8, i32, i32, i32, i32, i32)
declare void @__tensorops_impl_matmul2d_op_cooperative_tensor_init(i32, i32, i32, i32, i8, i8, i8, i32, ptr, i32, i32, i32, i32)
declare i16 @__tensorops_impl_matmul2d_op_cooperative_tensor_num_elements(i32, i32, i32, i32, i8, i8, i8, i32, ptr, i32, i32, i32)
declare i1 @__tensorops_impl_matmul2d_op_cooperative_tensor_is_valid_element(i32, i32, i32, i32, i8, i8, i8, i32, ptr, i16, i32, i32, i32, i32)
declare void @__tensorops_impl_matmul2d_op_cooperative_tensor_get_coordinate(i32, i32, i32, i32, i8, i8, i8, i32, ptr, i16, ptr, i32, i32, i32, i32, i32)
declare ptr @__tensorops_impl_matmul2d_op_cooperative_tensor_get_element_pointer(i32, i32, i32, i32, i8, i8, i8, i32, ptr, i16, i32, i32, i32)
!air.kernel = !{!120}
!120 = !{ptr @product, !121, !122}
!121 = !{}
!122 = !{!123}
!123 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"b"}

;;; fetch
define <4 x float> @fetch(<4 x float> %p) {
  ret <4 x float> %p
}
!air.vertex = !{!90}
!90 = !{ptr @fetch, !91, !93}
!91 = !{!92}
!92 = !{!"air.position", !"air.arg_type_name", !"float4"}
!93 = !{!94}
!94 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float4", !"air.arg_name", !"p"}
;;; moved
%struct.Set = type { ptr addrspace(2), ptr addrspace(2) }
declare void @llvm.experimental.noalias.scope.decl(metadata)
define <4 x float> @moved(<4 x float> %p, ptr addrspace(2) %s) {
  %at = getelementptr inbounds %struct.Set, ptr addrspace(2) %s, i32 0, i32 1
  %b = load ptr addrspace(2), ptr addrspace(2) %at, align 8
  call void @llvm.experimental.noalias.scope.decl(metadata !609)
  %x = load <4 x float>, ptr addrspace(2) %b, align 16, !alias.scope !609
  %y = fadd <4 x float> %p, %x
  ret <4 x float> %y
}
!air.vertex = !{!600}
!600 = !{ptr @moved, !601, !603}
!601 = !{!602}
!602 = !{!"air.position", !"air.arg_type_name", !"float4"}
!603 = !{!604, !605}
!604 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float4", !"air.arg_name", !"p"}
!605 = !{i32 1, !"air.indirect_buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 25, i32 1, !"air.read", !"air.address_space", i32 2, !"air.struct_type_info", !606, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"Set", !"air.arg_name", !"s"}
!606 = !{i32 0, i32 8, i32 0, !"float4", !"a", !"air.indirect_argument", !607, i32 8, i32 8, i32 0, !"float4", !"b", !"air.indirect_argument", !608}
!607 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"a"}
!608 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"b"}
!609 = !{!610}
!610 = distinct !{!610, !611}
!611 = distinct !{!611}
;;; gaps
@place = internal addrspace(3) global [6 x i32] undef, align 4
define void @gaps(ptr addrspace(1) %b, ptr addrspace(1) %t, ptr addrspace(1) %u) {
  %block = alloca [4 x <4 x i32>], align 16
  %events = alloca ptr, align 8
  %min = tail call <4 x i32> @air.atomic_fetch_min_explicit_texture_2d.s.v4i32(ptr addrspace(1) %t, <2 x i32> <i32 1, i32 1>, <2 x i32> zeroinitializer, <4 x i32> <i32 -3, i32 0, i32 0, i32 0>, i32 0, i32 3)
  %max = tail call <4 x i32> @air.atomic_fetch_max_explicit_texture_2d.s.v4i32(ptr addrspace(1) %t, <2 x i32> <i32 1, i32 1>, <2 x i32> zeroinitializer, <4 x i32> <i32 2, i32 0, i32 0, i32 0>, i32 0, i32 3)
  %now = tail call <4 x i32> @air.atomic_load_explicit_texture_2d.s.v4i32(ptr addrspace(1) %t, <2 x i32> <i32 1, i32 1>, <2 x i32> zeroinitializer, i32 0, i32 3)
  %min0 = extractelement <4 x i32> %min, i32 0
  %max0 = extractelement <4 x i32> %max, i32 0
  %now0 = extractelement <4 x i32> %now, i32 0
  store i32 %min0, ptr addrspace(1) %b, align 4
  %b1 = getelementptr i32, ptr addrspace(1) %b, i64 1
  store i32 %max0, ptr addrspace(1) %b1, align 4
  %b2 = getelementptr i32, ptr addrspace(1) %b, i64 2
  store i32 %now0, ptr addrspace(1) %b2, align 4
  %s = tail call ptr addrspace(2) @air.get_read_sampler()
  call void @air.block_read_texture_2d.s.v4i32(ptr addrspace(1) %u, ptr addrspace(2) %s, <2 x i32> <i32 3, i32 1>, <2 x i32> zeroinitializer, i32 0, i32 1, ptr %block, ptr null, <2 x i32> <i32 2, i32 2>)
  br label %texels
texels:
  %k = phi i64 [ 0, %0 ], [ %kn, %texels ]
  %tp = getelementptr <4 x i32>, ptr %block, i64 %k
  %tv = load i32, ptr %tp, align 16
  %to = add i64 %k, 3
  %op = getelementptr i32, ptr addrspace(1) %b, i64 %to
  store i32 %tv, ptr addrspace(1) %op, align 4
  %kn = add i64 %k, 1
  %kd = icmp eq i64 %kn, 4
  br i1 %kd, label %copy, label %texels
copy:
  %bits = tail call i32 @llvm.agx2.shfl(i16 -1, i16 3855)
  %b7 = getelementptr i32, ptr addrspace(1) %b, i64 7
  store i32 %bits, ptr addrspace(1) %b7, align 4
  %src = getelementptr i32, ptr addrspace(1) %b, i64 20
  %event = call ptr @air.simdgroup_async_copy_2d.p3i8.p1i8(i64 4, i64 4, ptr addrspace(3) @place, i64 3, i64 1, <2 x i64> <i64 3, i64 2>, ptr addrspace(1) %src, i64 4, i64 1, <2 x i64> <i64 3, i64 2>, <2 x i64> <i64 1, i64 0>, i32 0)
  store ptr %event, ptr %events, align 8
  %isnull = call i1 @air.is_null_simdgroup_event(ptr %event)
  call void @air.wait_simdgroup_events(i32 1, ptr %events)
  %nothing = call ptr @air.get_null_simdgroup_event()
  %wasnull = call i1 @air.is_null_simdgroup_event(ptr %nothing)
  %n14 = zext i1 %isnull to i32
  %n15 = zext i1 %wasnull to i32
  %b14 = getelementptr i32, ptr addrspace(1) %b, i64 14
  store i32 %n14, ptr addrspace(1) %b14, align 4
  %b15 = getelementptr i32, ptr addrspace(1) %b, i64 15
  store i32 %n15, ptr addrspace(1) %b15, align 4
  br label %back
back:
  %j = phi i64 [ 0, %copy ], [ %jn, %back ]
  %pp = getelementptr i32, ptr addrspace(3) @place, i64 %j
  %pv = load i32, ptr addrspace(3) %pp, align 4
  %jo = add i64 %j, 8
  %jp = getelementptr i32, ptr addrspace(1) %b, i64 %jo
  store i32 %pv, ptr addrspace(1) %jp, align 4
  %jn = add i64 %j, 1
  %jd = icmp eq i64 %jn, 6
  br i1 %jd, label %done, label %back
done:
  ret void
}
declare <4 x i32> @air.atomic_fetch_min_explicit_texture_2d.s.v4i32(ptr addrspace(1), <2 x i32>, <2 x i32>, <4 x i32>, i32, i32)
declare <4 x i32> @air.atomic_fetch_max_explicit_texture_2d.s.v4i32(ptr addrspace(1), <2 x i32>, <2 x i32>, <4 x i32>, i32, i32)
declare <4 x i32> @air.atomic_load_explicit_texture_2d.s.v4i32(ptr addrspace(1), <2 x i32>, <2 x i32>, i32, i32)
declare ptr addrspace(2) @air.get_read_sampler()
declare void @air.block_read_texture_2d.s.v4i32(ptr addrspace(1), ptr addrspace(2), <2 x i32>, <2 x i32>, i32, i32, ptr, ptr, <2 x i32>)
declare i32 @llvm.agx2.shfl(i16, i16)
declare ptr @air.simdgroup_async_copy_2d.p3i8.p1i8(i64, i64, ptr addrspace(3), i64, i64, <2 x i64>, ptr addrspace(1), i64, i64, <2 x i64>, <2 x i64>, i32)
declare void @air.wait_simdgroup_events(i32, ptr)
declare ptr @air.get_null_simdgroup_event()
declare i1 @air.is_null_simdgroup_event(ptr)
!air.kernel = !{!110}
!110 = !{ptr @gaps, !111, !112}
!111 = !{}
!112 = !{!113, !114, !115}
!113 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b"}
!114 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.arg_type_name", !"texture2d<int, read_write>", !"air.arg_name", !"t"}
!115 = !{i32 2, !"air.texture", !"air.location_index", i32 20, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<int, read>", !"air.arg_name", !"u"}
;;; samples
define void @samples(<4 x float> %p, i32 %s, ptr addrspace(1) %b) {
  %at = tail call fast <2 x float> @air.get_sample_position.v2f32(i32 %s, i32 0)
  %x = extractelement <4 x float> %p, i64 0
  %y = extractelement <4 x float> %p, i64 1
  %xi = fptoui float %x to i32
  %yi = fptoui float %y to i32
  %row = shl i32 %yi, 3
  %pixel = add i32 %row, %xi
  %first = shl i32 %pixel, 2
  %i = add i32 %first, %s
  %x2 = fmul float %x, 2.0
  %y2 = fmul float %y, 32.0
  %sx = extractelement <2 x float> %at, i64 0
  %sx8 = fmul float %sx, 2048.0
  %xy = fadd float %x2, %y2
  %all = fadd float %xy, %sx8
  %v = fptoui float %all to i32
  %e = getelementptr i32, ptr addrspace(1) %b, i32 %i
  %old = load i32, ptr addrspace(1) %e, align 4
  %new = add i32 %old, %v
  store i32 %new, ptr addrspace(1) %e, align 4
  ret void
}
declare <2 x float> @air.get_sample_position.v2f32(i32, i32)
!air.fragment = !{!120}
!120 = !{ptr @samples, !121, !122}
!121 = !{}
!122 = !{!123, !124, !125}
!123 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"p"}
!124 = !{i32 1, !"air.sample_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"s"}
!125 = !{i32 2, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b"}
;;; cells
%cell = type { i16, i32 }
%cells = type { <4 x float>, %cell }
define %cells @cells(%cell %in) {
  %n = extractvalue %cell %in, 0
  %w = extractvalue %cell %in, 1
  %nf = uitofp i16 %n to float
  %wf = uitofp i32 %w to float
  %r = fdiv float %nf, 255.0
  %g = fdiv float %wf, 255.0
  %c0 = insertelement <4 x float> <float undef, float undef, float 0.0, float 1.0>, float %r, i64 0
  %c1 = insertelement <4 x float> %c0, float %g, i64 1
  %n1 = add i16 %n, 1
  %w3 = mul i32 %w, 3
  %w1 = add i32 %w3, 1
  %o0 = insertvalue %cell undef, i16 %n1, 0
  %o1 = insertvalue %cell %o0, i32 %w1, 1
  %out0 = insertvalue %cells undef, <4 x float> %c1, 0
  %out1 = insertvalue %cells %out0, %cell %o1, 1
  ret %cells %out1
}
!air.fragment = !{!130}
!130 = !{ptr @cells, !131, !132}
!131 = !{!133, !134}
!132 = !{!135}
!133 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!134 = !{!"air.imageblock_data", !"air.imageblock_data_size", i32 8, !"air.struct_type_info", !136, !"air.arg_type_name", !"Cell", !"air.arg_name", !"out"}
!135 = !{i32 0, !"air.imageblock_data", !"air.imageblock_data_size", i32 8, !"air.struct_type_info", !136, !"air.arg_type_name", !"Cell", !"air.arg_name", !"in"}
!136 = !{i32 0, i32 2, i32 0, !"ushort", !"n", !"air.raster_order_group", i32 0, i32 4, i32 4, i32 0, !"uint", !"w", !"air.raster_order_group", i32 0}
;;; patch
%patched = type <{ <4 x float>, <4 x float> }>
define %patched @patch(ptr %cp, float %c, float %down, <2 x float> %uv, i32 %p, i32 %i) {
  %a = tail call { <2 x float> } @_Z6Corner.MTL_CONTROL_POINT_FN(i32 0, ptr %cp)
  %b = tail call { <2 x float> } @_Z6Corner.MTL_CONTROL_POINT_FN(i32 1, ptr %cp)
  %from = extractvalue { <2 x float> } %a, 0
  %to = extractvalue { <2 x float> } %b, 0
  %d = fsub <2 x float> %to, %from
  %m = fmul <2 x float> %d, %uv
  %at = fadd <2 x float> %from, %m
  %x = extractelement <2 x float> %at, i64 0
  %y0 = extractelement <2 x float> %at, i64 1
  %y = fsub float %y0, %down
  %p0 = insertelement <4 x float> <float undef, float undef, float 0.0, float 1.0>, float %x, i64 0
  %p1 = insertelement <4 x float> %p0, float %y, i64 1
  %i16 = mul i32 %i, 16
  %g = add i32 %i16, %p
  %gf = uitofp i32 %g to float
  %c0 = insertelement <4 x float> <float undef, float undef, float 0.0, float 1.0>, float %c, i64 0
  %c1 = insertelement <4 x float> %c0, float %gf, i64 1
  %r0 = insertvalue %patched undef, <4 x float> %p1, 0
  %r1 = insertvalue %patched %r0, <4 x float> %c1, 1
  ret %patched %r1
}
declare { <2 x float> } @_Z6Corner.MTL_CONTROL_POINT_FN(i32, ptr) section "air.externally_defined"
!air.vertex = !{!140}
!140 = !{ptr @patch, !141, !142, !143}
!141 = !{!144, !145}
!142 = !{!146, !149, !150, !151, !152, !153}
!143 = !{!"air.patch", !"quad", !"air.patch_control_point", i32 2}
!144 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"at"}
!145 = !{!"air.vertex_output", !"generated(5colorDv4_f)", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!146 = !{i32 0, !"air.patch_control_point_input", !147, !148}
!147 = !{!"air.patch_control_point_function", ptr @_Z6Corner.MTL_CONTROL_POINT_FN}
!148 = !{!"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float2", !"air.arg_name", !"at"}
!149 = !{i32 1, !"air.patch_input", !"air.location_index", i32 1, i32 1, !"air.arg_type_name", !"float", !"air.arg_name", !"c"}
!150 = !{i32 2, !"air.patch_input", !"air.location_index", i32 2, i32 1, !"air.arg_type_name", !"float", !"air.arg_name", !"down"}
!151 = !{i32 3, !"air.position_in_patch", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!152 = !{i32 4, !"air.patch_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"p"}
!153 = !{i32 5, !"air.instance_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
;;; band
define <4 x float> @band(<4 x float> %c, i32 %p) {
  %pf = uitofp i32 %p to float
  %all = insertelement <4 x float> %c, float %pf, i64 2
  %out = fdiv <4 x float> %all, <float 255.0, float 255.0, float 255.0, float 1.0>
  ret <4 x float> %out
}
!air.fragment = !{!160}
!160 = !{ptr @band, !161, !162}
!161 = !{!163}
!162 = !{!164, !165}
!163 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!164 = !{i32 0, !"air.fragment_input", !"generated(5colorDv4_f)", !"air.flat", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!165 = !{i32 1, !"air.primitive_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"p"}
;;; encode
%struct.Commands = type { ptr addrspace(1), ptr addrspace(1) }
define void @encode(ptr addrspace(2) %to, ptr addrspace(1) %data, ptr addrspace(2) %k, ptr addrspace(1) %id, i32 %i) {
  %cp = getelementptr inbounds %struct.Commands, ptr addrspace(2) %to, i32 0, i32 0
  %pp = getelementptr inbounds %struct.Commands, ptr addrspace(2) %to, i32 0, i32 1
  %c = load ptr addrspace(1), ptr addrspace(2) %cp, align 8
  %p = load ptr addrspace(1), ptr addrspace(2) %pp, align 8
  %none = icmp eq i32 %i, 2
  br i1 %none, label %clear, label %set
clear:
  tail call void @air.reset_compute_command(ptr addrspace(1) %c, i32 %i)
  %word = ptrtoint ptr addrspace(1) %c to i64
  %known = load i64, ptr addrspace(1) %id, align 8
  %same = icmp eq i64 %word, %known
  %sum = select i1 %same, i64 1, i64 2
  store i64 %sum, ptr addrspace(1) %id, align 8
  br label %end
set:
  tail call void @air.set_pipeline_state_compute_command(ptr addrspace(1) %c, i32 %i, ptr addrspace(1) %p)
  %i64 = mul i32 %i, 64
  %d = getelementptr inbounds i32, ptr addrspace(1) %data, i32 %i64
  tail call void @air.set_kernel_buffer_compute_command.p1i8(ptr addrspace(1) %c, i32 %i, ptr addrspace(1) %d, i32 0)
  %ki = getelementptr inbounds <4 x i32>, ptr addrspace(2) %k, i32 %i
  tail call void @air.set_kernel_buffer_compute_command.p2i8(ptr addrspace(1) %c, i32 %i, ptr addrspace(2) %ki, i32 1)
  %i10 = mul i32 %i, 10
  %w = add i32 %i10, 5
  %grid = insertelement <3 x i32> <i32 undef, i32 1, i32 1>, i32 %w, i64 0
  tail call void @air.concurrent_dispatch_threads_compute_command(ptr addrspace(1) %c, i32 %i, <3 x i32> %grid, <3 x i32> <i32 4, i32 1, i32 1>)
  br label %end
end:
  ret void
}
declare void @air.reset_compute_command(ptr addrspace(1), i32)
declare void @air.set_pipeline_state_compute_command(ptr addrspace(1), i32, ptr addrspace(1))
declare void @air.set_kernel_buffer_compute_command.p1i8(ptr addrspace(1), i32, ptr addrspace(1), i32)
declare void @air.set_kernel_buffer_compute_command.p2i8(ptr addrspace(1), i32, ptr addrspace(2), i32)
declare void @air.concurrent_dispatch_threads_compute_command(ptr addrspace(1), i32, <3 x i32>, <3 x i32>)
!air.kernel = !{!170}
!170 = !{ptr @encode, !171, !172}
!171 = !{}
!172 = !{!173, !177, !178, !535, !179}
!173 = !{i32 0, !"air.indirect_buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.struct_type_info", !174, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"Commands", !"air.arg_name", !"to"}
!174 = !{i32 0, i32 8, i32 0, !"command_buffer", !"c", !"air.indirect_argument", !175, i32 8, i32 8, i32 0, !"compute_pipeline_state", !"p", !"air.indirect_argument", !176}
!175 = !{i32 0, !"air.command_buffer", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"command_buffer", !"air.arg_name", !"c"}
!176 = !{i32 1, !"air.compute_pipeline_state", !"air.location_index", i32 1, i32 1, !"air.arg_type_name", !"compute_pipeline_state", !"air.arg_name", !"p"}
!177 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"data"}
!178 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"uint4", !"air.arg_name", !"k"}
!535 = !{i32 3, !"air.buffer", !"air.location_index", i32 30, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"ulong", !"air.arg_name", !"id"}
!179 = !{i32 4, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
;;; herd
%struct.Herd = type { i32 }
define void @herd(ptr addrspace(6) %h, ptr addrspace(3) %g, ptr addrspace(2) %count, i32 %o) {
  store i32 %o, ptr addrspace(6) %h, align 4
  %cp = getelementptr inbounds i32, ptr addrspace(2) %count, i32 %o
  %c = load i32, ptr addrspace(2) %cp, align 4
  %grid = insertelement <3 x i32> <i32 undef, i32 1, i32 1>, i32 %c, i64 0
  tail call void @air.set_threadgroups_per_grid_mesh_properties(ptr addrspace(3) %g, <3 x i32> %grid)
  ret void
}
declare void @air.set_threadgroups_per_grid_mesh_properties(ptr addrspace(3), <3 x i32>)
!air.object = !{!180}
!180 = !{ptr @herd, !181, !182}
!181 = !{}
!182 = !{!183, !184, !185, !186}
!183 = !{i32 0, !"air.payload", !"air.struct_type_info", !187, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"Herd", !"air.arg_name", !"h"}
!187 = !{i32 0, i32 4, i32 0, !"uint", !"o"}
!184 = !{i32 1, !"air.mesh_grid_properties", !"air.arg_type_name", !"mesh_grid_properties", !"air.arg_name", !"g"}
!185 = !{i32 2, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"count"}
!186 = !{i32 3, !"air.threadgroup_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"o"}
;;; leaf
%struct.Herd = type { i32 }
define void @leaf(ptr addrspace(7) %out, ptr addrspace(6) %h, i32 %m, i32 %i) {
  %o = load i32, ptr addrspace(6) %h, align 4
  %right = and i32 %i, 1
  %down = lshr i32 %i, 1
  %column = add i32 %o, %right
  %row = add i32 %m, %down
  %cf = uitofp i32 %column to float
  %rf = uitofp i32 %row to float
  %half = fmul float %cf, 5.0e-01
  %x = fadd float %half, -1.0
  %y = fsub float 1.0, %rf
  %p0 = insertelement <4 x float> <float undef, float undef, float 0.0, float 1.0>, float %x, i64 0
  %p1 = insertelement <4 x float> %p0, float %y, i64 1
  %o100 = add i32 %o, 100
  %red = uitofp i32 %o100 to float
  %green = uitofp i32 %m to float
  %c0 = insertelement <4 x float> <float undef, float undef, float 0.0, float 1.0>, float %red, i64 0
  %c1 = insertelement <4 x float> %c0, float %green, i64 1
  tail call void @air.set_position_mesh(ptr addrspace(7) %out, i32 %i, <4 x float> %p1)
  tail call void @air.set_vertex_data_mesh.v4f32(ptr addrspace(7) %out, i32 0, i32 %i, <4 x float> %c1)
  %i8 = trunc i32 %i to i8
  tail call void @air.set_index_mesh(ptr addrspace(7) %out, i32 %i, i8 %i8)
  %more = icmp ult i32 %i, 2
  br i1 %more, label %primitive, label %end
primitive:
  %i4 = add i32 %i, 4
  %i1 = add i8 %i8, 1
  tail call void @air.set_index_mesh(ptr addrspace(7) %out, i32 %i4, i8 %i1)
  %id = add i32 %o, 9
  tail call void @air.set_primitive_id_mesh(ptr addrspace(7) %out, i32 %i, i32 %id)
  %first = icmp eq i32 %i, 0
  br i1 %first, label %count, label %end
count:
  tail call void @air.set_primitive_count_mesh(ptr addrspace(7) %out, i32 2)
  br label %end
end:
  ret void
}
declare void @air.set_position_mesh(ptr addrspace(7), i32, <4 x float>)
declare void @air.set_vertex_data_mesh.v4f32(ptr addrspace(7), i32, i32, <4 x float>)
declare void @air.set_index_mesh(ptr addrspace(7), i32, i8)
declare void @air.set_primitive_id_mesh(ptr addrspace(7), i32, i32)
declare void @air.set_primitive_count_mesh(ptr addrspace(7), i32)
!air.mesh = !{!190}
!190 = !{ptr @leaf, !191, !192}
!191 = !{}
!192 = !{!193, !199, !200, !201}
!193 = !{i32 0, !"air.mesh", !194, !"air.arg_type_name", !"mesh<Shaded, Leaf, 4, 2, triangle>", !"air.arg_name", !"out"}
!194 = !{!"air.mesh_type_info", !195, !198, i32 4, i32 2, !"air.triangle"}
!195 = !{!196, !197}
!196 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"at"}
!197 = !{!"air.mesh_vertex_data", i32 0, !"generated(5colorDv4_f)", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!198 = !{!202}
!199 = !{i32 1, !"air.payload", !"air.struct_type_info", !203, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"Herd", !"air.arg_name", !"h"}
!203 = !{i32 0, i32 4, i32 0, !"uint", !"o"}
!200 = !{i32 2, !"air.threadgroup_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"m"}
!201 = !{i32 3, !"air.thread_index_in_threadgroup", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
!202 = !{!"air.primitive_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"id"}

;;; spread
define { <4 x float>, i32, i32 } @spread(<4 x float> %p, i32 %i) {
  %l = urem i32 %i, 3
  %v = udiv i32 %i, 3
  %a = insertvalue { <4 x float>, i32, i32 } undef, <4 x float> %p, 0
  %b = insertvalue { <4 x float>, i32, i32 } %a, i32 %l, 1
  %c = insertvalue { <4 x float>, i32, i32 } %b, i32 %v, 2
  ret { <4 x float>, i32, i32 } %c
}
!air.vertex = !{!10}
!10 = !{ptr @spread, !11, !15}
!11 = !{!12, !13, !14}
!12 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"at"}
!13 = !{!"air.render_target_array_index", !"air.arg_type_name", !"uint", !"air.arg_name", !"layer"}
!14 = !{!"air.viewport_array_index", !"air.arg_type_name", !"uint", !"air.arg_name", !"viewport"}
!15 = !{!16, !17}
!16 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float4", !"air.arg_name", !"p"}
!17 = !{i32 1, !"air.instance_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}

;;; handles
define internal fastcc { ptr addrspace(1), i32 } @pair(ptr addrspace(1) %t, i32 %n) {
  %a = insertvalue { ptr addrspace(1), i32 } undef, ptr addrspace(1) %t, 0
  %m = mul i32 %n, 1000
  %b = insertvalue { ptr addrspace(1), i32 } %a, i32 %m, 1
  ret { ptr addrspace(1), i32 } %b
}
declare { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1), ptr addrspace(2), <2 x i32>, <2 x i32>, i32, i32)
declare ptr addrspace(2) @air.get_read_sampler()
define void @handles(ptr addrspace(2) %h, ptr addrspace(1) %b, i32 %i) {
  %k = and i32 %i, 1
  %odd = icmp ne i32 %k, 0
  br i1 %odd, label %second, label %first
first:
  %p1 = getelementptr inbounds i8, ptr addrspace(2) %h, i64 8
  %t1 = load ptr addrspace(1), ptr addrspace(2) %p1, align 8
  %s1 = call fastcc { ptr addrspace(1), i32 } @pair(ptr addrspace(1) %t1, i32 1)
  br label %both
second:
  %p2 = getelementptr inbounds i8, ptr addrspace(2) %h, i64 24
  %t2 = load ptr addrspace(1), ptr addrspace(2) %p2, align 8
  %s2 = call fastcc { ptr addrspace(1), i32 } @pair(ptr addrspace(1) %t2, i32 2)
  br label %both
both:
  %s = phi { ptr addrspace(1), i32 } [ %s1, %first ], [ %s2, %second ]
  %t = extractvalue { ptr addrspace(1), i32 } %s, 0
  %n = extractvalue { ptr addrspace(1), i32 } %s, 1
  %q = call ptr addrspace(2) @air.get_read_sampler()
  %r = call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1) %t, ptr addrspace(2) %q, <2 x i32> zeroinitializer, <2 x i32> zeroinitializer, i32 0, i32 0)
  %x = extractvalue { <4 x i32>, i8 } %r, 0
  %y = extractelement <4 x i32> %x, i64 0
  %z = add i32 %y, %n
  %w = zext i32 %i to i64
  %o = getelementptr inbounds i32, ptr addrspace(1) %b, i64 %w
  store i32 %z, ptr addrspace(1) %o, align 4
  ret void
}
!air.kernel = !{!10}
!10 = !{ptr @handles, !11, !12}
!11 = !{}
!12 = !{!13, !14, !15}
!13 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_name", !"void", !"air.arg_name", !"h"}
!14 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b"}
!15 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}

;;; numbers
declare float @air.pow.f32(float, float)
declare float @air.fast_atan2.f32(float, float)
declare float @air.fast_fmod.f32(float, float)
declare float @air.sign.f32(float)
declare float @air.cos.f32(float)
declare float @air.fmod.f32(float, float)
declare float @air.rsqrt.f32(float)
declare half @air.sin.f16(half)
declare half @air.powr.f16(half, half)
declare float @air.mix.f32(float, float, float)
declare float @air.fast_tanpi.f32(float)
declare float @air.fast_sinpi.f32(float)
declare float @air.round.f32(float)
declare float @air.fract.f32(float)
declare float @air.fast_fmin.f32(float, float)
declare i1 @air.convert.u.i1.f.f32(float)
declare bfloat @air.convert.f.bf16.u.i32(i32)
declare i32 @air.pack.unorm.rgb10a2.v4f32(<4 x float>)
define void @numbers(ptr addrspace(1) %a, ptr addrspace(1) %o) {
  %v = load <4 x float>, ptr addrspace(1) %a, align 16
  %p1 = getelementptr inbounds <4 x float>, ptr addrspace(1) %a, i64 1
  %w = load <4 x float>, ptr addrspace(1) %p1, align 16
  %p2 = getelementptr inbounds <4 x float>, ptr addrspace(1) %a, i64 2
  %c = load <4 x float>, ptr addrspace(1) %p2, align 16
  %p3 = getelementptr inbounds i32, ptr addrspace(1) %a, i64 12
  %n = load i32, ptr addrspace(1) %p3, align 4
  %x0 = extractelement <4 x float> %v, i64 0
  %x1 = extractelement <4 x float> %v, i64 1
  %x2 = extractelement <4 x float> %v, i64 2
  %x3 = extractelement <4 x float> %v, i64 3
  %y0 = extractelement <4 x float> %w, i64 0
  %y1 = extractelement <4 x float> %w, i64 1
  %y2 = extractelement <4 x float> %w, i64 2
  %y3 = extractelement <4 x float> %w, i64 3
  %r0 = call float @air.pow.f32(float %x0, float %x1)
  %r1 = call float @air.fast_tanpi.f32(float %x2)
  %r2 = call float @air.fast_sinpi.f32(float %x1)
  %r3 = call float @air.round.f32(float %x3)
  %r4 = call float @air.fract.f32(float %y0)
  %r5 = call float @air.fast_fmin.f32(float %y1, float %y2)
  %b = call i1 @air.convert.u.i1.f.f32(float %y3)
  %r6 = select i1 %b, float 1.0, float 0.0
  %h = call bfloat @air.convert.f.bf16.u.i32(i32 %n)
  %h2 = fadd bfloat %h, %h
  %r7 = fpext bfloat %h2 to float
  %q = call i32 @air.pack.unorm.rgb10a2.v4f32(<4 x float> %c)
  %r8 = bitcast i32 %q to float
  store float %r0, ptr addrspace(1) %o, align 4
  %o1 = getelementptr inbounds float, ptr addrspace(1) %o, i64 1
  store float %r1, ptr addrspace(1) %o1, align 4
  %o2 = getelementptr inbounds float, ptr addrspace(1) %o, i64 2
  store float %r2, ptr addrspace(1) %o2, align 4
  %o3 = getelementptr inbounds float, ptr addrspace(1) %o, i64 3
  store float %r3, ptr addrspace(1) %o3, align 4
  %o4 = getelementptr inbounds float, ptr addrspace(1) %o, i64 4
  store float %r4, ptr addrspace(1) %o4, align 4
  %o5 = getelementptr inbounds float, ptr addrspace(1) %o, i64 5
  store float %r5, ptr addrspace(1) %o5, align 4
  %o6 = getelementptr inbounds float, ptr addrspace(1) %o, i64 6
  store float %r6, ptr addrspace(1) %o6, align 4
  %o7 = getelementptr inbounds float, ptr addrspace(1) %o, i64 7
  store float %r7, ptr addrspace(1) %o7, align 4
  %o8 = getelementptr inbounds float, ptr addrspace(1) %o, i64 8
  store float %r8, ptr addrspace(1) %o8, align 4
  %l = zext i32 %n to i33
  %m = mul i33 %l, 129
  %sh = lshr i33 %m, 1
  %t = trunc i33 %sh to i32
  %neg = ashr i33 %m, 30
  %sm = trunc i33 %neg to i32
  %o9 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 9
  store i32 %t, ptr addrspace(1) %o9, align 4
  %o10 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 10
  store i32 %sm, ptr addrspace(1) %o10, align 4
  %c1 = extractelement <4 x float> %c, i64 1
  %r11 = call float @air.fast_atan2.f32(float %y2, float %c1)
  %o11 = getelementptr inbounds float, ptr addrspace(1) %o, i64 11
  store float %r11, ptr addrspace(1) %o11, align 4
  %r12 = call float @air.fast_fmod.f32(float %x0, float %c1)
  %o12 = getelementptr inbounds float, ptr addrspace(1) %o, i64 12
  store float %r12, ptr addrspace(1) %o12, align 4
  %r13 = call float @air.sign.f32(float %r2)
  %o13 = getelementptr inbounds float, ptr addrspace(1) %o, i64 13
  store float %r13, ptr addrspace(1) %o13, align 4
  %p4 = getelementptr inbounds <4 x float>, ptr addrspace(1) %a, i64 4
  %e = load <4 x float>, ptr addrspace(1) %p4, align 16
  %e0 = extractelement <4 x float> %e, i64 0
  %e1 = extractelement <4 x float> %e, i64 1
  %e2 = extractelement <4 x float> %e, i64 2
  %e3 = extractelement <4 x float> %e, i64 3
  %r14 = fadd float %e0, %x1
  %o14 = getelementptr inbounds float, ptr addrspace(1) %o, i64 14
  store float %r14, ptr addrspace(1) %o14, align 4
  %r15 = fneg float %e0
  %o15 = getelementptr inbounds float, ptr addrspace(1) %o, i64 15
  store float %r15, ptr addrspace(1) %o15, align 4
  %s0 = fptrunc float %e0 to half
  %s1 = fptrunc float %y2 to half
  %s2 = call half @air.sin.f16(half %s1)
  %s3 = insertelement <2 x half> undef, half %s0, i64 0
  %s4 = insertelement <2 x half> %s3, half %s2, i64 1
  %r16 = bitcast <2 x half> %s4 to i32
  %o16 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 16
  store i32 %r16, ptr addrspace(1) %o16, align 4
  %r17 = fdiv float %e1, %e1
  %o17 = getelementptr inbounds float, ptr addrspace(1) %o, i64 17
  store float %r17, ptr addrspace(1) %o17, align 4
  %r18 = fdiv float %e2, %e3
  %o18 = getelementptr inbounds float, ptr addrspace(1) %o, i64 18
  store float %r18, ptr addrspace(1) %o18, align 4
  %s5 = fptrunc float 1.0e+01 to half
  %s6 = fptrunc float %x1 to half
  %s7 = call half @air.powr.f16(half %s5, half %s6)
  %r19 = fpext half %s7 to float
  %o19 = getelementptr inbounds float, ptr addrspace(1) %o, i64 19
  store float %r19, ptr addrspace(1) %o19, align 4
  %r20 = call float @air.mix.f32(float %e2, float %e3, float %y2)
  %o20 = getelementptr inbounds float, ptr addrspace(1) %o, i64 20
  store float %r20, ptr addrspace(1) %o20, align 4
  %r21 = call float @air.cos.f32(float %e3)
  %o21 = getelementptr inbounds float, ptr addrspace(1) %o, i64 21
  store float %r21, ptr addrspace(1) %o21, align 4
  %r22 = call float @air.fmod.f32(float %e3, float %x1)
  %o22 = getelementptr inbounds float, ptr addrspace(1) %o, i64 22
  store float %r22, ptr addrspace(1) %o22, align 4
  %r23 = call float @air.rsqrt.f32(float %x1)
  %o23 = getelementptr inbounds float, ptr addrspace(1) %o, i64 23
  store float %r23, ptr addrspace(1) %o23, align 4
  ret void
}
!air.kernel = !{!10}
!10 = !{ptr @numbers, !11, !12}
!11 = !{}
!12 = !{!13, !14}
!13 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"a"}
!14 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"o"}
;;; chosen
declare i1 @air.is_null_visible_function_table(ptr addrspace(1))
declare i32 @air.get_size_visible_function_table(ptr addrspace(1))
declare ptr @air.get_function_pointer_visible_function_table(ptr addrspace(1), i32)
define void @chosen(ptr addrspace(1) %t, ptr addrspace(1) %o, i32 %i) {
  %none = call i1 @air.is_null_visible_function_table(ptr addrspace(1) %t)
  %all = call i32 @air.get_size_visible_function_table(ptr addrspace(1) %t)
  %size = select i1 %none, i32 77, i32 %all
  %f = call ptr @air.get_function_pointer_visible_function_table(ptr addrspace(1) %t, i32 %i)
  %gone = icmp eq ptr %f, null
  br i1 %gone, label %done, label %ask
ask:
  %said = call i32 %f(i32 %i)
  br label %done
done:
  %x = phi i32 [ 1000, %0 ], [ %said, %ask ]
  %y = add i32 %x, %size
  %n = zext i32 %i to i64
  %p = getelementptr inbounds i32, ptr addrspace(1) %o, i64 %n
  store i32 %y, ptr addrspace(1) %p, align 4
  ret void
}
!air.kernel = !{!500}
!500 = !{ptr @chosen, !501, !502}
!501 = !{}
!502 = !{!503, !504, !505}
!503 = !{i32 0, !"air.visible_function_table", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"visible_function_table", !"air.arg_name", !"t"}
!504 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"o"}
!505 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
;;; twice
define i32 @twice(i32 %i) {
  %x = shl i32 %i, 1
  ret i32 %x
}
!air.visible = !{!510}
!510 = !{ptr @twice, !511, !512}
!511 = !{!513}
!512 = !{!514}
!513 = !{!"air.visible_output", !"air.arg_type_name", !"uint"}
!514 = !{i32 0, !"air.visible_input", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
;;; less
define i32 @less(i32 %i) {
  %x = sub i32 %i, 5
  ret i32 %x
}
!air.visible = !{!520}
!520 = !{ptr @less, !521, !522}
!521 = !{!523}
!522 = !{!524}
!523 = !{!"air.visible_output", !"air.arg_type_name", !"uint"}
!524 = !{i32 0, !"air.visible_input", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
;;; turns
define void @turns(ptr addrspace(1) %o, i32 %i) {
  %n = zext i32 %i to i64
  %p = getelementptr inbounds i32, ptr addrspace(1) %o, i64 %n
  %low = trunc i32 %i to i1
  br i1 %low, label %b, label %a
a:
  %ar = phi i32 [ 0, %0 ], [ %bn, %b ]
  %av = phi i32 [ 1, %0 ], [ %bw, %b ]
  %aw = shl i32 %av, 1
  %an = add i32 %ar, 1
  %ad = icmp uge i32 %an, %i
  br i1 %ad, label %done, label %b
b:
  %br = phi i32 [ 0, %0 ], [ %an, %a ]
  %bv = phi i32 [ 1, %0 ], [ %aw, %a ]
  %bw = add i32 %bv, 3
  %bn = add i32 %br, 1
  %bd = icmp uge i32 %bn, %i
  br i1 %bd, label %done, label %a
done:
  %x = phi i32 [ %aw, %a ], [ %bw, %b ]
  store i32 %x, ptr addrspace(1) %p, align 4
  ret void
}
!air.kernel = !{!530}
!530 = !{ptr @turns, !531, !532}
!531 = !{}
!532 = !{!533, !534}
!533 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"o"}
!534 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}

;;; laps
define void @laps(ptr addrspace(1) %o, i32 %i) {
  %n = zext i32 %i to i64
  %p = getelementptr inbounds i32, ptr addrspace(1) %o, i64 %n
  %low = and i32 %i, 3
  switch i32 %low, label %none [
    i32 0, label %a
    i32 3, label %d
    i32 2, label %c
    i32 1, label %b
  ]
a:
  %ar = phi i32 [ 0, %0 ], [ %dn, %d ]
  %av = phi i32 [ 1, %0 ], [ %dw, %d ]
  %aw = shl i32 %av, 1
  br label %b
b:
  %br = phi i32 [ 0, %0 ], [ %ar, %a ]
  %bv = phi i32 [ 1, %0 ], [ %aw, %a ]
  %bw = add i32 %bv, 3
  br label %c
c:
  %cr = phi i32 [ 0, %0 ], [ %br, %b ]
  %cv = phi i32 [ 1, %0 ], [ %bw, %b ]
  %cw = mul i32 %cv, 5
  br label %d
d:
  %dr = phi i32 [ 0, %0 ], [ %cr, %c ]
  %dv = phi i32 [ 1, %0 ], [ %cw, %c ]
  %dw = add i32 %dv, 7
  %dn = add i32 %dr, 1
  %dd = icmp ugt i32 %dn, %i
  br i1 %dd, label %done, label %a
done:
  store i32 %dw, ptr addrspace(1) %p, align 4
  ret void
none:
  unreachable
}
!air.kernel = !{!560}
!560 = !{ptr @laps, !561, !562}
!561 = !{}
!562 = !{!563, !564}
!563 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"o"}
!564 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}

;;; chain
define void @chain(ptr addrspace(2) %heads, ptr addrspace(1) %o, i32 %i) {
  %n = zext i32 %i to i64
  %h = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %heads, i64 %n
  %first = load ptr addrspace(1), ptr addrspace(2) %h, align 8
  %none = icmp eq ptr addrspace(1) %first, null
  br i1 %none, label %done, label %node
node:
  %p = phi ptr addrspace(1) [ %first, %0 ], [ %next, %node ]
  %sum = phi i32 [ 0, %0 ], [ %more, %node ]
  %vp = getelementptr inbounds i8, ptr addrspace(1) %p, i64 8
  %v = load i32, ptr addrspace(1) %vp, align 8
  %tens = mul i32 %sum, 10
  %more = add i32 %tens, %v
  %seen = getelementptr inbounds i8, ptr addrspace(1) %p, i64 12
  store i32 %more, ptr addrspace(1) %seen, align 4
  %next = load ptr addrspace(1), ptr addrspace(1) %p, align 8
  %end = icmp eq ptr addrspace(1) %next, null
  br i1 %end, label %done, label %node
done:
  %x = phi i32 [ 7, %0 ], [ %more, %node ]
  %w = getelementptr inbounds i32, ptr addrspace(1) %o, i64 %n
  store i32 %x, ptr addrspace(1) %w, align 4
  ret void
}
!air.kernel = !{!540}
!540 = !{ptr @chain, !541, !542}
!541 = !{}
!542 = !{!543, !544, !545}
!543 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"void", !"air.arg_name", !"heads"}
!544 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"o"}
!545 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}

;;; slots
@_ZL1N = internal unnamed_addr addrspace(2) global i32 undef, align 4
@llvm.global_ctors = appending global [1 x { i32, ptr, ptr }] [{ i32, ptr, ptr } { i32 65535, ptr @_GLOBAL__sub_I_slots.metal, ptr null }]
define internal void @_GLOBAL__sub_I_slots.metal() section "air.static_init" {
  store i32 64, ptr addrspace(2) @_ZL1N, align 4
  ret void
}
declare { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1), ptr addrspace(2), <2 x i32>, <2 x i32>, i32, i32)
declare void @air.write_texture_2d.u.v4i32(ptr addrspace(1), <2 x i32>, <4 x i32>, i32, i32)
declare ptr addrspace(2) @air.get_read_sampler()
define void @slots(ptr addrspace(2) %in, ptr addrspace(2) %out, ptr addrspace(1) %b) {
  %k = load i32, ptr addrspace(1) %b, align 4
  %w = zext i32 %k to i64
  %a1 = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %in, i64 %w
  %t = load ptr addrspace(1), ptr addrspace(2) %a1, align 8
  %q = call ptr addrspace(2) @air.get_read_sampler()
  %r = call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1) %t, ptr addrspace(2) %q, <2 x i32> zeroinitializer, <2 x i32> zeroinitializer, i32 0, i32 0)
  %x = extractvalue { <4 x i32>, i8 } %r, 0
  %y = mul <4 x i32> %x, <i32 3, i32 3, i32 3, i32 3>
  %a2 = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %out, i64 %w
  %u = load ptr addrspace(1), ptr addrspace(2) %a2, align 8
  call void @air.write_texture_2d.u.v4i32(ptr addrspace(1) %u, <2 x i32> zeroinitializer, <4 x i32> %y, i32 0, i32 2)
  ret void
}
!air.kernel = !{!10}
!10 = !{ptr @slots, !11, !12}
!11 = !{}
!12 = !{!13, !14, !15}
!13 = !{i32 0, !"air.texture", !"air.location_index", ptr addrspace(2) @_ZL1N, ptr addrspace(2) @_ZL1N, !"air.read", !"air.arg_type_name", !"array<texture2d<uint, read>, N>", !"air.arg_name", !"in"}
!14 = !{i32 1, !"air.texture", !"air.location_index", i32 0, ptr addrspace(2) @_ZL1N, !"air.write", !"air.arg_type_name", !"array<texture2d<uint, write>, N>", !"air.arg_name", !"out"}
!15 = !{i32 2, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b"}

;;; far
declare { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1), ptr addrspace(2), <2 x i32>, <2 x i32>, i32, i32)
declare void @air.write_texture_2d.u.v4i32(ptr addrspace(1), <2 x i32>, <4 x i32>, i32, i32)
declare i32 @air.get_num_mip_levels_texture_2d(ptr addrspace(1))
declare ptr addrspace(2) @air.get_read_sampler()
define void @far(ptr addrspace(1) %none, ptr addrspace(1) %in, ptr addrspace(1) %out) {
  %q = call ptr addrspace(2) @air.get_read_sampler()
  %r = call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1) %in, ptr addrspace(2) %q, <2 x i32> zeroinitializer, <2 x i32> zeroinitializer, i32 0, i32 0)
  %x = extractvalue { <4 x i32>, i8 } %r, 0
  %n = call i32 @air.get_num_mip_levels_texture_2d(ptr addrspace(1) %out)
  %h = mul i32 %n, 1000
  %v = insertelement <4 x i32> zeroinitializer, i32 %h, i64 0
  %y = add <4 x i32> %x, %v
  call void @air.write_texture_2d.u.v4i32(ptr addrspace(1) %out, <2 x i32> zeroinitializer, <4 x i32> %y, i32 0, i32 2)
  ret void
}
!air.kernel = !{!10}
!10 = !{ptr @far, !11, !12}
!11 = !{}
!12 = !{!13, !14, !15}
!13 = !{i32 0, !"air.texture", !"air.location_index", i32 127, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<uint, read>", !"air.arg_name", !"none"}
!14 = !{i32 1, !"air.texture", !"air.location_index", i32 64, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<uint, read>", !"air.arg_name", !"in"}
!15 = !{i32 2, !"air.texture", !"air.location_index", i32 100, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<uint, write>", !"air.arg_name", !"out"}

;;; kept
@held = internal unnamed_addr addrspace(3) global [4 x i32] undef, align 4
declare void @air.wg.barrier(i32, i32)
declare i1 @air.is_threadgroup_pointer(ptr addrspace(8))
declare i32 @air.atomic.generic.add.u.i32(ptr addrspace(8), i32, i32, i32, i1)
define void @kept(ptr addrspace(1) %k, ptr addrspace(1) %o, i32 %i) {
  %n = zext i32 %i to i64
  %own = getelementptr inbounds [4 x i32], ptr addrspace(3) @held, i64 0, i64 %n
  %v = add i32 %i, 5
  store i32 %v, ptr addrspace(3) %own, align 4
  %far = add i64 %n, 8
  %word = getelementptr inbounds i64, ptr addrspace(1) %k, i64 %far
  %a = addrspacecast ptr addrspace(3) %own to ptr addrspace(8)
  %b = addrspacecast ptr addrspace(1) %word to ptr addrspace(8)
  %odd = and i32 %i, 1
  %even = icmp eq i32 %odd, 0
  %p = select i1 %even, ptr addrspace(8) %a, ptr addrspace(8) %b
  %at = getelementptr inbounds ptr addrspace(8), ptr addrspace(1) %k, i64 %n
  store ptr addrspace(8) %p, ptr addrspace(1) %at, align 8
  call void @air.wg.barrier(i32 3, i32 1)
  %r = add i32 %i, 1
  %m = and i32 %r, 3
  %w = zext i32 %m to i64
  %from = getelementptr inbounds ptr addrspace(8), ptr addrspace(1) %k, i64 %w
  %q = load ptr addrspace(8), ptr addrspace(1) %from, align 8
  %old = call i32 @air.atomic.generic.add.u.i32(ptr addrspace(8) %q, i32 10, i32 0, i32 2, i1 true)
  %is = call i1 @air.is_threadgroup_pointer(ptr addrspace(8) %q)
  %more = select i1 %is, i32 100, i32 0
  %x = add i32 %old, %more
  %out = getelementptr inbounds i32, ptr addrspace(1) %o, i64 %n
  store i32 %x, ptr addrspace(1) %out, align 4
  ret void
}
!air.kernel = !{!540}
!540 = !{ptr @kept, !541, !542}
!541 = !{}
!542 = !{!543, !544, !545}
!543 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"ulong", !"air.arg_name", !"k"}
!544 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"o"}
!545 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
;;; high
define void @high(ptr addrspace(1) %b, <3 x i32> %at, <3 x i32> %group, <3 x i32> %groups, <3 x i32> %threads) {
  %aty = extractelement <3 x i32> %at, i64 1
  %atz = extractelement <3 x i32> %at, i64 2
  %ats = add i32 %aty, %atz
  %groupy = extractelement <3 x i32> %group, i64 1
  %groupz = extractelement <3 x i32> %group, i64 2
  %groups0 = add i32 %groupy, %groupz
  %all_y = extractelement <3 x i32> %groups, i64 1
  %all_z = extractelement <3 x i32> %groups, i64 2
  %alls = add i32 %all_y, %all_z
  %threadsy = extractelement <3 x i32> %threads, i64 1
  %threadsz = extractelement <3 x i32> %threads, i64 2
  %threadss = add i32 %threadsy, %threadsz
  %x = getelementptr inbounds i32, ptr addrspace(1) %b, i32 %ats
  %old = load i32, ptr addrspace(1) %x, align 4
  %g = mul i32 %alls, 1009
  %h = mul i32 %groups0, 1000003
  %p = add i32 %g, %h
  %q = add i32 %p, %threadss
  %n = add i32 %old, %q
  store i32 %n, ptr addrspace(1) %x, align 4
  ret void
}
!air.kernel = !{!0}
!0 = !{ptr @high, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5, !6, !7}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b"}
!4 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"at"}
!5 = !{i32 2, !"air.threadgroup_position_in_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"group"}
!6 = !{i32 3, !"air.threadgroups_per_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"groups"}
!7 = !{i32 4, !"air.threads_per_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"threads"}
;;; narrow
%narrow = type { <4 x float>, <4 x half>, <2 x half>, half }
define %narrow @narrow(ptr addrspace(1) %v, i32 %i) {
  %x = getelementptr inbounds <4 x float>, ptr addrspace(1) %v, i32 %i
  %p = load <4 x float>, ptr addrspace(1) %x, align 16
  %w = extractelement <4 x float> %p, i32 3
  %one = fptrunc float %w to half
  %x1 = fmul half %one, 0xH3266
  %x2 = fmul half %one, 0xH3666
  %x3 = fmul half %one, 0xH38CD
  %x4 = fmul half %one, 0xH3A66
  %c1 = insertelement <4 x half> undef, half %x1, i32 0
  %c2 = insertelement <4 x half> %c1, half %x2, i32 1
  %c3 = insertelement <4 x half> %c2, half %x3, i32 2
  %c4 = insertelement <4 x half> %c3, half %x4, i32 3
  %d1 = insertelement <2 x half> undef, half %x1, i32 0
  %d2 = insertelement <2 x half> %d1, half %x3, i32 1
  %r0 = insertvalue %narrow undef, <4 x float> %p, 0
  %r1 = insertvalue %narrow %r0, <4 x half> %c4, 1
  %r2 = insertvalue %narrow %r1, <2 x half> %d2, 2
  %r3 = insertvalue %narrow %r2, half %one, 3
  ret %narrow %r3
}
!air.vertex = !{!100}
!100 = !{ptr @narrow, !101, !106}
!101 = !{!102, !103, !104, !105}
!102 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"at"}
!103 = !{!"air.vertex_output", !"generated(5colorDv4_Dh)", !"air.arg_type_name", !"half4", !"air.arg_name", !"color"}
!104 = !{!"air.vertex_output", !"generated(4pairDv2_Dh)", !"air.arg_type_name", !"half2", !"air.arg_name", !"pair"}
!105 = !{!"air.vertex_output", !"generated(3oneDh)", !"air.arg_type_name", !"half", !"air.arg_name", !"one"}
!106 = !{!107, !108}
!107 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"v"}
!108 = !{i32 1, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}

;;; narrower
define <4 x half> @narrower(<4 x float> %p, <4 x half> %c, <2 x half> %d, half %one) {
  %r = extractelement <4 x half> %c, i32 3
  %g = extractelement <2 x half> %d, i32 1
  %a = extractelement <4 x half> %c, i32 1
  %c1 = insertelement <4 x half> undef, half %r, i32 0
  %c2 = insertelement <4 x half> %c1, half %g, i32 1
  %c3 = insertelement <4 x half> %c2, half %one, i32 2
  %c4 = insertelement <4 x half> %c3, half %a, i32 3
  ret <4 x half> %c4
}
!air.fragment = !{!110}
!110 = !{ptr @narrower, !111, !113}
!111 = !{!112}
!112 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"half4"}
!113 = !{!114, !115, !116, !117}
!114 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"at"}
!115 = !{i32 1, !"air.fragment_input", !"generated(5colorDv4_Dh)", !"air.center", !"air.perspective", !"air.arg_type_name", !"half4", !"air.arg_name", !"color"}
!116 = !{i32 2, !"air.fragment_input", !"generated(4pairDv2_Dh)", !"air.center", !"air.perspective", !"air.arg_type_name", !"half2", !"air.arg_name", !"pair"}
!117 = !{i32 3, !"air.fragment_input", !"generated(3oneDh)", !"air.center", !"air.perspective", !"air.arg_type_name", !"half", !"air.arg_name", !"one"}

;;; fade
define <4 x half> @fade(<4 x half> %c, <4 x half> %under) {
  %h = fmul <4 x half> %under, <half 0xH3800, half 0xH3800, half 0xH3800, half 0xH3800>
  %r = fadd <4 x half> %h, %c
  ret <4 x half> %r
}
!air.fragment = !{!120}
!120 = !{ptr @fade, !121, !123}
!121 = !{!122}
!122 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"half4"}
!123 = !{!124, !125}
!124 = !{i32 0, !"air.fragment_input", !"generated(5colorDv4_Dh)", !"air.center", !"air.perspective", !"air.arg_type_name", !"half4", !"air.arg_name", !"color"}
!125 = !{i32 1, !"air.render_target", i32 0, !"air.arg_type_name", !"half4", !"air.arg_name", !"under"}

;;; fades
%two = type { <4 x half>, <4 x half> }
define %two @fades(<4 x half> %c, <4 x half> %under) {
  %h = fmul <4 x half> %under, <half 0xH3800, half 0xH3800, half 0xH3800, half 0xH3800>
  %r = fadd <4 x half> %h, %c
  %t0 = insertvalue %two undef, <4 x half> %under, 0
  %t1 = insertvalue %two %t0, <4 x half> %r, 1
  ret %two %t1
}
!air.fragment = !{!130}
!130 = !{ptr @fades, !131, !134}
!131 = !{!132, !133}
!132 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"half4"}
!133 = !{!"air.render_target", i32 1, i32 0, !"air.arg_type_name", !"half4"}
!134 = !{!135, !136}
!135 = !{i32 0, !"air.fragment_input", !"generated(5colorDv4_Dh)", !"air.center", !"air.perspective", !"air.arg_type_name", !"half4", !"air.arg_name", !"color"}
!136 = !{i32 1, !"air.render_target", i32 1, !"air.arg_type_name", !"half4", !"air.arg_name", !"under"}

;;; trade
%two = type { <4 x half>, <4 x half> }
define %two @trade(<4 x half> %c, <4 x half> %a, <4 x half> %b) {
  %h = fmul <4 x half> %a, <half 0xH3800, half 0xH3800, half 0xH3800, half 0xH3800>
  %r = fadd <4 x half> %h, %c
  %t0 = insertvalue %two undef, <4 x half> %b, 0
  %t1 = insertvalue %two %t0, <4 x half> %r, 1
  ret %two %t1
}
!air.fragment = !{!140}
!140 = !{ptr @trade, !141, !144}
!141 = !{!142, !143}
!142 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"half4"}
!143 = !{!"air.render_target", i32 1, i32 0, !"air.arg_type_name", !"half4"}
!144 = !{!145, !146, !147}
!145 = !{i32 0, !"air.fragment_input", !"generated(5colorDv4_Dh)", !"air.center", !"air.perspective", !"air.arg_type_name", !"half4", !"air.arg_name", !"color"}
!146 = !{i32 1, !"air.render_target", i32 0, !"air.arg_type_name", !"half4", !"air.arg_name", !"a"}
!147 = !{i32 2, !"air.render_target", i32 1, !"air.arg_type_name", !"half4", !"air.arg_name", !"b"}

;;; deep
define void @deep(ptr addrspace(1) %b, <3 x i32> %g, <3 x i32> %l, i32 %n, <3 x i32> %s) {
  %gx = extractelement <3 x i32> %g, i64 0
  %gy = extractelement <3 x i32> %g, i64 1
  %gz = extractelement <3 x i32> %g, i64 2
  %lx = extractelement <3 x i32> %l, i64 0
  %ly = extractelement <3 x i32> %l, i64 1
  %lz = extractelement <3 x i32> %l, i64 2
  %sx = extractelement <3 x i32> %s, i64 0
  %sy = extractelement <3 x i32> %s, i64 1
  %sz = extractelement <3 x i32> %s, i64 2
  %h = mul i32 %gz, 4
  %r = add i32 %h, %gy
  %q = mul i32 %r, 6
  %i = add i32 %q, %gx
  %x = getelementptr inbounds <4 x i32>, ptr addrspace(1) %b, i32 %i
  %l1 = shl i32 %ly, 8
  %l2 = shl i32 %lz, 16
  %l3 = or i32 %lx, %l1
  %l4 = or i32 %l3, %l2
  %s1 = shl i32 %sy, 8
  %s2 = shl i32 %sz, 16
  %s3 = or i32 %sx, %s1
  %s4 = or i32 %s3, %s2
  %v0 = insertelement <4 x i32> <i32 undef, i32 undef, i32 undef, i32 1>, i32 %l4, i64 0
  %v1 = insertelement <4 x i32> %v0, i32 %n, i64 1
  %v2 = insertelement <4 x i32> %v1, i32 %s4, i64 2
  store <4 x i32> %v2, ptr addrspace(1) %x, align 16
  ret void
}
!air.kernel = !{!150}
!150 = !{ptr @deep, !151, !152}
!151 = !{}
!152 = !{!153, !154, !155, !156, !157}
!153 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"uint4", !"air.arg_name", !"b"}
!154 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"g"}
!155 = !{i32 2, !"air.thread_position_in_threadgroup", !"air.arg_type_name", !"uint3", !"air.arg_name", !"l"}
!156 = !{i32 3, !"air.thread_index_in_threadgroup", !"air.arg_type_name", !"uint", !"air.arg_name", !"n"}
!157 = !{i32 4, !"air.threads_per_threadgroup", !"air.arg_type_name", !"uint3", !"air.arg_name", !"s"}

;;; punned
define void @punned(ptr addrspace(1) %b, i32 %i) {
  %s = alloca [2 x i64], align 8
  %x = getelementptr inbounds i32, ptr addrspace(1) %b, i32 %i
  %v = load i32, ptr addrspace(1) %x, align 4
  %j = and i32 %v, 1
  %o = xor i32 %j, 1
  %p = getelementptr inbounds [2 x i64], ptr %s, i32 0, i32 %j
  %q = getelementptr inbounds [2 x i64], ptr %s, i32 0, i32 %o
  store i64 -2401053089206453570, ptr %p, align 8
  store i64 81985529216486895, ptr %q, align 8
  %f = uitofp i32 %v to float
  store float %f, ptr %p, align 8
  %a = load i64, ptr %p, align 8
  %al = trunc i64 %a to i32
  %as = lshr i64 %a, 32
  %ah = trunc i64 %as to i32
  %c = load i64, ptr %q, align 8
  %cl = trunc i64 %c to i32
  %r0 = add i32 %al, %ah
  %r1 = add i32 %r0, %cl
  store i32 %r1, ptr addrspace(1) %x, align 4
  ret void
}
!air.kernel = !{!160}
!160 = !{ptr @punned, !161, !162}
!161 = !{}
!162 = !{!163, !164}
!163 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b"}
!164 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}

;;; faces
@__air_sampler_state = internal addrspace(2) constant [2 x i64] [i64 34901797601023049, i64 0], align 8
define void @faces(ptr addrspace(1) %b, ptr addrspace(1) %t, i32 %i) {
  %k = zext i32 %i to i64
  %px = getelementptr inbounds <4 x float>, ptr addrspace(1) %b, i64 %k
  %d = load <4 x float>, ptr addrspace(1) %px, align 16
  %at = shufflevector <4 x float> %d, <4 x float> poison, <3 x i32> <i32 0, i32 1, i32 2>
  %r = tail call { <4 x float>, i8 } @air.read_texture_cube.v4f32(ptr addrspace(1) %t, <2 x i32> <i32 3, i32 1>, i32 %i, i32 0)
  %rv = extractvalue { <4 x float>, i8 } %r, 0
  %rx = extractelement <4 x float> %rv, i64 0
  %s = tail call { <4 x float>, i8 } @air.sample_texture_cube.v4f32(ptr addrspace(1) %t, ptr addrspace(2) @__air_sampler_state, <3 x float> %at, i1 true, float 0.0, float 0.0, i32 0)
  %sv = extractvalue { <4 x float>, i8 } %s, 0
  %sx = extractelement <4 x float> %sv, i64 0
  %o1 = insertelement <4 x float> %d, float %rx, i64 0
  %o2 = insertelement <4 x float> %o1, float %sx, i64 1
  store <4 x float> %o2, ptr addrspace(1) %px, align 16
  ret void
}
declare { <4 x float>, i8 } @air.read_texture_cube.v4f32(ptr addrspace(1), <2 x i32>, i32, i32)
declare { <4 x float>, i8 } @air.sample_texture_cube.v4f32(ptr addrspace(1), ptr addrspace(2), <3 x float>, i1, float, float, i32)
!air.kernel = !{!90}
!air.sampler_states = !{!96}
!90 = !{ptr @faces, !91, !92}
!91 = !{}
!92 = !{!93, !94, !95}
!93 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"b"}
!94 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texturecube<float, sample>", !"air.arg_name", !"t"}
!95 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
!96 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state}

;;; unordered
define void @unordered(ptr addrspace(1) %b, ptr addrspace(2) %c, i32 %i) {
  %x = getelementptr inbounds float, ptr addrspace(1) %b, i32 %i
  %v = load float, ptr addrspace(1) %x, align 4
  %k = load <4 x float>, ptr addrspace(2) %c, align 16
  %k0 = extractelement <4 x float> %k, i64 0
  %k1 = extractelement <4 x float> %k, i64 1
  %o0 = fcmp ord float %k0, %v
  %u0 = fcmp uno float %k0, %v
  %o1 = fcmp ord float %k1, %v
  %u1 = fcmp uno float %k1, %v
  %r0 = select i1 %o0, float 1.0, float 0.0
  %r1 = select i1 %u0, float 2.0, float 0.0
  %r2 = select i1 %o1, float 4.0, float 0.0
  %r3 = select i1 %u1, float 8.0, float 0.0
  %s0 = fadd float %r0, %r1
  %s1 = fadd float %r2, %r3
  %s = fadd float %s0, %s1
  %j = add i32 %i, 64
  %y = getelementptr inbounds float, ptr addrspace(1) %b, i32 %j
  store float %s, ptr addrspace(1) %y, align 4
  ret void
}
!air.kernel = !{!140}
!140 = !{ptr @unordered, !141, !142}
!141 = !{}
!142 = !{!143, !144, !145}
!143 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"b"}
!144 = !{i32 1, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"c"}
!145 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}

;;; copy
define void @copy(ptr addrspace(1) %t, ptr addrspace(1) %u) {
  %r = tail call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) null, <2 x i32> zeroinitializer, <2 x i32> zeroinitializer, i32 0, i32 3)
  %v = extractvalue { <4 x float>, i8 } %r, 0
  tail call void @air.write_texture_2d.v4f32(ptr addrspace(1) %u, <2 x i32> zeroinitializer, <4 x float> %v, i32 0, i32 2)
  ret void
}
declare { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x i32>, <2 x i32>, i32, i32)
declare void @air.write_texture_2d.v4f32(ptr addrspace(1), <2 x i32>, <4 x float>, i32, i32)
!air.kernel = !{!0}
!0 = !{ptr @copy, !1, !2}
!1 = !{}
!2 = !{!3, !4}
!3 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.arg_type_name", !"texture2d<float, read_write>", !"air.arg_name", !"t"}
!4 = !{i32 1, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<float, write>", !"air.arg_name", !"u"}
;;; calls
define void @calls(ptr addrspace(1) %b) {
  tail call void @halves.MTL_VISIBLE_FN_REF(ptr addrspace(1) %b, float 3.0)
  %x = load float, ptr addrspace(1) %b, align 4
  tail call void @halves.MTL_VISIBLE_FN_REF(ptr addrspace(1) %b, float %x)
  ret void
}
declare void @halves.MTL_VISIBLE_FN_REF(ptr addrspace(1), float)
!air.kernel = !{!0}
!0 = !{ptr @calls, !1, !2}
!1 = !{}
!2 = !{!3}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"b"}
;;; halves
define float @helper(float %x) noinline {
  %y = fadd float %x, 1.0
  ret float %y
}
define float @halves(ptr addrspace(1) %b, <2 x half> %h, i32 %unused) {
  %h0 = extractelement <2 x half> %h, i64 0
  %h1 = extractelement <2 x half> %h, i64 1
  %f0 = fpext half %h0 to float
  %f1 = fpext half %h1 to float
  %f = fadd float %f0, %f1
  %y = tail call float @helper(float %f)
  store float %y, ptr addrspace(1) %b, align 4
  ret float %y
}
!air.visible = !{!0}
!0 = !{ptr @halves, !1, !1}
!1 = !{}

;;; pick
define <4 x float> @pick(ptr addrspace(1) %v, i32 %i) {
  %x = getelementptr inbounds <4 x float>, ptr addrspace(1) %v, i32 %i
  %p = load <4 x float>, ptr addrspace(1) %x, align 16
  %t = extractelement <4 x float> %p, i64 2
  %k = fptoui float %t to i32
  %m = and i32 %k, 3
  switch i32 %m, label %never [ i32 0, label %a
    i32 1, label %b
    i32 2, label %c
    i32 3, label %d ]
never:
  unreachable
a:
  %av = fadd float %t, 1.0
  br label %d
b:
  %bv = fadd float %t, 2.0
  br label %d
c:
  %cv = fadd float %t, 3.0
  br label %d
d:
  %w = phi float [ %av, %a ], [ %bv, %b ], [ %cv, %c ], [ 8.0, %0 ]
  %y = insertelement <4 x float> %p, float %w, i64 3
  %z = insertelement <4 x float> %y, float 0.0, i64 2
  ret <4 x float> %z
}
!air.vertex = !{!10}
!10 = !{ptr @pick, !11, !13}
!11 = !{!12}
!12 = !{!"air.position", !"air.arg_type_name", !"float4"}
!13 = !{!14, !15}
!14 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"v"}
!15 = !{i32 1, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}

;;; place
%placed = type <{ <4 x float>, <4 x float> }>
define %placed @place(ptr addrspace(1) %v, i32 %i) {
  %x = getelementptr inbounds <4 x float>, ptr addrspace(1) %v, i32 %i
  %p = load <4 x float>, ptr addrspace(1) %x, align 16
  %a = extractelement <4 x float> %p, i64 2
  %b = extractelement <4 x float> %p, i64 3
  %m = fmul fast float %a, %b
  %z = fadd fast float %m, 0x3FB99999A0000000
  %p1 = insertelement <4 x float> %p, float %z, i64 2
  %p2 = insertelement <4 x float> %p1, float 1.0, i64 3
  %c1 = insertelement <4 x float> <float 0.0, float 1.0, float 1.0, float 1.0>, float 1.0, i64 0
  %r0 = insertvalue %placed undef, <4 x float> %p2, 0
  %r1 = insertvalue %placed %r0, <4 x float> %c1, 1
  ret %placed %r1
}
!air.vertex = !{!10}
!10 = !{ptr @place, !11, !13}
!11 = !{!12, !16}
!12 = !{!"air.position", !"air.arg_type_name", !"float4"}
!16 = !{!"air.vertex_output", !"generated(5colorDv4_f)", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!13 = !{!14, !15}
!14 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"v"}
!15 = !{i32 1, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}

;;; again
%placed = type <{ <4 x float>, <4 x float> }>
define %placed @again(ptr addrspace(1) %v, i32 %i) {
  %x = getelementptr inbounds <4 x float>, ptr addrspace(1) %v, i32 %i
  %p = load <4 x float>, ptr addrspace(1) %x, align 16
  %a = extractelement <4 x float> %p, i64 2
  %b = extractelement <4 x float> %p, i64 3
  %m = fmul fast float %a, %b
  %z = fadd fast float %m, 0x3FB99999A0000000
  %p1 = insertelement <4 x float> %p, float %z, i64 2
  %p2 = insertelement <4 x float> %p1, float 1.0, i64 3
  %c1 = insertelement <4 x float> <float 0.0, float 1.0, float 1.0, float 1.0>, float %m, i64 0
  %r0 = insertvalue %placed undef, <4 x float> %p2, 0
  %r1 = insertvalue %placed %r0, <4 x float> %c1, 1
  ret %placed %r1
}
!air.vertex = !{!10}
!10 = !{ptr @again, !11, !13}
!11 = !{!12, !16}
!12 = !{!"air.position", !"air.arg_type_name", !"float4"}
!16 = !{!"air.vertex_output", !"generated(5colorDv4_f)", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!13 = !{!14, !15}
!14 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"v"}
!15 = !{i32 1, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}

;;; pairs
@__air_sampler_state = internal addrspace(2) constant [2 x i64] [i64 34901797601017929, i64 0], align 8
@__air_sampler_state.1 = internal addrspace(2) constant [2 x i64] [i64 34901797601017856, i64 0], align 8
declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)
define void @pairs(ptr addrspace(1) %b, ptr addrspace(2) %t) {
  %e0 = fadd float 0.0, 0.0
  %e0a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 0  %e0t = load ptr addrspace(1), ptr addrspace(2) %e0a, align 8  %e0s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e0t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e0v = extractvalue { <4 x float>, i8 } %e0s, 0  %e0x = extractelement <4 x float> %e0v, i64 0  %e0m = fmul float %e0x, 1.0  %e1 = fadd float %e0, %e0m
  %e1a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 1  %e1t = load ptr addrspace(1), ptr addrspace(2) %e1a, align 8  %e1s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e1t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e1v = extractvalue { <4 x float>, i8 } %e1s, 0  %e1x = extractelement <4 x float> %e1v, i64 0  %e1m = fmul float %e1x, 2.0  %e2 = fadd float %e1, %e1m
  %e2a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 2  %e2t = load ptr addrspace(1), ptr addrspace(2) %e2a, align 8  %e2s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e2t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e2v = extractvalue { <4 x float>, i8 } %e2s, 0  %e2x = extractelement <4 x float> %e2v, i64 0  %e2m = fmul float %e2x, 3.0  %e3 = fadd float %e2, %e2m
  %e3a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 3  %e3t = load ptr addrspace(1), ptr addrspace(2) %e3a, align 8  %e3s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e3t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e3v = extractvalue { <4 x float>, i8 } %e3s, 0  %e3x = extractelement <4 x float> %e3v, i64 0  %e3m = fmul float %e3x, 4.0  %e4 = fadd float %e3, %e3m
  %e4a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 4  %e4t = load ptr addrspace(1), ptr addrspace(2) %e4a, align 8  %e4s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e4t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e4v = extractvalue { <4 x float>, i8 } %e4s, 0  %e4x = extractelement <4 x float> %e4v, i64 0  %e4m = fmul float %e4x, 5.0  %e5 = fadd float %e4, %e4m
  %e5a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 5  %e5t = load ptr addrspace(1), ptr addrspace(2) %e5a, align 8  %e5s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e5t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e5v = extractvalue { <4 x float>, i8 } %e5s, 0  %e5x = extractelement <4 x float> %e5v, i64 0  %e5m = fmul float %e5x, 6.0  %e6 = fadd float %e5, %e5m
  %e6a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 6  %e6t = load ptr addrspace(1), ptr addrspace(2) %e6a, align 8  %e6s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e6t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e6v = extractvalue { <4 x float>, i8 } %e6s, 0  %e6x = extractelement <4 x float> %e6v, i64 0  %e6m = fmul float %e6x, 7.0  %e7 = fadd float %e6, %e6m
  %e7a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 7  %e7t = load ptr addrspace(1), ptr addrspace(2) %e7a, align 8  %e7s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e7t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e7v = extractvalue { <4 x float>, i8 } %e7s, 0  %e7x = extractelement <4 x float> %e7v, i64 0  %e7m = fmul float %e7x, 8.0  %e8 = fadd float %e7, %e7m
  %e8a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 8  %e8t = load ptr addrspace(1), ptr addrspace(2) %e8a, align 8  %e8s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e8t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e8v = extractvalue { <4 x float>, i8 } %e8s, 0  %e8x = extractelement <4 x float> %e8v, i64 0  %e8m = fmul float %e8x, 9.0  %e9 = fadd float %e8, %e8m
  %e9a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 9  %e9t = load ptr addrspace(1), ptr addrspace(2) %e9a, align 8  %e9s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e9t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e9v = extractvalue { <4 x float>, i8 } %e9s, 0  %e9x = extractelement <4 x float> %e9v, i64 0  %e9m = fmul float %e9x, 10.0  %e10 = fadd float %e9, %e9m
  %e10a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 10  %e10t = load ptr addrspace(1), ptr addrspace(2) %e10a, align 8  %e10s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e10t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e10v = extractvalue { <4 x float>, i8 } %e10s, 0  %e10x = extractelement <4 x float> %e10v, i64 0  %e10m = fmul float %e10x, 11.0  %e11 = fadd float %e10, %e10m
  %e11a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 11  %e11t = load ptr addrspace(1), ptr addrspace(2) %e11a, align 8  %e11s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e11t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e11v = extractvalue { <4 x float>, i8 } %e11s, 0  %e11x = extractelement <4 x float> %e11v, i64 0  %e11m = fmul float %e11x, 12.0  %e12 = fadd float %e11, %e11m
  %e12a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 12  %e12t = load ptr addrspace(1), ptr addrspace(2) %e12a, align 8  %e12s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e12t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e12v = extractvalue { <4 x float>, i8 } %e12s, 0  %e12x = extractelement <4 x float> %e12v, i64 0  %e12m = fmul float %e12x, 13.0  %e13 = fadd float %e12, %e12m
  %e13a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 13  %e13t = load ptr addrspace(1), ptr addrspace(2) %e13a, align 8  %e13s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e13t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e13v = extractvalue { <4 x float>, i8 } %e13s, 0  %e13x = extractelement <4 x float> %e13v, i64 0  %e13m = fmul float %e13x, 14.0  %e14 = fadd float %e13, %e13m
  %e14a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 14  %e14t = load ptr addrspace(1), ptr addrspace(2) %e14a, align 8  %e14s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e14t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e14v = extractvalue { <4 x float>, i8 } %e14s, 0  %e14x = extractelement <4 x float> %e14v, i64 0  %e14m = fmul float %e14x, 15.0  %e15 = fadd float %e14, %e14m
  %e15a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 15  %e15t = load ptr addrspace(1), ptr addrspace(2) %e15a, align 8  %e15s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e15t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e15v = extractvalue { <4 x float>, i8 } %e15s, 0  %e15x = extractelement <4 x float> %e15v, i64 0  %e15m = fmul float %e15x, 16.0  %e16 = fadd float %e15, %e15m
  %e16a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 16  %e16t = load ptr addrspace(1), ptr addrspace(2) %e16a, align 8  %e16s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e16t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e16v = extractvalue { <4 x float>, i8 } %e16s, 0  %e16x = extractelement <4 x float> %e16v, i64 0  %e16m = fmul float %e16x, 17.0  %e17 = fadd float %e16, %e16m
  %e17a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 17  %e17t = load ptr addrspace(1), ptr addrspace(2) %e17a, align 8  %e17s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e17t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e17v = extractvalue { <4 x float>, i8 } %e17s, 0  %e17x = extractelement <4 x float> %e17v, i64 0  %e17m = fmul float %e17x, 18.0  %e18 = fadd float %e17, %e17m
  %e18a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 18  %e18t = load ptr addrspace(1), ptr addrspace(2) %e18a, align 8  %e18s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e18t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e18v = extractvalue { <4 x float>, i8 } %e18s, 0  %e18x = extractelement <4 x float> %e18v, i64 0  %e18m = fmul float %e18x, 19.0  %e19 = fadd float %e18, %e18m
  %e19a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 19  %e19t = load ptr addrspace(1), ptr addrspace(2) %e19a, align 8  %e19s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e19t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e19v = extractvalue { <4 x float>, i8 } %e19s, 0  %e19x = extractelement <4 x float> %e19v, i64 0  %e19m = fmul float %e19x, 20.0  %e20 = fadd float %e19, %e19m
  %e20a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 20  %e20t = load ptr addrspace(1), ptr addrspace(2) %e20a, align 8  %e20s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e20t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e20v = extractvalue { <4 x float>, i8 } %e20s, 0  %e20x = extractelement <4 x float> %e20v, i64 0  %e20m = fmul float %e20x, 21.0  %e21 = fadd float %e20, %e20m
  %e21a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 21  %e21t = load ptr addrspace(1), ptr addrspace(2) %e21a, align 8  %e21s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e21t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e21v = extractvalue { <4 x float>, i8 } %e21s, 0  %e21x = extractelement <4 x float> %e21v, i64 0  %e21m = fmul float %e21x, 22.0  %e22 = fadd float %e21, %e21m
  %e22a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 22  %e22t = load ptr addrspace(1), ptr addrspace(2) %e22a, align 8  %e22s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e22t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e22v = extractvalue { <4 x float>, i8 } %e22s, 0  %e22x = extractelement <4 x float> %e22v, i64 0  %e22m = fmul float %e22x, 23.0  %e23 = fadd float %e22, %e22m
  %e23a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 23  %e23t = load ptr addrspace(1), ptr addrspace(2) %e23a, align 8  %e23s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e23t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e23v = extractvalue { <4 x float>, i8 } %e23s, 0  %e23x = extractelement <4 x float> %e23v, i64 0  %e23m = fmul float %e23x, 24.0  %e24 = fadd float %e23, %e23m
  %e24a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 24  %e24t = load ptr addrspace(1), ptr addrspace(2) %e24a, align 8  %e24s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e24t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e24v = extractvalue { <4 x float>, i8 } %e24s, 0  %e24x = extractelement <4 x float> %e24v, i64 0  %e24m = fmul float %e24x, 25.0  %e25 = fadd float %e24, %e24m
  %e25a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 25  %e25t = load ptr addrspace(1), ptr addrspace(2) %e25a, align 8  %e25s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e25t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e25v = extractvalue { <4 x float>, i8 } %e25s, 0  %e25x = extractelement <4 x float> %e25v, i64 0  %e25m = fmul float %e25x, 26.0  %e26 = fadd float %e25, %e25m
  %e26a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 26  %e26t = load ptr addrspace(1), ptr addrspace(2) %e26a, align 8  %e26s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e26t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e26v = extractvalue { <4 x float>, i8 } %e26s, 0  %e26x = extractelement <4 x float> %e26v, i64 0  %e26m = fmul float %e26x, 27.0  %e27 = fadd float %e26, %e26m
  %e27a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 27  %e27t = load ptr addrspace(1), ptr addrspace(2) %e27a, align 8  %e27s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e27t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e27v = extractvalue { <4 x float>, i8 } %e27s, 0  %e27x = extractelement <4 x float> %e27v, i64 0  %e27m = fmul float %e27x, 28.0  %e28 = fadd float %e27, %e27m
  %e28a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 28  %e28t = load ptr addrspace(1), ptr addrspace(2) %e28a, align 8  %e28s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e28t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e28v = extractvalue { <4 x float>, i8 } %e28s, 0  %e28x = extractelement <4 x float> %e28v, i64 0  %e28m = fmul float %e28x, 29.0  %e29 = fadd float %e28, %e28m
  %e29a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 29  %e29t = load ptr addrspace(1), ptr addrspace(2) %e29a, align 8  %e29s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e29t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e29v = extractvalue { <4 x float>, i8 } %e29s, 0  %e29x = extractelement <4 x float> %e29v, i64 0  %e29m = fmul float %e29x, 30.0  %e30 = fadd float %e29, %e29m
  %e30a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 30  %e30t = load ptr addrspace(1), ptr addrspace(2) %e30a, align 8  %e30s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e30t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e30v = extractvalue { <4 x float>, i8 } %e30s, 0  %e30x = extractelement <4 x float> %e30v, i64 0  %e30m = fmul float %e30x, 31.0  %e31 = fadd float %e30, %e30m
  %e31a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 31  %e31t = load ptr addrspace(1), ptr addrspace(2) %e31a, align 8  %e31s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e31t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e31v = extractvalue { <4 x float>, i8 } %e31s, 0  %e31x = extractelement <4 x float> %e31v, i64 0  %e31m = fmul float %e31x, 32.0  %e32 = fadd float %e31, %e31m
  %e32a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 32  %e32t = load ptr addrspace(1), ptr addrspace(2) %e32a, align 8  %e32s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e32t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e32v = extractvalue { <4 x float>, i8 } %e32s, 0  %e32x = extractelement <4 x float> %e32v, i64 0  %e32m = fmul float %e32x, 33.0  %e33 = fadd float %e32, %e32m
  %e33a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 33  %e33t = load ptr addrspace(1), ptr addrspace(2) %e33a, align 8  %e33s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e33t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e33v = extractvalue { <4 x float>, i8 } %e33s, 0  %e33x = extractelement <4 x float> %e33v, i64 0  %e33m = fmul float %e33x, 34.0  %e34 = fadd float %e33, %e33m
  %e34a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 34  %e34t = load ptr addrspace(1), ptr addrspace(2) %e34a, align 8  %e34s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e34t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e34v = extractvalue { <4 x float>, i8 } %e34s, 0  %e34x = extractelement <4 x float> %e34v, i64 0  %e34m = fmul float %e34x, 35.0  %e35 = fadd float %e34, %e34m
  %e35a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 35  %e35t = load ptr addrspace(1), ptr addrspace(2) %e35a, align 8  %e35s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e35t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e35v = extractvalue { <4 x float>, i8 } %e35s, 0  %e35x = extractelement <4 x float> %e35v, i64 0  %e35m = fmul float %e35x, 36.0  %e36 = fadd float %e35, %e35m
  %e36a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 36  %e36t = load ptr addrspace(1), ptr addrspace(2) %e36a, align 8  %e36s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e36t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e36v = extractvalue { <4 x float>, i8 } %e36s, 0  %e36x = extractelement <4 x float> %e36v, i64 0  %e36m = fmul float %e36x, 37.0  %e37 = fadd float %e36, %e36m
  %e37a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 37  %e37t = load ptr addrspace(1), ptr addrspace(2) %e37a, align 8  %e37s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e37t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e37v = extractvalue { <4 x float>, i8 } %e37s, 0  %e37x = extractelement <4 x float> %e37v, i64 0  %e37m = fmul float %e37x, 38.0  %e38 = fadd float %e37, %e37m
  %e38a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 38  %e38t = load ptr addrspace(1), ptr addrspace(2) %e38a, align 8  %e38s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e38t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e38v = extractvalue { <4 x float>, i8 } %e38s, 0  %e38x = extractelement <4 x float> %e38v, i64 0  %e38m = fmul float %e38x, 39.0  %e39 = fadd float %e38, %e38m
  %e39a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 39  %e39t = load ptr addrspace(1), ptr addrspace(2) %e39a, align 8  %e39s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e39t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e39v = extractvalue { <4 x float>, i8 } %e39s, 0  %e39x = extractelement <4 x float> %e39v, i64 0  %e39m = fmul float %e39x, 40.0  %e40 = fadd float %e39, %e39m
  %e40a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 40  %e40t = load ptr addrspace(1), ptr addrspace(2) %e40a, align 8  %e40s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e40t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e40v = extractvalue { <4 x float>, i8 } %e40s, 0  %e40x = extractelement <4 x float> %e40v, i64 0  %e40m = fmul float %e40x, 41.0  %e41 = fadd float %e40, %e40m
  %e41a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 41  %e41t = load ptr addrspace(1), ptr addrspace(2) %e41a, align 8  %e41s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e41t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e41v = extractvalue { <4 x float>, i8 } %e41s, 0  %e41x = extractelement <4 x float> %e41v, i64 0  %e41m = fmul float %e41x, 42.0  %e42 = fadd float %e41, %e41m
  %e42a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 42  %e42t = load ptr addrspace(1), ptr addrspace(2) %e42a, align 8  %e42s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e42t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e42v = extractvalue { <4 x float>, i8 } %e42s, 0  %e42x = extractelement <4 x float> %e42v, i64 0  %e42m = fmul float %e42x, 43.0  %e43 = fadd float %e42, %e42m
  %e43a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 43  %e43t = load ptr addrspace(1), ptr addrspace(2) %e43a, align 8  %e43s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e43t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e43v = extractvalue { <4 x float>, i8 } %e43s, 0  %e43x = extractelement <4 x float> %e43v, i64 0  %e43m = fmul float %e43x, 44.0  %e44 = fadd float %e43, %e43m
  %e44a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 44  %e44t = load ptr addrspace(1), ptr addrspace(2) %e44a, align 8  %e44s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e44t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e44v = extractvalue { <4 x float>, i8 } %e44s, 0  %e44x = extractelement <4 x float> %e44v, i64 0  %e44m = fmul float %e44x, 45.0  %e45 = fadd float %e44, %e44m
  %e45a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 45  %e45t = load ptr addrspace(1), ptr addrspace(2) %e45a, align 8  %e45s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e45t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e45v = extractvalue { <4 x float>, i8 } %e45s, 0  %e45x = extractelement <4 x float> %e45v, i64 0  %e45m = fmul float %e45x, 46.0  %e46 = fadd float %e45, %e45m
  %e46a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 46  %e46t = load ptr addrspace(1), ptr addrspace(2) %e46a, align 8  %e46s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e46t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e46v = extractvalue { <4 x float>, i8 } %e46s, 0  %e46x = extractelement <4 x float> %e46v, i64 0  %e46m = fmul float %e46x, 47.0  %e47 = fadd float %e46, %e46m
  %e47a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 47  %e47t = load ptr addrspace(1), ptr addrspace(2) %e47a, align 8  %e47s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e47t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e47v = extractvalue { <4 x float>, i8 } %e47s, 0  %e47x = extractelement <4 x float> %e47v, i64 0  %e47m = fmul float %e47x, 48.0  %e48 = fadd float %e47, %e47m
  %e48a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 48  %e48t = load ptr addrspace(1), ptr addrspace(2) %e48a, align 8  %e48s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e48t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e48v = extractvalue { <4 x float>, i8 } %e48s, 0  %e48x = extractelement <4 x float> %e48v, i64 0  %e48m = fmul float %e48x, 49.0  %e49 = fadd float %e48, %e48m
  %e49a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 49  %e49t = load ptr addrspace(1), ptr addrspace(2) %e49a, align 8  %e49s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e49t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e49v = extractvalue { <4 x float>, i8 } %e49s, 0  %e49x = extractelement <4 x float> %e49v, i64 0  %e49m = fmul float %e49x, 50.0  %e50 = fadd float %e49, %e49m
  %e50a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 50  %e50t = load ptr addrspace(1), ptr addrspace(2) %e50a, align 8  %e50s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e50t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e50v = extractvalue { <4 x float>, i8 } %e50s, 0  %e50x = extractelement <4 x float> %e50v, i64 0  %e50m = fmul float %e50x, 51.0  %e51 = fadd float %e50, %e50m
  %e51a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 51  %e51t = load ptr addrspace(1), ptr addrspace(2) %e51a, align 8  %e51s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e51t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e51v = extractvalue { <4 x float>, i8 } %e51s, 0  %e51x = extractelement <4 x float> %e51v, i64 0  %e51m = fmul float %e51x, 52.0  %e52 = fadd float %e51, %e51m
  %e52a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 52  %e52t = load ptr addrspace(1), ptr addrspace(2) %e52a, align 8  %e52s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e52t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e52v = extractvalue { <4 x float>, i8 } %e52s, 0  %e52x = extractelement <4 x float> %e52v, i64 0  %e52m = fmul float %e52x, 53.0  %e53 = fadd float %e52, %e52m
  %e53a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 53  %e53t = load ptr addrspace(1), ptr addrspace(2) %e53a, align 8  %e53s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e53t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e53v = extractvalue { <4 x float>, i8 } %e53s, 0  %e53x = extractelement <4 x float> %e53v, i64 0  %e53m = fmul float %e53x, 54.0  %e54 = fadd float %e53, %e53m
  %e54a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 54  %e54t = load ptr addrspace(1), ptr addrspace(2) %e54a, align 8  %e54s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e54t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e54v = extractvalue { <4 x float>, i8 } %e54s, 0  %e54x = extractelement <4 x float> %e54v, i64 0  %e54m = fmul float %e54x, 55.0  %e55 = fadd float %e54, %e54m
  %e55a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 55  %e55t = load ptr addrspace(1), ptr addrspace(2) %e55a, align 8  %e55s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e55t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e55v = extractvalue { <4 x float>, i8 } %e55s, 0  %e55x = extractelement <4 x float> %e55v, i64 0  %e55m = fmul float %e55x, 56.0  %e56 = fadd float %e55, %e55m
  %e56a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 56  %e56t = load ptr addrspace(1), ptr addrspace(2) %e56a, align 8  %e56s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e56t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e56v = extractvalue { <4 x float>, i8 } %e56s, 0  %e56x = extractelement <4 x float> %e56v, i64 0  %e56m = fmul float %e56x, 57.0  %e57 = fadd float %e56, %e56m
  %e57a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 57  %e57t = load ptr addrspace(1), ptr addrspace(2) %e57a, align 8  %e57s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e57t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e57v = extractvalue { <4 x float>, i8 } %e57s, 0  %e57x = extractelement <4 x float> %e57v, i64 0  %e57m = fmul float %e57x, 58.0  %e58 = fadd float %e57, %e57m
  %e58a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 58  %e58t = load ptr addrspace(1), ptr addrspace(2) %e58a, align 8  %e58s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e58t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e58v = extractvalue { <4 x float>, i8 } %e58s, 0  %e58x = extractelement <4 x float> %e58v, i64 0  %e58m = fmul float %e58x, 59.0  %e59 = fadd float %e58, %e58m
  %e59a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 59  %e59t = load ptr addrspace(1), ptr addrspace(2) %e59a, align 8  %e59s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e59t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e59v = extractvalue { <4 x float>, i8 } %e59s, 0  %e59x = extractelement <4 x float> %e59v, i64 0  %e59m = fmul float %e59x, 60.0  %e60 = fadd float %e59, %e59m
  %e60a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 60  %e60t = load ptr addrspace(1), ptr addrspace(2) %e60a, align 8  %e60s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e60t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e60v = extractvalue { <4 x float>, i8 } %e60s, 0  %e60x = extractelement <4 x float> %e60v, i64 0  %e60m = fmul float %e60x, 61.0  %e61 = fadd float %e60, %e60m
  %e61a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 61  %e61t = load ptr addrspace(1), ptr addrspace(2) %e61a, align 8  %e61s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e61t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e61v = extractvalue { <4 x float>, i8 } %e61s, 0  %e61x = extractelement <4 x float> %e61v, i64 0  %e61m = fmul float %e61x, 62.0  %e62 = fadd float %e61, %e61m
  %e62a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 62  %e62t = load ptr addrspace(1), ptr addrspace(2) %e62a, align 8  %e62s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e62t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e62v = extractvalue { <4 x float>, i8 } %e62s, 0  %e62x = extractelement <4 x float> %e62v, i64 0  %e62m = fmul float %e62x, 63.0  %e63 = fadd float %e62, %e62m
  %e63a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 63  %e63t = load ptr addrspace(1), ptr addrspace(2) %e63a, align 8  %e63s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e63t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e63v = extractvalue { <4 x float>, i8 } %e63s, 0  %e63x = extractelement <4 x float> %e63v, i64 0  %e63m = fmul float %e63x, 64.0  %e64 = fadd float %e63, %e63m
  %e64a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 64  %e64t = load ptr addrspace(1), ptr addrspace(2) %e64a, align 8  %e64s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e64t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e64v = extractvalue { <4 x float>, i8 } %e64s, 0  %e64x = extractelement <4 x float> %e64v, i64 0  %e64m = fmul float %e64x, 65.0  %e65 = fadd float %e64, %e64m
  %e65a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 65  %e65t = load ptr addrspace(1), ptr addrspace(2) %e65a, align 8  %e65s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e65t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e65v = extractvalue { <4 x float>, i8 } %e65s, 0  %e65x = extractelement <4 x float> %e65v, i64 0  %e65m = fmul float %e65x, 66.0  %e66 = fadd float %e65, %e65m
  %e66a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 66  %e66t = load ptr addrspace(1), ptr addrspace(2) %e66a, align 8  %e66s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e66t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e66v = extractvalue { <4 x float>, i8 } %e66s, 0  %e66x = extractelement <4 x float> %e66v, i64 0  %e66m = fmul float %e66x, 67.0  %e67 = fadd float %e66, %e66m
  %e67a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 67  %e67t = load ptr addrspace(1), ptr addrspace(2) %e67a, align 8  %e67s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e67t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e67v = extractvalue { <4 x float>, i8 } %e67s, 0  %e67x = extractelement <4 x float> %e67v, i64 0  %e67m = fmul float %e67x, 68.0  %e68 = fadd float %e67, %e67m
  %e68a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 68  %e68t = load ptr addrspace(1), ptr addrspace(2) %e68a, align 8  %e68s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e68t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e68v = extractvalue { <4 x float>, i8 } %e68s, 0  %e68x = extractelement <4 x float> %e68v, i64 0  %e68m = fmul float %e68x, 69.0  %e69 = fadd float %e68, %e68m
  %e69a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 69  %e69t = load ptr addrspace(1), ptr addrspace(2) %e69a, align 8  %e69s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e69t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e69v = extractvalue { <4 x float>, i8 } %e69s, 0  %e69x = extractelement <4 x float> %e69v, i64 0  %e69m = fmul float %e69x, 70.0  %e70 = fadd float %e69, %e69m
  %e70a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 70  %e70t = load ptr addrspace(1), ptr addrspace(2) %e70a, align 8  %e70s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e70t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e70v = extractvalue { <4 x float>, i8 } %e70s, 0  %e70x = extractelement <4 x float> %e70v, i64 0  %e70m = fmul float %e70x, 71.0  %e71 = fadd float %e70, %e70m
  %e71a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 71  %e71t = load ptr addrspace(1), ptr addrspace(2) %e71a, align 8  %e71s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e71t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e71v = extractvalue { <4 x float>, i8 } %e71s, 0  %e71x = extractelement <4 x float> %e71v, i64 0  %e71m = fmul float %e71x, 72.0  %e72 = fadd float %e71, %e71m
  %e72a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 72  %e72t = load ptr addrspace(1), ptr addrspace(2) %e72a, align 8  %e72s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e72t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e72v = extractvalue { <4 x float>, i8 } %e72s, 0  %e72x = extractelement <4 x float> %e72v, i64 0  %e72m = fmul float %e72x, 73.0  %e73 = fadd float %e72, %e72m
  %e73a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 73  %e73t = load ptr addrspace(1), ptr addrspace(2) %e73a, align 8  %e73s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e73t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e73v = extractvalue { <4 x float>, i8 } %e73s, 0  %e73x = extractelement <4 x float> %e73v, i64 0  %e73m = fmul float %e73x, 74.0  %e74 = fadd float %e73, %e73m
  %e74a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 74  %e74t = load ptr addrspace(1), ptr addrspace(2) %e74a, align 8  %e74s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e74t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e74v = extractvalue { <4 x float>, i8 } %e74s, 0  %e74x = extractelement <4 x float> %e74v, i64 0  %e74m = fmul float %e74x, 75.0  %e75 = fadd float %e74, %e74m
  %e75a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 75  %e75t = load ptr addrspace(1), ptr addrspace(2) %e75a, align 8  %e75s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e75t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e75v = extractvalue { <4 x float>, i8 } %e75s, 0  %e75x = extractelement <4 x float> %e75v, i64 0  %e75m = fmul float %e75x, 76.0  %e76 = fadd float %e75, %e75m
  %e76a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 76  %e76t = load ptr addrspace(1), ptr addrspace(2) %e76a, align 8  %e76s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e76t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e76v = extractvalue { <4 x float>, i8 } %e76s, 0  %e76x = extractelement <4 x float> %e76v, i64 0  %e76m = fmul float %e76x, 77.0  %e77 = fadd float %e76, %e76m
  %e77a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 77  %e77t = load ptr addrspace(1), ptr addrspace(2) %e77a, align 8  %e77s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e77t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e77v = extractvalue { <4 x float>, i8 } %e77s, 0  %e77x = extractelement <4 x float> %e77v, i64 0  %e77m = fmul float %e77x, 78.0  %e78 = fadd float %e77, %e77m
  %e78a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 78  %e78t = load ptr addrspace(1), ptr addrspace(2) %e78a, align 8  %e78s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e78t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e78v = extractvalue { <4 x float>, i8 } %e78s, 0  %e78x = extractelement <4 x float> %e78v, i64 0  %e78m = fmul float %e78x, 79.0  %e79 = fadd float %e78, %e78m
  %e79a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 79  %e79t = load ptr addrspace(1), ptr addrspace(2) %e79a, align 8  %e79s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e79t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e79v = extractvalue { <4 x float>, i8 } %e79s, 0  %e79x = extractelement <4 x float> %e79v, i64 0  %e79m = fmul float %e79x, 80.0  %e80 = fadd float %e79, %e79m
  %e80a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 80  %e80t = load ptr addrspace(1), ptr addrspace(2) %e80a, align 8  %e80s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e80t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e80v = extractvalue { <4 x float>, i8 } %e80s, 0  %e80x = extractelement <4 x float> %e80v, i64 0  %e80m = fmul float %e80x, 81.0  %e81 = fadd float %e80, %e80m
  %e81a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 81  %e81t = load ptr addrspace(1), ptr addrspace(2) %e81a, align 8  %e81s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e81t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e81v = extractvalue { <4 x float>, i8 } %e81s, 0  %e81x = extractelement <4 x float> %e81v, i64 0  %e81m = fmul float %e81x, 82.0  %e82 = fadd float %e81, %e81m
  %e82a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 82  %e82t = load ptr addrspace(1), ptr addrspace(2) %e82a, align 8  %e82s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e82t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e82v = extractvalue { <4 x float>, i8 } %e82s, 0  %e82x = extractelement <4 x float> %e82v, i64 0  %e82m = fmul float %e82x, 83.0  %e83 = fadd float %e82, %e82m
  %e83a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 83  %e83t = load ptr addrspace(1), ptr addrspace(2) %e83a, align 8  %e83s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e83t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e83v = extractvalue { <4 x float>, i8 } %e83s, 0  %e83x = extractelement <4 x float> %e83v, i64 0  %e83m = fmul float %e83x, 84.0  %e84 = fadd float %e83, %e83m
  %e84a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 84  %e84t = load ptr addrspace(1), ptr addrspace(2) %e84a, align 8  %e84s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e84t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e84v = extractvalue { <4 x float>, i8 } %e84s, 0  %e84x = extractelement <4 x float> %e84v, i64 0  %e84m = fmul float %e84x, 85.0  %e85 = fadd float %e84, %e84m
  %e85a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 85  %e85t = load ptr addrspace(1), ptr addrspace(2) %e85a, align 8  %e85s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e85t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e85v = extractvalue { <4 x float>, i8 } %e85s, 0  %e85x = extractelement <4 x float> %e85v, i64 0  %e85m = fmul float %e85x, 86.0  %e86 = fadd float %e85, %e85m
  %e86a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 86  %e86t = load ptr addrspace(1), ptr addrspace(2) %e86a, align 8  %e86s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e86t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e86v = extractvalue { <4 x float>, i8 } %e86s, 0  %e86x = extractelement <4 x float> %e86v, i64 0  %e86m = fmul float %e86x, 87.0  %e87 = fadd float %e86, %e86m
  %e87a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 87  %e87t = load ptr addrspace(1), ptr addrspace(2) %e87a, align 8  %e87s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e87t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e87v = extractvalue { <4 x float>, i8 } %e87s, 0  %e87x = extractelement <4 x float> %e87v, i64 0  %e87m = fmul float %e87x, 88.0  %e88 = fadd float %e87, %e87m
  %e88a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 88  %e88t = load ptr addrspace(1), ptr addrspace(2) %e88a, align 8  %e88s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e88t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e88v = extractvalue { <4 x float>, i8 } %e88s, 0  %e88x = extractelement <4 x float> %e88v, i64 0  %e88m = fmul float %e88x, 89.0  %e89 = fadd float %e88, %e88m
  %e89a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 89  %e89t = load ptr addrspace(1), ptr addrspace(2) %e89a, align 8  %e89s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e89t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e89v = extractvalue { <4 x float>, i8 } %e89s, 0  %e89x = extractelement <4 x float> %e89v, i64 0  %e89m = fmul float %e89x, 90.0  %e90 = fadd float %e89, %e89m
  %e90a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 90  %e90t = load ptr addrspace(1), ptr addrspace(2) %e90a, align 8  %e90s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e90t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e90v = extractvalue { <4 x float>, i8 } %e90s, 0  %e90x = extractelement <4 x float> %e90v, i64 0  %e90m = fmul float %e90x, 91.0  %e91 = fadd float %e90, %e90m
  %e91a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 91  %e91t = load ptr addrspace(1), ptr addrspace(2) %e91a, align 8  %e91s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e91t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e91v = extractvalue { <4 x float>, i8 } %e91s, 0  %e91x = extractelement <4 x float> %e91v, i64 0  %e91m = fmul float %e91x, 92.0  %e92 = fadd float %e91, %e91m
  %e92a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 92  %e92t = load ptr addrspace(1), ptr addrspace(2) %e92a, align 8  %e92s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e92t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e92v = extractvalue { <4 x float>, i8 } %e92s, 0  %e92x = extractelement <4 x float> %e92v, i64 0  %e92m = fmul float %e92x, 93.0  %e93 = fadd float %e92, %e92m
  %e93a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 93  %e93t = load ptr addrspace(1), ptr addrspace(2) %e93a, align 8  %e93s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e93t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e93v = extractvalue { <4 x float>, i8 } %e93s, 0  %e93x = extractelement <4 x float> %e93v, i64 0  %e93m = fmul float %e93x, 94.0  %e94 = fadd float %e93, %e93m
  %e94a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 94  %e94t = load ptr addrspace(1), ptr addrspace(2) %e94a, align 8  %e94s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e94t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e94v = extractvalue { <4 x float>, i8 } %e94s, 0  %e94x = extractelement <4 x float> %e94v, i64 0  %e94m = fmul float %e94x, 95.0  %e95 = fadd float %e94, %e94m
  %e95a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 95  %e95t = load ptr addrspace(1), ptr addrspace(2) %e95a, align 8  %e95s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e95t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e95v = extractvalue { <4 x float>, i8 } %e95s, 0  %e95x = extractelement <4 x float> %e95v, i64 0  %e95m = fmul float %e95x, 96.0  %e96 = fadd float %e95, %e95m
  %e96a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 96  %e96t = load ptr addrspace(1), ptr addrspace(2) %e96a, align 8  %e96s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e96t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e96v = extractvalue { <4 x float>, i8 } %e96s, 0  %e96x = extractelement <4 x float> %e96v, i64 0  %e96m = fmul float %e96x, 97.0  %e97 = fadd float %e96, %e96m
  %e97a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 97  %e97t = load ptr addrspace(1), ptr addrspace(2) %e97a, align 8  %e97s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e97t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e97v = extractvalue { <4 x float>, i8 } %e97s, 0  %e97x = extractelement <4 x float> %e97v, i64 0  %e97m = fmul float %e97x, 98.0  %e98 = fadd float %e97, %e97m
  %e98a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 98  %e98t = load ptr addrspace(1), ptr addrspace(2) %e98a, align 8  %e98s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e98t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e98v = extractvalue { <4 x float>, i8 } %e98s, 0  %e98x = extractelement <4 x float> %e98v, i64 0  %e98m = fmul float %e98x, 99.0  %e99 = fadd float %e98, %e98m
  %e99a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 99  %e99t = load ptr addrspace(1), ptr addrspace(2) %e99a, align 8  %e99s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %e99t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %e99v = extractvalue { <4 x float>, i8 } %e99s, 0  %e99x = extractelement <4 x float> %e99v, i64 0  %e99m = fmul float %e99x, 100.0  %e100 = fadd float %e99, %e99m
  %z0 = fadd float 0.0, 0.0
  %z0a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 0  %z0t = load ptr addrspace(1), ptr addrspace(2) %z0a, align 8  %z0s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %z0t, ptr addrspace(2) @__air_sampler_state.1, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %z0v = extractvalue { <4 x float>, i8 } %z0s, 0  %z0x = extractelement <4 x float> %z0v, i64 0  %z0m = fmul float %z0x, 1.0  %z1 = fadd float %z0, %z0m
  %z1a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 1  %z1t = load ptr addrspace(1), ptr addrspace(2) %z1a, align 8  %z1s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %z1t, ptr addrspace(2) @__air_sampler_state.1, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %z1v = extractvalue { <4 x float>, i8 } %z1s, 0  %z1x = extractelement <4 x float> %z1v, i64 0  %z1m = fmul float %z1x, 2.0  %z2 = fadd float %z1, %z1m
  %z2a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 2  %z2t = load ptr addrspace(1), ptr addrspace(2) %z2a, align 8  %z2s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %z2t, ptr addrspace(2) @__air_sampler_state.1, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %z2v = extractvalue { <4 x float>, i8 } %z2s, 0  %z2x = extractelement <4 x float> %z2v, i64 0  %z2m = fmul float %z2x, 3.0  %z3 = fadd float %z2, %z2m
  %z3a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 3  %z3t = load ptr addrspace(1), ptr addrspace(2) %z3a, align 8  %z3s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %z3t, ptr addrspace(2) @__air_sampler_state.1, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %z3v = extractvalue { <4 x float>, i8 } %z3s, 0  %z3x = extractelement <4 x float> %z3v, i64 0  %z3m = fmul float %z3x, 4.0  %z4 = fadd float %z3, %z3m
  %z4a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 4  %z4t = load ptr addrspace(1), ptr addrspace(2) %z4a, align 8  %z4s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %z4t, ptr addrspace(2) @__air_sampler_state.1, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %z4v = extractvalue { <4 x float>, i8 } %z4s, 0  %z4x = extractelement <4 x float> %z4v, i64 0  %z4m = fmul float %z4x, 5.0  %z5 = fadd float %z4, %z4m
  %z5a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 5  %z5t = load ptr addrspace(1), ptr addrspace(2) %z5a, align 8  %z5s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %z5t, ptr addrspace(2) @__air_sampler_state.1, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %z5v = extractvalue { <4 x float>, i8 } %z5s, 0  %z5x = extractelement <4 x float> %z5v, i64 0  %z5m = fmul float %z5x, 6.0  %z6 = fadd float %z5, %z5m
  %z6a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 6  %z6t = load ptr addrspace(1), ptr addrspace(2) %z6a, align 8  %z6s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %z6t, ptr addrspace(2) @__air_sampler_state.1, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %z6v = extractvalue { <4 x float>, i8 } %z6s, 0  %z6x = extractelement <4 x float> %z6v, i64 0  %z6m = fmul float %z6x, 7.0  %z7 = fadd float %z6, %z6m
  %z7a = getelementptr inbounds ptr addrspace(1), ptr addrspace(2) %t, i64 7  %z7t = load ptr addrspace(1), ptr addrspace(2) %z7a, align 8  %z7s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %z7t, ptr addrspace(2) @__air_sampler_state.1, <2 x float> <float 3.0, float 0.5>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)  %z7v = extractvalue { <4 x float>, i8 } %z7s, 0  %z7x = extractelement <4 x float> %z7v, i64 0  %z7m = fmul float %z7x, 8.0  %z8 = fadd float %z7, %z7m
  store float %e100, ptr addrspace(1) %b, align 4
  %b1 = getelementptr inbounds float, ptr addrspace(1) %b, i64 1
  store float %z8, ptr addrspace(1) %b1, align 4
  ret void
}
!air.kernel = !{!10}
!air.sampler_states = !{!16, !17}
!10 = !{ptr @pairs, !11, !12}
!11 = !{}
!12 = !{!13, !14}
!13 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"b"}
!14 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 100, !"air.sample", !"air.arg_type_name", !"array<texture2d<float, sample>, 100>", !"air.arg_name", !"t"}
!16 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state}
!17 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state.1}
;;; arrays
%"struct.metal::texture2d" = type { ptr addrspace(1) }
%"struct.metal::array" = type { [4 x %"struct.metal::texture2d"] }
%struct.Set = type { %"struct.metal::array", %"struct.metal::texture2d", %"struct.metal::array", ptr addrspace(1) }
declare { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1), ptr addrspace(2), <2 x i32>, <2 x i32>, i32, i32)
declare void @air.write_texture_2d.u.v4i32(ptr addrspace(1), <2 x i32>, <4 x i32>, i32, i32)
declare ptr addrspace(2) @air.get_read_sampler()
define void @arrays(ptr addrspace(2) %s) {
  %q = call ptr addrspace(2) @air.get_read_sampler()
  %p1 = getelementptr inbounds %struct.Set, ptr addrspace(2) %s, i64 0, i32 1, i32 0
  %t1 = load ptr addrspace(1), ptr addrspace(2) %p1, align 8
  %r1 = call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1) %t1, ptr addrspace(2) %q, <2 x i32> zeroinitializer, <2 x i32> zeroinitializer, i32 0, i32 0)
  %x1 = extractvalue { <4 x i32>, i8 } %r1, 0
  %pn = getelementptr inbounds %struct.Set, ptr addrspace(2) %s, i64 0, i32 3
  %pb = load ptr addrspace(1), ptr addrspace(2) %pn, align 8
  %n = load i32, ptr addrspace(1) %pb, align 4
  br label %loop
loop:
  %i = phi i32 [ 0, %0 ], [ %j, %loop ]
  %w = zext i32 %i to i64
  %p2 = getelementptr inbounds %struct.Set, ptr addrspace(2) %s, i64 0, i32 2, i32 0, i64 %w, i32 0
  %t2 = load ptr addrspace(1), ptr addrspace(2) %p2, align 8
  %r2 = call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1) %t2, ptr addrspace(2) %q, <2 x i32> zeroinitializer, <2 x i32> zeroinitializer, i32 0, i32 0)
  %x2 = extractvalue { <4 x i32>, i8 } %r2, 0
  %x = add <4 x i32> %x1, %x2
  %p0 = getelementptr inbounds %struct.Set, ptr addrspace(2) %s, i64 0, i32 0, i32 0, i64 %w, i32 0
  %t0 = load ptr addrspace(1), ptr addrspace(2) %p0, align 8
  call void @air.write_texture_2d.u.v4i32(ptr addrspace(1) %t0, <2 x i32> zeroinitializer, <4 x i32> %x, i32 0, i32 2)
  %j = add i32 %i, 1
  %more = icmp ult i32 %j, %n
  br i1 %more, label %loop, label %done
done:
  ret void
}
!air.kernel = !{!10}
!10 = !{ptr @arrays, !11, !12}
!11 = !{}
!12 = !{!13}
!13 = !{i32 0, !"air.indirect_buffer", !"air.buffer_size", i32 80, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.struct_type_info", !14, !"air.arg_type_size", i32 80, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"Set", !"air.arg_name", !"s"}
!14 = !{i32 0, i32 32, i32 0, !"array<texture2d<uint, write>, 4>", !"to", !"air.indirect_argument", !15, i32 32, i32 8, i32 0, !"texture2d<uint, sample>", !"one", !"air.indirect_argument", !16, i32 40, i32 32, i32 0, !"array<texture2d<uint, sample>, 4>", !"from", !"air.indirect_argument", !17, i32 72, i32 8, i32 0, !"uint", !"n", !"air.indirect_argument", !18}
!15 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 4, !"air.write", !"air.arg_type_name", !"array<texture2d<uint, write>, 4>", !"air.arg_name", !"to"}
!16 = !{i32 1, !"air.texture", !"air.location_index", i32 4, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<uint, sample>", !"air.arg_name", !"one"}
!17 = !{i32 2, !"air.texture", !"air.location_index", i32 5, i32 4, !"air.sample", !"air.arg_type_name", !"array<texture2d<uint, sample>, 4>", !"air.arg_name", !"from"}
!18 = !{i32 3, !"air.buffer", !"air.location_index", i32 9, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"n"}
;;; wide
%struct.Set = type { ptr addrspace(2), ptr addrspace(1) }
define void @wide(ptr addrspace(2) %s) {
  %p0 = getelementptr inbounds %struct.Set, ptr addrspace(2) %s, i64 0, i32 0
  %b = load ptr addrspace(2), ptr addrspace(2) %p0, align 8
  %p1 = getelementptr inbounds %struct.Set, ptr addrspace(2) %s, i64 0, i32 1
  %o = load ptr addrspace(1), ptr addrspace(2) %p1, align 8
  %n = load i32, ptr addrspace(1) %o, align 4
  %w = zext i32 %n to i64
  %at = getelementptr inbounds i8, ptr addrspace(2) %b, i64 %w
  %x = load <4 x i32>, ptr addrspace(2) %at, align 16
  %y = load <4 x i32>, ptr addrspace(2) %b, align 16
  %z = add <4 x i32> %x, %y
  store <4 x i32> %z, ptr addrspace(1) %o, align 16
  ret void
}
!air.kernel = !{!10}
!10 = !{ptr @wide, !11, !12}
!11 = !{}
!12 = !{!13}
!13 = !{i32 0, !"air.indirect_buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.struct_type_info", !14, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"Set", !"air.arg_name", !"s"}
!14 = !{i32 0, i32 8, i32 0, !"uint4", !"b", !"air.indirect_argument", !15, i32 8, i32 8, i32 0, !"uint", !"o", !"air.indirect_argument", !16}
!15 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"uint4", !"air.arg_name", !"b"}
!16 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"o"}
;;; matrices
%struct.Halves = type { <64 x half>, [3 x <64 x half>] }
declare void @llvm.memset.p0.i64(ptr, i8, i64, i1)
declare void @llvm.memcpy.p0.p0.i64(ptr, ptr, i64, i1)
define void @matrices(ptr addrspace(1) %b, i32 %i) {
entry:
  %m = alloca [2 x [8 x <64 x float>]], align 256
  %n = alloca [16 x <64 x float>], align 256
  %h = alloca %struct.Halves, align 128
  %w = alloca [4 x <64 x float>], align 256
  call void @llvm.memset.p0.i64(ptr %n, i8 0, i64 4096, i1 false)
  %hundred = mul i32 %i, 100
  br label %fill
fill:
  %k = phi i32 [ 0, %entry ], [ %k1, %fill ]
  %vi = add i32 %hundred, %k
  %v = uitofp i32 %vi to float
  %u = fadd float %v, 5.000000e-01
  %x0 = insertelement <2 x float> undef, float %v, i64 0
  %x1 = insertelement <2 x float> %x0, float %u, i64 1
  %x = shufflevector <2 x float> %x1, <2 x float> poison, <64 x i32> <i32 0, i32 1, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison>
  %row = lshr i32 %k, 3
  %col = and i32 %k, 7
  %rowl = zext i32 %row to i64
  %coll = zext i32 %col to i64
  %to = getelementptr inbounds [2 x [8 x <64 x float>]], ptr %m, i64 0, i64 %rowl, i64 %coll
  store <64 x float> %x, ptr %to, align 256
  %k1 = add i32 %k, 1
  %more = icmp ult i32 %k1, 16
  br i1 %more, label %fill, label %walk
walk:
  %p = phi ptr [ %w, %fill ], [ %pn, %walk ]
  %l = phi i32 [ 0, %fill ], [ %l1, %walk ]
  %lv = uitofp i32 %l to float
  %y0 = insertelement <2 x float> undef, float %lv, i64 0
  %y1 = insertelement <2 x float> %y0, float 2.000000e+00, i64 1
  %y = shufflevector <2 x float> %y1, <2 x float> poison, <64 x i32> <i32 0, i32 1, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison>
  store <64 x float> %y, ptr %p, align 256
  %pn = getelementptr inbounds <64 x float>, ptr %p, i64 1
  %l1 = add i32 %l, 1
  %on = icmp ult i32 %l1, 4
  br i1 %on, label %walk, label %out
out:
  %n3 = getelementptr inbounds [16 x <64 x float>], ptr %n, i64 0, i64 3
  %m1 = getelementptr inbounds i8, ptr %m, i64 2048
  call void @llvm.memcpy.p0.p0.i64(ptr %n3, ptr %m1, i64 512, i1 false)
  %ih = uitofp i32 %i to half
  %z0 = insertelement <2 x half> undef, half %ih, i64 0
  %z1 = insertelement <2 x half> %z0, half 0xH3800, i64 1
  %z = shufflevector <2 x half> %z1, <2 x half> poison, <64 x i32> <i32 0, i32 1, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison, i32 poison>
  store <64 x half> %z, ptr %h, align 128
  %h1 = getelementptr inbounds i8, ptr %h, i64 256
  store <64 x half> %z, ptr %h1, align 128
  %j = and i32 %i, 15
  %jl = zext i32 %j to i64
  %at = shl i64 %jl, 8
  %fp = getelementptr inbounds i8, ptr %m, i64 %at
  %f = load <64 x float>, ptr %fp, align 256
  %r0 = extractelement <64 x float> %f, i64 0
  %odd = and i32 %i, 3
  %oddl = zext i32 %odd to i64
  %which = add i64 %oddl, 2
  %gp = getelementptr inbounds [16 x <64 x float>], ptr %n, i64 0, i64 %which
  %g = load <64 x float>, ptr %gp, align 256
  %r1 = extractelement <64 x float> %g, i64 1
  %hp = getelementptr inbounds %struct.Halves, ptr %h, i64 0, i32 1, i64 1
  %hv = load <64 x half>, ptr %hp, align 128
  %hs = shufflevector <64 x half> %hv, <64 x half> poison, <2 x i32> <i32 0, i32 1>
  %ha = extractelement <2 x half> %hs, i64 0
  %hb = extractelement <2 x half> %hs, i64 1
  %hc = fadd half %ha, %hb
  %r2 = fpext half %hc to float
  %wp = getelementptr inbounds [4 x <64 x float>], ptr %w, i64 0, i64 %oddl
  %wv = load <64 x float>, ptr %wp, align 256
  %r3 = extractelement <64 x float> %wv, i64 0
  %o0 = insertelement <4 x float> undef, float %r0, i64 0
  %o1 = insertelement <4 x float> %o0, float %r1, i64 1
  %o2 = insertelement <4 x float> %o1, float %r2, i64 2
  %o3 = insertelement <4 x float> %o2, float %r3, i64 3
  %il = zext i32 %i to i64
  %bp = getelementptr inbounds <4 x float>, ptr addrspace(1) %b, i64 %il
  store <4 x float> %o3, ptr addrspace(1) %bp, align 16
  ret void
}
!air.kernel = !{!10}
!10 = !{ptr @matrices, !11, !12}
!11 = !{}
!12 = !{!13, !14}
!13 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"b"}
!14 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
;;; walk
@_ZL2at = internal unnamed_addr addrspace(2) global i32 undef, align 4
@llvm.global_ctors = appending global [1 x { i32, ptr, ptr }] [{ i32, ptr, ptr } { i32 65535, ptr @_GLOBAL__sub_I_walk.metal, ptr null }]
define internal void @_GLOBAL__sub_I_walk.metal() section "air.static_init" {
  store i32 1, ptr addrspace(2) @_ZL2at, align 4
  ret void
}
define void @walk(ptr addrspace(1) %b, ptr addrspace(2) %c, i32 %i) {
  %l = zext i32 %i to i64
  %p = getelementptr inbounds <4 x i32>, ptr addrspace(2) %c, i64 %l, i64 0
  %v = load i32, ptr addrspace(2) %p, align 16
  %x = getelementptr inbounds i32, ptr addrspace(1) %b, i64 %l
  store i32 %v, ptr addrspace(1) %x, align 4
  ret void
}
!air.kernel = !{!0}
!0 = !{ptr @walk, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b"}
!4 = !{i32 1, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", ptr addrspace(2) @_ZL2at, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"uint4", !"air.arg_name", !"c"}
!5 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
;;; exact
declare <4 x float> @air.unpack.unorm4x8.v4f32(i32)
declare <2 x float> @air.unpack.snorm2x16.v2f32(i32)
declare float @air.sinpi.f32(float)
declare float @air.tanpi.f32(float)
define void @exact(ptr addrspace(1) %b, i32 %i) {
  %w = mul i32 %i, 66051
  %u = call <4 x float> @air.unpack.unorm4x8.v4f32(i32 %w)
  %n = call <2 x float> @air.unpack.snorm2x16.v2f32(i32 %w)
  %f = uitofp i32 %i to float
  %x = fmul float %f, 7.812500e-03
  %s = call float @air.sinpi.f32(float %x)
  %t = call float @air.tanpi.f32(float %x)
  %n4 = shufflevector <2 x float> %n, <2 x float> undef, <4 x i32> <i32 0, i32 1, i32 undef, i32 undef>
  %r0 = insertelement <4 x float> %n4, float %s, i64 2
  %r1 = insertelement <4 x float> %r0, float %t, i64 3
  %j = shl i32 %i, 1
  %k = or i32 %j, 1
  %p = getelementptr inbounds <4 x float>, ptr addrspace(1) %b, i32 %j
  store <4 x float> %u, ptr addrspace(1) %p, align 16
  %q = getelementptr inbounds <4 x float>, ptr addrspace(1) %b, i32 %k
  store <4 x float> %r1, ptr addrspace(1) %q, align 16
  ret void
}
!air.kernel = !{!10}
!10 = !{ptr @exact, !11, !12}
!11 = !{}
!12 = !{!13, !14}
!13 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"b"}
!14 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
;;; fetched
%struct.Px = type { ptr, ptr addrspace(1), ptr addrspace(2) }
declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)
define internal i32 @one(ptr %self, i32 %i) noinline {
  %odd = and i32 %i, 1
  %l = zext i32 %odd to i64
  %held = load ptr, ptr %self, align 8
  %at = getelementptr inbounds [2 x ptr addrspace(2)], ptr %held, i64 0, i64 %l
  %from = load ptr addrspace(2), ptr %at, align 8
  %word = getelementptr inbounds i32, ptr addrspace(2) %from, i64 %l
  %v = load i32, ptr addrspace(2) %word, align 4
  %pt = getelementptr inbounds %struct.Px, ptr %self, i64 0, i32 1
  %ps = getelementptr inbounds %struct.Px, ptr %self, i64 0, i32 2
  %t = load ptr addrspace(1), ptr %pt, align 8
  %s = load ptr addrspace(2), ptr %ps, align 8
  %r = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x float> <float 0.375, float 0.375>, i1 true, <2 x i32> zeroinitializer, i1 true, float 0.0, float 0.0, i32 0)
  %rgba = extractvalue { <4 x float>, i8 } %r, 0
  %red = extractelement <4 x float> %rgba, i64 0
  %hundred = fmul float %red, 2.550000e+02
  %near = fadd float %hundred, 5.000000e-01
  %whole = fptoui float %near to i32
  %sum = add i32 %v, %whole
  ret i32 %sum
}
define void @fetched(ptr addrspace(1) %b, ptr addrspace(2) %c, ptr addrspace(2) %d, ptr addrspace(1) %t, ptr addrspace(2) %s, i32 %i) {
  %list = alloca [2 x ptr addrspace(2)], align 8
  %self = alloca %struct.Px, align 8
  store ptr addrspace(2) %c, ptr %list, align 8
  %second = getelementptr inbounds [2 x ptr addrspace(2)], ptr %list, i64 0, i64 1
  store ptr addrspace(2) %d, ptr %second, align 8
  store ptr %list, ptr %self, align 8
  %pt = getelementptr inbounds %struct.Px, ptr %self, i64 0, i32 1
  store ptr addrspace(1) %t, ptr %pt, align 8
  %ps = getelementptr inbounds %struct.Px, ptr %self, i64 0, i32 2
  store ptr addrspace(2) %s, ptr %ps, align 8
  %sum = call i32 @one(ptr %self, i32 %i)
  %n = zext i32 %i to i64
  %x = getelementptr inbounds i32, ptr addrspace(1) %b, i64 %n
  store i32 %sum, ptr addrspace(1) %x, align 4
  ret void
}
!air.kernel = !{!0}
!0 = !{ptr @fetched, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5, !6, !7, !8}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b"}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"c"}
!5 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"d"}
!6 = !{i32 3, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"t"}
!7 = !{i32 4, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"s"}
!8 = !{i32 5, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
;;; left
declare float @air.simd_sum.f32(float) #0
declare void @air.discard_fragment() #1
define <4 x float> @left(<4 x float> %p) {
  %n = call float @air.simd_sum.f32(float 1.0) #0
  %x = extractelement <4 x float> %p, i64 0
  %i = fptoui float %x to i32
  %o = and i32 %i, 1
  %c = icmp eq i32 %o, 0
  br i1 %c, label %on, label %gone
gone:
  call void @air.discard_fragment() #1
  br label %on
on:
  %m = call float @air.simd_sum.f32(float 1.0) #0
  %r = fdiv float %n, 255.0
  %g = fdiv float %m, 255.0
  %c0 = insertelement <4 x float> <float undef, float undef, float 0.0, float 1.0>, float %r, i64 0
  %c1 = insertelement <4 x float> %c0, float %g, i64 1
  ret <4 x float> %c1
}
attributes #0 = { convergent nounwind }
attributes #1 = { nounwind }
!air.fragment = !{!60}
!60 = !{ptr @left, !61, !63}
!61 = !{!62}
!62 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!63 = !{!64}
!64 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"p"}
;;; marked
; struct Marked { float4 c [[color(0)]]; float z [[depth(any)]]; uint s [[stencil]]; };
; fragment Marked marked(float4 p [[position]]) { uint v = uint(p.y) * 16 + uint(p.x); return {float4(v / 255.0, 0, 0, 1), (v + 0.5) / 512, v}; }
define { <4 x float>, float, i32 } @marked(<4 x float> %p) {
  %x = extractelement <4 x float> %p, i64 0
  %y = extractelement <4 x float> %p, i64 1
  %xi = fptoui float %x to i32
  %yi = fptoui float %y to i32
  %row = shl i32 %yi, 4
  %v = add i32 %row, %xi
  %f = uitofp i32 %v to float
  %r = fdiv float %f, 255.0
  %h = fadd float %f, 0.5
  %z = fmul float %h, 0.001953125
  %c = insertelement <4 x float> <float undef, float 0.0, float 0.0, float 1.0>, float %r, i64 0
  %a = insertvalue { <4 x float>, float, i32 } undef, <4 x float> %c, 0
  %b = insertvalue { <4 x float>, float, i32 } %a, float %z, 1
  %d = insertvalue { <4 x float>, float, i32 } %b, i32 %v, 2
  ret { <4 x float>, float, i32 } %d
}
!air.fragment = !{!60}
!60 = !{ptr @marked, !61, !65}
!61 = !{!62, !63, !64}
!62 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"c"}
!63 = !{!"air.depth", !"air.depth_qualifier", !"air.any", !"air.arg_type_name", !"float", !"air.arg_name", !"z"}
!64 = !{!"air.stencil", !"air.arg_type_name", !"uint", !"air.arg_name", !"s"}
!65 = !{!66}
!66 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"p"}
