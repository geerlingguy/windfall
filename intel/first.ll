; SPDX-License-Identifier: MIT
; The first compute shaders for an Intel card, as Apple's Metal front end emits them (AIR). intel/first.sh compiles them into
; first_shaders.hpp, and shaders.cpp says what each one should write.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

@table = internal unnamed_addr addrspace(2) constant [8 x i32] [i32 3, i32 1415926, i32 -5, i32 35897, i32 932384, i32 -6264, i32 33832, i32 795], align 4

declare void @air.wg.barrier(i32, i32)
declare i32 @air.atomic.global.add.u.i32(ptr addrspace(1), i32, i32, i32, i1)
declare float @air.fma.f32(float, float, float)
declare float @air.sqrt.f32(float)

; b[i] = i * 3 + 7
define void @numbers(ptr addrspace(1) %b, i32 %i) {
  %v0 = mul i32 %i, 3
  %v = add i32 %v0, 7
  %z = zext i32 %i to i64
  %p = getelementptr inbounds i32, ptr addrspace(1) %b, i64 %z
  store i32 %v, ptr addrspace(1) %p, align 4
  ret void
}

; b[place in the grid] = position in the threadgroup, and the threadgroup's
define void @places(ptr addrspace(1) %b, <3 x i32> %at, <3 x i32> %l, <3 x i32> %g, <3 x i32> %n) {
  %x = extractelement <3 x i32> %at, i64 0
  %y = extractelement <3 x i32> %at, i64 1
  %z = extractelement <3 x i32> %at, i64 2
  %nx = extractelement <3 x i32> %n, i64 0
  %ny = extractelement <3 x i32> %n, i64 1
  %a = mul i32 %z, %ny
  %c = add i32 %a, %y
  %d = mul i32 %c, %nx
  %i = add i32 %d, %x
  %lx = extractelement <3 x i32> %l, i64 0
  %ly = extractelement <3 x i32> %l, i64 1
  %lz = extractelement <3 x i32> %l, i64 2
  %gx = extractelement <3 x i32> %g, i64 0
  %gy = extractelement <3 x i32> %g, i64 1
  %gz = extractelement <3 x i32> %g, i64 2
  %s1 = shl i32 %ly, 5
  %s2 = shl i32 %lz, 10
  %s3 = shl i32 %gx, 15
  %s4 = shl i32 %gy, 20
  %s5 = shl i32 %gz, 25
  %o1 = or i32 %lx, %s1
  %o2 = or i32 %o1, %s2
  %o3 = or i32 %o2, %s3
  %o4 = or i32 %o3, %s4
  %o5 = or i32 %o4, %s5
  %iz = zext i32 %i to i64
  %p = getelementptr inbounds i32, ptr addrspace(1) %b, i64 %iz
  store i32 %o5, ptr addrspace(1) %p, align 4
  ret void
}

; shared[l] = i * 5 + 1; wait for the others; b[i] = shared[63 - l]
define void @shared(ptr addrspace(1) %b, i32 %i, i32 %l, ptr addrspace(3) %t) {
  %v0 = mul i32 %i, 5
  %v = add i32 %v0, 1
  %lz = zext i32 %l to i64
  %p = getelementptr inbounds i32, ptr addrspace(3) %t, i64 %lz
  store i32 %v, ptr addrspace(3) %p, align 4
  call void @air.wg.barrier(i32 2, i32 1)
  %o = sub i32 63, %l
  %oz = zext i32 %o to i64
  %q = getelementptr inbounds i32, ptr addrspace(3) %t, i64 %oz
  %r = load i32, ptr addrspace(3) %q, align 4
  %iz = zext i32 %i to i64
  %w = getelementptr inbounds i32, ptr addrspace(1) %b, i64 %iz
  store i32 %r, ptr addrspace(1) %w, align 4
  ret void
}

