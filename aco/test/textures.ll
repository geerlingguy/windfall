; SPDX-License-Identifier: MIT
; Texture kernels as Apple's Metal front end emits them (AIR), for test.sh. In Metal:
;   copy_2d:     out.write(in.read(gid), gid)                                     texture2d
;   copy_array:  out.write(in.read(gid.xy, gid.z), gid.xy, gid.z)                 texture2d_array
;   sample_arg:  out.write(in.sample(s, float2(gid) * k), gid)                    a sampler argument, a buffer
;   sample_expr: the same with a constexpr sampler (linear, clamp to edge)
;   size_uint:   b[0] = uint4(in.get_width(), in.get_height(), in.get_array_size(), in.get_num_mip_levels())
;   copy_half:   copy_2d with half4 texels
;   sample_3d:   out.write(in.sample(s, float3(gid.xyx) * 0.5), gid)              texture3d, constexpr sampler
;   accumulate:  t.write(t.read(gid) + 1, gid), twice, a barrier between          access::read_write
;   fenced:      the same with uint texels and t.fence() between
;   grid_size:   b[0] = n.xyzz, n [[threads_per_grid]]
;   mix_floats:  b[0] = mix(b[0], b[1], b[2])                                     float4
;   dot_floats:  b[0].xy = dot(b[0], b[1]), dot(b[1], b[1]), fast and exact       float4
;   bytes_below: d[i] = max(s[i - 1], s[i], s[i + 1])                             uchar buffers
;   size_level:  b[0] = uint4(t.get_width(), t.get_height(), t.get_num_mip_levels(), t.get_width(1))
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

; min and mag linear, normalized, clamp to edge, LOD 0 to 65504 (half 0x7bff)
@__air_sampler_state = internal addrspace(2) constant i64 34901797600496201, align 8

declare { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x i32>, <2 x i32>, i32, i32)
declare { <4 x float>, i8 } @air.read_texture_2d_array.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x i32>, i32, <2 x i32>, i32, i32)
declare void @air.write_texture_2d.v4f32(ptr addrspace(1), <2 x i32>, <4 x float>, i32, i32)
declare void @air.write_texture_2d_array.v4f32(ptr addrspace(1), <2 x i32>, i32, <4 x float>, i32, i32)
declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)
declare { <4 x half>, i8 } @air.read_texture_2d.v4f16(ptr addrspace(1), ptr addrspace(2), <2 x i32>, <2 x i32>, i32, i32)
declare void @air.write_texture_2d.v4f16(ptr addrspace(1), <2 x i32>, <4 x half>, i32, i32)
declare { <4 x float>, i8 } @air.sample_texture_3d.v4f32(ptr addrspace(1), ptr addrspace(2), <3 x float>, i1, <3 x i32>, i1, float, float, i32)
declare i32 @air.get_width_texture_2d_array(ptr addrspace(1), i32)
declare i32 @air.get_height_texture_2d_array(ptr addrspace(1), i32)
declare i32 @air.get_array_size_texture_2d_array(ptr addrspace(1))
declare i32 @air.get_num_mip_levels_texture_2d_array(ptr addrspace(1))
declare ptr addrspace(2) @air.get_read_sampler()
declare void @air.wg.barrier(i32, i32)
declare { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1), ptr addrspace(2), <2 x i32>, <2 x i32>, i32, i32)
declare void @air.write_texture_2d.u.v4i32(ptr addrspace(1), <2 x i32>, <4 x i32>, i32, i32)
declare void @air.fence_texture_2d(ptr addrspace(1))
declare i32 @air.get_width_texture_2d(ptr addrspace(1), i32)
declare i32 @air.get_height_texture_2d(ptr addrspace(1), i32)
declare i32 @air.get_num_mip_levels_texture_2d(ptr addrspace(1))
declare <2 x float> @air.convert.f.v2f32.u.v2i32(<2 x i32>)

