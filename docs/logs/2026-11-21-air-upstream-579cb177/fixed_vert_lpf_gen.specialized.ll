source_filename = "fixed_vert_lpf_gen"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "spirv-unknown-vulkan1.2"

%"struct.CA::OGL::Metal::VertexShaderConfig" = type { [2 x i8], i8, i8 }
%struct.SurfaceVertexBC = type { <4 x float>, [2 x <2 x float>], i32, [12 x i8] }
%struct.SurfaceVertexXC = type { <4 x float>, [2 x <2 x float>], <4 x half>, [8 x i8] }
%struct.LineVertexBC = type { [2 x float], i32 }
%struct.LineVertexXC = type { <2 x float>, <4 x half> }
%struct.PointVertex = type { <2 x float>, float, i32 }
%"struct.metal::matrix" = type { [4 x <4 x float>] }

@__metal_implicit_fc_pred_0 = internal addrspace(2) global i8 0, align 1
@__metal_implicit_fc_pred_1 = internal addrspace(2) global i8 0, align 1
@__metal_implicit_fc_pred_2 = internal addrspace(2) global i8 0, align 1
@__metal_implicit_fc_pred_3 = internal addrspace(2) global i8 0, align 1
@__metal_implicit_fc_pred_4 = internal addrspace(2) global i8 0, align 1
@__metal_implicit_fc_pred_7 = internal addrspace(2) global i8 0, align 1
@__metal_implicit_fc_pred_8 = internal addrspace(2) global i8 0, align 1
@_ZL18vry_has_texcoord1B = internal unnamed_addr addrspace(2) global i8 0, align 1
@_ZL18vry_has_texcoord0B = internal unnamed_addr addrspace(2) global i8 0, align 1
@_ZL18vry_has_texcoord1A = internal unnamed_addr addrspace(2) global i8 0, align 1
@_ZL18vry_has_texcoord0A = internal unnamed_addr addrspace(2) global i8 0, align 1
@_ZL18vry_has_point_size = internal unnamed_addr addrspace(2) global i8 0, align 1
@_ZL22vtx_attr_has_texcoords = internal unnamed_addr addrspace(2) global i8 0, align 1
@_ZL23vtx_attr_has_point_size = internal unnamed_addr addrspace(2) global i8 0, align 1
@_ZL16fc_vertex_layout = internal unnamed_addr addrspace(2) global i8 undef, align 1
@_ZL10fc_generic = internal unnamed_addr addrspace(2) global i8 undef, align 1
@_Z16fc_vertex_layout.MTL_FC_INIT_3_h = internal addrspace(2) externally_initialized constant i8 0, section "air.fc_initializer", align 1
@_Z18fc_texcoord_count1.MTL_FC_INIT_52_h = internal addrspace(2) externally_initialized constant i8 0, section "air.fc_initializer", align 1
@_Z18fc_texcoord_count0.MTL_FC_INIT_51_h = internal addrspace(2) externally_initialized constant i8 0, section "air.fc_initializer", align 1
@_ZL20fc_has_chroma_matrix = internal unnamed_addr addrspace(2) global i8 0, align 1
@_ZL21fc_has_texture_matrix = internal unnamed_addr addrspace(2) global i8 0, align 1
@_ZL13fc_base_color = internal unnamed_addr addrspace(2) global i8 undef, align 1
@_Z13fc_base_color.MTL_FC_INIT_1_b = internal unnamed_addr addrspace(2) externally_initialized constant i8 1, section "air.fc_initializer", align 1
@_Z10fc_generic.MTL_FC_INIT_0_b = internal unnamed_addr addrspace(2) externally_initialized constant i8 1, section "air.fc_initializer", align 1
@_ZL20unused_chroma_matrix = internal unnamed_addr addrspace(2) constant [2 x <4 x float>] [<4 x float> <float 0x7FF8000000000000, float 0x7FF8000000000000, float 0x7FF8000000000000, float 0x7FF8000000000000>, <4 x float> <float 0x7FF8000000000000, float 0x7FF8000000000000, float 0x7FF8000000000000, float 0x7FF8000000000000>], align 16
@_ZL21unused_texture_matrix = internal unnamed_addr addrspace(2) constant [2 x <4 x float>] [<4 x float> <float 0x7FF8000000000000, float 0x7FF8000000000000, float 0x7FF8000000000000, float 0x7FF8000000000000>, <4 x float> <float 0x7FF8000000000000, float 0x7FF8000000000000, float 0x7FF8000000000000, float 0x7FF8000000000000>], align 16

