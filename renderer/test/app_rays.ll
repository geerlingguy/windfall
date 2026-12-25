; SPDX-License-Identifier: MIT
; What Apple's compiler makes of app_rays.metal, with the pointers untyped as LLVM 17 and later write them (llvm-dis)
source_filename = "app_rays.metal"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx26.0.0"

%struct.Ray = type { [3 x float], float, [3 x float], float }
%struct.Hit = type { i32, float, i32, i32, i32, i32, [2 x float], i32, i32, [4 x [3 x float]], [4 x [3 x float]], [3 x float], [3 x float] }
%"struct.metal::raytracing::intersection_result.4" = type { %"struct.metal::raytracing::_intersection_result_base", %"struct.metal::raytracing::_intersection_result_instancing_ext.5", %"struct.metal::raytracing::_intersection_result_triangle_data_ext.base.7", %"struct.metal::raytracing::_intersection_result_world_space_data_ext.10" }
%"struct.metal::raytracing::_intersection_result_base" = type { i32, float, i32, i32, ptr addrspace(1) }
%"struct.metal::raytracing::_intersection_result_instancing_ext.5" = type { i32, i32 }
%"struct.metal::raytracing::_intersection_result_triangle_data_ext.base.7" = type <{ <2 x float>, i8 }>
%"struct.metal::raytracing::_intersection_result_world_space_data_ext.10" = type { %"struct.metal::matrix", %"struct.metal::matrix" }
%"struct.metal::matrix" = type { [4 x <3 x float>] }
%struct.Settings = type { i32, i32, i32, i32, i32, i32, i32 }
%struct.Scene = type { %"struct.metal::raytracing::_acceleration_structure.0", ptr addrspace(1) }
%"struct.metal::raytracing::_acceleration_structure.0" = type { ptr addrspace(1) }

; Function Attrs: mustprogress nounwind willreturn
define void @closest(ptr addrspace(1) %0, ptr addrspace(1) %1, ptr addrspace(1) nocapture noundef readonly "air-buffer-no-alias" %2, ptr addrspace(1) nocapture noundef writeonly "air-buffer-no-alias" %3, ptr addrspace(2) nocapture noundef readonly align 4 dereferenceable(4) "air-buffer-no-alias" %4, i32 noundef %5) local_unnamed_addr #0 {
  %7 = zext i32 %5 to i64
  %8 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %2, i64 %7, i32 0, i64 0
  %9 = load float, ptr addrspace(1) %8, align 4, !tbaa.struct !57, !alias.scope !63, !noalias !66
  %10 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %2, i64 %7, i32 0, i64 1
  %11 = load float, ptr addrspace(1) %10, align 4, !tbaa.struct !71, !alias.scope !63, !noalias !66
  %12 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %2, i64 %7, i32 0, i64 2
  %13 = load float, ptr addrspace(1) %12, align 4, !tbaa.struct !72, !alias.scope !63, !noalias !66
  %14 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %2, i64 %7, i32 1
  %15 = load float, ptr addrspace(1) %14, align 4, !tbaa.struct !73, !alias.scope !63, !noalias !66
  %16 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %2, i64 %7, i32 2, i64 0
  %17 = load float, ptr addrspace(1) %16, align 4, !tbaa.struct !74, !alias.scope !63, !noalias !66
  %18 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %2, i64 %7, i32 2, i64 1
  %19 = load float, ptr addrspace(1) %18, align 4, !tbaa.struct !75, !alias.scope !63, !noalias !66
  %20 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %2, i64 %7, i32 2, i64 2
  %21 = load float, ptr addrspace(1) %20, align 4, !tbaa.struct !76, !alias.scope !63, !noalias !66
  %22 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %2, i64 %7, i32 3
  %23 = load float, ptr addrspace(1) %22, align 4, !tbaa.struct !77, !alias.scope !63, !noalias !66
  %24 = insertelement <3 x float> undef, float %9, i64 0
  %25 = insertelement <3 x float> %24, float %11, i64 1
  %26 = insertelement <3 x float> %25, float %13, i64 2
  %27 = insertelement <3 x float> undef, float %17, i64 0
  %28 = insertelement <3 x float> %27, float %19, i64 1
  %29 = insertelement <3 x float> %28, float %21, i64 2
  %30 = load i32, ptr addrspace(2) %4, align 4, !tbaa !78, !alias.scope !80, !noalias !81
  %31 = icmp eq i32 %30, 0
  %32 = and i32 %5, 1
  %33 = icmp eq i32 %32, 0
  %34 = or i1 %33, %31
  %35 = select i1 %34, ptr addrspace(1) %0, ptr addrspace(1) %1
  %36 = tail call ptr addrspace(1) @air.get_null_intersection_function_table() #9
  %37 = tail call { i32, float, i32, i32, ptr addrspace(1), <2 x float>, i1 } @air.intersect.triangle_data(<3 x float> %26, <3 x float> %29, float %15, float %23, ptr addrspace(1) readonly %35, ptr addrspace(1) readonly %36, ptr null, i64 0, i32 0, i32 0, i32 0, i32 0, i32 0, i32 3, i32 -1, i32 -1, i32 0, i1 false) #10
  %38 = extractvalue { i32, float, i32, i32, ptr addrspace(1), <2 x float>, i1 } %37, 0
  %39 = extractvalue { i32, float, i32, i32, ptr addrspace(1), <2 x float>, i1 } %37, 1
  %40 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %3, i64 %7, i32 0
  store i32 %38, ptr addrspace(1) %40, align 4, !tbaa !82, !alias.scope !84, !noalias !85
  %41 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %3, i64 %7, i32 1
  store float %39, ptr addrspace(1) %41, align 4, !tbaa !86, !alias.scope !84, !noalias !85
  %42 = icmp eq i32 %38, 0
  br i1 %42, label %60, label %43

43:                                               ; preds = %6
  %44 = extractvalue { i32, float, i32, i32, ptr addrspace(1), <2 x float>, i1 } %37, 4
  %45 = bitcast ptr addrspace(1) %44 to ptr addrspace(1)
  %46 = extractvalue { i32, float, i32, i32, ptr addrspace(1), <2 x float>, i1 } %37, 6
  %47 = extractvalue { i32, float, i32, i32, ptr addrspace(1), <2 x float>, i1 } %37, 5
  %48 = extractvalue { i32, float, i32, i32, ptr addrspace(1), <2 x float>, i1 } %37, 3
  %49 = extractvalue { i32, float, i32, i32, ptr addrspace(1), <2 x float>, i1 } %37, 2
  %50 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %3, i64 %7, i32 2
  store i32 %49, ptr addrspace(1) %50, align 4, !tbaa !87, !alias.scope !84, !noalias !85
  %51 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %3, i64 %7, i32 3
  store i32 %48, ptr addrspace(1) %51, align 4, !tbaa !88, !alias.scope !84, !noalias !85
  %52 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %3, i64 %7, i32 6, i64 0
  %53 = extractelement <2 x float> %47, i64 0
  store float %53, ptr addrspace(1) %52, align 4, !tbaa !61, !alias.scope !84, !noalias !85
  %54 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %3, i64 %7, i32 6, i64 1
  %55 = extractelement <2 x float> %47, i64 1
  store float %55, ptr addrspace(1) %54, align 4, !tbaa !61, !alias.scope !84, !noalias !85
  %56 = zext i1 %46 to i32
  %57 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %3, i64 %7, i32 7
  store i32 %56, ptr addrspace(1) %57, align 4, !tbaa !89, !alias.scope !84, !noalias !85
  %58 = load i32, ptr addrspace(1) %45, align 4, !tbaa !78
  %59 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %3, i64 %7, i32 8
  store i32 %58, ptr addrspace(1) %59, align 4, !tbaa !90, !alias.scope !84, !noalias !85
  br label %60

60:                                               ; preds = %43, %6
  ret void
}