define void @copy_2d(ptr addrspace(1) %in, ptr addrspace(1) %out, <2 x i32> %gid) {
  %s = call ptr addrspace(2) @air.get_read_sampler()
  %r = call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %in, ptr addrspace(2) %s, <2 x i32> %gid, <2 x i32> zeroinitializer, i32 0, i32 0)
  %v = extractvalue { <4 x float>, i8 } %r, 0
  call void @air.write_texture_2d.v4f32(ptr addrspace(1) %out, <2 x i32> %gid, <4 x float> %v, i32 0, i32 2)
  ret void
}

define void @copy_array(ptr addrspace(1) %in, ptr addrspace(1) %out, <3 x i32> %gid) {
  %s = call ptr addrspace(2) @air.get_read_sampler()
  %xy = shufflevector <3 x i32> %gid, <3 x i32> poison, <2 x i32> <i32 0, i32 1>
  %z = extractelement <3 x i32> %gid, i64 2
  %r = call { <4 x float>, i8 } @air.read_texture_2d_array.v4f32(ptr addrspace(1) %in, ptr addrspace(2) %s, <2 x i32> %xy, i32 %z, <2 x i32> zeroinitializer, i32 0, i32 0)
  %v = extractvalue { <4 x float>, i8 } %r, 0
  call void @air.write_texture_2d_array.v4f32(ptr addrspace(1) %out, <2 x i32> %xy, i32 %z, <4 x float> %v, i32 0, i32 2)
  ret void
}

define void @sample_arg(ptr addrspace(1) %in, ptr addrspace(1) %out, ptr addrspace(2) %s, ptr addrspace(2) %k, <2 x i32> %gid) {
  %f = call <2 x float> @air.convert.f.v2f32.u.v2i32(<2 x i32> %gid)
  %kv = load <2 x float>, ptr addrspace(2) %k, align 8
  %c = fmul fast <2 x float> %f, %kv
  %r = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %in, ptr addrspace(2) %s, <2 x float> %c, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)
  %v = extractvalue { <4 x float>, i8 } %r, 0
  call void @air.write_texture_2d.v4f32(ptr addrspace(1) %out, <2 x i32> %gid, <4 x float> %v, i32 0, i32 2)
  ret void
}

define void @sample_expr(ptr addrspace(1) %in, ptr addrspace(1) %out, ptr addrspace(2) %k, <2 x i32> %gid) {
  %f = call <2 x float> @air.convert.f.v2f32.u.v2i32(<2 x i32> %gid)
  %kv = load <2 x float>, ptr addrspace(2) %k, align 8
  %c = fmul fast <2 x float> %f, %kv
  %r = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %in, ptr addrspace(2) @__air_sampler_state, <2 x float> %c, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)
  %v = extractvalue { <4 x float>, i8 } %r, 0
  call void @air.write_texture_2d.v4f32(ptr addrspace(1) %out, <2 x i32> %gid, <4 x float> %v, i32 0, i32 2)
  ret void
}

define void @size_uint(ptr addrspace(1) %in, ptr addrspace(1) %b) {
  %w = call i32 @air.get_width_texture_2d_array(ptr addrspace(1) %in, i32 0)
  %h = call i32 @air.get_height_texture_2d_array(ptr addrspace(1) %in, i32 0)
  %n = call i32 @air.get_array_size_texture_2d_array(ptr addrspace(1) %in)
  %m = call i32 @air.get_num_mip_levels_texture_2d_array(ptr addrspace(1) %in)
  %v0 = insertelement <4 x i32> poison, i32 %w, i64 0
  %v1 = insertelement <4 x i32> %v0, i32 %h, i64 1
  %v2 = insertelement <4 x i32> %v1, i32 %n, i64 2
  %v3 = insertelement <4 x i32> %v2, i32 %m, i64 3
  store <4 x i32> %v3, ptr addrspace(1) %b, align 16
  ret void
}

