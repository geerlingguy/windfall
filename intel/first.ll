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

; The same with 256 threads in a threadgroup, which use 12 KiB and wait twice: shared[l * 12] = i * 5 + 1; b[i] = shared[(255 - l) * 12]
define void @waits(ptr addrspace(1) %b, i32 %i, i32 %l, ptr addrspace(3) %t) {
  %v0 = mul i32 %i, 5
  %v = add i32 %v0, 1
  %l12 = mul i32 %l, 12
  %lz = zext i32 %l12 to i64
  %p = getelementptr inbounds i32, ptr addrspace(3) %t, i64 %lz
  store i32 %v, ptr addrspace(3) %p, align 4
  call void @air.wg.barrier(i32 2, i32 1)
  %o = sub i32 255, %l
  %o12 = mul i32 %o, 12
  %oz = zext i32 %o12 to i64
  %q = getelementptr inbounds i32, ptr addrspace(3) %t, i64 %oz
  %r = load i32, ptr addrspace(3) %q, align 4
  call void @air.wg.barrier(i32 2, i32 1)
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

; 8 x 16 times 16 x 16 with the matrix unit, by each SIMD-group. The arguments are explained at emit_xe2_matmul in air2nir.c.
; a(r, k) = (r * 16 + k) % 7 - 3, b(k, n) = (k * 5 + n * 3 + threadgroup) % 11 - 5, and the sum starts at r. b[threadgroup * 128 + r * 16 + n]
define internal half @a_at(i32 %i, i32 %odd) alwaysinline {
  %k = shl i32 %i, 1
  %at = add i32 %k, %odd
  %m = urem i32 %at, 7
  %s = sub i32 %m, 3
  %h = sitofp i32 %s to half
  ret half %h
}
define internal <4 x half> @a_four(i32 %l) alwaysinline {
  %i1 = add i32 %l, 32
  %a0 = call half @a_at(i32 %l, i32 0)
  %a1 = call half @a_at(i32 %l, i32 1)
  %a2 = call half @a_at(i32 %i1, i32 0)
  %a3 = call half @a_at(i32 %i1, i32 1)
  %v0 = insertelement <4 x half> undef, half %a0, i32 0
  %v1 = insertelement <4 x half> %v0, half %a1, i32 1
  %v2 = insertelement <4 x half> %v1, half %a2, i32 2
  %v3 = insertelement <4 x half> %v2, half %a3, i32 3
  ret <4 x half> %v3
}
define internal half @b_at(i32 %l, i32 %g, i32 %p, i32 %odd) alwaysinline {
  %half = lshr i32 %l, 4
  %n = and i32 %l, 15
  %p2 = shl i32 %p, 1
  %pair = add i32 %p2, %half
  %k0 = shl i32 %pair, 1
  %k = add i32 %k0, %odd
  %k5 = mul i32 %k, 5
  %n3 = mul i32 %n, 3
  %s0 = add i32 %k5, %n3
  %s1 = add i32 %s0, %g
  %m = urem i32 %s1, 11
  %s = sub i32 %m, 5
  %h = sitofp i32 %s to half
  ret half %h
}
define internal <4 x half> @b_four(i32 %l, i32 %g, i32 %p) alwaysinline {
  %p1 = add i32 %p, 1
  %b0 = call half @b_at(i32 %l, i32 %g, i32 %p, i32 0)
  %b1 = call half @b_at(i32 %l, i32 %g, i32 %p, i32 1)
  %b2 = call half @b_at(i32 %l, i32 %g, i32 %p1, i32 0)
  %b3 = call half @b_at(i32 %l, i32 %g, i32 %p1, i32 1)
  %v0 = insertelement <4 x half> undef, half %b0, i32 0
  %v1 = insertelement <4 x half> %v0, half %b1, i32 1
  %v2 = insertelement <4 x half> %v1, half %b2, i32 2
  %v3 = insertelement <4 x half> %v2, half %b3, i32 3
  ret <4 x half> %v3
}
declare <4 x float> @air.windfall_matmul8x16(<4 x float>, <4 x half>, <4 x half>, <4 x half>) convergent
define void @matrix(ptr addrspace(1) %b, i32 %i, i32 %l) {
  %g = lshr i32 %i, 5
  %a = call <4 x half> @a_four(i32 %l)
  %b0 = call <4 x half> @b_four(i32 %l, i32 %g, i32 0)
  %b1 = call <4 x half> @b_four(i32 %l, i32 %g, i32 2)
  %r0 = lshr i32 %l, 4
  %f = uitofp i32 %r0 to float
  %f1 = fadd float %f, 2.0
  %f2 = fadd float %f, 4.0
  %f3 = fadd float %f, 6.0
  %s0 = insertelement <4 x float> undef, float %f, i32 0
  %s1 = insertelement <4 x float> %s0, float %f1, i32 1
  %s2 = insertelement <4 x float> %s1, float %f2, i32 2
  %s3 = insertelement <4 x float> %s2, float %f3, i32 3
  %v = call <4 x float> @air.windfall_matmul8x16(<4 x float> %s3, <4 x half> %a, <4 x half> %b0, <4 x half> %b1)
  %base = shl i32 %g, 7
  %j = add i32 %base, %l
  br label %store
store:
  %c = phi i32 [ 0, %0 ], [ %c1, %store ]
  %e = extractelement <4 x float> %v, i32 %c
  %row = shl i32 %c, 5
  %w = add i32 %j, %row
  %wz = zext i32 %w to i64
  %p = getelementptr inbounds float, ptr addrspace(1) %b, i64 %wz
  store float %e, ptr addrspace(1) %p, align 4
  %c1 = add i32 %c, 1
  %d = icmp eq i32 %c1, 4
  br i1 %d, label %end, label %store
end:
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

; For the speed of the matrix unit: 2 sums, each 1024 times sum += a * b, where all of a is a[0] and all of b a[1]. Each thread
; writes one of its numbers
define void @products(ptr addrspace(1) %b, i32 %i, ptr addrspace(1) %a) {
  %m = load float, ptr addrspace(1) %a, align 4
  %ap = getelementptr inbounds float, ptr addrspace(1) %a, i64 1
  %c = load float, ptr addrspace(1) %ap, align 4
  %mh = fptrunc float %m to half
  %ch = fptrunc float %c to half
  %m0 = insertelement <4 x half> undef, half %mh, i32 0
  %mv = shufflevector <4 x half> %m0, <4 x half> undef, <4 x i32> zeroinitializer
  %c0 = insertelement <4 x half> undef, half %ch, i32 0
  %cv = shufflevector <4 x half> %c0, <4 x half> undef, <4 x i32> zeroinitializer
  br label %loop
loop:
  %k = phi i32 [ 0, %0 ], [ %k1, %loop ]
  %x = phi <4 x float> [ zeroinitializer, %0 ], [ %x1, %loop ]
  %y = phi <4 x float> [ <float 1.0, float 1.0, float 1.0, float 1.0>, %0 ], [ %y1, %loop ]
  %x1 = call <4 x float> @air.windfall_matmul8x16(<4 x float> %x, <4 x half> %mv, <4 x half> %cv, <4 x half> %cv)
  %y1 = call <4 x float> @air.windfall_matmul8x16(<4 x float> %y, <4 x half> %mv, <4 x half> %cv, <4 x half> %cv)
  %k1 = add i32 %k, 1
  %e = icmp eq i32 %k1, 1024
  br i1 %e, label %done, label %loop
done:
  %s = fadd <4 x float> %x1, %y1
  %q = and i32 %i, 3
  %t = extractelement <4 x float> %s, i32 %q
  %iz = zext i32 %i to i64
  %p = getelementptr inbounds float, ptr addrspace(1) %b, i64 %iz
  store float %t, ptr addrspace(1) %p, align 4
  ret void
}

; min and mag linear, normalized, clamp to edge
@__air_sampler_state = internal addrspace(2) constant i64 34901797600496201, align 8
declare ptr addrspace(2) @air.get_read_sampler()
declare float @air.rint.f32(float)
declare void @air.write_texture_2d_array.v4f32(ptr addrspace(1), <2 x i32>, i32, <4 x float>, i32, i32)
declare { <4 x float>, i8 } @air.read_texture_2d_array.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x i32>, i32, <2 x i32>, i32, i32)
declare { <4 x float>, i8 } @air.sample_texture_2d_array.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i32, i1, <2 x i32>, i1, float, float, i32)

