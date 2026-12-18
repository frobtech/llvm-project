; RUN: llc -mtriple=aarch64-linux-gnu -relocation-model=pic < %s | FileCheck %s
; RUN: llc -mtriple=aarch64-linux-gnu -relocation-model=pic -data-sections < %s | FileCheck %s

; Globals in custom sections under DLS. A non-constant global in a custom
; section whose name is not reserved is DLS, and the section gets SHF_DLS.
; Constants are never DLS, with or without relocations, so a section of
; constants keeps its ordinary flags. Names starting with "." and LLVM's
; instrumentation sections keep their ordinary flags and direct access,
; except for names that start with the DLS section names themselves.

@mut = internal global i32 42, section "my_mut", align 4
@mut_bss = internal global i32 0, section "my_mut", align 4
@desc_rel = internal constant ptr @mut, section "my_descs", align 8
@desc_end = internal constant ptr null, section "my_descs", align 8
@ro_tbl = internal constant i32 7, section "my_ro", align 4
@no_dls = internal global i32 43, section "my_no_dls", align 4 #0
@sys_data = internal global i32 44, section ".data.sys", align 4
@dot_dlsdata = internal global i32 45, section ".dlsdata.manual", align 4
@dot_dlsbss = internal global i32 0, section ".dlsbss.manual", align 4
@init = internal global ptr null, section ".init_array", align 8
@prf_cnts = internal global i64 0, section "__llvm_prf_cnts", align 8
@offload = internal global i64 0, section "llvm_offload_entries", align 8
@pragma_bss = internal global i32 0, align 4 #1
@pragma_dot = internal global i32 1, align 4 #2
@pragma_relro_mut = internal global i32 2, align 4 #3
@ext_custom = external hidden global i32, section "my_mut"
@ext_sys = external hidden global i32, section ".data.sys"
@__start_my_mut = external hidden global i8

; CHECK-LABEL: get_mut:
; CHECK:       .Ldls_got_page[[MP:[0-9_]+]]:
; CHECK-NEXT:  adrp x8, :got:mut
; CHECK-NEXT:  .Ldls_got_load[[ML:[0-9_]+]]:
; CHECK-NEXT:  ldr x8, [x8, :dls_got_lo12:.Ldls_got_page[[MP]]]
; CHECK-NEXT:  ldr w0, [x8, :dls_lo12:.Ldls_got_load[[ML]]]
define i32 @get_mut() {
  %v = load i32, ptr @mut, align 4
  ret i32 %v
}

; CHECK-LABEL: get_mut_bss:
; CHECK:       adrp x8, :got:mut_bss
define i32 @get_mut_bss() {
  %v = load i32, ptr @mut_bss, align 4
  ret i32 %v
}

; A table of constants where some entries need relocations and some do not:
; neither kind is DLS, so both are reached directly and can share a section.
; CHECK-LABEL: get_desc_rel:
; CHECK:       adrp x0, desc_rel
; CHECK-NEXT:  add x0, x0, :lo12:desc_rel
define ptr @get_desc_rel() {
  ret ptr @desc_rel
}

; CHECK-LABEL: get_desc_end:
; CHECK:       adrp x0, desc_end
; CHECK-NEXT:  add x0, x0, :lo12:desc_end
define ptr @get_desc_end() {
  ret ptr @desc_end
}

; CHECK-LABEL: get_ro_tbl:
; CHECK:       adrp x8, ro_tbl
; CHECK-NEXT:  ldr w0, [x8, :lo12:ro_tbl]
define i32 @get_ro_tbl() {
  %v = load i32, ptr @ro_tbl, align 4
  ret i32 %v
}

; CHECK-LABEL: get_no_dls:
; CHECK:       adrp x8, no_dls
define i32 @get_no_dls() {
  %v = load i32, ptr @no_dls, align 4
  ret i32 %v
}