define void @accumulate(ptr addrspace(1) %t, <2 x i32> %gid) {
  %s = call ptr addrspace(2) @air.get_read_sampler()
  %r = call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x i32> %gid, <2 x i32> zeroinitializer, i32 0, i32 0)
  %v = extractvalue { <4 x float>, i8 } %r, 0
  %a = fadd <4 x float> %v, <float 1.0, float 1.0, float 1.0, float 1.0>
  call void @air.write_texture_2d.v4f32(ptr addrspace(1) %t, <2 x i32> %gid, <4 x float> %a, i32 0, i32 3)
  call void @air.wg.barrier(i32 4, i32 1)
  %r2 = call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x i32> %gid, <2 x i32> zeroinitializer, i32 0, i32 0)
  %v2 = extractvalue { <4 x float>, i8 } %r2, 0
  %a2 = fadd <4 x float> %v2, <float 1.0, float 1.0, float 1.0, float 1.0>
  call void @air.write_texture_2d.v4f32(ptr addrspace(1) %t, <2 x i32> %gid, <4 x float> %a2, i32 0, i32 3)
  ret void
}

define void @fenced(ptr addrspace(1) %t, <2 x i32> %gid) {
  %s = call ptr addrspace(2) @air.get_read_sampler()
  %r = call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x i32> %gid, <2 x i32> zeroinitializer, i32 0, i32 0)
  %v = extractvalue { <4 x i32>, i8 } %r, 0
  %a = add <4 x i32> %v, <i32 1, i32 1, i32 1, i32 1>
  call void @air.write_texture_2d.u.v4i32(ptr addrspace(1) %t, <2 x i32> %gid, <4 x i32> %a, i32 0, i32 3)
  call void @air.fence_texture_2d(ptr addrspace(1) %t)
  %r2 = call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x i32> %gid, <2 x i32> zeroinitializer, i32 0, i32 0)
  %v2 = extractvalue { <4 x i32>, i8 } %r2, 0
  %a2 = add <4 x i32> %v2, <i32 1, i32 1, i32 1, i32 1>
  call void @air.write_texture_2d.u.v4i32(ptr addrspace(1) %t, <2 x i32> %gid, <4 x i32> %a2, i32 0, i32 3)
  ret void
}

define void @size_level(ptr addrspace(1) %in, ptr addrspace(1) %b) {
  %w = call i32 @air.get_width_texture_2d(ptr addrspace(1) %in, i32 0)
  %h = call i32 @air.get_height_texture_2d(ptr addrspace(1) %in, i32 0)
  %m = call i32 @air.get_num_mip_levels_texture_2d(ptr addrspace(1) %in)
  %w1 = call i32 @air.get_width_texture_2d(ptr addrspace(1) %in, i32 1)
  %v0 = insertelement <4 x i32> poison, i32 %w, i64 0
  %v1 = insertelement <4 x i32> %v0, i32 %h, i64 1
  %v2 = insertelement <4 x i32> %v1, i32 %m, i64 2
  %v3 = insertelement <4 x i32> %v2, i32 %w1, i64 3
  store <4 x i32> %v3, ptr addrspace(1) %b, align 16
  ret void
}

define void @copy_half(ptr addrspace(1) %in, ptr addrspace(1) %out, <2 x i32> %gid) {
  %s = call ptr addrspace(2) @air.get_read_sampler()
  %r = call { <4 x half>, i8 } @air.read_texture_2d.v4f16(ptr addrspace(1) %in, ptr addrspace(2) %s, <2 x i32> %gid, <2 x i32> zeroinitializer, i32 0, i32 0)
  %v = extractvalue { <4 x half>, i8 } %r, 0
  call void @air.write_texture_2d.v4f16(ptr addrspace(1) %out, <2 x i32> %gid, <4 x half> %v, i32 0, i32 2)
  ret void
}