; t.write(float4(at, 255) / 255, at.xy, at.z)
define void @paint(ptr addrspace(1) %t, <3 x i32> %at) {
  %xy = shufflevector <3 x i32> %at, <3 x i32> poison, <2 x i32> <i32 0, i32 1>
  %z = extractelement <3 x i32> %at, i64 2
  %four = shufflevector <3 x i32> %at, <3 x i32> <i32 255, i32 poison, i32 poison>, <4 x i32> <i32 0, i32 1, i32 2, i32 3>
  %f = uitofp <4 x i32> %four to <4 x float>
  %v = fdiv <4 x float> %f, splat (float 255.0)
  call void @air.write_texture_2d_array.v4f32(ptr addrspace(1) %t, <2 x i32> %xy, i32 %z, <4 x float> %v, i32 0, i32 2)
  ret void
}

; A texel as an integer: red in halves of 1/255, green and blue in whole ones
define internal i32 @texel(<4 x float> %v) alwaysinline {
  %s = fmul <4 x float> %v, <float 510.0, float 255.0, float 255.0, float 3.0>
  %r0 = extractelement <4 x float> %s, i64 0
  %g0 = extractelement <4 x float> %s, i64 1
  %b0 = extractelement <4 x float> %s, i64 2
  %a0 = extractelement <4 x float> %s, i64 3
  %r1 = call float @air.rint.f32(float %r0)
  %g1 = call float @air.rint.f32(float %g0)
  %b1 = call float @air.rint.f32(float %b0)
  %a1 = call float @air.rint.f32(float %a0)
  %r = fptoui float %r1 to i32
  %g = fptoui float %g1 to i32
  %b = fptoui float %b1 to i32
  %a = fptoui float %a1 to i32
  %g2 = shl i32 %g, 10
  %b2 = shl i32 %b, 20
  %a2 = shl i32 %a, 30
  %rg = or i32 %r, %g2
  %ba = or i32 %b2, %a2
  %all = or i32 %rg, %ba
  ret i32 %all
}