; Function Attrs: mustprogress nofree nosync nounwind willreturn
define internal void @_GLOBAL__sub_I_ogl_metal_uber.metal() #0 section "air.static_init" {
.critedge1:
  %0 = load i8, ptr addrspace(2) @_Z10fc_generic.MTL_FC_INIT_0_b, align 1, !tbaa !44, !range !48
  store i8 %0, ptr addrspace(2) @_ZL10fc_generic, align 1, !tbaa !44
  %1 = load i8, ptr addrspace(2) @_Z13fc_base_color.MTL_FC_INIT_1_b, align 1, !tbaa !44, !range !48
  store i8 %1, ptr addrspace(2) @_ZL13fc_base_color, align 1, !tbaa !44
  %2 = load i8, ptr addrspace(2) @_Z16fc_vertex_layout.MTL_FC_INIT_3_h, align 1, !tbaa !49
  store i8 %2, ptr addrspace(2) @_ZL16fc_vertex_layout, align 1, !tbaa !49
  %3 = load i8, ptr addrspace(2) @_Z18fc_texcoord_count0.MTL_FC_INIT_51_h, align 1, !tbaa !49
  %4 = load i8, ptr addrspace(2) @_Z18fc_texcoord_count1.MTL_FC_INIT_52_h, align 1, !tbaa !49
  %5 = icmp ne i8 %0, 0
  %6 = icmp eq i8 %2, 0
  %7 = or i8 %4, %3
  %8 = icmp ne i8 %7, 0
  %9 = and i1 %6, %8
  %10 = or i1 %5, %9
  %11 = zext i1 %10 to i8
  store i8 %11, ptr addrspace(2) @_ZL21fc_has_texture_matrix, align 1, !tbaa !44
  %12 = icmp ugt i8 %7, 1
  %13 = and i1 %6, %12
  %14 = or i1 %5, %13
  %15 = zext i1 %14 to i8
  store i8 %15, ptr addrspace(2) @_ZL20fc_has_chroma_matrix, align 1, !tbaa !44
  %16 = icmp eq i32 0, 0
  %17 = icmp eq i32 0, 0
  %18 = icmp eq i32 0, 0
  %19 = load i8, ptr addrspace(2) @_ZL10fc_generic, align 1, !tbaa !44, !range !48
  %20 = icmp ne i8 %19, 0
  %21 = load i8, ptr addrspace(2) @_ZL16fc_vertex_layout, align 1
  %22 = icmp eq i8 %21, 2
  %23 = select i1 %20, i1 true, i1 %22
  %24 = zext i1 %23 to i8
  store i8 %24, ptr addrspace(2) @_ZL23vtx_attr_has_point_size, align 1, !tbaa !44
  %25 = icmp eq i8 %21, 0
  %26 = select i1 %20, i1 true, i1 %25
  %27 = zext i1 %26 to i8
  store i8 %27, ptr addrspace(2) @_ZL22vtx_attr_has_texcoords, align 1, !tbaa !44
  %28 = icmp ne i8 %19, 0
  %29 = select i1 %18, i1 %22, i1 false
  %30 = select i1 %28, i1 true, i1 %29
  %31 = zext i1 %30 to i8
  store i8 %31, ptr addrspace(2) @_ZL18vry_has_point_size, align 1, !tbaa !44
  %32 = icmp ne i8 %3, 0
  %33 = select i1 %16, i1 %32, i1 false
  %34 = select i1 %28, i1 true, i1 %33
  %35 = zext i1 %34 to i8
  store i8 %35, ptr addrspace(2) @_ZL18vry_has_texcoord0A, align 1, !tbaa !44
  %36 = icmp ne i8 %4, 0
  %37 = select i1 %17, i1 %36, i1 false
  %38 = select i1 %28, i1 true, i1 %37
  %39 = zext i1 %38 to i8
  store i8 %39, ptr addrspace(2) @_ZL18vry_has_texcoord1A, align 1, !tbaa !44
  %40 = icmp ugt i8 %3, 1
  %41 = select i1 %16, i1 %40, i1 false
  %42 = select i1 %28, i1 true, i1 %41
  %43 = zext i1 %42 to i8
  store i8 %43, ptr addrspace(2) @_ZL18vry_has_texcoord0B, align 1, !tbaa !44
  %44 = icmp ugt i8 %4, 1
  %45 = select i1 %17, i1 %44, i1 false
  %46 = select i1 %28, i1 true, i1 %45
  %47 = zext i1 %46 to i8
  store i8 %47, ptr addrspace(2) @_ZL18vry_has_texcoord1B, align 1, !tbaa !44
  %48 = tail call i8 @air.normalize_function_constant_predicate.i8(i8 %31) #3
  store i8 1, ptr addrspace(2) @__metal_implicit_fc_pred_0, align 1
  %49 = tail call i8 @air.normalize_function_constant_predicate.i8(i8 %35) #3
  store i8 1, ptr addrspace(2) @__metal_implicit_fc_pred_1, align 1
  %50 = tail call i8 @air.normalize_function_constant_predicate.i8(i8 %39) #3
  store i8 1, ptr addrspace(2) @__metal_implicit_fc_pred_2, align 1
  %51 = tail call i8 @air.normalize_function_constant_predicate.i8(i8 %43) #3
  store i8 1, ptr addrspace(2) @__metal_implicit_fc_pred_3, align 1
  %52 = tail call i8 @air.normalize_function_constant_predicate.i8(i8 %47) #3
  store i8 1, ptr addrspace(2) @__metal_implicit_fc_pred_4, align 1
  %53 = tail call i8 @air.normalize_function_constant_predicate.i8(i8 %11) #3
  store i8 1, ptr addrspace(2) @__metal_implicit_fc_pred_7, align 1
  %54 = tail call i8 @air.normalize_function_constant_predicate.i8(i8 %15) #3
  store i8 1, ptr addrspace(2) @__metal_implicit_fc_pred_8, align 1
  ret void
}

