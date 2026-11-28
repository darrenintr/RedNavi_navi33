; SPDX-License-Identifier: BSD-3-Clause
; An original AIR kernel for the inline-argument-buffer layout test (metal_command_lifecycle_test --inline-air).
; It is compiled to bitcode on the host. Its metadata gives the argument-buffer layout; the translated kernel is also executed on the SwiftShader CPU ICD (--inline-execute), never on a GPU.
;
;   struct alignas(16) Args { uint x [[id(5)]]; alignas(16) uint arr[2] [[id(20)]]; };
;       // x at 0, arr at 16 and 20, 32 bytes, 16-byte aligned. The padding comes from the explicit alignas of the struct and of arr;
;       // an argument ID is a name, never an offset (ids 5 and 20 say nothing about byte 5 or 20).
;   kernel void inline_probe(constant Args &a [[buffer(0)]], device uint *out [[buffer(1)]]);

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx14.0.0"

define void @inline_probe(ptr addrspace(2) nocapture readonly align 16 dereferenceable(32) %a, ptr addrspace(1) nocapture align 4 dereferenceable(4) %out) {
entry:
  %x = load i32, ptr addrspace(2) %a, align 16
  %p1 = getelementptr inbounds i8, ptr addrspace(2) %a, i64 16
  %y = load i32, ptr addrspace(2) %p1, align 16
  %p2 = getelementptr inbounds i8, ptr addrspace(2) %a, i64 20
  %z = load i32, ptr addrspace(2) %p2, align 4
  %s = add i32 %x, %y
  %t = add i32 %s, %z
  store i32 %t, ptr addrspace(1) %out, align 4
  ret void
}

define void @mixed_probe(ptr addrspace(2) nocapture readonly align 8 dereferenceable(16) %a) {
entry:
  ret void
}

!llvm.module.flags = !{!20, !21}
!air.version = !{!22}
!air.language_version = !{!23}
!air.kernel = !{!1, !30}

!1 = !{ptr @inline_probe, !2, !3}
!2 = !{}
!3 = !{!4, !10}
!4 = !{i32 0, !"air.indirect_buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.struct_type_info", !5, !"air.arg_type_size", i32 32, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"Args", !"air.arg_name", !"a"}
!5 = !{i32 0, i32 4, i32 0, !"uint", !"x", !"air.indirect_argument", !6, i32 16, i32 4, i32 2, !"uint", !"arr", !"air.indirect_argument", !7}
!6 = !{i32 0, !"air.indirect_constant", !"air.location_index", i32 5, i32 1}
!7 = !{i32 1, !"air.indirect_constant", !"air.location_index", i32 20, i32 1}
!10 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!20 = !{i32 7, !"air.max_device_buffers", i32 31}
!21 = !{i32 7, !"air.max_constant_buffers", i32 31}
!22 = !{i32 2, i32 8, i32 0}
!23 = !{!"Metal", i32 3, i32 1, i32 0}

; mixed_probe: slot 0 is an argument buffer holding a constant (id 5, offset 0) and a pointer (id 6, offset 8): not inline-only.
!30 = !{ptr @mixed_probe, !2, !31}
!31 = !{!32}
!32 = !{i32 0, !"air.indirect_buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.struct_type_info", !33, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"Mixed", !"air.arg_name", !"a"}
!33 = !{i32 0, i32 4, i32 0, !"uint", !"x", !"air.indirect_argument", !6, i32 8, i32 8, i32 0, !"device uint*", !"p", !"air.indirect_argument", !34}
!34 = !{i32 1, !"air.buffer", !"air.location_index", i32 6, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"p"}