; Function Attrs: nounwind
define void @settings(ptr addrspace(1) %0, ptr addrspace(1) nocapture noundef readonly "air-buffer-no-alias" %1, ptr addrspace(1) nocapture noundef writeonly "air-buffer-no-alias" %2, ptr addrspace(2) nocapture noundef readonly align 4 dereferenceable(28) "air-buffer-no-alias" %3, i32 noundef %4) local_unnamed_addr #1 {
  %6 = alloca %"struct.metal::raytracing::intersection_result.4", align 16
  %7 = getelementptr inbounds %struct.Settings, ptr addrspace(2) %3, i64 0, i32 0
  %8 = load i32, ptr addrspace(2) %7, align 4, !tbaa !91, !alias.scope !93, !noalias !96
  %9 = getelementptr inbounds %struct.Settings, ptr addrspace(2) %3, i64 0, i32 1
  %10 = load i32, ptr addrspace(2) %9, align 4, !tbaa !100, !alias.scope !93, !noalias !96
  %11 = getelementptr inbounds %struct.Settings, ptr addrspace(2) %3, i64 0, i32 2
  %12 = load i32, ptr addrspace(2) %11, align 4, !tbaa !101, !alias.scope !93, !noalias !96
  %13 = getelementptr inbounds %struct.Settings, ptr addrspace(2) %3, i64 0, i32 3
  %14 = load i32, ptr addrspace(2) %13, align 4, !tbaa !102, !alias.scope !93, !noalias !96
  %15 = getelementptr inbounds %struct.Settings, ptr addrspace(2) %3, i64 0, i32 4
  %16 = load i32, ptr addrspace(2) %15, align 4, !tbaa !103, !alias.scope !93, !noalias !96
  %17 = getelementptr inbounds %struct.Settings, ptr addrspace(2) %3, i64 0, i32 6
  %18 = load i32, ptr addrspace(2) %17, align 4, !tbaa !104, !alias.scope !93, !noalias !96
  %19 = icmp ne i32 %18, 0
  %20 = bitcast ptr %6 to ptr
  call void @llvm.lifetime.start.p0(i64 176, ptr nonnull %20) #11
  %21 = zext i32 %4 to i64
  %22 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %1, i64 %21, i32 0, i64 0
  %23 = load float, ptr addrspace(1) %22, align 4, !tbaa.struct !57, !alias.scope !105, !noalias !106
  %24 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %1, i64 %21, i32 0, i64 1
  %25 = load float, ptr addrspace(1) %24, align 4, !tbaa.struct !71, !alias.scope !105, !noalias !106
  %26 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %1, i64 %21, i32 0, i64 2
  %27 = load float, ptr addrspace(1) %26, align 4, !tbaa.struct !72, !alias.scope !105, !noalias !106
  %28 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %1, i64 %21, i32 1
  %29 = load float, ptr addrspace(1) %28, align 4, !tbaa.struct !73, !alias.scope !105, !noalias !106
  %30 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %1, i64 %21, i32 2, i64 0
  %31 = load float, ptr addrspace(1) %30, align 4, !tbaa.struct !74, !alias.scope !105, !noalias !106
  %32 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %1, i64 %21, i32 2, i64 1
  %33 = load float, ptr addrspace(1) %32, align 4, !tbaa.struct !75, !alias.scope !105, !noalias !106
  %34 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %1, i64 %21, i32 2, i64 2
  %35 = load float, ptr addrspace(1) %34, align 4, !tbaa.struct !76, !alias.scope !105, !noalias !106
  %36 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %1, i64 %21, i32 3
  %37 = load float, ptr addrspace(1) %36, align 4, !tbaa.struct !77, !alias.scope !105, !noalias !106
  %38 = insertelement <3 x float> undef, float %23, i64 0
  %39 = insertelement <3 x float> %38, float %25, i64 1
  %40 = insertelement <3 x float> %39, float %27, i64 2
  %41 = insertelement <3 x float> undef, float %31, i64 0
  %42 = insertelement <3 x float> %41, float %33, i64 1
  %43 = insertelement <3 x float> %42, float %35, i64 2
  %44 = getelementptr inbounds %struct.Settings, ptr addrspace(2) %3, i64 0, i32 5
  %45 = load i32, ptr addrspace(2) %44, align 4, !tbaa !107, !alias.scope !93, !noalias !96
  %46 = tail call ptr addrspace(1) @air.get_null_intersection_function_table() #9
  %47 = tail call { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } @air.intersect.instancing.triangle_data.world_space_data(<3 x float> %40, <3 x float> %43, float %29, float %37, ptr addrspace(1) readonly %0, i32 %45, ptr addrspace(1) readonly %46, ptr null, i64 0, i32 %8, i32 %10, i32 %12, i32 %14, i32 %16, i32 3, i32 -1, i32 -1, i32 0, i1 false, i1 %19) #10
  %48 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %47, 0
  %49 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %47, 1
  %50 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %47, 2
  %51 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %47, 3
  %52 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %47, 4
  %53 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %47, 5
  %54 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %47, 6
  %55 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %47, 7
  %56 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %47, 8
  %57 = zext i1 %56 to i8
  %58 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %47, 9
  %59 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %47, 10
  %60 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %47, 11
  %61 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %47, 12
  %62 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %47, 13
  %63 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %47, 14
  %64 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %47, 15
  %65 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } %47, 16
  %66 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %6, i64 0, i32 0, i32 0
  store i32 %48, ptr %66, align 16
  %67 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %6, i64 0, i32 0, i32 1
  store float %49, ptr %67, align 4
  %68 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %6, i64 0, i32 0, i32 2
  store i32 %50, ptr %68, align 8
  %69 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %6, i64 0, i32 0, i32 3
  store i32 %51, ptr %69, align 4
  %70 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %6, i64 0, i32 0, i32 4
  store ptr addrspace(1) %52, ptr %70, align 16
  %71 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %6, i64 0, i32 1, i32 0
  store i32 %53, ptr %71, align 8
  %72 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %6, i64 0, i32 1, i32 1
  store i32 %54, ptr %72, align 4
  %73 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %6, i64 0, i32 2, i32 0
  store <2 x float> %55, ptr %73, align 16
  %74 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %6, i64 0, i32 2, i32 1
  store i8 %57, ptr %74, align 8
  %75 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %6, i64 0, i32 3, i32 0, i32 0, i64 0
  store <3 x float> %58, ptr %75, align 16
  %76 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %6, i64 0, i32 3, i32 0, i32 0, i64 1
  store <3 x float> %59, ptr %76, align 16
  %77 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %6, i64 0, i32 3, i32 0, i32 0, i64 2
  store <3 x float> %60, ptr %77, align 16
  %78 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %6, i64 0, i32 3, i32 0, i32 0, i64 3
  store <3 x float> %61, ptr %78, align 16
  %79 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %6, i64 0, i32 3, i32 1, i32 0, i64 0
  store <3 x float> %62, ptr %79, align 16
  %80 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %6, i64 0, i32 3, i32 1, i32 0, i64 1
  store <3 x float> %63, ptr %80, align 16
  %81 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %6, i64 0, i32 3, i32 1, i32 0, i64 2
  store <3 x float> %64, ptr %81, align 16
  %82 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %6, i64 0, i32 3, i32 1, i32 0, i64 3
  store <3 x float> %65, ptr %82, align 16
  %83 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %21, i32 0
  store i32 %48, ptr addrspace(1) %83, align 4, !tbaa !82, !alias.scope !108, !noalias !109
  %84 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %21, i32 1
  store float %49, ptr addrspace(1) %84, align 4, !tbaa !86, !alias.scope !108, !noalias !109
  %85 = icmp eq i32 %48, 0
  br i1 %85, label %118, label %86

86:                                               ; preds = %5
  %87 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %21, i32 2
  store i32 %50, ptr addrspace(1) %87, align 4, !tbaa !87, !alias.scope !108, !noalias !109
  %88 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %21, i32 3
  store i32 %51, ptr addrspace(1) %88, align 4, !tbaa !88, !alias.scope !108, !noalias !109
  %89 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %21, i32 4
  store i32 %53, ptr addrspace(1) %89, align 4, !tbaa !110, !alias.scope !108, !noalias !109
  %90 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %21, i32 5
  store i32 %54, ptr addrspace(1) %90, align 4, !tbaa !111, !alias.scope !108, !noalias !109
  %91 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %21, i32 6, i64 0
  %92 = extractelement <2 x float> %55, i64 0
  store float %92, ptr addrspace(1) %91, align 4, !tbaa !61, !alias.scope !108, !noalias !109
  %93 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %21, i32 6, i64 1
  %94 = extractelement <2 x float> %55, i64 1
  store float %94, ptr addrspace(1) %93, align 4, !tbaa !61, !alias.scope !108, !noalias !109
  %95 = zext i1 %56 to i32
  %96 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %21, i32 7
  store i32 %95, ptr addrspace(1) %96, align 4, !tbaa !89, !alias.scope !108, !noalias !109
  br label %97

