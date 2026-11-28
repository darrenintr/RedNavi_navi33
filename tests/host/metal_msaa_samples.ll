; SPDX-License-Identifier: BSD-3-Clause
; Original, synthetic AIR fragment functions for metal_command_lifecycle_test --metal-msaa (NOT Apple compiler output; hand-written, compiled to bitcode on the host).
;   sample_seed:   sample 0 is red (0.8), every other sample blue (0.8)                         -- reads [[sample_id]] only
;   sample_rotate: sample 0 returns its previous colour rotated (g, b, r, a), others keep it    -- reads [[color(0)]] and [[sample_id]]

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx14.0.0"

define <4 x float> @sample_seed(i32 %s) {
  %first = icmp eq i32 %s, 0
  %c = select i1 %first, <4 x float> <float 0x3FE99999A0000000, float 0.0, float 0.0, float 1.0>, <4 x float> <float 0.0, float 0.0, float 0x3FE99999A0000000, float 1.0>
  ret <4 x float> %c
}

define <4 x float> @sample_rotate(<4 x float> %previous, i32 %s) {
  %first = icmp eq i32 %s, 0
  %rotated = shufflevector <4 x float> %previous, <4 x float> poison, <4 x i32> <i32 1, i32 2, i32 0, i32 3>
  %c = select i1 %first, <4 x float> %rotated, <4 x float> %previous
  ret <4 x float> %c
}

!llvm.module.flags = !{!20, !21}
!air.version = !{!22}
!air.language_version = !{!23}
!air.fragment = !{!0, !10}
!air.compile_options = !{!5}

!0 = !{ptr @sample_seed, !1, !3}
!1 = !{!2}
!2 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"result"}
!3 = !{!4}
!4 = !{i32 0, !"air.sample_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"sample"}
!10 = !{ptr @sample_rotate, !1, !13}
!13 = !{!14, !15}
!14 = !{i32 0, !"air.render_target", i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"previous"}
!15 = !{i32 1, !"air.sample_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"sample"}
!5 = !{!"air.compile.framebuffer_fetch_enable"}
!20 = !{i32 7, !"air.max_device_buffers", i32 31}
!21 = !{i32 7, !"air.max_constant_buffers", i32 31}
!22 = !{i32 2, i32 8, i32 0}
!23 = !{!"Metal", i32 3, i32 1, i32 0}
