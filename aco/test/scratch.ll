target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"
; SPDX-License-Identifier: MIT
; uint a[1100]; a[k] = i * 31 + k; 200 times a[(i + r * 7) % 1100] += a[(i + r * 7 + 13) % 1100] ^ r; b[i] = a[i % 1100]
define void @array(ptr addrspace(1) %b, i32 %i) {
  %a = alloca [1100 x i32], align 4
  %s = mul i32 %i, 31
  br label %fill
fill:
  %k = phi i32 [ 0, %0 ], [ %k1, %fill ]
  %kz = zext i32 %k to i64
  %kp = getelementptr inbounds [1100 x i32], ptr %a, i64 0, i64 %kz
  %kv = add i32 %s, %k
  store i32 %kv, ptr %kp, align 4
  %k1 = add i32 %k, 1
  %kd = icmp eq i32 %k1, 1100
  br i1 %kd, label %walk, label %fill
walk:
  %r = phi i32 [ 0, %fill ], [ %r1, %walk ]
  %r7 = mul i32 %r, 7
  %at0 = add i32 %i, %r7
  %at = urem i32 %at0, 1100
  %from0 = add i32 %at, 13
  %from = urem i32 %from0, 1100
  %atz = zext i32 %at to i64
  %fromz = zext i32 %from to i64
  %pa = getelementptr inbounds [1100 x i32], ptr %a, i64 0, i64 %atz
  %pf = getelementptr inbounds [1100 x i32], ptr %a, i64 0, i64 %fromz
  %f = load i32, ptr %pf, align 4
  %x = xor i32 %f, %r
  %o = load i32, ptr %pa, align 4
  %n = add i32 %o, %x
  store i32 %n, ptr %pa, align 4
  %r1 = add i32 %r, 1
  %rd = icmp eq i32 %r1, 200
  br i1 %rd, label %end, label %walk
end:
  %m = urem i32 %i, 1100
  %mz = zext i32 %m to i64
  %pm = getelementptr inbounds [1100 x i32], ptr %a, i64 0, i64 %mz
  %v = load i32, ptr %pm, align 4
  %iz = zext i32 %i to i64
  %bp = getelementptr inbounds i32, ptr addrspace(1) %b, i64 %iz
  store i32 %v, ptr addrspace(1) %bp, align 4
  ret void
}
!air.kernel = !{!1}
!0 = !{}
!1 = !{ptr @array, !0, !2}
!2 = !{!3, !4}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b"}
!4 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