; b[2 * n] = texel(t.sample(linear, (at.xy + (1, 0.5)) / size, at.z)), between two texels of a row; b[2 * n + 1] = texel(t.read(at.xy / 2, at.z, 1))
define void @look(ptr addrspace(1) %t, ptr addrspace(1) %b, <3 x i32> %at) {
  %rs = call ptr addrspace(2) @air.get_read_sampler()
  %xy = shufflevector <3 x i32> %at, <3 x i32> poison, <2 x i32> <i32 0, i32 1>
  %x = extractelement <3 x i32> %at, i64 0
  %y = extractelement <3 x i32> %at, i64 1
  %z = extractelement <3 x i32> %at, i64 2
  %f = uitofp <2 x i32> %xy to <2 x float>
  %m = fadd <2 x float> %f, <float 1.0, float 0.5>
  %c = fmul <2 x float> %m, <float 0.015625, float 0.03125>
  %s0 = call { <4 x float>, i8 } @air.sample_texture_2d_array.v4f32(ptr addrspace(1) %t, ptr addrspace(2) @__air_sampler_state, <2 x float> %c, i32 %z, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)
  %s1 = extractvalue { <4 x float>, i8 } %s0, 0
  %s2 = call i32 @texel(<4 x float> %s1)
  %half = lshr <2 x i32> %xy, splat (i32 1)
  %r0 = call { <4 x float>, i8 } @air.read_texture_2d_array.v4f32(ptr addrspace(1) %t, ptr addrspace(2) %rs, <2 x i32> %half, i32 %z, <2 x i32> zeroinitializer, i32 1, i32 0)
  %r1 = extractvalue { <4 x float>, i8 } %r0, 0
  %r2 = call i32 @texel(<4 x float> %r1)
  %zy = mul i32 %z, 32
  %row = add i32 %zy, %y
  %rows = mul i32 %row, 64
  %n = add i32 %rows, %x
  %n2 = shl i32 %n, 1
  %i = zext i32 %n2 to i64
  %p = getelementptr inbounds i32, ptr addrspace(1) %b, i64 %i
  store i32 %s2, ptr addrspace(1) %p, align 4
  %q = getelementptr inbounds i32, ptr addrspace(1) %p, i64 1
  store i32 %r2, ptr addrspace(1) %q, align 4
  ret void
}

!air.kernel = !{!1, !2, !3, !4, !5, !6, !7, !8, !9, !30, !31, !39}
!39 = !{ptr @waits, !0, !13}
!30 = !{ptr @paint, !0, !32}
!31 = !{ptr @look, !0, !33}
!32 = !{!34, !36}
!33 = !{!35, !37, !38}
!34 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.write", !"air.arg_type_name", !"texture2d_array<float, write>", !"air.arg_name", !"t"}
!35 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d_array<float, sample>", !"air.arg_name", !"t"}
!36 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"at"}
!37 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b"}
!38 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"at"}
!0 = !{}
!1 = !{ptr @numbers, !0, !11}
!2 = !{ptr @places, !0, !12}
!3 = !{ptr @shared, !0, !13}
!4 = !{ptr @steps, !0, !11}
!5 = !{ptr @count, !0, !11}
!6 = !{ptr @speed, !0, !14}
!9 = !{ptr @products, !0, !14}
!8 = !{ptr @matrix, !0, !15}
!15 = !{!20, !21, !26}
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
