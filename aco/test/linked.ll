; SPDX-License-Identifier: MIT
; A kernel that calls a visible function its pipeline links. linked.sh fills in CALLEE, PARAMS and ARGS.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-macosx15.0.0"

declare float @CALLEE.MTL_VISIBLE_FN_REF(PARAMS) section "air.externally_defined"

define void @call_CALLEE(ptr addrspace(1) %b, i32 %i) {
  %p = getelementptr float, ptr addrspace(1) %b, i32 %i
  %x = load float, ptr addrspace(1) %p, align 4
  %r = call float @CALLEE.MTL_VISIBLE_FN_REF(ARGS)
  store float %r, ptr addrspace(1) %p, align 4
  ret void
}

!air.visible_function_references = !{!0}
!0 = !{!"air.visible_function_reference", ptr @CALLEE.MTL_VISIBLE_FN_REF, !"CALLEE"}
!air.kernel = !{!3}
!3 = !{ptr @call_CALLEE, !6, !7}
!6 = !{}
!7 = !{!8, !9}
!8 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"b"}
!9 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