; Function Attrs: mustprogress nofree nosync nounwind willreturn memory(none)
declare i8 @air.normalize_function_constant_predicate.i8(i8) local_unnamed_addr #1

; Function Attrs: mustprogress nofree nosync nounwind willreturn memory(none)
declare i1 @air.is_function_constant_defined(ptr addrspace(2) nocapture) local_unnamed_addr #1

; Function Attrs: mustprogress nofree nosync nounwind willreturn memory(read)
define <{ <4 x float>, float, <2 x float>, <2 x float>, <2 x float>, <2 x float>, <4 x float> }> @fixed_vert_lpf_gen(ptr addrspace(1) nocapture noundef readonly "air-buffer-no-alias" %0, i32 noundef %1, ptr addrspace(2) nocapture noundef readonly align 1 dereferenceable(4) "air-buffer-no-alias" %2, ptr addrspace(2) nocapture noundef readonly align 16 dereferenceable(64) "air-buffer-no-alias" %3, ptr addrspace(2) nocapture noundef readonly "air-buffer-no-alias" %4, ptr addrspace(2) nocapture noundef readonly "air-buffer-no-alias" %5) local_unnamed_addr #2 {
  %7 = getelementptr inbounds %"struct.CA::OGL::Metal::VertexShaderConfig", ptr addrspace(2) %2, i64 0, i32 1
  %8 = load i8, ptr addrspace(2) %7, align 1, !tbaa !50, !alias.scope !53, !noalias !56
  switch i8 %8, label %73 [
    i8 0, label %9
    i8 1, label %36
    i8 2, label %61
  ]

9:                                                ; preds = %6
  %10 = load i8, ptr addrspace(2) @_ZL13fc_base_color, align 1, !tbaa !44, !range !48
  %11 = icmp eq i8 %10, 0
  br i1 %11, label %24, label %12

12:                                               ; preds = %9
  %13 = bitcast ptr addrspace(1) %0 to ptr addrspace(1)
  %14 = zext i32 %1 to i64
  %15 = getelementptr inbounds %struct.SurfaceVertexBC, ptr addrspace(1) %13, i64 %14, i32 0
  %16 = load <4 x float>, ptr addrspace(1) %15, align 16, !tbaa !49, !alias.scope !61, !noalias !62
  %17 = getelementptr inbounds %struct.SurfaceVertexBC, ptr addrspace(1) %13, i64 %14, i32 1, i64 0
  %18 = load <2 x float>, ptr addrspace(1) %17, align 16, !tbaa !49, !alias.scope !61, !noalias !62
  %19 = getelementptr inbounds %struct.SurfaceVertexBC, ptr addrspace(1) %13, i64 %14, i32 1, i64 1
  %20 = load <2 x float>, ptr addrspace(1) %19, align 8, !tbaa !49, !alias.scope !61, !noalias !62
  %21 = getelementptr inbounds %struct.SurfaceVertexBC, ptr addrspace(1) %13, i64 %14, i32 2
  %22 = load i32, ptr addrspace(1) %21, align 16, !tbaa !63, !alias.scope !61, !noalias !62
  %23 = tail call fast <4 x float> @air.unpack.unorm4x8.v4f32(i32 %22) #3
  br label %73

24:                                               ; preds = %9
  %25 = bitcast ptr addrspace(1) %0 to ptr addrspace(1)
  %26 = zext i32 %1 to i64
  %27 = getelementptr inbounds %struct.SurfaceVertexXC, ptr addrspace(1) %25, i64 %26, i32 0
  %28 = load <4 x float>, ptr addrspace(1) %27, align 16, !tbaa !49, !alias.scope !61, !noalias !62
  %29 = getelementptr inbounds %struct.SurfaceVertexXC, ptr addrspace(1) %25, i64 %26, i32 1, i64 0
  %30 = load <2 x float>, ptr addrspace(1) %29, align 16, !tbaa !49, !alias.scope !61, !noalias !62
  %31 = getelementptr inbounds %struct.SurfaceVertexXC, ptr addrspace(1) %25, i64 %26, i32 1, i64 1
  %32 = load <2 x float>, ptr addrspace(1) %31, align 8, !tbaa !49, !alias.scope !61, !noalias !62
  %33 = getelementptr inbounds %struct.SurfaceVertexXC, ptr addrspace(1) %25, i64 %26, i32 2
  %34 = load <4 x half>, ptr addrspace(1) %33, align 16, !tbaa !49, !alias.scope !61, !noalias !62
  %35 = tail call fast <4 x float> @air.convert.f.v4f32.f.v4f16(<4 x half> %34) #3
  br label %73

