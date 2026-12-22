; SPDX-License-Identifier: MIT
; The visible functions that linked.ll's kernels call (linked.sh).
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-macosx15.0.0"

declare float @twice.MTL_VISIBLE_FN_REF(float) section "air.externally_defined"

define float @twice(float %x) {
  %r = fmul float %x, 2.0
  ret float %r
}

define float @first(float %x) {
  %r = fadd float %x, 1.0
  ret float %r
}

define float @outer(float %x) {
  %t = call float @twice.MTL_VISIBLE_FN_REF(float %x)
  %r = fadd float %t, 4.0
  ret float %r
}

!air.visible_function_references = !{!0}
!0 = !{!"air.visible_function_reference", ptr @twice.MTL_VISIBLE_FN_REF, !"twice"}
!air.visible = !{!1, !2, !3}
!1 = !{ptr @twice, !4, !4}
!2 = !{ptr @first, !4, !4}
!3 = !{ptr @outer, !4, !4}
!4 = !{}
