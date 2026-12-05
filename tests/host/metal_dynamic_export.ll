; SPDX-License-Identifier: BSD-3-Clause
target datalayout = "e-p:64:64:64-i1:8:8-i8:8-i16:16-i32:32-i64:64-v16:16-v24:32-v32:32-v48:64-v64:64-v96:128-v128:128-v192:256-v256:256-v512:512-v1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx14.0.0"

@dyl_offset = addrspace(2) constant i32 3, align 4

define i32 @dyl_scale(i32 %value) {
  %scaled = mul i32 %value, 2
  ret i32 %scaled
}

!air.version = !{!0}
!air.language_version = !{!1}
!0 = !{i32 2, i32 8, i32 0}
!1 = !{!"Metal", i32 3, i32 1, i32 0}