36:                                               ; preds = %6
  %37 = load i8, ptr addrspace(2) @_ZL13fc_base_color, align 1, !tbaa !44, !range !48
  %38 = icmp eq i8 %37, 0
  br i1 %38, label %51, label %39

39:                                               ; preds = %36
  %40 = bitcast ptr addrspace(1) %0 to ptr addrspace(1)
  %41 = zext i32 %1 to i64
  %42 = getelementptr inbounds %struct.LineVertexBC, ptr addrspace(1) %40, i64 %41, i32 0, i64 0
  %43 = load float, ptr addrspace(1) %42, align 4, !alias.scope !61, !noalias !62
  %44 = getelementptr inbounds %struct.LineVertexBC, ptr addrspace(1) %40, i64 %41, i32 0, i64 1
  %45 = load float, ptr addrspace(1) %44, align 4, !alias.scope !61, !noalias !62
  %46 = insertelement <4 x float> <float poison, float poison, float 0.000000e+00, float 1.000000e+00>, float %43, i64 0
  %47 = insertelement <4 x float> %46, float %45, i64 1
  %48 = getelementptr inbounds %struct.LineVertexBC, ptr addrspace(1) %40, i64 %41, i32 1
  %49 = load i32, ptr addrspace(1) %48, align 4, !tbaa !66, !alias.scope !61, !noalias !62
  %50 = tail call fast <4 x float> @air.unpack.unorm4x8.v4f32(i32 %49) #3
  br label %73

51:                                               ; preds = %36
  %52 = bitcast ptr addrspace(1) %0 to ptr addrspace(1)
  %53 = zext i32 %1 to i64
  %54 = getelementptr inbounds %struct.LineVertexXC, ptr addrspace(1) %52, i64 %53, i32 0
  %55 = load <2 x float>, ptr addrspace(1) %54, align 8, !tbaa !49, !alias.scope !61, !noalias !62
  %56 = shufflevector <2 x float> %55, <2 x float> poison, <4 x i32> <i32 0, i32 1, i32 poison, i32 poison>
  %57 = shufflevector <4 x float> %56, <4 x float> <float poison, float poison, float 0.000000e+00, float 1.000000e+00>, <4 x i32> <i32 0, i32 1, i32 6, i32 7>
  %58 = getelementptr inbounds %struct.LineVertexXC, ptr addrspace(1) %52, i64 %53, i32 1
  %59 = load <4 x half>, ptr addrspace(1) %58, align 8, !tbaa !49, !alias.scope !61, !noalias !62
  %60 = tail call fast <4 x float> @air.convert.f.v4f32.f.v4f16(<4 x half> %59) #3
  br label %73

61:                                               ; preds = %6
  %62 = bitcast ptr addrspace(1) %0 to ptr addrspace(1)
  %63 = zext i32 %1 to i64
  %64 = getelementptr inbounds %struct.PointVertex, ptr addrspace(1) %62, i64 %63, i32 0
  %65 = load <2 x float>, ptr addrspace(1) %64, align 8, !tbaa !49, !alias.scope !61, !noalias !62
  %66 = shufflevector <2 x float> %65, <2 x float> poison, <4 x i32> <i32 0, i32 1, i32 poison, i32 poison>
  %67 = shufflevector <4 x float> %66, <4 x float> <float poison, float poison, float 0.000000e+00, float 1.000000e+00>, <4 x i32> <i32 0, i32 1, i32 6, i32 7>
  %68 = getelementptr inbounds %struct.PointVertex, ptr addrspace(1) %62, i64 %63, i32 1
  %69 = load float, ptr addrspace(1) %68, align 8, !tbaa !68, !alias.scope !61, !noalias !62
  %70 = getelementptr inbounds %struct.PointVertex, ptr addrspace(1) %62, i64 %63, i32 2
  %71 = load i32, ptr addrspace(1) %70, align 4, !tbaa !71, !alias.scope !61, !noalias !62
  %72 = tail call fast <4 x float> @air.unpack.unorm4x8.v4f32(i32 %71) #3
  br label %73

