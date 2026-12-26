; SPDX-License-Identifier: MIT
; The last three functions of app_rays.metal, a module each, written by hand after what Apple's compiler makes of the others and
; of metal2vulkan's intersection functions. test_app_copies.sh splits this file at the ";;;" lines and puts what is above the
; first one before every part.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx26.0.0"
;;; even
define i1 @even(i32 %p, i32 %i) {
  %n = add i32 %i, %p
  %odd = and i32 %n, 1
  %yes = icmp eq i32 %odd, 0
  ret i1 %yes
}
!air.intersection = !{!0}
!0 = !{ptr @even, !1, !3, !"air.triangle", !"air.instancing", !"air.triangle_data", !"air.world_space_data"}
!1 = !{!2}
!2 = !{!"air.accept_intersection", !"air.arg_type_name", !"bool"}
!3 = !{!4, !5}
!4 = !{i32 0, !"air.primitive_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"p"}
!5 = !{i32 1, !"air.instance_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
;;; ball
%struct.Judged = type { i8, float }
define %struct.Judged @ball(<3 x float> %from, <3 x float> %d, float %nearest, float %farthest, i32 %p, ptr %last, ptr addrspace(1) %spheres) {
  %n = zext i32 %p to i64
  %at = getelementptr inbounds [4 x float], ptr addrspace(1) %spheres, i64 %n, i64 0
  %s = load <4 x float>, ptr addrspace(1) %at, align 4
  %middle = shufflevector <4 x float> %s, <4 x float> undef, <3 x i32> <i32 0, i32 1, i32 2>
  %r = extractelement <4 x float> %s, i64 3
  %o = fsub <3 x float> %from, %middle
  %a = call float @air.dot.v3f32(<3 x float> %d, <3 x float> %d)
  %b = call float @air.dot.v3f32(<3 x float> %o, <3 x float> %d)
  %oo = call float @air.dot.v3f32(<3 x float> %o, <3 x float> %o)
  %rr = fmul float %r, %r
  %c = fsub float %oo, %rr
  %bb = fmul float %b, %b
  %ac = fmul float %a, %c
  %e = fsub float %bb, %ac
  %e0 = call float @air.fmax.f32(float %e, float 0.0)
  %root = call float @air.sqrt.f32(float %e0)
  %sum = fadd float %b, %root
  %minus = fneg float %sum
  %t = fdiv float %minus, %a
  %h0 = fcmp oge float %e, 0.0
  %h1 = fcmp oge float %t, %nearest
  %h2 = fcmp olt float %t, %farthest
  %h01 = and i1 %h0, %h1
  %hit = and i1 %h01, %h2
  br i1 %hit, label %yes, label %done
yes:
  store i32 %p, ptr %last, align 4
  br label %done
done:
  %says = zext i1 %hit to i8
  %x = insertvalue %struct.Judged undef, i8 %says, 0
  %y = insertvalue %struct.Judged %x, float %t, 1
  ret %struct.Judged %y
}
declare float @air.dot.v3f32(<3 x float>, <3 x float>)
declare float @air.fmax.f32(float, float)
declare float @air.sqrt.f32(float)
!air.intersection = !{!0}
!0 = !{ptr @ball, !1, !4, !"air.bounding_box", !"air.instancing", !"air.triangle_data", !"air.world_space_data"}
!1 = !{!2, !3}
!2 = !{!"air.accept_intersection", !"air.arg_type_name", !"bool", !"air.arg_name", !"accept"}
!3 = !{!"air.distance", !"air.arg_type_name", !"float", !"air.arg_name", !"t"}
!4 = !{!5, !6, !7, !8, !9, !10, !11}
!5 = !{i32 0, !"air.origin", !"air.arg_type_name", !"float3", !"air.arg_name", !"from"}
!6 = !{i32 1, !"air.direction", !"air.arg_type_name", !"float3", !"air.arg_name", !"d"}
!7 = !{i32 2, !"air.min_distance", !"air.arg_type_name", !"float", !"air.arg_name", !"nearest"}
!8 = !{i32 3, !"air.max_distance", !"air.arg_type_name", !"float", !"air.arg_name", !"farthest"}
!9 = !{i32 4, !"air.primitive_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"p"}
!10 = !{i32 5, !"air.payload", !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"last"}
!11 = !{i32 6, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"packed_float4", !"air.arg_name", !"spheres"}
;;; judged
%struct.Ray = type { [3 x float], float, [3 x float], float }
%struct.Hit = type { i32, float, i32, i32, i32, i32, [2 x float], i32, i32, [4 x [3 x float]], [4 x [3 x float]], [3 x float], [3 x float] }
%"struct.metal::raytracing::intersection_result.4" = type { %"struct.metal::raytracing::_intersection_result_base", %"struct.metal::raytracing::_intersection_result_instancing_ext.5", %"struct.metal::raytracing::_intersection_result_triangle_data_ext.base.7", %"struct.metal::raytracing::_intersection_result_world_space_data_ext.10" }
%"struct.metal::raytracing::_intersection_result_base" = type { i32, float, i32, i32, ptr addrspace(1) }
%"struct.metal::raytracing::_intersection_result_instancing_ext.5" = type { i32, i32 }
%"struct.metal::raytracing::_intersection_result_triangle_data_ext.base.7" = type <{ <2 x float>, i8 }>
%"struct.metal::raytracing::_intersection_result_world_space_data_ext.10" = type { %"struct.metal::matrix", %"struct.metal::matrix" }
%"struct.metal::matrix" = type { [4 x <3 x float>] }
%struct.Settings = type { i32, i32, i32, i32, i32, i32, i32 }
define void @judged(ptr addrspace(1) %v0, ptr addrspace(1) nocapture noundef readonly "air-buffer-no-alias" %v1, ptr addrspace(1) nocapture noundef writeonly "air-buffer-no-alias" %v2, ptr addrspace(2) nocapture noundef readonly align 4 dereferenceable(28) "air-buffer-no-alias" %v3, i32 noundef %v4, ptr addrspace(1) %table) local_unnamed_addr {
v5:
  %last = alloca i32, align 4
  %v6 = alloca %"struct.metal::raytracing::intersection_result.4", align 16
  %v7 = getelementptr inbounds %struct.Settings, ptr addrspace(2) %v3, i64 0, i32 0
  %v8 = load i32, ptr addrspace(2) %v7, align 4
  %v9 = getelementptr inbounds %struct.Settings, ptr addrspace(2) %v3, i64 0, i32 1
  %v10 = load i32, ptr addrspace(2) %v9, align 4
  %v11 = getelementptr inbounds %struct.Settings, ptr addrspace(2) %v3, i64 0, i32 2
  %v12 = load i32, ptr addrspace(2) %v11, align 4
  %v13 = getelementptr inbounds %struct.Settings, ptr addrspace(2) %v3, i64 0, i32 3
  %v14 = load i32, ptr addrspace(2) %v13, align 4
  %v15 = getelementptr inbounds %struct.Settings, ptr addrspace(2) %v3, i64 0, i32 4
  %v16 = load i32, ptr addrspace(2) %v15, align 4
  %v17 = getelementptr inbounds %struct.Settings, ptr addrspace(2) %v3, i64 0, i32 6
  %v18 = load i32, ptr addrspace(2) %v17, align 4
  %v19 = icmp ne i32 %v18, 0
  %v20 = bitcast ptr %v6 to ptr
  call void @llvm.lifetime.start.p0(i64 176, ptr nonnull %v20)
  %v21 = zext i32 %v4 to i64
  %v22 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %v1, i64 %v21, i32 0, i64 0
  %v23 = load float, ptr addrspace(1) %v22, align 4
  %v24 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %v1, i64 %v21, i32 0, i64 1
  %v25 = load float, ptr addrspace(1) %v24, align 4
  %v26 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %v1, i64 %v21, i32 0, i64 2
  %v27 = load float, ptr addrspace(1) %v26, align 4
  %v28 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %v1, i64 %v21, i32 1
  %v29 = load float, ptr addrspace(1) %v28, align 4
  %v30 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %v1, i64 %v21, i32 2, i64 0
  %v31 = load float, ptr addrspace(1) %v30, align 4
  %v32 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %v1, i64 %v21, i32 2, i64 1
  %v33 = load float, ptr addrspace(1) %v32, align 4
  %v34 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %v1, i64 %v21, i32 2, i64 2
  %v35 = load float, ptr addrspace(1) %v34, align 4
  %v36 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %v1, i64 %v21, i32 3
  %v37 = load float, ptr addrspace(1) %v36, align 4
  %v38 = insertelement <3 x float> undef, float %v23, i64 0
  %v39 = insertelement <3 x float> %v38, float %v25, i64 1
  %v40 = insertelement <3 x float> %v39, float %v27, i64 2
  %v41 = insertelement <3 x float> undef, float %v31, i64 0
  %v42 = insertelement <3 x float> %v41, float %v33, i64 1
  %v43 = insertelement <3 x float> %v42, float %v35, i64 2
  %v44 = getelementptr inbounds %struct.Settings, ptr addrspace(2) %v3, i64 0, i32 5
  %v45 = load i32, ptr addrspace(2) %v44, align 4
  store i32 -1, ptr %last, align 4
  %v47 = tail call { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } @air.intersect.instancing.triangle_data.world_space_data(<3 x float> %v40, <3 x float> %v43, float %v29, float %v37, ptr addrspace(1) readonly %v0, i32 %v45, ptr addrspace(1) readonly %table, ptr %last, i64 4, i32 %v8, i32 %v10, i32 %v12, i32 %v14, i32 %v16, i32 3, i32 -1, i32 -1, i32 0, i1 false, i1 %v19)
  %v48 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %v47, 0
  %v49 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %v47, 1
  %v50 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %v47, 2
  %v51 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %v47, 3
  %v52 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %v47, 4
  %v53 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %v47, 5
  %v54 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %v47, 6
  %v55 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %v47, 7
  %v56 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %v47, 8
  %v57 = zext i1 %v56 to i8
  %v58 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %v47, 9
  %v59 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %v47, 10
  %v60 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %v47, 11
  %v61 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %v47, 12
  %v62 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %v47, 13
  %v63 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %v47, 14
  %v64 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %v47, 15
  %v65 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %v47, 16
  %v66 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %v6, i64 0, i32 0, i32 0
  store i32 %v48, ptr %v66, align 16
  %v67 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %v6, i64 0, i32 0, i32 1
  store float %v49, ptr %v67, align 4
  %v68 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %v6, i64 0, i32 0, i32 2
  store i32 %v50, ptr %v68, align 8
  %v69 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %v6, i64 0, i32 0, i32 3
  store i32 %v51, ptr %v69, align 4
  %v70 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %v6, i64 0, i32 0, i32 4
  store ptr addrspace(1) %v52, ptr %v70, align 16
  %v71 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %v6, i64 0, i32 1, i32 0
  store i32 %v53, ptr %v71, align 8
  %v72 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %v6, i64 0, i32 1, i32 1
  store i32 %v54, ptr %v72, align 4
  %v73 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %v6, i64 0, i32 2, i32 0
  store <2 x float> %v55, ptr %v73, align 16
  %v74 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %v6, i64 0, i32 2, i32 1
  store i8 %v57, ptr %v74, align 8
  %v75 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %v6, i64 0, i32 3, i32 0, i32 0, i64 0
  store <3 x float> %v58, ptr %v75, align 16
  %v76 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %v6, i64 0, i32 3, i32 0, i32 0, i64 1
  store <3 x float> %v59, ptr %v76, align 16
  %v77 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %v6, i64 0, i32 3, i32 0, i32 0, i64 2
  store <3 x float> %v60, ptr %v77, align 16
  %v78 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %v6, i64 0, i32 3, i32 0, i32 0, i64 3
  store <3 x float> %v61, ptr %v78, align 16
  %v79 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %v6, i64 0, i32 3, i32 1, i32 0, i64 0
  store <3 x float> %v62, ptr %v79, align 16
  %v80 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %v6, i64 0, i32 3, i32 1, i32 0, i64 1
  store <3 x float> %v63, ptr %v80, align 16
  %v81 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %v6, i64 0, i32 3, i32 1, i32 0, i64 2
  store <3 x float> %v64, ptr %v81, align 16
  %v82 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %v6, i64 0, i32 3, i32 1, i32 0, i64 3
  store <3 x float> %v65, ptr %v82, align 16
  %v83 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %v2, i64 %v21, i32 0
  store i32 %v48, ptr addrspace(1) %v83, align 4
  %v84 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %v2, i64 %v21, i32 1
  store float %v49, ptr addrspace(1) %v84, align 4
  %v85 = icmp eq i32 %v48, 0
  br i1 %v85, label %v118, label %v86

v86:                                               ; preds = %v5
  %box = icmp eq i32 %v48, 2
  %ball = load i32, ptr %last, align 4
  %primitive = select i1 %box, i32 %ball, i32 %v50
  %where = select i1 %box, <2 x float> zeroinitializer, <2 x float> %v55
  %seen = select i1 %box, i1 false, i1 %v56
  %v87 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %v2, i64 %v21, i32 2
  store i32 %primitive, ptr addrspace(1) %v87, align 4
  %v88 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %v2, i64 %v21, i32 3
  store i32 %v51, ptr addrspace(1) %v88, align 4
  %v89 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %v2, i64 %v21, i32 4
  store i32 %v53, ptr addrspace(1) %v89, align 4
  %v90 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %v2, i64 %v21, i32 5
  store i32 %v54, ptr addrspace(1) %v90, align 4
  %v91 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %v2, i64 %v21, i32 6, i64 0
  %v92 = extractelement <2 x float> %where, i64 0
  store float %v92, ptr addrspace(1) %v91, align 4
  %v93 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %v2, i64 %v21, i32 6, i64 1
  %v94 = extractelement <2 x float> %where, i64 1
  store float %v94, ptr addrspace(1) %v93, align 4
  %v95 = zext i1 %seen to i32
  %v96 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %v2, i64 %v21, i32 7
  store i32 %v95, ptr addrspace(1) %v96, align 4
  br label %v97

v97:                                               ; preds = %v97, %v86
  %v98 = phi i32 [ 0, %v86 ], [ %v116, %v97 ]
  %v99 = zext i32 %v98 to i64
  %v100 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %v6, i64 0, i32 3, i32 0, i32 0, i64 %v99
  %v101 = load <3 x float>, ptr %v100, align 16
  %v102 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %v2, i64 %v21, i32 9, i64 %v99, i64 0
  %v103 = extractelement <3 x float> %v101, i64 0
  store float %v103, ptr addrspace(1) %v102, align 4
  %v104 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %v2, i64 %v21, i32 9, i64 %v99, i64 1
  %v105 = extractelement <3 x float> %v101, i64 1
  store float %v105, ptr addrspace(1) %v104, align 4
  %v106 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %v2, i64 %v21, i32 9, i64 %v99, i64 2
  %v107 = extractelement <3 x float> %v101, i64 2
  store float %v107, ptr addrspace(1) %v106, align 4
  %v108 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %v6, i64 0, i32 3, i32 1, i32 0, i64 %v99
  %v109 = load <3 x float>, ptr %v108, align 16
  %v110 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %v2, i64 %v21, i32 10, i64 %v99, i64 0
  %v111 = extractelement <3 x float> %v109, i64 0
  store float %v111, ptr addrspace(1) %v110, align 4
  %v112 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %v2, i64 %v21, i32 10, i64 %v99, i64 1
  %v113 = extractelement <3 x float> %v109, i64 1
  store float %v113, ptr addrspace(1) %v112, align 4
  %v114 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %v2, i64 %v21, i32 10, i64 %v99, i64 2
  %v115 = extractelement <3 x float> %v109, i64 2
  store float %v115, ptr addrspace(1) %v114, align 4
  %v116 = add nuw nsw i32 %v98, 1
  %v117 = icmp eq i32 %v116, 4
  br i1 %v117, label %v118, label %v97

v118:                                              ; preds = %v97, %v5
  call void @llvm.lifetime.end.p0(i64 176, ptr nonnull %v20)
  ret void
}
declare { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } @air.intersect.instancing.triangle_data.world_space_data(<3 x float>, <3 x float>, float, float, ptr addrspace(1) readonly, i32, ptr addrspace(1) readonly, ptr, i64, i32, i32, i32, i32, i32, i32, i32, i32, i32, i1, i1) local_unnamed_addr
declare void @llvm.lifetime.start.p0(i64 immarg, ptr nocapture)
declare void @llvm.lifetime.end.p0(i64 immarg, ptr nocapture)
!air.kernel = !{!0}
!0 = !{ptr @judged, !10, !1}
!1 = !{!2, !3, !4, !5, !6, !11}
!2 = !{i32 0, !"air.instance_acceleration_structure", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"acceleration_structure<instancing>", !"air.arg_name", !"as"}
!3 = !{i32 1, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 1, !"air.struct_type_info", !7, !"air.arg_type_size", i32 32, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"Ray", !"air.arg_name", !"rays"}
!4 = !{i32 2, !"air.buffer", !"air.location_index", i32 3, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.struct_type_info", !8, !"air.arg_type_size", i32 160, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"Hit", !"air.arg_name", !"out"}
!5 = !{i32 3, !"air.buffer", !"air.buffer_size", i32 28, !"air.location_index", i32 4, i32 1, !"air.read", !"air.address_space", i32 2, !"air.struct_type_info", !9, !"air.arg_type_size", i32 28, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"Settings", !"air.arg_name", !"s"}
!6 = !{i32 4, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
!7 = !{i32 0, i32 12, i32 0, !"packed_float3", !"o", i32 12, i32 4, i32 0, !"float", !"tmin", i32 16, i32 12, i32 0, !"packed_float3", !"d", i32 28, i32 4, i32 0, !"float", !"tmax"}
!8 = !{i32 0, i32 4, i32 0, !"uint", !"type", i32 4, i32 4, i32 0, !"float", !"t", i32 8, i32 4, i32 0, !"uint", !"primitive", i32 12, i32 4, i32 0, !"uint", !"geometry", i32 16, i32 4, i32 0, !"uint", !"instance", i32 20, i32 4, i32 0, !"uint", !"user", i32 24, i32 8, i32 0, !"packed_float2", !"bary", i32 32, i32 4, i32 0, !"uint", !"front", i32 36, i32 4, i32 0, !"uint", !"data", i32 40, i32 12, i32 4, !"packed_float3", !"to_object", i32 88, i32 12, i32 4, !"packed_float3", !"to_world", i32 136, i32 12, i32 0, !"packed_float3", !"origin", i32 148, i32 12, i32 0, !"packed_float3", !"direction"}
!9 = !{i32 0, i32 4, i32 0, !"uint", !"winding", i32 4, i32 4, i32 0, !"uint", !"cull", i32 8, i32 4, i32 0, !"uint", !"geometry_cull", i32 12, i32 4, i32 0, !"uint", !"opacity_cull", i32 16, i32 4, i32 0, !"uint", !"opacity", i32 20, i32 4, i32 0, !"uint", !"mask", i32 24, i32 4, i32 0, !"uint", !"any"}
!10 = !{}
!11 = !{i32 5, !"air.intersection_function_table", !"air.location_index", i32 6, i32 1, !"air.read_write", !"air.arg_type_name", !"intersection_function_table<instancing, triangle_data, world_space_data>", !"air.arg_name", !"table"}
