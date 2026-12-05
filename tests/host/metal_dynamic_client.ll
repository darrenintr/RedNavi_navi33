; SPDX-License-Identifier: BSD-3-Clause
target datalayout = "e-p:64:64:64-i1:8:8-i8:8-i16:16-i32:32-i64:64-v16:16-v24:32-v32:32-v48:64-v64:64-v96:128-v128:128-v192:256-v256:256-v512:512-v1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx14.0.0"

@dyl_offset = external addrspace(2) constant i32
@air.dyld_flat_table = hidden global [2 x ptr] [ptr @dyl_scale, ptr addrspacecast (ptr addrspace(2) @dyl_offset to ptr)], section "air.dyld_flat_table"

declare i32 @dyl_scale(i32)

define void @dynamic_client(ptr addrspace(1) %output) {
  %scaled = call i32 @dyl_scale(i32 2)
  %offset = load i32, ptr addrspace(2) @dyl_offset, align 4
  %result = add i32 %scaled, %offset
  store i32 %result, ptr addrspace(1) %output, align 4
  ret void
}

define <4 x float> @dynamic_color() {
  %scaled = call i32 @dyl_scale(i32 2)
  %offset = load i32, ptr addrspace(2) @dyl_offset, align 4
  %result = add i32 %scaled, %offset
  %red = icmp eq i32 %result, 7
  %color = select i1 %red, <4 x float> <float 1.0, float 0.0, float 0.0, float 1.0>, <4 x float> <float 0.0, float 0.0, float 1.0, float 1.0>
  ret <4 x float> %color
}

define <4 x float> @dynamic_vertex(i32 %n) {
  %scaled = call i32 @dyl_scale(i32 2)
  %normal = icmp eq i32 %scaled, 4
  %x1 = icmp eq i32 %n, 1
  %y1 = icmp eq i32 %n, 2
  %x = select i1 %x1, float 1.0, float -1.0
  %y = select i1 %y1, float 1.0, float -1.0
  %p = insertelement <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, float %x, i32 0
  %q = insertelement <4 x float> %p, float %y, i32 1
  %r = select i1 %normal, <4 x float> %q, <4 x float> <float 1.0, float 1.0, float 0.0, float 1.0>
  ret <4 x float> %r
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}
!air.fragment = !{!6}
!air.vertex = !{!9}
!0 = !{i32 2, i32 8, i32 0}
!1 = !{!"Metal", i32 3, i32 1, i32 0}
!2 = !{ptr @dynamic_client, !3, !4}
!3 = !{}
!4 = !{!5}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"output"}
!6 = !{ptr @dynamic_color, !7, !3}
!7 = !{!8}
!8 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"result"}
!9 = !{ptr @dynamic_vertex, !10, !12}
!10 = !{!11}
!11 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!12 = !{!13}
!13 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"n"}