73:                                               ; preds = %61, %51, %39, %24, %12, %6
  %74 = phi <4 x float> [ %67, %61 ], [ %47, %39 ], [ %57, %51 ], [ %16, %12 ], [ %28, %24 ], [ <float 0x7FF8000000000000, float 0x7FF8000000000000, float 0x7FF8000000000000, float 0x7FF8000000000000>, %6 ]
  %75 = phi float [ %69, %61 ], [ 0x7FF8000000000000, %39 ], [ 0x7FF8000000000000, %51 ], [ 0x7FF8000000000000, %12 ], [ 0x7FF8000000000000, %24 ], [ 0x7FF8000000000000, %6 ]
  %76 = phi <2 x float> [ <float 0x7FF8000000000000, float 0x7FF8000000000000>, %61 ], [ <float 0x7FF8000000000000, float 0x7FF8000000000000>, %39 ], [ <float 0x7FF8000000000000, float 0x7FF8000000000000>, %51 ], [ %18, %12 ], [ %30, %24 ], [ <float 0x7FF8000000000000, float 0x7FF8000000000000>, %6 ]
  %77 = phi <2 x float> [ <float 0x7FF8000000000000, float 0x7FF8000000000000>, %61 ], [ <float 0x7FF8000000000000, float 0x7FF8000000000000>, %39 ], [ <float 0x7FF8000000000000, float 0x7FF8000000000000>, %51 ], [ %20, %12 ], [ %32, %24 ], [ <float 0x7FF8000000000000, float 0x7FF8000000000000>, %6 ]
  %78 = phi <4 x float> [ %72, %61 ], [ %50, %39 ], [ %60, %51 ], [ %23, %12 ], [ %35, %24 ], [ <float 0x7FF8000000000000, float 0x7FF8000000000000, float 0x7FF8000000000000, float 0x7FF8000000000000>, %6 ]
  %79 = getelementptr inbounds %"struct.CA::OGL::Metal::VertexShaderConfig", ptr addrspace(2) %2, i64 0, i32 0, i64 0
  %80 = load i8, ptr addrspace(2) %79, align 1, !tbaa.struct !72, !alias.scope !53, !noalias !56
  %81 = getelementptr inbounds %"struct.CA::OGL::Metal::VertexShaderConfig", ptr addrspace(2) %2, i64 0, i32 0, i64 1
  %82 = load i8, ptr addrspace(2) %81, align 1, !tbaa.struct !74, !alias.scope !53, !noalias !56
  %83 = load i8, ptr addrspace(2) @_ZL21fc_has_texture_matrix, align 1, !tbaa !44, !range !48
  %84 = icmp eq i8 %83, 0
  %85 = select i1 %84, ptr addrspace(2) @_ZL21unused_texture_matrix, ptr addrspace(2) %4
  %86 = load i8, ptr addrspace(2) @_ZL20fc_has_chroma_matrix, align 1, !tbaa !44, !range !48
  %87 = icmp eq i8 %86, 0
  %88 = select i1 %87, ptr addrspace(2) @_ZL20unused_chroma_matrix, ptr addrspace(2) %5
  %89 = getelementptr inbounds %"struct.metal::matrix", ptr addrspace(2) %3, i64 0, i32 0, i64 0
  %90 = load <4 x float>, ptr addrspace(2) %89, align 16, !tbaa !49, !alias.scope !75, !noalias !76
  %91 = getelementptr inbounds %"struct.metal::matrix", ptr addrspace(2) %3, i64 0, i32 0, i64 1
  %92 = load <4 x float>, ptr addrspace(2) %91, align 16, !tbaa !49, !alias.scope !75, !noalias !76
  %93 = getelementptr inbounds %"struct.metal::matrix", ptr addrspace(2) %3, i64 0, i32 0, i64 2
  %94 = load <4 x float>, ptr addrspace(2) %93, align 16, !tbaa !49, !alias.scope !75, !noalias !76
  %95 = getelementptr inbounds %"struct.metal::matrix", ptr addrspace(2) %3, i64 0, i32 0, i64 3
  %96 = load <4 x float>, ptr addrspace(2) %95, align 16, !tbaa !49, !alias.scope !75, !noalias !76
  %97 = load i8, ptr addrspace(2) @_ZL23vtx_attr_has_point_size, align 1, !tbaa !44, !range !48
  %98 = load i8, ptr addrspace(2) @_ZL18vry_has_point_size, align 1
  %99 = load i8, ptr addrspace(2) @_ZL22vtx_attr_has_texcoords, align 1, !tbaa !44, !range !48
  %100 = icmp eq i8 %99, 0
  br i1 %100, label %154, label %101

101:                                              ; preds = %73
  %102 = load i8, ptr addrspace(2) @_ZL18vry_has_texcoord0A, align 1, !tbaa !44, !range !48
  %103 = icmp eq i8 %102, 0
  %104 = icmp eq i8 %80, 0
  %105 = select i1 %103, i1 true, i1 %104
  br i1 %105, label %112, label %106

106:                                              ; preds = %101
  %107 = load <4 x float>, ptr addrspace(2) %85, align 16
  %108 = shufflevector <4 x float> %107, <4 x float> poison, <2 x i32> <i32 0, i32 1>
  %109 = fmul fast <2 x float> %108, %76
  %110 = shufflevector <4 x float> %107, <4 x float> poison, <2 x i32> <i32 2, i32 3>
  %111 = fadd fast <2 x float> %109, %110
  br label %112

112:                                              ; preds = %106, %101
  %113 = phi <2 x float> [ %111, %106 ], [ zeroinitializer, %101 ]
  %114 = load i8, ptr addrspace(2) @_ZL18vry_has_texcoord1A, align 1, !tbaa !44, !range !48
  %115 = icmp eq i8 %114, 0
  %116 = icmp eq i8 %82, 0
  %117 = select i1 %115, i1 true, i1 %116
  br i1 %117, label %125, label %118

