; SPDX-License-Identifier: BSD-3-Clause
; An original, synthetic AIR compute kernel for metal_command_lifecycle_test --depth-compare (NOT Apple compiler output; hand-written, compiled to bitcode on the host):
;
;   kernel void depth_compare_probe(depth2d<float> d [[texture(0)]], sampler s [[sampler(0)]], device float *out [[buffer(0)]]) {
;       constexpr sampler ge(compare_func::greater_equal);     // nearest, clamp to edge
;       const float2 uv = float2(0.5);
;       out[0] = d.sample_compare(s, uv, 0.25);                // the bound sampler, compared
;       out[1] = d.sample_compare(s, uv, 0.75);
;       out[2] = d.sample_compare(ge, uv, 0.25);               // the constexpr sampler, compared
;       out[3] = d.sample_compare(ge, uv, 0.75);
;       out[4] = d.sample(s, uv);                              // the bound sampler again, not compared: the depth itself
;   }
;
; The constexpr sampler word is the AIR encoding of that state: address modes clamp to edge (1, 1, 1), nearest filters, compare function 4 (greater_equal) in bits 16-19,
; LOD clamp 0 to the largest half.

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx14.0.0"

@__air_sampler_state = internal addrspace(2) constant [2 x i64] [i64 34901797600755785, i64 0], align 8

define void @depth_compare_probe(ptr addrspace(1) %d, ptr addrspace(2) nocapture readonly %s, ptr addrspace(1) nocapture align 4 %out) {
entry:
  %a = tail call { float, i8 } @air.sample_compare_depth_2d.f32(ptr addrspace(1) nocapture readonly %d, ptr addrspace(2) nocapture readonly %s, i32 1, <2 x float> <float 5.000000e-01, float 5.000000e-01>, float 2.500000e-01, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %a0 = extractvalue { float, i8 } %a, 0
  %b = tail call { float, i8 } @air.sample_compare_depth_2d.f32(ptr addrspace(1) nocapture readonly %d, ptr addrspace(2) nocapture readonly %s, i32 1, <2 x float> <float 5.000000e-01, float 5.000000e-01>, float 7.500000e-01, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %b0 = extractvalue { float, i8 } %b, 0
  %c = tail call { float, i8 } @air.sample_compare_depth_2d.f32(ptr addrspace(1) nocapture readonly %d, ptr addrspace(2) nocapture readonly @__air_sampler_state, i32 1, <2 x float> <float 5.000000e-01, float 5.000000e-01>, float 2.500000e-01, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %c0 = extractvalue { float, i8 } %c, 0
  %e = tail call { float, i8 } @air.sample_compare_depth_2d.f32(ptr addrspace(1) nocapture readonly %d, ptr addrspace(2) nocapture readonly @__air_sampler_state, i32 1, <2 x float> <float 5.000000e-01, float 5.000000e-01>, float 7.500000e-01, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %e0 = extractvalue { float, i8 } %e, 0
  %f = tail call { float, i8 } @air.sample_depth_2d.f32(ptr addrspace(1) nocapture readonly %d, ptr addrspace(2) nocapture readonly %s, i32 1, <2 x float> <float 5.000000e-01, float 5.000000e-01>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %f0 = extractvalue { float, i8 } %f, 0
  store float %a0, ptr addrspace(1) %out, align 4
  %p1 = getelementptr inbounds float, ptr addrspace(1) %out, i64 1
  store float %b0, ptr addrspace(1) %p1, align 4
  %p2 = getelementptr inbounds float, ptr addrspace(1) %out, i64 2
  store float %c0, ptr addrspace(1) %p2, align 4
  %p3 = getelementptr inbounds float, ptr addrspace(1) %out, i64 3
  store float %e0, ptr addrspace(1) %p3, align 4
  %p4 = getelementptr inbounds float, ptr addrspace(1) %out, i64 4
  store float %f0, ptr addrspace(1) %p4, align 4
  ret void
}

declare { float, i8 } @air.sample_compare_depth_2d.f32(ptr addrspace(1) nocapture readonly, ptr addrspace(2) nocapture readonly, i32, <2 x float>, float, i1, <2 x i32>, i1, float, float, i32)
declare { float, i8 } @air.sample_depth_2d.f32(ptr addrspace(1) nocapture readonly, ptr addrspace(2) nocapture readonly, i32, <2 x float>, i1, <2 x i32>, i1, float, float, i32)

!llvm.module.flags = !{!20, !21, !24, !25}
!air.version = !{!22}
!air.language_version = !{!23}
!air.kernel = !{!1}
!air.sampler_states = !{!30}

!1 = !{ptr @depth_compare_probe, !2, !3}
!2 = !{}
!3 = !{!10, !11, !12}
!10 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"depth2d<float, sample>", !"air.arg_name", !"d"}
!11 = !{i32 1, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"s"}
!12 = !{i32 2, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!20 = !{i32 7, !"air.max_device_buffers", i32 31}
!21 = !{i32 7, !"air.max_constant_buffers", i32 31}
!22 = !{i32 2, i32 8, i32 0}
!23 = !{!"Metal", i32 3, i32 1, i32 0}
!24 = !{i32 7, !"air.max_textures", i32 128}
!25 = !{i32 7, !"air.max_samplers", i32 16}
!30 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state}
