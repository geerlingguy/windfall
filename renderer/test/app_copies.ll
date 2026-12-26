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
;   fragment float4 member(constant Set &s [[buffer(25)]]) { return *s.b; }
;   struct In { float4 p [[attribute(0)]]; };
;   vertex float4 fetch(In v [[stage_in]]) { return v.p; }
;   struct Node { device Node *next; uint value, seen; };
;   kernel void chain(device Node *constant *heads [[buffer(0)]], device uint *o [[buffer(1)]], uint i [[thread_position_in_grid]]) {
;     uint sum = heads[i] ? 0 : 7; for (device Node *p = heads[i]; p; p = p->next) p->seen = sum = sum * 10 + p->value; o[i] = sum; }
; kept: threads 0 to 3 keep a generic pointer, into threadgroup memory for even ones and to the device word k[i + 8] for odd ones, in k[i];
;   after a barrier each adds 10 to what its right neighbor's pointer reaches, and o[i] is what that held, plus 100 if it is threadgroup memory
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
!44 = !{i32 0, !"air.indirect_buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 25, i32 1, !"air.read", !"air.address_space", i32 2, !"air.struct_type_info", !45, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"Set", !"air.arg_name", !"s"}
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