118:                                              ; preds = %112
  %119 = getelementptr inbounds <4 x float>, ptr addrspace(2) %85, i64 1
  %120 = load <4 x float>, ptr addrspace(2) %119, align 16
  %121 = shufflevector <4 x float> %120, <4 x float> poison, <2 x i32> <i32 0, i32 1>
  %122 = fmul fast <2 x float> %121, %77
  %123 = shufflevector <4 x float> %120, <4 x float> poison, <2 x i32> <i32 2, i32 3>
  %124 = fadd fast <2 x float> %122, %123
  br label %125

125:                                              ; preds = %118, %112
  %126 = phi <2 x float> [ %124, %118 ], [ zeroinitializer, %112 ]
  %127 = load i8, ptr addrspace(2) @_ZL18vry_has_texcoord0B, align 1
  %128 = icmp ne i8 %127, 0
  %129 = xor i1 %103, true
  %130 = select i1 %129, i1 %128, i1 false
  %131 = icmp ugt i8 %80, 1
  %132 = select i1 %130, i1 %131, i1 false
  br i1 %132, label %133, label %139

133:                                              ; preds = %125
  %134 = load <4 x float>, ptr addrspace(2) %88, align 16
  %135 = shufflevector <4 x float> %134, <4 x float> poison, <2 x i32> <i32 0, i32 1>
  %136 = fmul fast <2 x float> %135, %113
  %137 = shufflevector <4 x float> %134, <4 x float> poison, <2 x i32> <i32 2, i32 3>
  %138 = fadd fast <2 x float> %136, %137
  br label %139

139:                                              ; preds = %133, %125
  %140 = phi <2 x float> [ %138, %133 ], [ zeroinitializer, %125 ]
  %141 = load i8, ptr addrspace(2) @_ZL18vry_has_texcoord1B, align 1
  %142 = icmp ne i8 %141, 0
  %143 = xor i1 %115, true
  %144 = select i1 %143, i1 %142, i1 false
  %145 = icmp ugt i8 %82, 1
  %146 = select i1 %144, i1 %145, i1 false
  br i1 %146, label %147, label %154

147:                                              ; preds = %139
  %148 = getelementptr inbounds <4 x float>, ptr addrspace(2) %88, i64 1
  %149 = load <4 x float>, ptr addrspace(2) %148, align 16
  %150 = shufflevector <4 x float> %149, <4 x float> poison, <2 x i32> <i32 0, i32 1>
  %151 = fmul fast <2 x float> %150, %126
  %152 = shufflevector <4 x float> %149, <4 x float> poison, <2 x i32> <i32 2, i32 3>
  %153 = fadd fast <2 x float> %151, %152
  br label %154

154:                                              ; preds = %147, %139, %73
  %155 = phi <2 x float> [ %113, %147 ], [ %113, %139 ], [ zeroinitializer, %73 ]
  %156 = phi <2 x float> [ %126, %147 ], [ %126, %139 ], [ zeroinitializer, %73 ]
  %157 = phi <2 x float> [ %140, %147 ], [ %140, %139 ], [ zeroinitializer, %73 ]
  %158 = phi <2 x float> [ %153, %147 ], [ zeroinitializer, %139 ], [ zeroinitializer, %73 ]
  %159 = icmp eq i8 %97, 0
  %160 = icmp eq i8 %98, 0
  %161 = select i1 %159, i1 true, i1 %160
  %162 = select i1 %161, float 0.000000e+00, float %75
  %163 = shufflevector <4 x float> %74, <4 x float> poison, <4 x i32> zeroinitializer
  %164 = fmul fast <4 x float> %90, %163
  %165 = shufflevector <4 x float> %74, <4 x float> undef, <4 x i32> <i32 1, i32 1, i32 1, i32 1>
  %166 = fmul fast <4 x float> %92, %165
  %167 = fadd fast <4 x float> %166, %164
  %168 = shufflevector <4 x float> %74, <4 x float> undef, <4 x i32> <i32 2, i32 2, i32 2, i32 2>
  %169 = fmul fast <4 x float> %94, %168
  %170 = fadd fast <4 x float> %167, %169
  %171 = shufflevector <4 x float> %74, <4 x float> undef, <4 x i32> <i32 3, i32 3, i32 3, i32 3>
  %172 = fmul fast <4 x float> %96, %171
  %173 = fadd fast <4 x float> %170, %172
  %174 = insertvalue <{ <4 x float>, float, <2 x float>, <2 x float>, <2 x float>, <2 x float>, <4 x float> }> undef, <4 x float> %173, 0
  %175 = insertvalue <{ <4 x float>, float, <2 x float>, <2 x float>, <2 x float>, <2 x float>, <4 x float> }> %174, float %162, 1
  %176 = insertvalue <{ <4 x float>, float, <2 x float>, <2 x float>, <2 x float>, <2 x float>, <4 x float> }> %175, <2 x float> %155, 2
  %177 = insertvalue <{ <4 x float>, float, <2 x float>, <2 x float>, <2 x float>, <2 x float>, <4 x float> }> %176, <2 x float> %156, 3
  %178 = insertvalue <{ <4 x float>, float, <2 x float>, <2 x float>, <2 x float>, <2 x float>, <4 x float> }> %177, <2 x float> %157, 4
  %179 = insertvalue <{ <4 x float>, float, <2 x float>, <2 x float>, <2 x float>, <2 x float>, <4 x float> }> %178, <2 x float> %158, 5
  %180 = insertvalue <{ <4 x float>, float, <2 x float>, <2 x float>, <2 x float>, <2 x float>, <4 x float> }> %179, <4 x float> %78, 6
  ret <{ <4 x float>, float, <2 x float>, <2 x float>, <2 x float>, <2 x float>, <4 x float> }> %180
}