; b[i] = how many steps i + 1 takes to 1, when n becomes n / 2 or 3 * n + 1, and the table's number for i % 8 added. Each
; thread of a SIMD-group goes around the loop another number of times
define void @steps(ptr addrspace(1) %b, i32 %i) {
  %first = add i32 %i, 1
  br label %test
test:
  %n = phi i32 [ %first, %0 ], [ %next, %both ]
  %k = phi i32 [ 0, %0 ], [ %k1, %both ]
  %end = icmp eq i32 %n, 1
  br i1 %end, label %done, label %go
go:
  %odd0 = and i32 %n, 1
  %odd = icmp ne i32 %odd0, 0
  br i1 %odd, label %up, label %down
up:
  %u0 = mul i32 %n, 3
  %u = add i32 %u0, 1
  br label %both
down:
  %h = lshr i32 %n, 1
  br label %both
both:
  %next = phi i32 [ %u, %up ], [ %h, %down ]
  %k1 = add i32 %k, 1
  br label %test
done:
  %m = and i32 %i, 7
  %mz = zext i32 %m to i64
  %tp = getelementptr inbounds [8 x i32], ptr addrspace(2) @table, i64 0, i64 %mz
  %tv = load i32, ptr addrspace(2) %tp, align 4
  %v = add i32 %k, %tv
  %iz = zext i32 %i to i64
  %p = getelementptr inbounds i32, ptr addrspace(1) %b, i64 %iz
  store i32 %v, ptr addrspace(1) %p, align 4
  ret void
}

; b[0] counts the threads, b[i + 1] = sqrt(float(i * i)) * 0.5 + 1.25
define void @count(ptr addrspace(1) %b, i32 %i) {
  %old = call i32 @air.atomic.global.add.u.i32(ptr addrspace(1) %b, i32 1, i32 0, i32 2, i1 true)
  %q = mul i32 %i, %i
  %f = uitofp i32 %q to float
  %s = call float @air.sqrt.f32(float %f)
  %v = call float @air.fma.f32(float %s, float 5.0e-01, float 1.25e+00)
  %i1 = add i32 %i, 1
  %iz = zext i32 %i1 to i64
  %p = getelementptr inbounds float, ptr addrspace(1) %b, i64 %iz
  store float %v, ptr addrspace(1) %p, align 4
  ret void
}

; uint a[64]; a[k] = i * 31 + k; 200 times a[(i + r * 7) % 64] += a[(i + r * 7 + 13) % 64] ^ r; b[i] = a[i % 64]
define void @private(ptr addrspace(1) %b, i32 %i) {
  %a = alloca [64 x i32], align 4
  %s = mul i32 %i, 31
  br label %fill
fill:
  %k = phi i32 [ 0, %0 ], [ %k1, %fill ]
  %kz = zext i32 %k to i64
  %kp = getelementptr inbounds [64 x i32], ptr %a, i64 0, i64 %kz
  %kv = add i32 %s, %k
  store i32 %kv, ptr %kp, align 4
  %k1 = add i32 %k, 1
  %kd = icmp eq i32 %k1, 64
  br i1 %kd, label %walk, label %fill
walk:
  %r = phi i32 [ 0, %fill ], [ %r1, %walk ]
  %r7 = mul i32 %r, 7
  %at0 = add i32 %i, %r7
  %at = and i32 %at0, 63
  %from0 = add i32 %at, 13
  %from = and i32 %from0, 63
  %atz = zext i32 %at to i64
  %fromz = zext i32 %from to i64
  %pa = getelementptr inbounds [64 x i32], ptr %a, i64 0, i64 %atz
  %pf = getelementptr inbounds [64 x i32], ptr %a, i64 0, i64 %fromz
  %f = load i32, ptr %pf, align 4
  %x = xor i32 %f, %r
  %o = load i32, ptr %pa, align 4
  %n = add i32 %o, %x
  store i32 %n, ptr %pa, align 4
  %r1 = add i32 %r, 1
  %rd = icmp eq i32 %r1, 200
  br i1 %rd, label %end, label %walk
end:
  %m = and i32 %i, 63
  %mz = zext i32 %m to i64
  %pm = getelementptr inbounds [64 x i32], ptr %a, i64 0, i64 %mz
  %v = load i32, ptr %pm, align 4
  %iz = zext i32 %i to i64
  %bp = getelementptr inbounds i32, ptr addrspace(1) %b, i64 %iz
  store i32 %v, ptr addrspace(1) %bp, align 4
  ret void
}

