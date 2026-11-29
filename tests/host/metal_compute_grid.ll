; SPDX-License-Identifier: BSD-3-Clause
; An original, synthetic AIR compute kernel for metal_command_lifecycle_test --compute-grid (NOT Apple compiler output; hand-written, compiled to bitcode on the host):
;   kernel void grid_stamp(device uint *out [[buffer(0)]], uint3 gid [[thread_position_in_grid]]) { out[gid.x + 8 * gid.y] = 100 * gid.y + gid.x + 1; }

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx14.0.0"

define void @grid_stamp(ptr addrspace(1) nocapture align 4 %out, <3 x i32> %gid) {
entry:
  %x = extractelement <3 x i32> %gid, i32 0
  %y = extractelement <3 x i32> %gid, i32 1
  %z = extractelement <3 x i32> %gid, i32 2
  %xOK = icmp ult i32 %x, 8
  %yOK = icmp ult i32 %y, 8
  %zOK = icmp eq i32 %z, 0
  %xyOK = and i1 %xOK, %yOK
  %valid = and i1 %xyOK, %zOK
  br i1 %valid, label %stamp, label %end
stamp:
  %row = mul i32 %y, 8
  %idx = add i32 %row, %x
  %h = mul i32 %y, 100
  %v0 = add i32 %h, %x
  %v = add i32 %v0, 1
  %p = getelementptr inbounds i32, ptr addrspace(1) %out, i32 %idx
  store i32 %v, ptr addrspace(1) %p, align 4
  br label %end
end:
  ret void
}

; Dispatch arguments written by a compute shader into an unmapped private buffer.
define void @indirect_counts(ptr addrspace(1) nocapture align 4 %out) {
entry:
  store i32 -1, ptr addrspace(1) %out, align 4
  %x = getelementptr i32, ptr addrspace(1) %out, i32 1
  %y = getelementptr i32, ptr addrspace(1) %out, i32 2
  %z = getelementptr i32, ptr addrspace(1) %out, i32 3
  store i32 2, ptr addrspace(1) %x, align 4
  store i32 3, ptr addrspace(1) %y, align 4
  store i32 2, ptr addrspace(1) %z, align 4
  ret void
}

; The first invocation records the grid dimensions exposed to Metal code.
define void @indirect_grid(ptr addrspace(1) nocapture align 4 %out, <3 x i32> %gid, <3 x i32> %grid, <3 x i32> %groups) {
entry:
  %x = extractelement <3 x i32> %gid, i32 0
  %y = extractelement <3 x i32> %gid, i32 1
  %z = extractelement <3 x i32> %gid, i32 2
  %xy = or i32 %x, %y
  %xyz = or i32 %xy, %z
  %origin = icmp eq i32 %xyz, 0
  br i1 %origin, label %write, label %end
write:
  %tx = extractelement <3 x i32> %grid, i32 0
  %ty = extractelement <3 x i32> %grid, i32 1
  %tz = extractelement <3 x i32> %grid, i32 2
  %nx = extractelement <3 x i32> %groups, i32 0
  %ny = extractelement <3 x i32> %groups, i32 1
  %nz = extractelement <3 x i32> %groups, i32 2
  %p1 = getelementptr i32, ptr addrspace(1) %out, i32 1
  %p2 = getelementptr i32, ptr addrspace(1) %out, i32 2
  %p3 = getelementptr i32, ptr addrspace(1) %out, i32 3
  %p4 = getelementptr i32, ptr addrspace(1) %out, i32 4
  %p5 = getelementptr i32, ptr addrspace(1) %out, i32 5
  store i32 %tx, ptr addrspace(1) %out, align 4
  store i32 %ty, ptr addrspace(1) %p1, align 4
  store i32 %tz, ptr addrspace(1) %p2, align 4
  store i32 %nx, ptr addrspace(1) %p3, align 4
  store i32 %ny, ptr addrspace(1) %p4, align 4
  store i32 %nz, ptr addrspace(1) %p5, align 4
  br label %end
end:
  ret void
}

!llvm.module.flags = !{!20, !21}
!air.version = !{!22}
!air.language_version = !{!23}
!air.kernel = !{!1, !4, !6}

!1 = !{ptr @grid_stamp, !2, !3}
!2 = !{}
!3 = !{!10, !11}
!4 = !{ptr @indirect_counts, !2, !5}
!5 = !{!10}
!6 = !{ptr @indirect_grid, !2, !7}
!7 = !{!10, !11, !12, !13}
!10 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!11 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"gid"}
!12 = !{i32 2, !"air.threads_per_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"grid"}
!13 = !{i32 3, !"air.threadgroups_per_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"groups"}
!20 = !{i32 7, !"air.max_device_buffers", i32 31}
!21 = !{i32 7, !"air.max_constant_buffers", i32 31}
!22 = !{i32 2, i32 8, i32 0}
!23 = !{!"Metal", i32 3, i32 1, i32 0}
