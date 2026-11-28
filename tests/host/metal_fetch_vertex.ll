; SPDX-License-Identifier: BSD-3-Clause
; An original, synthetic AIR vertex function for metal_command_lifecycle_test --metal-fetch (NOT Apple compiler output; written by hand and compiled to bitcode on the host).
; It uses only [[vertex_id]] and no resources: vertex 0 is (-1,-1), vertex 1 is (1,-1), vertex 2 is (-1,1).

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx14.0.0"

define <4 x float> @fetch_vertex(i32 %n) {
  %x1 = icmp eq i32 %n, 1
  %y1 = icmp eq i32 %n, 2
  %x = select i1 %x1, float 1.0, float -1.0
  %y = select i1 %y1, float 1.0, float -1.0
  %p = insertelement <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, float %x, i32 0
  %q = insertelement <4 x float> %p, float %y, i32 1
  ret <4 x float> %q
}

!llvm.module.flags = !{!20, !21}
!air.version = !{!22}
!air.language_version = !{!23}
!air.vertex = !{!0}

!0 = !{ptr @fetch_vertex, !1, !3}
!1 = !{!2}
!2 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!3 = !{!4}
!4 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"n"}
!20 = !{i32 7, !"air.max_device_buffers", i32 31}
!21 = !{i32 7, !"air.max_constant_buffers", i32 31}
!22 = !{i32 2, i32 8, i32 0}
!23 = !{!"Metal", i32 3, i32 1, i32 0}