97:                                               ; preds = %97, %86
  %98 = phi i32 [ 0, %86 ], [ %116, %97 ]
  %99 = zext i32 %98 to i64
  %100 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %6, i64 0, i32 3, i32 0, i32 0, i64 %99
  %101 = load <3 x float>, ptr %100, align 16, !tbaa !58
  %102 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %21, i32 9, i64 %99, i64 0
  %103 = extractelement <3 x float> %101, i64 0
  store float %103, ptr addrspace(1) %102, align 4, !tbaa !61, !alias.scope !108, !noalias !109
  %104 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %21, i32 9, i64 %99, i64 1
  %105 = extractelement <3 x float> %101, i64 1
  store float %105, ptr addrspace(1) %104, align 4, !tbaa !61, !alias.scope !108, !noalias !109
  %106 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %21, i32 9, i64 %99, i64 2
  %107 = extractelement <3 x float> %101, i64 2
  store float %107, ptr addrspace(1) %106, align 4, !tbaa !61, !alias.scope !108, !noalias !109
  %108 = getelementptr inbounds %"struct.metal::raytracing::intersection_result.4", ptr %6, i64 0, i32 3, i32 1, i32 0, i64 %99
  %109 = load <3 x float>, ptr %108, align 16, !tbaa !58
  %110 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %21, i32 10, i64 %99, i64 0
  %111 = extractelement <3 x float> %109, i64 0
  store float %111, ptr addrspace(1) %110, align 4, !tbaa !61, !alias.scope !108, !noalias !109
  %112 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %21, i32 10, i64 %99, i64 1
  %113 = extractelement <3 x float> %109, i64 1
  store float %113, ptr addrspace(1) %112, align 4, !tbaa !61, !alias.scope !108, !noalias !109
  %114 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %21, i32 10, i64 %99, i64 2
  %115 = extractelement <3 x float> %109, i64 2
  store float %115, ptr addrspace(1) %114, align 4, !tbaa !61, !alias.scope !108, !noalias !109
  %116 = add nuw nsw i32 %98, 1
  %117 = icmp eq i32 %116, 4
  br i1 %117, label %118, label %97, !llvm.loop !112

118:                                              ; preds = %97, %5
  call void @llvm.lifetime.end.p0(i64 176, ptr nonnull %20) #11
  ret void
}

; Function Attrs: nounwind
define void @query(ptr addrspace(1) %0, ptr addrspace(1) nocapture noundef readonly "air-buffer-no-alias" %1, ptr addrspace(1) nocapture noundef writeonly "air-buffer-no-alias" %2, ptr addrspace(2) nocapture noundef readonly align 4 dereferenceable(28) "air-buffer-no-alias" %3, ptr addrspace(1) nocapture noundef readonly "air-buffer-no-alias" %4, i32 noundef %5) local_unnamed_addr #1 {
  %7 = alloca %"struct.metal::matrix", align 16
  %8 = alloca %"struct.metal::matrix", align 16
  %9 = getelementptr inbounds %struct.Settings, ptr addrspace(2) %3, i64 0, i32 0
  %10 = load i32, ptr addrspace(2) %9, align 4, !tbaa !91, !alias.scope !114, !noalias !117
  %11 = getelementptr inbounds %struct.Settings, ptr addrspace(2) %3, i64 0, i32 1
  %12 = load i32, ptr addrspace(2) %11, align 4, !tbaa !100, !alias.scope !114, !noalias !117
  %13 = getelementptr inbounds %struct.Settings, ptr addrspace(2) %3, i64 0, i32 2
  %14 = load i32, ptr addrspace(2) %13, align 4, !tbaa !101, !alias.scope !114, !noalias !117
  %15 = getelementptr inbounds %struct.Settings, ptr addrspace(2) %3, i64 0, i32 3
  %16 = load i32, ptr addrspace(2) %15, align 4, !tbaa !102, !alias.scope !114, !noalias !117
  %17 = getelementptr inbounds %struct.Settings, ptr addrspace(2) %3, i64 0, i32 4
  %18 = load i32, ptr addrspace(2) %17, align 4, !tbaa !103, !alias.scope !114, !noalias !117
  %19 = getelementptr inbounds %struct.Settings, ptr addrspace(2) %3, i64 0, i32 6
  %20 = load i32, ptr addrspace(2) %19, align 4, !tbaa !104, !alias.scope !114, !noalias !117
  %21 = icmp ne i32 %20, 0
  %22 = tail call ptr @air.allocate_intersection_query.instancing.triangle_data() #10
  %23 = zext i32 %5 to i64
  %24 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %1, i64 %23, i32 0, i64 0
  %25 = load float, ptr addrspace(1) %24, align 4, !tbaa.struct !57, !alias.scope !122, !noalias !123
  %26 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %1, i64 %23, i32 0, i64 1
  %27 = load float, ptr addrspace(1) %26, align 4, !tbaa.struct !71, !alias.scope !122, !noalias !123
  %28 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %1, i64 %23, i32 0, i64 2
  %29 = load float, ptr addrspace(1) %28, align 4, !tbaa.struct !72, !alias.scope !122, !noalias !123
  %30 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %1, i64 %23, i32 1
  %31 = load float, ptr addrspace(1) %30, align 4, !tbaa.struct !73, !alias.scope !122, !noalias !123
  %32 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %1, i64 %23, i32 2, i64 0
  %33 = load float, ptr addrspace(1) %32, align 4, !tbaa.struct !74, !alias.scope !122, !noalias !123
  %34 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %1, i64 %23, i32 2, i64 1
  %35 = load float, ptr addrspace(1) %34, align 4, !tbaa.struct !75, !alias.scope !122, !noalias !123
  %36 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %1, i64 %23, i32 2, i64 2
  %37 = load float, ptr addrspace(1) %36, align 4, !tbaa.struct !76, !alias.scope !122, !noalias !123
  %38 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %1, i64 %23, i32 3
  %39 = load float, ptr addrspace(1) %38, align 4, !tbaa.struct !77, !alias.scope !122, !noalias !123
  %40 = insertelement <3 x float> undef, float %25, i64 0
  %41 = insertelement <3 x float> %40, float %27, i64 1
  %42 = insertelement <3 x float> %41, float %29, i64 2
  %43 = insertelement <3 x float> undef, float %33, i64 0
  %44 = insertelement <3 x float> %43, float %35, i64 1
  %45 = insertelement <3 x float> %44, float %37, i64 2
  %46 = getelementptr inbounds %struct.Settings, ptr addrspace(2) %3, i64 0, i32 5
  %47 = load i32, ptr addrspace(2) %46, align 4, !tbaa !107, !alias.scope !114, !noalias !117
  tail call void @air.reset_intersection_query.instancing.triangle_data(ptr %22, <3 x float> %42, <3 x float> %45, float %31, float %39, ptr addrspace(1) readonly %0, i32 %47, i32 %10, i32 %12, i32 %14, i32 %16, i32 %18, i32 3, i32 -1, i32 -1, i32 0, i1 false, i1 %21) #10
  %48 = tail call i1 @air.next_intersection_query.instancing.triangle_data(ptr %22) #10
  br i1 %48, label %49, label %98

49:                                               ; preds = %96, %6
  %50 = tail call i32 @air.get_candidate_intersection_type_intersection_query.instancing.triangle_data(ptr nocapture readonly %22) #12
  %51 = icmp eq i32 %50, 1
  %52 = tail call i32 @air.get_candidate_primitive_id_intersection_query.instancing.triangle_data(ptr nocapture readonly %22) #12
  br i1 %51, label %53, label %59

53:                                               ; preds = %49
  %54 = tail call i32 @air.get_candidate_instance_id_intersection_query.instancing.triangle_data(ptr nocapture readonly %22) #12
  %55 = add i32 %54, %52
  %56 = and i32 %55, 1
  %57 = icmp eq i32 %56, 0
  br i1 %57, label %58, label %96, !llvm.loop !124

58:                                               ; preds = %53
  tail call void @air.commit_triangle_intersection_intersection_query.instancing.triangle_data(ptr %22) #10
  br label %96, !llvm.loop !124

