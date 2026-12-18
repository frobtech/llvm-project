; RUN: llc -mtriple=x86_64-unknown-linux-gnu -relocation-model=pic < %s | FileCheck %s

@g_custom_rw = hidden global i32 1, section "my_data", align 4
@g_custom_bss = hidden global i32 0, section "my_bss", align 4
@g_custom_ro = hidden constant i32 2, section "my_ro", align 4
@g_custom_nodls = hidden global i32 3, section "my_nodls", align 4 #0
@g_dot_reserved = hidden global i32 4, section ".custom_data", align 4
@g_dlsdata_explicit = hidden global i32 5, section ".dlsdata.manual", align 4
@g_dlsbss_explicit = hidden global i32 0, section ".dlsbss.manual", align 4
@g_llvm_meta = hidden global i32 6, section "llvm_offload_entries", align 4
@__start_my_data = external hidden global i8

attributes #0 = { "no-dls" }

define ptr @get_start() {
; CHECK-LABEL: get_start:
; CHECK:       movq __start_my_data@GOTPCREL(%rip), %rax
  ret ptr @__start_my_data
}

define i32 @read_custom() {
; CHECK-LABEL: read_custom:
; CHECK-DAG:   movq g_custom_rw@GOTPCREL(%rip), %r
; CHECK-DAG:   movq g_dlsdata_explicit@GOTPCREL(%rip), %r
; CHECK-DAG:   g_custom_nodls(%rip)
; CHECK-DAG:   g_dot_reserved(%rip)
; CHECK-DAG:   g_llvm_meta(%rip)
  %a = load i32, ptr @g_custom_rw, align 4
  %b = load i32, ptr @g_dlsdata_explicit, align 4
  %c = load i32, ptr @g_custom_nodls, align 4
  %d = load i32, ptr @g_dot_reserved, align 4
  %e = load i32, ptr @g_llvm_meta, align 4
  %s1 = add i32 %a, %b
  %s2 = add i32 %c, %d
  %s3 = add i32 %s1, %s2
  %s4 = add i32 %s3, %e
  ret i32 %s4
}

; CHECK: .section my_data,"awD",@progbits
; CHECK: g_custom_rw:
; CHECK: .section my_bss,"awD",@progbits
; CHECK: g_custom_bss:
; CHECK: .section my_ro,"a",@progbits
; CHECK: g_custom_ro:
; CHECK: .section my_nodls,"aw",@progbits
; CHECK: g_custom_nodls:
; CHECK: .section .custom_data,"aw",@progbits
; CHECK: g_dot_reserved:
; CHECK: .section .dlsdata.manual,"awD",@progbits
; CHECK: g_dlsdata_explicit:
; CHECK: .section .dlsbss.manual,"awD",@nobits
; CHECK: g_dlsbss_explicit:
; CHECK: .section llvm_offload_entries,"aw",@progbits
; CHECK: g_llvm_meta:

!llvm.module.flags = !{!0}
!0 = !{i32 1, !"dls", i32 1}
