; SPDX-License-Identifier: MIT
; Compare-exchange as Apple's Metal front end emits it (AIR), for atomics.sh: the call returns the value it found, and
; the shader compares that with the expected one. In Metal, with e = 7 (7.0 in exchange_float):
;   exchange_device: o[i] = atomic_compare_exchange_weak_explicit(&a[i], &e, 100, relaxed, relaxed)   device atomic_uint
;   exchange_group:  the same                                                                         threadgroup atomic_uint
;   exchange_float:  the same with 100.0                                                              device atomic<float>
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

declare i32 @air.atomic.global.cmpxchg.weak.i32(ptr addrspace(1), ptr, i32, i32, i32, i32, i32, i1)
declare i32 @air.atomic.local.cmpxchg.weak.i32(ptr addrspace(3), ptr, i32, i32, i32, i32, i32, i1)
declare float @air.atomic.global.cmpxchg.weak.f32(ptr addrspace(1), ptr, float, i32, i32, i32, i32, i1)

define void @exchange_device(ptr addrspace(1) %a, ptr addrspace(1) %o, i32 %i) {
  %e = alloca i32, align 4
  store i32 7, ptr %e, align 4
  %n = zext i32 %i to i64
  %p = getelementptr inbounds i32, ptr addrspace(1) %a, i64 %n
  %found = call i32 @air.atomic.global.cmpxchg.weak.i32(ptr addrspace(1) %p, ptr %e, i32 100, i32 0, i32 0, i32 2, i32 0, i1 false)
  %made = icmp eq i32 %found, 7
  %r = zext i1 %made to i32
  %q = getelementptr inbounds i32, ptr addrspace(1) %o, i64 %n
  store i32 %r, ptr addrspace(1) %q, align 4
  ret void
}

define void @exchange_group(ptr addrspace(3) %a, ptr addrspace(1) %o, i32 %i) {
  %e = alloca i32, align 4
  store i32 7, ptr %e, align 4
  %n = zext i32 %i to i64
  %found = call i32 @air.atomic.local.cmpxchg.weak.i32(ptr addrspace(3) %a, ptr %e, i32 100, i32 0, i32 0, i32 1, i32 0, i1 false)
  %made = icmp eq i32 %found, 7
  %r = zext i1 %made to i32
  %q = getelementptr inbounds i32, ptr addrspace(1) %o, i64 %n
  store i32 %r, ptr addrspace(1) %q, align 4
  ret void
}

define void @exchange_float(ptr addrspace(1) %a, ptr addrspace(1) %o, i32 %i) {
  %e = alloca float, align 4
  store float 7.0, ptr %e, align 4
  %n = zext i32 %i to i64
  %p = getelementptr inbounds float, ptr addrspace(1) %a, i64 %n
  %found = call float @air.atomic.global.cmpxchg.weak.f32(ptr addrspace(1) %p, ptr %e, float 100.0, i32 0, i32 0, i32 2, i32 0, i1 false)
  %bits = bitcast float %found to i32
  %made = icmp eq i32 %bits, 1088421888 ; 7.0
  %r = zext i1 %made to i32
  %q = getelementptr inbounds i32, ptr addrspace(1) %o, i64 %n
  store i32 %r, ptr addrspace(1) %q, align 4
  ret void
}

!air.kernel = !{!1, !2, !3}
!0 = !{}
!1 = !{ptr @exchange_device, !0, !4}
!2 = !{ptr @exchange_group, !0, !5}
!3 = !{ptr @exchange_float, !0, !4}
!4 = !{!6, !7, !8}
!5 = !{!9, !7, !8}
!6 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"atomic_uint", !"air.arg_name", !"a"}
!7 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"o"}
!8 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
!9 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 3, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"atomic_uint", !"air.arg_name", !"a"}
