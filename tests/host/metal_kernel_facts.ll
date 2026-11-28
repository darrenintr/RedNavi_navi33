; SPDX-License-Identifier: BSD-3-Clause
; An original, synthetic AIR compute kernel for metal_command_lifecycle_test --kernel-facts (NOT Apple compiler output; hand-written, compiled to bitcode on the host):
;
;   [[max_total_threads_per_threadgroup(4)]]
;   kernel void facts_probe(device uint *out [[buffer(0)]], uint tid [[thread_position_in_grid]]) {
;       threadgroup uint scratch[5];            // 20 bytes of static threadgroup memory: Metal reports 32 (rounded up to 16)
;       scratch[4] = 7;                         // every thread stores the same value
;       out[tid] = scratch[4] + tid;
;   }

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx14.0.0"

@facts_probe.scratch = internal addrspace(3) global [5 x i32] zeroinitializer, align 4

define void @facts_probe(ptr addrspace(1) nocapture align 4 %out, i32 %tid) {
entry:
  %slot = getelementptr inbounds [5 x i32], ptr addrspace(3) @facts_probe.scratch, i64 0, i64 4
  store i32 7, ptr addrspace(3) %slot, align 4
  %seven = load i32, ptr addrspace(3) %slot, align 4
  %v = add i32 %seven, %tid
  %index = zext i32 %tid to i64
  %p = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %index
  store i32 %v, ptr addrspace(1) %p, align 4
  ret void
}

!llvm.module.flags = !{!20, !21}
!air.version = !{!22}
!air.language_version = !{!23}
!air.kernel = !{!1}

!1 = !{ptr @facts_probe, !2, !3, !4}
!2 = !{}
!3 = !{!10, !11}
!4 = !{!"air.max_work_group_size", i32 4}
!10 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!11 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
!20 = !{i32 7, !"air.max_device_buffers", i32 31}
!21 = !{i32 7, !"air.max_constant_buffers", i32 31}
!22 = !{i32 2, i32 8, i32 0}
!23 = !{!"Metal", i32 3, i32 1, i32 0}