59:                                               ; preds = %49
  %60 = zext i32 %52 to i64
  %61 = getelementptr inbounds [4 x float], ptr addrspace(1) %4, i64 %60, i64 0
  %62 = load float, ptr addrspace(1) %61, align 4, !alias.scope !125, !noalias !126
  %63 = insertelement <3 x float> undef, float %62, i64 0
  %64 = getelementptr inbounds [4 x float], ptr addrspace(1) %4, i64 %60, i64 1
  %65 = load float, ptr addrspace(1) %64, align 4, !alias.scope !125, !noalias !126
  %66 = insertelement <3 x float> %63, float %65, i64 1
  %67 = getelementptr inbounds [4 x float], ptr addrspace(1) %4, i64 %60, i64 2
  %68 = load float, ptr addrspace(1) %67, align 4, !alias.scope !125, !noalias !126
  %69 = insertelement <3 x float> %66, float %68, i64 2
  %70 = getelementptr inbounds [4 x float], ptr addrspace(1) %4, i64 %60, i64 3
  %71 = load float, ptr addrspace(1) %70, align 4, !alias.scope !125, !noalias !126
  %72 = tail call fast <3 x float> @air.get_candidate_ray_origin_intersection_query.instancing.triangle_data(ptr nocapture readonly %22) #12
  %73 = fsub fast <3 x float> %72, %69
  %74 = tail call fast <3 x float> @air.get_candidate_ray_direction_intersection_query.instancing.triangle_data(ptr nocapture readonly %22) #12
  %75 = tail call fast float @air.dot.v3f32(<3 x float> %74, <3 x float> %74) #13
  %76 = tail call fast float @air.dot.v3f32(<3 x float> %73, <3 x float> %74) #13
  %77 = tail call fast float @air.dot.v3f32(<3 x float> %73, <3 x float> %73) #13
  %78 = fmul fast float %71, %71
  %79 = fsub fast float %77, %78
  %80 = fmul fast float %76, %76
  %81 = fmul fast float %79, %75
  %82 = fsub fast float %80, %81
  %83 = tail call fast float @air.fast_fmax.f32(float %82, float 0.000000e+00) #13
  %84 = tail call fast float @air.fast_sqrt.f32(float %83) #13
  %85 = fadd fast float %84, %76
  %86 = fneg fast float %85
  %87 = fdiv fast float %86, %75
  %88 = fcmp fast ult float %82, 0.000000e+00
  br i1 %88, label %96, label %89

89:                                               ; preds = %59
  %90 = tail call fast float @air.get_ray_min_distance_intersection_query.instancing.triangle_data(ptr nocapture readonly %22) #12
  %91 = fcmp fast ult float %87, %90
  br i1 %91, label %96, label %92

92:                                               ; preds = %89
  %93 = tail call fast float @air.get_committed_distance_intersection_query.instancing.triangle_data(ptr nocapture readonly %22) #12
  %94 = fcmp fast olt float %87, %93
  br i1 %94, label %95, label %96

95:                                               ; preds = %92
  tail call void @air.commit_bounding_box_intersection_intersection_query.instancing.triangle_data(ptr %22, float %87) #10
  br label %96

96:                                               ; preds = %95, %92, %89, %59, %58, %53
  %97 = tail call i1 @air.next_intersection_query.instancing.triangle_data(ptr %22) #10
  br i1 %97, label %49, label %98

98:                                               ; preds = %96, %6
  %99 = tail call i32 @air.get_committed_intersection_type_intersection_query.instancing.triangle_data(ptr nocapture readonly %22) #12
  %100 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %23, i32 0
  store i32 %99, ptr addrspace(1) %100, align 4, !tbaa !82, !alias.scope !127, !noalias !128
  %101 = tail call fast float @air.get_committed_distance_intersection_query.instancing.triangle_data(ptr nocapture readonly %22) #12
  %102 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %23, i32 1
  store float %101, ptr addrspace(1) %102, align 4, !tbaa !86, !alias.scope !127, !noalias !128
  %103 = icmp eq i32 %99, 0
  br i1 %103, label %179, label %104

104:                                              ; preds = %98
  %105 = tail call i32 @air.get_committed_primitive_id_intersection_query.instancing.triangle_data(ptr nocapture readonly %22) #12
  %106 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %23, i32 2
  store i32 %105, ptr addrspace(1) %106, align 4, !tbaa !87, !alias.scope !127, !noalias !128
  %107 = tail call i32 @air.get_committed_geometry_id_intersection_query.instancing.triangle_data(ptr nocapture readonly %22) #12
  %108 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %23, i32 3
  store i32 %107, ptr addrspace(1) %108, align 4, !tbaa !88, !alias.scope !127, !noalias !128
  %109 = tail call i32 @air.get_committed_instance_id_intersection_query.instancing.triangle_data(ptr nocapture readonly %22) #12
  %110 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %23, i32 4
  store i32 %109, ptr addrspace(1) %110, align 4, !tbaa !110, !alias.scope !127, !noalias !128
  %111 = tail call i32 @air.get_committed_user_instance_id_intersection_query.instancing.triangle_data(ptr nocapture readonly %22) #12
  %112 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %23, i32 5
  store i32 %111, ptr addrspace(1) %112, align 4, !tbaa !111, !alias.scope !127, !noalias !128
  %113 = icmp eq i32 %99, 1
  br i1 %113, label %114, label %123

114:                                              ; preds = %104
  %115 = tail call fast <2 x float> @air.get_committed_triangle_barycentric_coord_intersection_query.instancing.triangle_data(ptr nocapture readonly %22) #12
  %116 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %23, i32 6, i64 0
  %117 = extractelement <2 x float> %115, i64 0
  store float %117, ptr addrspace(1) %116, align 4, !tbaa !61, !alias.scope !127, !noalias !128
  %118 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %23, i32 6, i64 1
  %119 = extractelement <2 x float> %115, i64 1
  store float %119, ptr addrspace(1) %118, align 4, !tbaa !61, !alias.scope !127, !noalias !128
  %120 = tail call i1 @air.is_committed_triangle_front_facing_intersection_query.instancing.triangle_data(ptr nocapture readonly %22) #12
  %121 = zext i1 %120 to i32
  %122 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %23, i32 7
  store i32 %121, ptr addrspace(1) %122, align 4, !tbaa !89, !alias.scope !127, !noalias !128
  br label %123

123:                                              ; preds = %114, %104
  %124 = tail call fast <3 x float> @air.get_committed_ray_origin_intersection_query.instancing.triangle_data(ptr nocapture readonly %22) #12
  %125 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %23, i32 11, i64 0
  %126 = extractelement <3 x float> %124, i64 0
  store float %126, ptr addrspace(1) %125, align 4, !tbaa !61, !alias.scope !127, !noalias !128
  %127 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %23, i32 11, i64 1
  %128 = extractelement <3 x float> %124, i64 1
  store float %128, ptr addrspace(1) %127, align 4, !tbaa !61, !alias.scope !127, !noalias !128
  %129 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %23, i32 11, i64 2
  %130 = extractelement <3 x float> %124, i64 2
  store float %130, ptr addrspace(1) %129, align 4, !tbaa !61, !alias.scope !127, !noalias !128
  %131 = tail call fast <3 x float> @air.get_committed_ray_direction_intersection_query.instancing.triangle_data(ptr nocapture readonly %22) #12
  %132 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %23, i32 12, i64 0
  %133 = extractelement <3 x float> %131, i64 0
  store float %133, ptr addrspace(1) %132, align 4, !tbaa !61, !alias.scope !127, !noalias !128
  %134 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %23, i32 12, i64 1
  %135 = extractelement <3 x float> %131, i64 1
  store float %135, ptr addrspace(1) %134, align 4, !tbaa !61, !alias.scope !127, !noalias !128
  %136 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %23, i32 12, i64 2
  %137 = extractelement <3 x float> %131, i64 2
  store float %137, ptr addrspace(1) %136, align 4, !tbaa !61, !alias.scope !127, !noalias !128
  %138 = bitcast ptr %7 to ptr
  %139 = tail call { <3 x float>, <3 x float>, <3 x float>, <3 x float> } @air.get_committed_world_to_object_transform_intersection_query.instancing.triangle_data(ptr nocapture readonly %22) #12
  %140 = extractvalue { <3 x float>, <3 x float>, <3 x float>, <3 x float> } %139, 0
  %141 = extractvalue { <3 x float>, <3 x float>, <3 x float>, <3 x float> } %139, 1
  %142 = extractvalue { <3 x float>, <3 x float>, <3 x float>, <3 x float> } %139, 2
  %143 = extractvalue { <3 x float>, <3 x float>, <3 x float>, <3 x float> } %139, 3
  %144 = getelementptr inbounds %"struct.metal::matrix", ptr %7, i64 0, i32 0, i64 0
  %145 = getelementptr inbounds %"struct.metal::matrix", ptr %7, i64 0, i32 0, i64 1
  %146 = getelementptr inbounds %"struct.metal::matrix", ptr %7, i64 0, i32 0, i64 2
  %147 = getelementptr inbounds %"struct.metal::matrix", ptr %7, i64 0, i32 0, i64 3
  %148 = bitcast ptr %8 to ptr
  %149 = tail call { <3 x float>, <3 x float>, <3 x float>, <3 x float> } @air.get_committed_object_to_world_transform_intersection_query.instancing.triangle_data(ptr nocapture readonly %22) #12
  %150 = extractvalue { <3 x float>, <3 x float>, <3 x float>, <3 x float> } %149, 0
  %151 = extractvalue { <3 x float>, <3 x float>, <3 x float>, <3 x float> } %149, 1
  %152 = extractvalue { <3 x float>, <3 x float>, <3 x float>, <3 x float> } %149, 2
  %153 = extractvalue { <3 x float>, <3 x float>, <3 x float>, <3 x float> } %149, 3
  %154 = getelementptr inbounds %"struct.metal::matrix", ptr %8, i64 0, i32 0, i64 0
  %155 = getelementptr inbounds %"struct.metal::matrix", ptr %8, i64 0, i32 0, i64 1
  %156 = getelementptr inbounds %"struct.metal::matrix", ptr %8, i64 0, i32 0, i64 2
  %157 = getelementptr inbounds %"struct.metal::matrix", ptr %8, i64 0, i32 0, i64 3
  br label %158

