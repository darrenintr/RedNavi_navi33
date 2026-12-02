; SPDX-License-Identifier: BSD-3-Clause
; Synthetic AIR for a kernel calling a visible function supplied by its pipeline descriptor.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx14.0.0"

define void @linked_kernel(ptr addrspace(1) nocapture align 4 %out) {
  %result = call i32 @callback.MTL_VISIBLE_FN_REF(i32 4)
  store i32 %result, ptr addrspace(1) %out, align 4
  ret void
}

declare i32 @callback.MTL_VISIBLE_FN_REF(i32) section "air.externally_defined"

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}
!air.visible_function_references = !{!5}
!0 = !{i32 2, i32 8, i32 0}
!1 = !{!"Metal", i32 3, i32 1, i32 0}
!2 = !{ptr @linked_kernel, !3, !4}
!3 = !{}
!4 = !{!6}
!5 = !{!"air.visible_function_reference", ptr @callback.MTL_VISIBLE_FN_REF, !"callback"}
!6 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