; Function Attrs: mustprogress nofree nosync nounwind willreturn memory(none)
declare <4 x float> @air.unpack.unorm4x8.v4f32(i32) local_unnamed_addr #1

; Function Attrs: mustprogress nofree nosync nounwind willreturn memory(none)
declare <4 x float> @air.convert.f.v4f32.f.v4f16(<4 x half>) local_unnamed_addr #1

attributes #0 = { mustprogress nofree nosync nounwind willreturn "approx-func-fp-math"="true" "frame-pointer"="all" "min-legal-vector-width"="16" "no-builtins" "no-infs-fp-math"="true" "no-nans-fp-math"="true" "no-signed-zeros-fp-math"="true" "no-trapping-math"="true" "stack-protector-buffer-size"="8" "unsafe-fp-math"="true" }
attributes #1 = { mustprogress nofree nosync nounwind willreturn memory(none) }
attributes #2 = { mustprogress nofree nosync nounwind willreturn memory(read) "approx-func-fp-math"="true" "frame-pointer"="all" "min-legal-vector-width"="128" "no-builtins" "no-infs-fp-math"="true" "no-nans-fp-math"="true" "no-signed-zeros-fp-math"="true" "no-trapping-math"="true" "stack-protector-buffer-size"="8" "unsafe-fp-math"="true" }
attributes #3 = { nounwind willreturn memory(none) }

!llvm.module.flags = !{!0, !1, !2, !3, !4, !5, !6, !7, !8}
!llvm.ident = !{!9}
!air.version = !{!10}
!air.language_version = !{!11}
!air.compile_options = !{!12, !13, !14}
!air.vertex = !{!15}
!air.function_constants = !{!39, !40, !41, !42, !43}