; For the speed: eight numbers, each 4096 * 4 times x = x * a[0] + a[1]. b[i] = their sum
define void @speed(ptr addrspace(1) %b, i32 %i, ptr addrspace(1) %a) {
  %m = load float, ptr addrspace(1) %a, align 4
  %ap = getelementptr inbounds float, ptr addrspace(1) %a, i64 1
  %c = load float, ptr addrspace(1) %ap, align 4
  %m0 = insertelement <4 x float> undef, float %m, i32 0
  %mv = shufflevector <4 x float> %m0, <4 x float> undef, <4 x i32> zeroinitializer
  %c0 = insertelement <4 x float> undef, float %c, i32 0
  %cv = shufflevector <4 x float> %c0, <4 x float> undef, <4 x i32> zeroinitializer
  br label %loop
loop:
  %k = phi i32 [ 0, %0 ], [ %k1, %loop ]
  %x = phi <4 x float> [ <float 0.0, float 1.0, float 2.0, float 3.0>, %0 ], [ %x4, %loop ]
  %y = phi <4 x float> [ <float 4.0, float 5.0, float 6.0, float 7.0>, %0 ], [ %y4, %loop ]
  %x1 = call <4 x float> @air.fma.v4f32(<4 x float> %x, <4 x float> %mv, <4 x float> %cv)
  %y1 = call <4 x float> @air.fma.v4f32(<4 x float> %y, <4 x float> %mv, <4 x float> %cv)
  %x2 = call <4 x float> @air.fma.v4f32(<4 x float> %x1, <4 x float> %mv, <4 x float> %cv)
  %y2 = call <4 x float> @air.fma.v4f32(<4 x float> %y1, <4 x float> %mv, <4 x float> %cv)
  %x3 = call <4 x float> @air.fma.v4f32(<4 x float> %x2, <4 x float> %mv, <4 x float> %cv)
  %y3 = call <4 x float> @air.fma.v4f32(<4 x float> %y2, <4 x float> %mv, <4 x float> %cv)
  %x4 = call <4 x float> @air.fma.v4f32(<4 x float> %x3, <4 x float> %mv, <4 x float> %cv)
  %y4 = call <4 x float> @air.fma.v4f32(<4 x float> %y3, <4 x float> %mv, <4 x float> %cv)
  %k1 = add i32 %k, 1
  %e = icmp eq i32 %k1, 4096
  br i1 %e, label %done, label %loop
done:
  %s = fadd <4 x float> %x4, %y4
  %s0 = extractelement <4 x float> %s, i32 0
  %s1 = extractelement <4 x float> %s, i32 1
  %s2 = extractelement <4 x float> %s, i32 2
  %s3 = extractelement <4 x float> %s, i32 3
  %t0 = fadd float %s0, %s1
  %t1 = fadd float %s2, %s3
  %t = fadd float %t0, %t1
  %iz = zext i32 %i to i64
  %p = getelementptr inbounds float, ptr addrspace(1) %b, i64 %iz
  store float %t, ptr addrspace(1) %p, align 4
  ret void
}
declare <4 x float> @air.fma.v4f32(<4 x float>, <4 x float>, <4 x float>)

!air.kernel = !{!1, !2, !3, !4, !5, !6, !7}
!0 = !{}
!1 = !{ptr @numbers, !0, !11}
!2 = !{ptr @places, !0, !12}
!3 = !{ptr @shared, !0, !13}
!4 = !{ptr @steps, !0, !11}
!5 = !{ptr @count, !0, !11}
!6 = !{ptr @speed, !0, !14}
!7 = !{ptr @private, !0, !11}
!11 = !{!20, !21}
!12 = !{!20, !22, !23, !24, !25}
!13 = !{!20, !21, !26, !27}
!14 = !{!20, !21, !28}
!20 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b"}
!21 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
!22 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"at"}
!23 = !{i32 2, !"air.thread_position_in_threadgroup", !"air.arg_type_name", !"uint3", !"air.arg_name", !"l"}
!24 = !{i32 3, !"air.threadgroup_position_in_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"g"}
!25 = !{i32 4, !"air.threads_per_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"n"}
!26 = !{i32 2, !"air.thread_position_in_threadgroup", !"air.arg_type_name", !"uint", !"air.arg_name", !"l"}
!27 = !{i32 3, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 3, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"t"}
!28 = !{i32 2, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"a"}