158:                                              ; preds = %158, %123
  %159 = phi i32 [ 0, %123 ], [ %177, %158 ]
  call void @llvm.lifetime.start.p0(i64 64, ptr nonnull %138) #11
  store <3 x float> %140, ptr %144, align 16
  store <3 x float> %141, ptr %145, align 16
  store <3 x float> %142, ptr %146, align 16
  store <3 x float> %143, ptr %147, align 16
  %160 = zext i32 %159 to i64
  %161 = getelementptr inbounds %"struct.metal::matrix", ptr %7, i64 0, i32 0, i64 %160
  %162 = load <3 x float>, ptr %161, align 16, !tbaa !58
  %163 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %23, i32 9, i64 %160, i64 0
  %164 = extractelement <3 x float> %162, i64 0
  store float %164, ptr addrspace(1) %163, align 4, !tbaa !61, !alias.scope !127, !noalias !128
  %165 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %23, i32 9, i64 %160, i64 1
  %166 = extractelement <3 x float> %162, i64 1
  store float %166, ptr addrspace(1) %165, align 4, !tbaa !61, !alias.scope !127, !noalias !128
  %167 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %23, i32 9, i64 %160, i64 2
  %168 = extractelement <3 x float> %162, i64 2
  store float %168, ptr addrspace(1) %167, align 4, !tbaa !61, !alias.scope !127, !noalias !128
  call void @llvm.lifetime.end.p0(i64 64, ptr nonnull %138) #11
  call void @llvm.lifetime.start.p0(i64 64, ptr nonnull %148) #11
  store <3 x float> %150, ptr %154, align 16
  store <3 x float> %151, ptr %155, align 16
  store <3 x float> %152, ptr %156, align 16
  store <3 x float> %153, ptr %157, align 16
  %169 = getelementptr inbounds %"struct.metal::matrix", ptr %8, i64 0, i32 0, i64 %160
  %170 = load <3 x float>, ptr %169, align 16, !tbaa !58
  %171 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %23, i32 10, i64 %160, i64 0
  %172 = extractelement <3 x float> %170, i64 0
  store float %172, ptr addrspace(1) %171, align 4, !tbaa !61, !alias.scope !127, !noalias !128
  %173 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %23, i32 10, i64 %160, i64 1
  %174 = extractelement <3 x float> %170, i64 1
  store float %174, ptr addrspace(1) %173, align 4, !tbaa !61, !alias.scope !127, !noalias !128
  %175 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %2, i64 %23, i32 10, i64 %160, i64 2
  %176 = extractelement <3 x float> %170, i64 2
  store float %176, ptr addrspace(1) %175, align 4, !tbaa !61, !alias.scope !127, !noalias !128
  call void @llvm.lifetime.end.p0(i64 64, ptr nonnull %148) #11
  %177 = add nuw nsw i32 %159, 1
  %178 = icmp eq i32 %177, 4
  br i1 %178, label %179, label %158, !llvm.loop !129

179:                                              ; preds = %158, %98
  tail call void @air.deallocate_intersection_query.instancing.triangle_data(ptr %22) #10
  ret void
}

; Function Attrs: mustprogress nounwind willreturn
declare ptr @air.allocate_intersection_query.instancing.triangle_data() local_unnamed_addr #2

; Function Attrs: mustprogress nounwind willreturn
declare void @air.deallocate_intersection_query.instancing.triangle_data(ptr) local_unnamed_addr #2

; Function Attrs: mustprogress nounwind willreturn
define void @scene(ptr addrspace(2) nocapture noundef readonly align 8 dereferenceable(16) "air-buffer-no-alias" %0, ptr addrspace(1) nocapture noundef readonly "air-buffer-no-alias" %1, i32 noundef %2) local_unnamed_addr #0 {
  %4 = zext i32 %2 to i64
  %5 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %1, i64 %4, i32 0, i64 0
  %6 = load float, ptr addrspace(1) %5, align 4, !tbaa.struct !57, !alias.scope !130, !noalias !133
  %7 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %1, i64 %4, i32 0, i64 1
  %8 = load float, ptr addrspace(1) %7, align 4, !tbaa.struct !71, !alias.scope !130, !noalias !133
  %9 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %1, i64 %4, i32 0, i64 2
  %10 = load float, ptr addrspace(1) %9, align 4, !tbaa.struct !72, !alias.scope !130, !noalias !133
  %11 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %1, i64 %4, i32 1
  %12 = load float, ptr addrspace(1) %11, align 4, !tbaa.struct !73, !alias.scope !130, !noalias !133
  %13 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %1, i64 %4, i32 2, i64 0
  %14 = load float, ptr addrspace(1) %13, align 4, !tbaa.struct !74, !alias.scope !130, !noalias !133
  %15 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %1, i64 %4, i32 2, i64 1
  %16 = load float, ptr addrspace(1) %15, align 4, !tbaa.struct !75, !alias.scope !130, !noalias !133
  %17 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %1, i64 %4, i32 2, i64 2
  %18 = load float, ptr addrspace(1) %17, align 4, !tbaa.struct !76, !alias.scope !130, !noalias !133
  %19 = getelementptr inbounds %struct.Ray, ptr addrspace(1) %1, i64 %4, i32 3
  %20 = load float, ptr addrspace(1) %19, align 4, !tbaa.struct !77, !alias.scope !130, !noalias !133
  %21 = insertelement <3 x float> undef, float %6, i64 0
  %22 = insertelement <3 x float> %21, float %8, i64 1
  %23 = insertelement <3 x float> %22, float %10, i64 2
  %24 = insertelement <3 x float> undef, float %14, i64 0
  %25 = insertelement <3 x float> %24, float %16, i64 1
  %26 = insertelement <3 x float> %25, float %18, i64 2
  %27 = getelementptr inbounds %struct.Scene, ptr addrspace(2) %0, i64 0, i32 0, i32 0
  %28 = load ptr addrspace(1), ptr addrspace(2) %27, align 8, !alias.scope !133, !noalias !130
  %29 = tail call ptr addrspace(1) @air.get_null_intersection_function_table() #9
  %30 = tail call { i32, float, i32, i32, ptr addrspace(1), i32, i32 } @air.intersect.instancing(<3 x float> %23, <3 x float> %26, float %12, float %20, ptr addrspace(1) readonly %28, i32 -1, ptr addrspace(1) readonly %29, ptr null, i64 0, i32 0, i32 0, i32 0, i32 0, i32 0, i32 3, i32 -1, i32 -1, i32 0, i1 false, i1 false) #10
  %31 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32 } %30, 0
  %32 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32 } %30, 1
  %33 = getelementptr inbounds %struct.Scene, ptr addrspace(2) %0, i64 0, i32 1
  %34 = load ptr addrspace(1), ptr addrspace(2) %33, align 8, !tbaa !135, !alias.scope !133, !noalias !130
  %35 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %34, i64 %4, i32 0
  store i32 %31, ptr addrspace(1) %35, align 4, !tbaa !82
  %36 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %34, i64 %4, i32 1
  store float %32, ptr addrspace(1) %36, align 4, !tbaa !86
  %37 = tail call i32 @air.get_instance_count_instance_acceleration_structure(ptr addrspace(1) nocapture readonly %28) #12
  %38 = getelementptr inbounds %struct.Hit, ptr addrspace(1) %34, i64 %4, i32 4
  store i32 %37, ptr addrspace(1) %38, align 4, !tbaa !110
  ret void
}