define void @sample_3d(ptr addrspace(1) %in, ptr addrspace(1) %out, <2 x i32> %gid) {
  %f = call <2 x float> @air.convert.f.v2f32.u.v2i32(<2 x i32> %gid)
  %f3 = shufflevector <2 x float> %f, <2 x float> poison, <3 x i32> <i32 0, i32 1, i32 0>
  %c = fmul fast <3 x float> %f3, <float 0.5, float 0.5, float 0.5>
  %r = call { <4 x float>, i8 } @air.sample_texture_3d.v4f32(ptr addrspace(1) %in, ptr addrspace(2) @__air_sampler_state, <3 x float> %c, i1 true, <3 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)
  %v = extractvalue { <4 x float>, i8 } %r, 0
  call void @air.write_texture_2d.v4f32(ptr addrspace(1) %out, <2 x i32> %gid, <4 x float> %v, i32 0, i32 2)
  ret void
}

define void @grid_size(ptr addrspace(1) %b, <3 x i32> %n) {
  %v = shufflevector <3 x i32> %n, <3 x i32> poison, <4 x i32> <i32 0, i32 1, i32 2, i32 2>
  store <4 x i32> %v, ptr addrspace(1) %b, align 16
  ret void
}

; a float4 20 bytes from the next in threadgroup memory, called 16-byte aligned (MPS's convolutions)
define void @unaligned_tg(ptr addrspace(3) %t, <3 x i32> %p) {
  %x = extractelement <3 x i32> %p, i32 0
  %o = mul i32 %x, 5
  %a = getelementptr float, ptr addrspace(3) %t, i32 %o
  %f = uitofp i32 %x to float
  %v = insertelement <4 x float> <float 1.0, float 2.0, float 3.0, float 4.0>, float %f, i32 0
  store <4 x float> %v, ptr addrspace(3) %a, align 16
  ret void
}

declare <4 x float> @air.mix.v4f32(<4 x float>, <4 x float>, <4 x float>)
define void @mix_floats(ptr addrspace(1) %b) {
  %pb = getelementptr <4 x float>, ptr addrspace(1) %b, i64 1
  %pc = getelementptr <4 x float>, ptr addrspace(1) %b, i64 2
  %x = load <4 x float>, ptr addrspace(1) %b, align 16
  %y = load <4 x float>, ptr addrspace(1) %pb, align 16
  %z = load <4 x float>, ptr addrspace(1) %pc, align 16
  %r = call fast <4 x float> @air.mix.v4f32(<4 x float> %x, <4 x float> %y, <4 x float> %z)
  store <4 x float> %r, ptr addrspace(1) %b, align 16
  ret void
}

declare float @air.dot.v4f32(<4 x float>, <4 x float>)
define void @dot_floats(ptr addrspace(1) %b) {
  %pb = getelementptr <4 x float>, ptr addrspace(1) %b, i64 1
  %x = load <4 x float>, ptr addrspace(1) %b, align 16
  %y = load <4 x float>, ptr addrspace(1) %pb, align 16
  %d = call fast float @air.dot.v4f32(<4 x float> %x, <4 x float> %y)
  %e = call float @air.dot.v4f32(<4 x float> %y, <4 x float> %y)
  %r0 = insertelement <4 x float> %x, float %d, i32 0
  %r = insertelement <4 x float> %r0, float %e, i32 1
  store <4 x float> %r, ptr addrspace(1) %b, align 16
  ret void
}

; three bytes from one below the index: read as one vector, in pieces
define void @bytes_below(ptr addrspace(1) %s, ptr addrspace(1) %d, i32 %i) {
  %i0 = sext i32 %i to i64
  %im = add nsw i32 %i, -1
  %i1 = sext i32 %im to i64
  %ip = add nsw i32 %i, 1
  %i2 = sext i32 %ip to i64
  %p0 = getelementptr inbounds i8, ptr addrspace(1) %s, i64 %i0
  %p1 = getelementptr inbounds i8, ptr addrspace(1) %s, i64 %i1
  %p2 = getelementptr inbounds i8, ptr addrspace(1) %s, i64 %i2
  %a = load i8, ptr addrspace(1) %p1, align 1
  %b = load i8, ptr addrspace(1) %p0, align 1
  %c = load i8, ptr addrspace(1) %p2, align 1
  %ab = icmp ugt i8 %a, %b
  %m = select i1 %ab, i8 %a, i8 %b
  %mc = icmp ugt i8 %m, %c
  %r = select i1 %mc, i8 %m, i8 %c
  %q = getelementptr inbounds i8, ptr addrspace(1) %d, i64 %i0
  store i8 %r, ptr addrspace(1) %q, align 1
  ret void
}

!air.kernel = !{!1, !2, !3, !4, !5, !6, !7, !8, !9, !10, !36, !47, !51, !54, !91}
!54 = !{ptr @dot_floats, !0, !52}
!51 = !{ptr @mix_floats, !0, !52}
!52 = !{!53}
!53 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"b"}
!36 = !{ptr @grid_size, !0, !37}
!37 = !{!38, !39}
!38 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"uint4", !"air.arg_name", !"b"}
!39 = !{i32 1, !"air.threads_per_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"n"}
!0 = !{}
!1 = !{ptr @copy_2d, !0, !11}
!2 = !{ptr @copy_array, !0, !12}
!3 = !{ptr @sample_arg, !0, !13}
!4 = !{ptr @sample_expr, !0, !14}
!5 = !{ptr @size_uint, !0, !15}
!6 = !{ptr @accumulate, !0, !16}
!7 = !{ptr @copy_half, !0, !17}
!8 = !{ptr @sample_3d, !0, !18}
!9 = !{ptr @fenced, !0, !19}
!10 = !{ptr @size_level, !0, !15}
!19 = !{!35, !34}
!35 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.arg_type_name", !"texture2d<uint, read_write>", !"air.arg_name", !"t"}
!17 = !{!27, !28, !30}
!18 = !{!29, !21, !30}
!27 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<half, sample>", !"air.arg_name", !"in"}
!28 = !{i32 1, !"air.texture", !"air.location_index", i32 3, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<half, write>", !"air.arg_name", !"out"}
!29 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture3d<float, sample>", !"air.arg_name", !"in"}
!11 = !{!20, !21, !30}
!12 = !{!20, !21, !31}
!13 = !{!20, !21, !22, !23, !32}
!14 = !{!20, !21, !24, !33}
!15 = !{!20, !25}
!16 = !{!26, !34}
!20 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"in"}
!21 = !{i32 1, !"air.texture", !"air.location_index", i32 3, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<float, write>", !"air.arg_name", !"out"}
!22 = !{i32 2, !"air.sampler", !"air.location_index", i32 1, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"s"}
!23 = !{i32 3, !"air.buffer", !"air.buffer_size", i32 8, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"float2", !"air.arg_name", !"k"}
!24 = !{i32 2, !"air.buffer", !"air.buffer_size", i32 8, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"float2", !"air.arg_name", !"k"}
!25 = !{i32 1, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"uint4", !"air.arg_name", !"b"}
!26 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.arg_type_name", !"texture2d<float, read_write>", !"air.arg_name", !"t"}
!30 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
!31 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"gid"}
!32 = !{i32 4, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
!33 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
!34 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
!47 = !{ptr @unaligned_tg, !0, !48}
!48 = !{!49, !50}
!49 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 3, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"t"}
!50 = !{i32 1, !"air.thread_position_in_threadgroup", !"air.arg_type_name", !"uint3", !"air.arg_name", !"p"}
!91 = !{ptr @bytes_below, !0, !92}
!92 = !{!93, !94, !95}
!93 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 1, !"air.arg_type_align_size", i32 1, !"air.arg_type_name", !"uchar", !"air.arg_name", !"s"}
!94 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 1, !"air.arg_type_align_size", i32 1, !"air.arg_type_name", !"uchar", !"air.arg_name", !"d"}
!95 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
