; RUN: llc -mtriple=x86_64-unknown-linux-gnu -relocation-model=pic < %s | FileCheck %s --check-prefix=PIC
; RUN: llc -mtriple=x86_64-unknown-linux-gnu -relocation-model=pic -data-sections < %s | FileCheck %s --check-prefix=DATASEC
; RUN: llc -mtriple=x86_64-unknown-linux-gnu -relocation-model=static < %s | FileCheck %s --check-prefix=STATIC

@g_init = hidden global i32 42, align 4
@g_zero = hidden global i32 0, align 4
@g_nodls = hidden global i32 7, align 4 #0
@g_const = hidden constant i32 99, align 4
@g_ext_hidden = external hidden global i32
@__dso_handle = external dso_local global i8

attributes #0 = { "no-dls" }

define i32 @load_dls() {
; PIC-LABEL: load_dls:
; PIC-DAG:   movq g_init@GOTPCREL(%rip), %r
; PIC-DAG:   movq g_zero@GOTPCREL(%rip), %r
; PIC-DAG:   movq g_ext_hidden@GOTPCREL(%rip), %r
; PIC:       retq
; STATIC-LABEL: load_dls:
; STATIC-NOT: GOTPCREL
; STATIC:     retq
  %a = load i32, ptr @g_init, align 4
  %b = load i32, ptr @g_zero, align 4
  %c = load i32, ptr @g_ext_hidden, align 4
  %ab = add i32 %a, %b
  %abc = add i32 %ab, %c
  ret i32 %abc
}

define i32 @load_non_dls() {
; PIC-LABEL: load_non_dls:
; PIC:       movl g_nodls(%rip), %eax
; PIC:       addl g_const(%rip), %eax
  %a = load i32, ptr @g_nodls, align 4
  %b = load i32, ptr @g_const, align 4
  %ab = add i32 %a, %b
  ret i32 %ab
}

define ptr @get_dso_handle() {
; PIC-LABEL: get_dso_handle:
; PIC:       leaq __dso_handle(%rip), %rax
  ret ptr @__dso_handle
}

; PIC: .section .dlsdata,"awD",@progbits
; PIC: g_init:
; PIC: .section .dlsbss,"awD",@nobits
; PIC: g_zero:
; PIC: .data
; PIC: g_nodls:
; PIC: .section .rodata,"a",@progbits
; PIC: g_const:

; DATASEC: .section .dlsdata.g_init,"awD",@progbits
; DATASEC: .section .dlsbss.g_zero,"awD",@nobits

; STATIC-NOT: .dlsdata
; STATIC-NOT: .dlsbss

!llvm.module.flags = !{!0}
!0 = !{i32 1, !"dls", i32 1}