; Function Attrs: mustprogress nofree nosync nounwind willreturn memory(none)
define <{ <4 x float>, <2 x float> }> @sky(i32 noundef %0) local_unnamed_addr #3 {
  %2 = shl i32 %0, 1
  %3 = and i32 %2, 2
  %4 = tail call fast float @air.convert.f.f32.u.i32(i32 %3) #13
  %5 = insertelement <2 x float> undef, float %4, i64 0
  %6 = and i32 %0, 2
  %7 = tail call fast float @air.convert.f.f32.u.i32(i32 %6) #13
  %8 = insertelement <2 x float> %5, float %7, i64 1
  %9 = fmul fast <2 x float> %8, <float 2.000000e+00, float 2.000000e+00>
  %10 = fadd fast <2 x float> %9, <float -1.000000e+00, float -1.000000e+00>
  %11 = shufflevector <2 x float> %10, <2 x float> poison, <4 x i32> <i32 0, i32 1, i32 poison, i32 poison>
  %12 = shufflevector <4 x float> %11, <4 x float> <float poison, float poison, float 0.000000e+00, float 1.000000e+00>, <4 x i32> <i32 0, i32 1, i32 6, i32 7>
  %13 = insertvalue <{ <4 x float>, <2 x float> }> undef, <4 x float> %12, 0
  %14 = insertvalue <{ <4 x float>, <2 x float> }> %13, <2 x float> %10, 1
  ret <{ <4 x float>, <2 x float> }> %14
}

; Function Attrs: mustprogress nofree nosync nounwind willreturn memory(none)
declare float @air.convert.f.f32.u.i32(i32) local_unnamed_addr #4

; Function Attrs: mustprogress nounwind willreturn
define <4 x float> @ground(<4 x float> %0, <2 x float> %1, ptr addrspace(1) %2) local_unnamed_addr #5 {
  %4 = fmul fast <2 x float> %1, <float 4.000000e+00, float 4.000000e+00>
  %5 = shufflevector <2 x float> %4, <2 x float> poison, <3 x i32> <i32 0, i32 1, i32 poison>
  %6 = insertelement <3 x float> %5, float 2.000000e+01, i64 2
  %7 = tail call ptr addrspace(1) @air.get_null_intersection_function_table() #9
  %8 = tail call { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1 } @air.intersect.instancing.triangle_data(<3 x float> %6, <3 x float> <float 0.000000e+00, float 0.000000e+00, float -1.000000e+00>, float 0.000000e+00, float 0x7FF0000000000000, ptr addrspace(1) readonly %2, i32 -1, ptr addrspace(1) readonly %7, ptr null, i64 0, i32 0, i32 0, i32 0, i32 0, i32 0, i32 3, i32 -1, i32 -1, i32 0, i1 false, i1 false) #10
  %9 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1 } %8, 0
  %10 = icmp eq i32 %9, 0
  br i1 %10, label %20, label %11

11:                                               ; preds = %3
  %12 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1 } %8, 8
  %13 = extractvalue { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1 } %8, 5
  %14 = add i32 %13, 1
  %15 = tail call fast float @air.convert.f.f32.u.i32(i32 %14) #13
  %16 = fmul fast float %15, 0x3F70101020000000
  %17 = tail call fast float @air.convert.f.f32.u.i1(i1 %12) #13
  %18 = insertelement <4 x float> <float poison, float poison, float 0.000000e+00, float 1.000000e+00>, float %16, i64 0
  %19 = insertelement <4 x float> %18, float %17, i64 1
  br label %20

20:                                               ; preds = %11, %3
  %21 = phi fast <4 x float> [ %19, %11 ], [ <float 0.000000e+00, float 0.000000e+00, float 1.000000e+00, float 1.000000e+00>, %3 ]
  ret <4 x float> %21
}

; Function Attrs: mustprogress nofree nosync nounwind willreturn memory(none)
declare float @air.convert.f.f32.u.i1(i1) local_unnamed_addr #4

; Function Attrs: mustprogress nounwind willreturn
declare void @air.reset_intersection_query.instancing.triangle_data(ptr, <3 x float>, <3 x float>, float, float, ptr addrspace(1) readonly, i32, i32, i32, i32, i32, i32, i32, i32, i32, i32, i1, i1) local_unnamed_addr #2

; Function Attrs: mustprogress nofree nosync nounwind willreturn memory(none)
declare float @air.dot.v3f32(<3 x float>, <3 x float>) local_unnamed_addr #4

; Function Attrs: mustprogress nofree nosync nounwind willreturn memory(none)
declare float @air.fast_sqrt.f32(float) local_unnamed_addr #4

; Function Attrs: mustprogress nofree nosync nounwind willreturn memory(none)
declare float @air.fast_fmax.f32(float, float) local_unnamed_addr #4

; Function Attrs: mustprogress nofree nounwind willreturn memory(inaccessiblemem: read)
declare ptr addrspace(1) @air.get_null_intersection_function_table() local_unnamed_addr #6

; Function Attrs: mustprogress nounwind willreturn
declare { i32, float, i32, i32, ptr addrspace(1), <2 x float>, i1 } @air.intersect.triangle_data(<3 x float>, <3 x float>, float, float, ptr addrspace(1) readonly, ptr addrspace(1) readonly, ptr, i64, i32, i32, i32, i32, i32, i32, i32, i32, i32, i1) local_unnamed_addr #2

; Function Attrs: mustprogress nounwind willreturn
declare { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float>, <3 x float> } @air.intersect.instancing.triangle_data.world_space_data(<3 x float>, <3 x float>, float, float, ptr addrspace(1) readonly, i32, ptr addrspace(1) readonly, ptr, i64, i32, i32, i32, i32, i32, i32, i32, i32, i32, i1, i1) local_unnamed_addr #2

; Function Attrs: mustprogress nounwind willreturn
declare i1 @air.next_intersection_query.instancing.triangle_data(ptr) local_unnamed_addr #2

; Function Attrs: mustprogress nofree nounwind willreturn memory(argmem: read)
declare i32 @air.get_candidate_primitive_id_intersection_query.instancing.triangle_data(ptr nocapture readonly) local_unnamed_addr #7

; Function Attrs: mustprogress nofree nounwind willreturn memory(argmem: read)
declare i32 @air.get_candidate_instance_id_intersection_query.instancing.triangle_data(ptr nocapture readonly) local_unnamed_addr #7

; Function Attrs: mustprogress nofree nounwind willreturn memory(argmem: read)
declare i32 @air.get_candidate_intersection_type_intersection_query.instancing.triangle_data(ptr nocapture readonly) local_unnamed_addr #7

; Function Attrs: mustprogress nounwind willreturn
declare void @air.commit_triangle_intersection_intersection_query.instancing.triangle_data(ptr) local_unnamed_addr #2

; Function Attrs: mustprogress nofree nounwind willreturn memory(argmem: read)
declare <3 x float> @air.get_candidate_ray_origin_intersection_query.instancing.triangle_data(ptr nocapture readonly) local_unnamed_addr #7

; Function Attrs: mustprogress nofree nounwind willreturn memory(argmem: read)
declare <3 x float> @air.get_candidate_ray_direction_intersection_query.instancing.triangle_data(ptr nocapture readonly) local_unnamed_addr #7

; Function Attrs: mustprogress nofree nounwind willreturn memory(argmem: read)
declare float @air.get_ray_min_distance_intersection_query.instancing.triangle_data(ptr nocapture readonly) local_unnamed_addr #7

; Function Attrs: mustprogress nofree nounwind willreturn memory(argmem: read)
declare float @air.get_committed_distance_intersection_query.instancing.triangle_data(ptr nocapture readonly) local_unnamed_addr #7

; Function Attrs: mustprogress nounwind willreturn
declare void @air.commit_bounding_box_intersection_intersection_query.instancing.triangle_data(ptr, float) local_unnamed_addr #2

; Function Attrs: mustprogress nofree nounwind willreturn memory(argmem: read)
declare i32 @air.get_committed_intersection_type_intersection_query.instancing.triangle_data(ptr nocapture readonly) local_unnamed_addr #7

; Function Attrs: mustprogress nofree nounwind willreturn memory(argmem: read)
declare i32 @air.get_committed_primitive_id_intersection_query.instancing.triangle_data(ptr nocapture readonly) local_unnamed_addr #7

; Function Attrs: mustprogress nofree nounwind willreturn memory(argmem: read)
declare i32 @air.get_committed_geometry_id_intersection_query.instancing.triangle_data(ptr nocapture readonly) local_unnamed_addr #7

; Function Attrs: mustprogress nofree nounwind willreturn memory(argmem: read)
declare i32 @air.get_committed_instance_id_intersection_query.instancing.triangle_data(ptr nocapture readonly) local_unnamed_addr #7

; Function Attrs: mustprogress nofree nounwind willreturn memory(argmem: read)
declare i32 @air.get_committed_user_instance_id_intersection_query.instancing.triangle_data(ptr nocapture readonly) local_unnamed_addr #7