; CHECK-LABEL: get_sys_data:
; CHECK:       adrp x8, sys_data
define i32 @get_sys_data() {
  %v = load i32, ptr @sys_data, align 4
  ret i32 %v
}

; CHECK-LABEL: get_init:
; CHECK:       adrp x8, init
define ptr @get_init() {
  %v = load ptr, ptr @init, align 8
  ret ptr %v
}

; CHECK-LABEL: get_prf_cnts:
; CHECK:       adrp x8, prf_cnts
define i64 @get_prf_cnts() {
  %v = load i64, ptr @prf_cnts, align 8
  ret i64 %v
}

; CHECK-LABEL: get_offload:
; CHECK:       adrp x8, offload
define i64 @get_offload() {
  %v = load i64, ptr @offload, align 8
  ret i64 %v
}

; CHECK-LABEL: get_pragma_bss:
; CHECK:       adrp x8, :got:pragma_bss
define i32 @get_pragma_bss() {
  %v = load i32, ptr @pragma_bss, align 4
  ret i32 %v
}

; CHECK-LABEL: get_pragma_dot:
; CHECK:       adrp x8, pragma_dot
define i32 @get_pragma_dot() {
  %v = load i32, ptr @pragma_dot, align 4
  ret i32 %v
}

; A relro-section pragma does not apply to a writable global, so it is an
; ordinary DLS global in .dlsdata.
; CHECK-LABEL: get_pragma_relro_mut:
; CHECK:       adrp x8, :got:pragma_relro_mut
define i32 @get_pragma_relro_mut() {
  %v = load i32, ptr @pragma_relro_mut, align 4
  ret i32 %v
}

; CHECK-LABEL: get_ext_custom:
; CHECK:       adrp x8, :got:ext_custom
define i32 @get_ext_custom() {
  %v = load i32, ptr @ext_custom, align 4
  ret i32 %v
}

; CHECK-LABEL: get_ext_sys:
; CHECK:       adrp x8, ext_sys
define i32 @get_ext_sys() {
  %v = load i32, ptr @ext_sys, align 4
  ret i32 %v
}

; CHECK-LABEL: get_start:
; CHECK:       .Ldls_got_page[[SP:[0-9_]+]]:
; CHECK-NEXT:  adrp x0, :got:__start_my_mut
; CHECK-NEXT:  .Ldls_got_load[[SL:[0-9_]+]]:
; CHECK-NEXT:  ldr x0, [x0, :dls_got_lo12:.Ldls_got_page[[SP]]]
; CHECK-NEXT:  add x0, x0, :dls_lo12:.Ldls_got_load[[SL]]
define ptr @get_start() {
  ret ptr @__start_my_mut
}

; CHECK-DAG: .section my_mut,"awD",@progbits
; CHECK-DAG: .section my_descs,"aw",@progbits
; CHECK-DAG: .section my_ro,"a",@progbits
; CHECK-DAG: .section llvm_offload_entries,"aw",@progbits
; CHECK-DAG: .section my_no_dls,"aw",@progbits
; CHECK-DAG: .section .data.sys,"aw",@progbits
; CHECK-DAG: .section .dlsdata.manual,"awD",@progbits
; CHECK-DAG: .section .dlsbss.manual,"awD",@nobits
; CHECK-DAG: .section .init_array,"aw",@init_array
; CHECK-DAG: .section __llvm_prf_cnts,"aw",@progbits
; CHECK-DAG: .section my_bss,"awD",@nobits
; CHECK-DAG: .section .my_data,"aw",@progbits
; CHECK-NOT: my_relro
; CHECK-NOT: my_descs,"a{{w?}}D"

attributes #0 = { "no-dls" }
attributes #1 = { "bss-section"="my_bss" }
attributes #2 = { "data-section"=".my_data" }
attributes #3 = { "relro-section"="my_relro" }

!llvm.module.flags = !{!0, !1}
!0 = !{i32 8, !"PIC Level", i32 2}
!1 = !{i32 1, !"dls", i32 1}
