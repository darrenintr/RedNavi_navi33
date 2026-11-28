; SPDX-License-Identifier: BSD-3-Clause
; An original, synthetic AIR compute kernel for metal_command_lifecycle_test --compute-grid (NOT Apple compiler output; hand-written, compiled to bitcode on the host):
;   kernel void grid_stamp(device uint *out [[buffer(0)]], uint3 gid [[thread_position_in_grid]]) { out[gid.x + 8 * gid.y] = 100 * gid.y + gid.x + 1; }

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx14.0.0"

define void @grid_stamp(ptr addrspace(1) nocapture align 4 %out, <3 x i32> %gid) {
entry:
  %x = extractelement <3 x i32> %gid, i32 0
  %y = extractelement <3 x i32> %gid, i32 1
  %row = mul i32 %y, 8
  %idx = add i32 %row, %x
  %h = mul i32 %y, 100
  %v0 = add i32 %h, %x
  %v = add i32 %v0, 1
  %p = getelementptr inbounds i32, ptr addrspace(1) %out, i32 %idx
  store i32 %v, ptr addrspace(1) %p, align 4
  ret void
}

!llvm.module.flags = !{!20, !21}
!air.version = !{!22}
!air.language_version = !{!23}
!air.kernel = !{!1}

!1 = !{ptr @grid_stamp, !2, !3}
!2 = !{}
!3 = !{!10, !11}
!10 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!11 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"gid"}
!20 = !{i32 7, !"air.max_device_buffers", i32 31}
!21 = !{i32 7, !"air.max_constant_buffers", i32 31}
!22 = !{i32 2, i32 8, i32 0}
!23 = !{!"Metal", i32 3, i32 1, i32 0}