; Function Attrs: mustprogress nofree nounwind willreturn memory(argmem: read)
declare <2 x float> @air.get_committed_triangle_barycentric_coord_intersection_query.instancing.triangle_data(ptr nocapture readonly) local_unnamed_addr #7

; Function Attrs: mustprogress nofree nounwind willreturn memory(argmem: read)
declare i1 @air.is_committed_triangle_front_facing_intersection_query.instancing.triangle_data(ptr nocapture readonly) local_unnamed_addr #7

; Function Attrs: mustprogress nofree nounwind willreturn memory(argmem: read)
declare <3 x float> @air.get_committed_ray_origin_intersection_query.instancing.triangle_data(ptr nocapture readonly) local_unnamed_addr #7

; Function Attrs: mustprogress nofree nounwind willreturn memory(argmem: read)
declare <3 x float> @air.get_committed_ray_direction_intersection_query.instancing.triangle_data(ptr nocapture readonly) local_unnamed_addr #7

; Function Attrs: mustprogress nofree nounwind willreturn memory(argmem: read)
declare { <3 x float>, <3 x float>, <3 x float>, <3 x float> } @air.get_committed_world_to_object_transform_intersection_query.instancing.triangle_data(ptr nocapture readonly) local_unnamed_addr #7

; Function Attrs: mustprogress nofree nounwind willreturn memory(argmem: read)
declare { <3 x float>, <3 x float>, <3 x float>, <3 x float> } @air.get_committed_object_to_world_transform_intersection_query.instancing.triangle_data(ptr nocapture readonly) local_unnamed_addr #7

; Function Attrs: mustprogress nounwind willreturn
declare { i32, float, i32, i32, ptr addrspace(1), i32, i32 } @air.intersect.instancing(<3 x float>, <3 x float>, float, float, ptr addrspace(1) readonly, i32, ptr addrspace(1) readonly, ptr, i64, i32, i32, i32, i32, i32, i32, i32, i32, i32, i1, i1) local_unnamed_addr #2

; Function Attrs: mustprogress nofree nounwind willreturn memory(argmem: read)
declare i32 @air.get_instance_count_instance_acceleration_structure(ptr addrspace(1) nocapture readonly) local_unnamed_addr #7

; Function Attrs: mustprogress nounwind willreturn
declare { i32, float, i32, i32, ptr addrspace(1), i32, i32, <2 x float>, i1 } @air.intersect.instancing.triangle_data(<3 x float>, <3 x float>, float, float, ptr addrspace(1) readonly, i32, ptr addrspace(1) readonly, ptr, i64, i32, i32, i32, i32, i32, i32, i32, i32, i32, i1, i1) local_unnamed_addr #2

; Function Attrs: nocallback nofree nosync nounwind willreturn memory(argmem: readwrite)
declare void @llvm.lifetime.start.p0(i64 immarg, ptr nocapture) #8

; Function Attrs: nocallback nofree nosync nounwind willreturn memory(argmem: readwrite)
declare void @llvm.lifetime.end.p0(i64 immarg, ptr nocapture) #8

attributes #0 = { mustprogress nounwind willreturn "approx-func-fp-math"="true" "frame-pointer"="all" "min-legal-vector-width"="96" "no-builtins" "no-infs-fp-math"="true" "no-nans-fp-math"="true" "no-signed-zeros-fp-math"="true" "no-trapping-math"="true" "stack-protector-buffer-size"="8" "unsafe-fp-math"="true" }
attributes #1 = { nounwind "approx-func-fp-math"="true" "frame-pointer"="all" "min-legal-vector-width"="96" "no-builtins" "no-infs-fp-math"="true" "no-nans-fp-math"="true" "no-signed-zeros-fp-math"="true" "no-trapping-math"="true" "stack-protector-buffer-size"="8" "unsafe-fp-math"="true" }
attributes #2 = { mustprogress nounwind willreturn }
attributes #3 = { mustprogress nofree nosync nounwind willreturn memory(none) "approx-func-fp-math"="true" "frame-pointer"="all" "min-legal-vector-width"="0" "no-builtins" "no-infs-fp-math"="true" "no-nans-fp-math"="true" "no-signed-zeros-fp-math"="true" "no-trapping-math"="true" "stack-protector-buffer-size"="8" "unsafe-fp-math"="true" }
attributes #4 = { mustprogress nofree nosync nounwind willreturn memory(none) }
attributes #5 = { mustprogress nounwind willreturn "approx-func-fp-math"="true" "frame-pointer"="all" "min-legal-vector-width"="128" "no-builtins" "no-infs-fp-math"="true" "no-nans-fp-math"="true" "no-signed-zeros-fp-math"="true" "no-trapping-math"="true" "stack-protector-buffer-size"="8" "unsafe-fp-math"="true" }
attributes #6 = { mustprogress nofree nounwind willreturn memory(inaccessiblemem: read) }
attributes #7 = { mustprogress nofree nounwind willreturn memory(argmem: read) }
attributes #8 = { nocallback nofree nosync nounwind willreturn memory(argmem: readwrite) }
attributes #9 = { nounwind willreturn memory(inaccessiblemem: read) }
attributes #10 = { nounwind willreturn }
attributes #11 = { nounwind }
attributes #12 = { nounwind willreturn memory(argmem: read) }
attributes #13 = { nounwind willreturn memory(none) }

!llvm.module.flags = !{!0, !1, !2, !3, !4, !5, !6, !7, !8}
!air.kernel = !{!9, !20, !28, !31}
!air.vertex = !{!37}
!air.fragment = !{!43}
!air.compile_options = !{!50, !51, !52}
!llvm.ident = !{!53}
!air.version = !{!54}
!air.language_version = !{!55}
!air.source_file_name = !{!56}

