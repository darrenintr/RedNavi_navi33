; SPDX-License-Identifier: BSD-3-Clause
; Two visible AIR definitions linked into a separate module under the same alias in turn.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx14.0.0"

define i32 @linked_add(i32 %value) {
  %result = add i32 %value, 3
  ret i32 %result
}

define i32 @linked_multiply(i32 %value) {
  %result = mul i32 %value, 3
  ret i32 %result
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.visible = !{!2, !3}
!0 = !{i32 2, i32 8, i32 0}
!1 = !{!"Metal", i32 3, i32 1, i32 0}
!2 = !{ptr @linked_add, !4, !5}
!3 = !{ptr @linked_multiply, !4, !5}
!4 = !{!6}
!5 = !{!7}
!6 = !{!"air.visible_output", !"air.arg_type_name", !"uint"}
!7 = !{i32 0, !"air.visible_input", !"air.arg_type_name", !"uint", !"air.arg_name", !"value"}