!0 = !{i32 2, !"SDK Version", [2 x i32] [i32 15, i32 8]}
!1 = !{i32 1, !"wchar_size", i32 4}
!2 = !{i32 7, !"frame-pointer", i32 2}
!3 = !{i32 7, !"air.max_device_buffers", i32 31}
!4 = !{i32 7, !"air.max_constant_buffers", i32 31}
!5 = !{i32 7, !"air.max_threadgroup_buffers", i32 31}
!6 = !{i32 7, !"air.max_textures", i32 128}
!7 = !{i32 7, !"air.max_read_write_textures", i32 8}
!8 = !{i32 7, !"air.max_samplers", i32 16}
!9 = !{!"Apple metal version 32023.622 (metalfe-32023.622)"}
!10 = !{i32 2, i32 7, i32 0}
!11 = !{!"Metal", i32 3, i32 2, i32 0}
!12 = !{!"air.compile.denorms_disable"}
!13 = !{!"air.compile.fast_math_enable"}
!14 = !{!"air.compile.framebuffer_fetch_enable"}
!15 = !{ptr @fixed_vert_lpf_gen, !16, !29}
!16 = !{!17, !18, !20, !22, !24, !26, !28}
!17 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!18 = !{!"air.point_size", !"air.arg_type_name", !"float", !"air.arg_name", !"point_size"}
!19 = !{ptr addrspace(2) @__metal_implicit_fc_pred_0, !"bool", !"vry_has_point_size"}
!20 = !{!"air.vertex_output", !"generated(10texcoord0ADv2_f)", !"air.arg_type_name", !"float2", !"air.arg_name", !"texcoord0A"}
!21 = !{ptr addrspace(2) @__metal_implicit_fc_pred_1, !"bool", !"vry_has_texcoord0A"}
!22 = !{!"air.vertex_output", !"generated(10texcoord1ADv2_f)", !"air.arg_type_name", !"float2", !"air.arg_name", !"texcoord1A"}
!23 = !{ptr addrspace(2) @__metal_implicit_fc_pred_2, !"bool", !"vry_has_texcoord1A"}
!24 = !{!"air.vertex_output", !"generated(10texcoord0BDv2_f)", !"air.arg_type_name", !"float2", !"air.arg_name", !"texcoord0B"}
!25 = !{ptr addrspace(2) @__metal_implicit_fc_pred_3, !"bool", !"vry_has_texcoord0B"}
!26 = !{!"air.vertex_output", !"generated(10texcoord1BDv2_f)", !"air.arg_type_name", !"float2", !"air.arg_name", !"texcoord1B"}
!27 = !{ptr addrspace(2) @__metal_implicit_fc_pred_4, !"bool", !"vry_has_texcoord1B"}
!28 = !{!"air.vertex_output", !"generated(5colorDv4_f)", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!29 = !{!30, !31, !32, !34, !35, !37}
!30 = !{i32 0, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_name", !"void", !"air.arg_name", !"vertex_buffer"}
!31 = !{i32 1, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
!32 = !{i32 2, !"air.buffer", !"air.buffer_size", i32 4, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.struct_type_info", !33, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 1, !"air.arg_type_name", !"CA::OGL::Metal::VertexShaderConfig", !"air.arg_name", !"config"}
!33 = !{i32 0, i32 1, i32 2, !"uchar", !"texcoord_counts", i32 2, i32 1, i32 0, !"uchar", !"layout", i32 3, i32 1, i32 0, !"bool", !"has_vertex_color"}
!34 = !{i32 3, !"air.buffer", !"air.buffer_size", i32 64, !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 64, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4x4", !"air.arg_name", !"mvp_matrix"}
!35 = !{i32 4, !"air.buffer", !"air.location_index", i32 3, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"texture_matrix"}
!36 = !{ptr addrspace(2) @__metal_implicit_fc_pred_7, !"bool", !"fc_has_texture_matrix"}
!37 = !{i32 5, !"air.buffer", !"air.location_index", i32 4, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"chroma_matrix"}
!38 = !{ptr addrspace(2) @__metal_implicit_fc_pred_8, !"bool", !"fc_has_chroma_matrix"}
!39 = !{ptr addrspace(2) @_Z10fc_generic.MTL_FC_INIT_0_b, !"bool", !"fc_generic", i32 0, i1 true}
!40 = !{ptr addrspace(2) @_Z13fc_base_color.MTL_FC_INIT_1_b, !"bool", !"fc_base_color", i32 1, i1 true}
!41 = !{ptr addrspace(2) @_Z16fc_vertex_layout.MTL_FC_INIT_3_h, !"uchar", !"fc_vertex_layout", i32 3, i1 false}
!42 = !{ptr addrspace(2) @_Z18fc_texcoord_count0.MTL_FC_INIT_51_h, !"uchar", !"fc_texcoord_count0", i32 51, i1 false}
!43 = !{ptr addrspace(2) @_Z18fc_texcoord_count1.MTL_FC_INIT_52_h, !"uchar", !"fc_texcoord_count1", i32 52, i1 false}
!44 = !{!45, !45, i64 0}
!45 = !{!"bool", !46, i64 0}
!46 = !{!"omnipotent char", !47, i64 0}
!47 = !{!"Simple C++ TBAA"}
!48 = !{i8 0, i8 2}
!49 = !{!46, !46, i64 0}
!50 = !{!51, !52, i64 2}
!51 = !{!"_ZTSN2CA3OGL5Metal18VertexShaderConfigE", !46, i64 0, !52, i64 2, !45, i64 3}
!52 = !{!"_ZTSN2CA3OGL5Metal12VertexLayoutE", !46, i64 0}
!53 = !{!54}
!54 = distinct !{!54, !55, !"air-alias-scope-arg(2)"}
!55 = distinct !{!55, !"air-alias-scopes(fixed_vert_lpf_gen)"}
!56 = !{!57, !58, !59, !60}
!57 = distinct !{!57, !55, !"air-alias-scope-arg(0)"}
!58 = distinct !{!58, !55, !"air-alias-scope-arg(3)"}
!59 = distinct !{!59, !55, !"air-alias-scope-arg(4)"}
!60 = distinct !{!60, !55, !"air-alias-scope-arg(5)"}
!61 = !{!57}
!62 = !{!54, !58, !59, !60}
!63 = !{!64, !65, i64 32}
!64 = !{!"_ZTSZN10UberShaderIffE11load_vertexEN2CA3OGL5Metal12VertexLayoutEPU9MTLdeviceKvjE15SurfaceVertexBC", !46, i64 0, !46, i64 16, !65, i64 32}
!65 = !{!"int", !46, i64 0}
!66 = !{!67, !65, i64 8}
!67 = !{!"_ZTSZN10UberShaderIffE11load_vertexEN2CA3OGL5Metal12VertexLayoutEPU9MTLdeviceKvjE12LineVertexBC", !46, i64 0, !65, i64 8}
!68 = !{!69, !70, i64 8}
!69 = !{!"_ZTSZN10UberShaderIffE11load_vertexEN2CA3OGL5Metal12VertexLayoutEPU9MTLdeviceKvjE11PointVertex", !46, i64 0, !70, i64 8, !65, i64 12}
!70 = !{!"float", !46, i64 0}
!71 = !{!69, !65, i64 12}
!72 = !{i64 0, i64 2, !49, i64 2, i64 1, !73, i64 3, i64 1, !44}
!73 = !{!52, !52, i64 0}
!74 = !{i64 0, i64 1, !49, i64 1, i64 1, !73, i64 2, i64 1, !44}
!75 = !{!58}
!76 = !{!57, !54, !59, !60}
