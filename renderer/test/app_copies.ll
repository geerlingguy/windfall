; SPDX-License-Identifier: MIT
; The shaders of test_app_copies.c, as Apple's Metal front end emits them (AIR), a module each: the
; script splits this file at the ";;;" lines and puts what is above the first one before every part. In Metal:
;   kernel void add(device uint *b [[buffer(0)]], constant uint4 &c [[buffer(1)]], uint i [[thread_position_in_grid]]) { b[i] = b[i] * c.y + c.x + i; }
;   vertex float4 corner(const device float4 *v [[buffer(0)]], uint i [[vertex_id]]) { return v[i]; }
;   fragment float4 plain(constant float4 &c [[buffer(0)]]) { return c; }
;   struct Set { constant float4 *a [[id(0)]], *b [[id(1)]]; };
;   fragment float4 member(constant Set &s [[buffer(25)]]) { return *s.b; }
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

!air.version = !{!30}
!air.language_version = !{!31}
!30 = !{i32 2, i32 9, i32 0}
!31 = !{!"Metal", i32 4, i32 0, i32 0}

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
