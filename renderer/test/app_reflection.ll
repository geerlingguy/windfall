; SPDX-License-Identifier: MIT
; What Apple's Metal compiler writes about the arguments of app_reflection.metal's functions, without their bodies.

;;; vertex
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-macosx15.8.0"

define void @refl_vertex() {
  ret void
}

!air.vertex = !{!0}
!0 = !{ptr @refl_vertex, !1, !4}
!1 = !{!2, !3}
!2 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!3 = !{!"air.vertex_output", !"generated(2uvDv2_f)", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!4 = !{!5, !6, !7, !8, !11, !12, !13, !14}
!5 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float3", !"air.arg_name", !"position"}
!6 = !{i32 1, !"air.vertex_input", !"air.location_index", i32 1, i32 1, !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!7 = !{i32 2, !"air.vertex_input", !"air.location_index", i32 4, i32 1, !"air.arg_type_name", !"float4", !"air.arg_name", !"late"}
!8 = !{i32 3, !"air.buffer", !"air.buffer_size", i32 656, !"air.location_index", i32 3, i32 1, !"air.read", !"air.address_space", i32 2, !"air.struct_type_info", !9, !"air.arg_type_size", i32 656, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"Frame", !"air.arg_name", !"frame"}
!9 = !{i32 0, i32 64, i32 0, !"float4x4", !"view", i32 64, i32 48, i32 0, !"float3x3", !"normal", i32 112, i32 24, i32 0, !"half3x4", !"narrow", !"air.struct_type_info", !10, i32 144, i32 48, i32 4, !"Light", !"lights", i32 336, i32 4, i32 7, !"float", !"weights", i32 368, i32 16, i32 6, !"float4", !"grid", !"air.struct_type_info", !10, i32 464, i32 48, i32 0, !"Light", !"one", i32 512, i32 8, i32 0, !"int2", !"i2", i32 528, i32 16, i32 0, !"uint3", !"u3", i32 544, i32 2, i32 0, !"short", !"s", i32 552, i32 8, i32 0, !"ushort4", !"us4", i32 560, i32 1, i32 0, !"char", !"c", i32 562, i32 2, i32 0, !"uchar2", !"uc2", i32 564, i32 1, i32 0, !"bool", !"flag", i32 568, i32 4, i32 0, !"bool4", !"flags", i32 576, i32 8, i32 0, !"long", !"l", i32 592, i32 16, i32 0, !"ulong2", !"ul2", i32 608, i32 4, i32 0, !"uint", !"mode", i32 612, i32 1, i32 0, !"uchar", !"small", i32 614, i32 6, i32 0, !"packed_half3", !"ph", i32 620, i32 4, i32 0, !"packed_uchar4", !"pu", i32 624, i32 8, i32 0, !"packed_int2", !"pi", i32 632, i32 1, i32 16, !"uchar", !"bytes"}
!10 = !{i32 0, i32 16, i32 0, !"float3", !"color", i32 16, i32 12, i32 0, !"packed_float3", !"at", i32 28, i32 4, i32 0, !"float", !"reach", i32 32, i32 8, i32 0, !"half4", !"tint"}
!11 = !{i32 4, !"air.buffer", !"air.location_index", i32 5, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 64, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4x4", !"air.arg_name", !"bones"}
!12 = !{i32 5, !"air.texture", !"air.location_index", i32 2, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"height"}
!13 = !{i32 6, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 6, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"unused", !"air.arg_unused"}
!14 = !{i32 7, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"id"}

;;; fragment
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-macosx15.8.0"

define void @refl_fragment() {
  ret void
}

!air.fragment = !{!0}
!0 = !{ptr @refl_fragment, !1, !3}
!1 = !{!2}
!2 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!3 = !{!4, !5, !6, !33, !40, !42, !43, !44, !45, !46, !47, !48, !49, !50, !51, !52, !53, !54, !55, !56}
!4 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"position", !"air.arg_unused"}
!5 = !{i32 1, !"air.fragment_input", !"generated(2uvDv2_f)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!6 = !{i32 2, !"air.indirect_buffer", !"air.buffer_size", i32 336, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.struct_type_info", !7, !"air.arg_type_size", i32 336, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"Scene", !"air.arg_name", !"scene"}
!7 = !{i32 0, i32 8, i32 0, !"texture2d<float, sample>", !"color", !"air.indirect_argument", !8, i32 8, i32 8, i32 0, !"depth2d<float, sample>", !"depth", !"air.indirect_argument", !9, i32 16, i32 8, i32 0, !"sampler", !"smp", !"air.indirect_argument", !10, i32 24, i32 8, i32 0, !"Light", !"lights", !"air.indirect_argument", !11, i32 32, i32 8, i32 0, !"float4", !"points", !"air.indirect_argument", !13, i32 40, i32 8, i32 0, !"texture2d<half, write>", !"out", !"air.indirect_argument", !14, i32 48, i32 16, i32 0, !"float4", !"value", !"air.indirect_argument", !15, i32 64, i32 24, i32 0, !"array<texture2d<float, sample>, 3>", !"many", !"air.indirect_argument", !16, !"air.struct_type_info", !17, i32 88, i32 16, i32 0, !"metal::array", !"lists", !"air.indirect_argument", i32 20, !"air.struct_type_info", !19, i32 104, i32 16, i32 0, !"Inner", !"inner", !"air.indirect_argument", i32 30, !"air.struct_type_info", !22, i32 128, i32 48, i32 0, !"Light", !"plain", !"air.indirect_argument", i32 40, i32 176, i32 4, i32 3, !"float", !"weights", !"air.indirect_argument", !27, !"air.struct_type_info", !22, i32 192, i32 48, i32 2, !"Light", !"group", !"air.indirect_argument", i32 60, i32 288, i32 16, i32 0, !"array<sampler, 2>", !"smps", !"air.indirect_argument", !28, !"air.struct_type_info", !29, i32 304, i32 24, i32 0, !"metal::array", !"pairs", !"air.indirect_argument", i32 90, !"air.struct_type_info", !31, i32 328, i32 4, i32 0, !"metal::_atomic", !"hits", !"air.indirect_argument", i32 100}
!8 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"color"}
!9 = !{i32 1, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.sample", !"air.arg_type_name", !"depth2d<float, sample>", !"air.arg_name", !"depth"}
!10 = !{i32 2, !"air.sampler", !"air.location_index", i32 2, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"smp"}
!11 = !{i32 3, !"air.buffer", !"air.location_index", i32 3, i32 1, !"air.read", !"air.address_space", i32 2, !"air.struct_type_info", !12, !"air.arg_type_size", i32 48, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"Light", !"air.arg_name", !"lights"}
!12 = !{i32 0, i32 16, i32 0, !"float3", !"color", i32 16, i32 12, i32 0, !"packed_float3", !"at", i32 28, i32 4, i32 0, !"float", !"reach", i32 32, i32 8, i32 0, !"half4", !"tint"}
!13 = !{i32 4, !"air.buffer", !"air.location_index", i32 4, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"points"}
!14 = !{i32 5, !"air.texture", !"air.location_index", i32 5, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<half, write>", !"air.arg_name", !"out"}
!15 = !{i32 6, !"air.indirect_constant", !"air.location_index", i32 6, i32 1, !"air.arg_type_name", !"float4", !"air.arg_name", !"value"}
!16 = !{i32 7, !"air.texture", !"air.location_index", i32 10, i32 3, !"air.sample", !"air.arg_type_name", !"array<texture2d<float, sample>, 3>", !"air.arg_name", !"many"}
!17 = !{i32 0, i32 8, i32 2, !"uint", !"__elems", !"air.indirect_argument", !18}
!18 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"__elems"}
!19 = !{i32 0, i32 8, i32 0, !"texture2d<float, sample>", !"wrapped", !"air.indirect_argument", !20, i32 8, i32 4, i32 0, !"float", !"scale", !"air.indirect_argument", !21}
!20 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"wrapped"}
!21 = !{i32 1, !"air.indirect_constant", !"air.location_index", i32 1, i32 1, !"air.arg_type_name", !"float", !"air.arg_name", !"scale"}
!22 = !{i32 0, i32 16, i32 0, !"float3", !"color", !"air.indirect_argument", !23, i32 16, i32 12, i32 0, !"packed_float3", !"at", !"air.indirect_argument", !24, i32 28, i32 4, i32 0, !"float", !"reach", !"air.indirect_argument", !25, i32 32, i32 8, i32 0, !"half4", !"tint", !"air.indirect_argument", !26}
!23 = !{i32 0, !"air.indirect_constant", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float3", !"air.arg_name", !"color"}
!24 = !{i32 1, !"air.indirect_constant", !"air.location_index", i32 1, i32 1, !"air.arg_type_name", !"packed_float3", !"air.arg_name", !"at"}
!25 = !{i32 2, !"air.indirect_constant", !"air.location_index", i32 2, i32 1, !"air.arg_type_name", !"float", !"air.arg_name", !"reach"}
!26 = !{i32 3, !"air.indirect_constant", !"air.location_index", i32 3, i32 1, !"air.arg_type_name", !"half4", !"air.arg_name", !"tint"}
!27 = !{i32 11, !"air.indirect_constant", !"air.location_index", i32 50, i32 1, !"air.arg_type_name", !"float", !"air.arg_name", !"weights"}
!28 = !{i32 13, !"air.sampler", !"air.location_index", i32 80, i32 2, !"air.arg_type_name", !"array<sampler, 2>", !"air.arg_name", !"smps"}
!29 = !{i32 0, i32 8, i32 3, !"float2", !"__elems", !"air.indirect_argument", !30}
!30 = !{i32 0, !"air.indirect_constant", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float2", !"air.arg_name", !"__elems"}
!31 = !{i32 0, i32 4, i32 0, !"uint", !"__s", !"air.indirect_argument", !32}
!32 = !{i32 0, !"air.indirect_constant", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"uint", !"air.arg_name", !"__s"}
!33 = !{i32 3, !"air.indirect_buffer", !"air.buffer_size", i32 160, !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.struct_type_info", !34, !"air.arg_type_size", i32 160, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"Loose", !"air.arg_name", !"loose"}
!34 = !{i32 0, i32 8, i32 0, !"Light", !"lights", !"air.indirect_argument", !35, i32 8, i32 8, i32 0, !"texturecube<float, sample>", !"sky", !"air.indirect_argument", !36, i32 16, i32 4, i32 0, !"uint", !"count", !"air.indirect_argument", !37, i32 20, i32 4, i32 5, !"float", !"tail", !"air.indirect_argument", !38, !"air.struct_type_info", !22, i32 48, i32 48, i32 2, !"Light", !"group", !"air.indirect_argument", i32 8, i32 144, i32 4, i32 0, !"uint", !"after", !"air.indirect_argument", !39}
!35 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.struct_type_info", !12, !"air.arg_type_size", i32 48, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"Light", !"air.arg_name", !"lights"}
!36 = !{i32 1, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.sample", !"air.arg_type_name", !"texturecube<float, sample>", !"air.arg_name", !"sky"}
!37 = !{i32 2, !"air.indirect_constant", !"air.location_index", i32 2, i32 1, !"air.arg_type_name", !"uint", !"air.arg_name", !"count"}
!38 = !{i32 3, !"air.indirect_constant", !"air.location_index", i32 3, i32 1, !"air.arg_type_name", !"float", !"air.arg_name", !"tail"}
!39 = !{i32 5, !"air.indirect_constant", !"air.location_index", i32 16, i32 1, !"air.arg_type_name", !"uint", !"air.arg_name", !"after"}
!40 = !{i32 4, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 2, !"air.struct_type_info", !41, !"air.arg_type_size", i32 656, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"Frame", !"air.arg_name", !"frames"}
!41 = !{i32 0, i32 64, i32 0, !"float4x4", !"view", i32 64, i32 48, i32 0, !"float3x3", !"normal", i32 112, i32 24, i32 0, !"half3x4", !"narrow", !"air.struct_type_info", !12, i32 144, i32 48, i32 4, !"Light", !"lights", i32 336, i32 4, i32 7, !"float", !"weights", i32 368, i32 16, i32 6, !"float4", !"grid", !"air.struct_type_info", !12, i32 464, i32 48, i32 0, !"Light", !"one", i32 512, i32 8, i32 0, !"int2", !"i2", i32 528, i32 16, i32 0, !"uint3", !"u3", i32 544, i32 2, i32 0, !"short", !"s", i32 552, i32 8, i32 0, !"ushort4", !"us4", i32 560, i32 1, i32 0, !"char", !"c", i32 562, i32 2, i32 0, !"uchar2", !"uc2", i32 564, i32 1, i32 0, !"bool", !"flag", i32 568, i32 4, i32 0, !"bool4", !"flags", i32 576, i32 8, i32 0, !"long", !"l", i32 592, i32 16, i32 0, !"ulong2", !"ul2", i32 608, i32 4, i32 0, !"uint", !"mode", i32 612, i32 1, i32 0, !"uchar", !"small", i32 614, i32 6, i32 0, !"packed_half3", !"ph", i32 620, i32 4, i32 0, !"packed_uchar4", !"pu", i32 624, i32 8, i32 0, !"packed_int2", !"pi", i32 632, i32 1, i32 16, !"uchar", !"bytes"}
!42 = !{i32 5, !"air.buffer", !"air.buffer_size", i32 4, !"air.location_index", i32 4, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"extra"}
!43 = !{i32 6, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"plain"}
!44 = !{i32 7, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d_array<half, sample>", !"air.arg_name", !"layers"}
!45 = !{i32 8, !"air.texture", !"air.location_index", i32 2, i32 1, !"air.sample", !"air.arg_type_name", !"texturecube_array<float, sample>", !"air.arg_name", !"cubes"}
!46 = !{i32 9, !"air.texture", !"air.location_index", i32 3, i32 1, !"air.sample", !"air.arg_type_name", !"texture3d<uint, sample>", !"air.arg_name", !"volume"}
!47 = !{i32 10, !"air.texture", !"air.location_index", i32 4, i32 1, !"air.read", !"air.arg_type_name", !"texture2d_ms<float, read>", !"air.arg_name", !"ms"}
!48 = !{i32 11, !"air.texture", !"air.location_index", i32 5, i32 1, !"air.sample", !"air.arg_type_name", !"depth2d_array<float, sample>", !"air.arg_name", !"shadow"}
!49 = !{i32 12, !"air.texture", !"air.location_index", i32 6, i32 1, !"air.sample", !"air.arg_type_name", !"texture1d<float, sample>", !"air.arg_name", !"line"}
!50 = !{i32 13, !"air.texture", !"air.location_index", i32 7, i32 1, !"air.read", !"air.arg_type_name", !"texture_buffer<int, read>", !"air.arg_name", !"texels"}
!51 = !{i32 14, !"air.texture", !"air.location_index", i32 8, i32 4, !"air.sample", !"air.arg_type_name", !"array<texture2d<float, sample>, 4>", !"air.arg_name", !"four"}
!52 = !{i32 15, !"air.texture", !"air.location_index", i32 12, i32 1, !"air.sample", !"air.arg_type_name", !"depthcube<float, sample>", !"air.arg_name", !"cube"}
!53 = !{i32 16, !"air.texture", !"air.location_index", i32 13, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<short, read>", !"air.arg_name", !"shorts"}
!54 = !{i32 17, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"s0"}
!55 = !{i32 18, !"air.sampler", !"air.location_index", i32 3, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"s3"}
!56 = !{i32 19, !"air.sampler", !"air.location_index", i32 5, i32 2, !"air.arg_type_name", !"array<sampler, 2>", !"air.arg_name", !"two"}

;;; kernel
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-macosx15.8.0"

define void @refl_kernel() {
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @refl_kernel, !1, !2}
!1 = !{}
!2 = !{!3, !6, !7, !8, !9, !10, !12, !13, !14, !15, !16, !17, !18, !19, !20, !22, !23}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.struct_type_info", !4, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"Cell", !"air.arg_name", !"cells"}
!4 = !{i32 0, i32 8, i32 0, !"float2", !"speed", !"air.struct_type_info", !5, i32 8, i32 4, i32 0, !"metal::_atomic", !"hits"}
!5 = !{i32 0, i32 4, i32 0, !"uint", !"__s"}
!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"in"}
!7 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"half3", !"air.arg_name", !"out"}
!8 = !{i32 3, !"air.buffer", !"air.buffer_size", i32 8, !"air.location_index", i32 3, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"uint2", !"air.arg_name", !"size"}
!9 = !{i32 4, !"air.buffer", !"air.buffer_size", i32 128, !"air.location_index", i32 4, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"table"}
!10 = !{i32 5, !"air.buffer", !"air.location_index", i32 5, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.struct_type_info", !11, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"metal::_atomic", !"air.arg_name", !"sum"}
!11 = !{i32 0, i32 4, i32 0, !"int", !"__s"}
!12 = !{i32 6, !"air.buffer", !"air.location_index", i32 6, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 12, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"packed_float3", !"air.arg_name", !"packed"}
!13 = !{i32 7, !"air.buffer", !"air.buffer_size", i32 1, !"air.location_index", i32 7, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 1, !"air.arg_type_align_size", i32 1, !"air.arg_type_name", !"bool", !"air.arg_name", !"on"}
!14 = !{i32 8, !"air.buffer", !"air.location_index", i32 8, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_name", !"void", !"air.arg_name", !"raw"}
!15 = !{i32 9, !"air.buffer", !"air.buffer_size", i32 4, !"air.location_index", i32 9, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"mode"}
!16 = !{i32 10, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<float, write>", !"air.arg_name", !"image"}
!17 = !{i32 11, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.arg_type_name", !"texture2d<uint, read_write>", !"air.arg_name", !"both"}
!18 = !{i32 12, !"air.texture", !"air.location_index", i32 2, i32 1, !"air.write", !"air.arg_type_name", !"texture3d<half, write>", !"air.arg_name", !"deep"}
!19 = !{i32 13, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 3, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"local"}
!20 = !{i32 14, !"air.buffer", !"air.buffer_size", i32 48, !"air.location_index", i32 2, i32 1, !"air.read_write", !"air.address_space", i32 3, !"air.struct_type_info", !21, !"air.arg_type_size", i32 48, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"Light", !"air.arg_name", !"shared"}
!21 = !{i32 0, i32 16, i32 0, !"float3", !"color", i32 16, i32 12, i32 0, !"packed_float3", !"at", i32 28, i32 4, i32 0, !"float", !"reach", i32 32, i32 8, i32 0, !"half4", !"tint"}
!22 = !{i32 15, !"air.buffer", !"air.buffer_size", i32 2, !"air.location_index", i32 3, i32 1, !"air.read_write", !"air.address_space", i32 3, !"air.arg_type_size", i32 2, !"air.arg_type_align_size", i32 2, !"air.arg_type_name", !"ushort", !"air.arg_name", !"tiny"}
!23 = !{i32 16, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"at"}