!0 = !{i32 2, !"SDK Version", [2 x i32] [i32 26, i32 5]}
!1 = !{i32 1, !"wchar_size", i32 4}
!2 = !{i32 7, !"frame-pointer", i32 2}
!3 = !{i32 7, !"air.max_device_buffers", i32 31}
!4 = !{i32 7, !"air.max_constant_buffers", i32 31}
!5 = !{i32 7, !"air.max_threadgroup_buffers", i32 31}
!6 = !{i32 7, !"air.max_textures", i32 128}
!7 = !{i32 7, !"air.max_read_write_textures", i32 8}
!8 = !{i32 7, !"air.max_samplers", i32 16}
!9 = !{ptr @closest, !10, !11}
!10 = !{}
!11 = !{!12, !13, !14, !16, !18, !19}
!12 = !{i32 0, !"air.primitive_acceleration_structure", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"acceleration_structure<>", !"air.arg_name", !"a"}
!13 = !{i32 1, !"air.primitive_acceleration_structure", !"air.location_index", i32 1, i32 1, !"air.read", !"air.arg_type_name", !"acceleration_structure<>", !"air.arg_name", !"b"}
!14 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 1, !"air.struct_type_info", !15, !"air.arg_type_size", i32 32, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"Ray", !"air.arg_name", !"rays"}
!15 = !{i32 0, i32 12, i32 0, !"packed_float3", !"o", i32 12, i32 4, i32 0, !"float", !"tmin", i32 16, i32 12, i32 0, !"packed_float3", !"d", i32 28, i32 4, i32 0, !"float", !"tmax"}
!16 = !{i32 3, !"air.buffer", !"air.location_index", i32 3, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.struct_type_info", !17, !"air.arg_type_size", i32 160, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"Hit", !"air.arg_name", !"out"}
!17 = !{i32 0, i32 4, i32 0, !"uint", !"type", i32 4, i32 4, i32 0, !"float", !"t", i32 8, i32 4, i32 0, !"uint", !"primitive", i32 12, i32 4, i32 0, !"uint", !"geometry", i32 16, i32 4, i32 0, !"uint", !"instance", i32 20, i32 4, i32 0, !"uint", !"user", i32 24, i32 8, i32 0, !"packed_float2", !"bary", i32 32, i32 4, i32 0, !"uint", !"front", i32 36, i32 4, i32 0, !"uint", !"data", i32 40, i32 12, i32 4, !"packed_float3", !"to_object", i32 88, i32 12, i32 4, !"packed_float3", !"to_world", i32 136, i32 12, i32 0, !"packed_float3", !"origin", i32 148, i32 12, i32 0, !"packed_float3", !"direction"}
!18 = !{i32 4, !"air.buffer", !"air.buffer_size", i32 4, !"air.location_index", i32 4, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"both"}
!19 = !{i32 5, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
!20 = !{ptr @settings, !10, !21}
!21 = !{!22, !23, !24, !25, !27}
!22 = !{i32 0, !"air.instance_acceleration_structure", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"acceleration_structure<instancing>", !"air.arg_name", !"as"}
!23 = !{i32 1, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 1, !"air.struct_type_info", !15, !"air.arg_type_size", i32 32, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"Ray", !"air.arg_name", !"rays"}
!24 = !{i32 2, !"air.buffer", !"air.location_index", i32 3, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.struct_type_info", !17, !"air.arg_type_size", i32 160, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"Hit", !"air.arg_name", !"out"}
!25 = !{i32 3, !"air.buffer", !"air.buffer_size", i32 28, !"air.location_index", i32 4, i32 1, !"air.read", !"air.address_space", i32 2, !"air.struct_type_info", !26, !"air.arg_type_size", i32 28, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"Settings", !"air.arg_name", !"s"}
!26 = !{i32 0, i32 4, i32 0, !"uint", !"winding", i32 4, i32 4, i32 0, !"uint", !"cull", i32 8, i32 4, i32 0, !"uint", !"geometry_cull", i32 12, i32 4, i32 0, !"uint", !"opacity_cull", i32 16, i32 4, i32 0, !"uint", !"opacity", i32 20, i32 4, i32 0, !"uint", !"mask", i32 24, i32 4, i32 0, !"uint", !"any"}
!27 = !{i32 4, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
!28 = !{ptr @query, !10, !29}
!29 = !{!22, !23, !24, !25, !30, !19}
!30 = !{i32 4, !"air.buffer", !"air.location_index", i32 5, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"packed_float4", !"air.arg_name", !"spheres"}
!31 = !{ptr @scene, !10, !32}
!32 = !{!33, !23, !36}
!33 = !{i32 0, !"air.indirect_buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.struct_type_info", !34, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"Scene", !"air.arg_name", !"s"}
!34 = !{i32 0, i32 8, i32 0, !"acceleration_structure<instancing>", !"as", !"air.indirect_argument", !22, i32 8, i32 8, i32 0, !"Hit", !"out", !"air.indirect_argument", !35}
!35 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.struct_type_info", !17, !"air.arg_type_size", i32 160, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"Hit", !"air.arg_name", !"out"}
!36 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
!37 = !{ptr @sky, !38, !41}
!38 = !{!39, !40}
!39 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"p"}
!40 = !{!"air.vertex_output", !"generated(1wDv2_f)", !"air.arg_type_name", !"float2", !"air.arg_name", !"w"}
!41 = !{!42}
!42 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
!43 = !{ptr @ground, !44, !46}
!44 = !{!45}
!45 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!46 = !{!47, !48, !49}
!47 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"p", !"air.arg_unused"}
!48 = !{i32 1, !"air.fragment_input", !"generated(1wDv2_f)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"w"}
!49 = !{i32 2, !"air.instance_acceleration_structure", !"air.location_index", i32 1, i32 1, !"air.read", !"air.arg_type_name", !"acceleration_structure<instancing>", !"air.arg_name", !"as"}
!50 = !{!"air.compile.denorms_disable"}
!51 = !{!"air.compile.fast_math_enable"}
!52 = !{!"air.compile.framebuffer_fetch_enable"}
!53 = !{!"Apple metal version 32023.883 (metalfe-32023.883)"}
!54 = !{i32 2, i32 8, i32 0}
!55 = !{!"Metal", i32 3, i32 1, i32 0}
!56 = !{!"app_rays.metal"}
!57 = !{i64 0, i64 12, !58, i64 12, i64 4, !61, i64 16, i64 12, !58, i64 28, i64 4, !61}
!58 = !{!59, !59, i64 0}
!59 = !{!"omnipotent char", !60, i64 0}
!60 = !{!"Simple C++ TBAA"}
!61 = !{!62, !62, i64 0}
!62 = !{!"float", !59, i64 0}
!63 = !{!64}
!64 = distinct !{!64, !65, !"air-alias-scope-arg(2)"}
!65 = distinct !{!65, !"air-alias-scopes(closest)"}
!66 = !{!67, !68, !69, !70}
!67 = distinct !{!67, !65, !"air-alias-scope-arg(0)"}
!68 = distinct !{!68, !65, !"air-alias-scope-arg(1)"}
!69 = distinct !{!69, !65, !"air-alias-scope-arg(3)"}
!70 = distinct !{!70, !65, !"air-alias-scope-arg(4)"}
!71 = !{i64 0, i64 8, !58, i64 8, i64 4, !61, i64 12, i64 12, !58, i64 24, i64 4, !61}
!72 = !{i64 0, i64 4, !58, i64 4, i64 4, !61, i64 8, i64 12, !58, i64 20, i64 4, !61}
!73 = !{i64 0, i64 4, !61, i64 4, i64 12, !58, i64 16, i64 4, !61}
!74 = !{i64 0, i64 12, !58, i64 12, i64 4, !61}
!75 = !{i64 0, i64 8, !58, i64 8, i64 4, !61}
!76 = !{i64 0, i64 4, !58, i64 4, i64 4, !61}
!77 = !{i64 0, i64 4, !61}
!78 = !{!79, !79, i64 0}
!79 = !{!"int", !59, i64 0}
!80 = !{!70}
!81 = !{!67, !68, !64, !69}
!82 = !{!83, !79, i64 0}
!83 = !{!"_ZTS3Hit", !79, i64 0, !62, i64 4, !79, i64 8, !79, i64 12, !79, i64 16, !79, i64 20, !59, i64 24, !79, i64 32, !79, i64 36, !59, i64 40, !59, i64 88, !59, i64 136, !59, i64 148}
!84 = !{!69}
!85 = !{!67, !68, !64, !70}
!86 = !{!83, !62, i64 4}
!87 = !{!83, !79, i64 8}
!88 = !{!83, !79, i64 12}
!89 = !{!83, !79, i64 32}
!90 = !{!83, !79, i64 36}
!91 = !{!92, !79, i64 0}
!92 = !{!"_ZTS8Settings", !79, i64 0, !79, i64 4, !79, i64 8, !79, i64 12, !79, i64 16, !79, i64 20, !79, i64 24}
!93 = !{!94}
!94 = distinct !{!94, !95, !"air-alias-scope-arg(3)"}
!95 = distinct !{!95, !"air-alias-scopes(settings)"}
!96 = !{!97, !98, !99}
!97 = distinct !{!97, !95, !"air-alias-scope-arg(0)"}
!98 = distinct !{!98, !95, !"air-alias-scope-arg(1)"}
!99 = distinct !{!99, !95, !"air-alias-scope-arg(2)"}
!100 = !{!92, !79, i64 4}
!101 = !{!92, !79, i64 8}
!102 = !{!92, !79, i64 12}
!103 = !{!92, !79, i64 16}
!104 = !{!92, !79, i64 24}
!105 = !{!98}
!106 = !{!97, !99, !94}
!107 = !{!92, !79, i64 20}
!108 = !{!99}
!109 = !{!97, !98, !94}
!110 = !{!83, !79, i64 16}
!111 = !{!83, !79, i64 20}
!112 = distinct !{!112, !113}
!113 = !{!"llvm.loop.mustprogress"}
!114 = !{!115}
!115 = distinct !{!115, !116, !"air-alias-scope-arg(3)"}
!116 = distinct !{!116, !"air-alias-scopes(query)"}
!117 = !{!118, !119, !120, !121}
!118 = distinct !{!118, !116, !"air-alias-scope-arg(0)"}
!119 = distinct !{!119, !116, !"air-alias-scope-arg(1)"}
!120 = distinct !{!120, !116, !"air-alias-scope-arg(2)"}
!121 = distinct !{!121, !116, !"air-alias-scope-arg(4)"}
!122 = !{!119}
!123 = !{!118, !120, !115, !121}
!124 = distinct !{!124, !113}
!125 = !{!121}
!126 = !{!118, !119, !120, !115}
!127 = !{!120}
!128 = !{!118, !119, !115, !121}
!129 = distinct !{!129, !113}
!130 = !{!131}
!131 = distinct !{!131, !132, !"air-alias-scope-arg(1)"}
!132 = distinct !{!132, !"air-alias-scopes(scene)"}
!133 = !{!134}
!134 = distinct !{!134, !132, !"air-alias-scope-arg(0)"}
!135 = !{!136, !139, i64 8}
!136 = !{!"_ZTS5Scene", !137, i64 0, !139, i64 8}
!137 = !{!"_ZTSN5metal10raytracing23_acceleration_structureIJNS0_10instancingEEEE", !138, i64 0}
!138 = !{!"__metal_instance_acceleration_structure_t", !59, i64 0}
!139 = !{!"any pointer", !59, i64 0}
