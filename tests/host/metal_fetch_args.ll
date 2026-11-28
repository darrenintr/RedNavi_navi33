; SPDX-License-Identifier: BSD-3-Clause
; An original, synthetic AIR fragment function for metal_command_lifecycle_test --air-fetch. It is NOT Apple compiler output: it is written by hand to carry the metadata of a
; framebuffer-fetch fragment function ([[color(0)]] read, render target 0 written) and is compiled to bitcode on the host. It returns its previous colour rotated one lane
; (g, b, r, a); the translated module runs only on the SwiftShader CPU ICD.

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx14.0.0"

define <4 x float> @fetch_rotate(<4 x float> %previous) {
  %rotated = shufflevector <4 x float> %previous, <4 x float> poison, <4 x i32> <i32 1, i32 2, i32 0, i32 3>
  ret <4 x float> %rotated
}

!llvm.module.flags = !{!20, !21}
!air.version = !{!22}
!air.language_version = !{!23}
!air.fragment = !{!0}
!air.compile_options = !{!5}

!0 = !{ptr @fetch_rotate, !1, !3}
!1 = !{!2}
!2 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"result"}
!3 = !{!4}
!4 = !{i32 0, !"air.render_target", i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"previous"}
!5 = !{!"air.compile.framebuffer_fetch_enable"}
!20 = !{i32 7, !"air.max_device_buffers", i32 31}
!21 = !{i32 7, !"air.max_constant_buffers", i32 31}
!22 = !{i32 2, i32 8, i32 0}
!23 = !{!"Metal", i32 3, i32 1, i32 0}
