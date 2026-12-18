; RUN: llc -mtriple=x86_64-unknown-linux-gnu -relocation-model=pic < %s | FileCheck %s --check-prefixes=CHECK,NODATASEC
; RUN: llc -mtriple=x86_64-unknown-linux-gnu -relocation-model=pic -data-sections < %s | FileCheck %s --check-prefixes=CHECK,DATASEC
; RUN: llc -mtriple=x86_64-unknown-linux-gnu -relocation-model=pic -code-model=large < %s | FileCheck %s --check-prefix=LARGE
; RUN: llc -mtriple=i686-unknown-linux-gnu -relocation-model=pic < %s | FileCheck %s --check-prefix=I686
; RUN: llc -mtriple=x86_64-unknown-linux-gnu -relocation-model=static < %s | FileCheck %s --check-prefix=STATIC
; RUN: sed 's/!"PIE Level", i32 0/!"PIE Level", i32 2/' %s | llc -mtriple=x86_64-unknown-linux-gnu -relocation-model=pic | FileCheck %s --check-prefix=PIEDLS
; RUN: sed 's/!"PIE Level", i32 0/!"PIE Level", i32 2/; /!"dls"/d; s/!{!0, !1, !2}/!{!0, !1}/' %s | llc -mtriple=x86_64-unknown-linux-gnu -relocation-model=pic | FileCheck %s --check-prefix=PIE

$g_comdat = comdat any

@g_data = dso_local global i32 42, align 4
@g_bss = internal global i32 0, align 4
@g_hidden = hidden global i32 7, align 4
@g_protected = protected global i32 11, align 4
@g_comdat = linkonce_odr hidden global i32 21, comdat, align 4
@g_common = common hidden global i32 0, align 4
@g_ro_pragma_mut = internal global i32 31, align 4 #1
@g_data_pragma = internal global i32 32, align 4 #2
@g_const = internal constant i32 99, align 4
@g_ext_const = external dso_local hidden constant i32, align 4
@g_optout = internal global i32 13, align 4 #0
@g_explicit = dso_local global i32 55, section ".custom_data", align 4
@g_explicit_dlsdata = dso_local global i32 56, section ".dlsdata.manual", align 4
@g_ext_hidden = external dso_local hidden global i32, align 4
@g_avail_ext = available_externally dso_local hidden global i32 0, align 4
@g_ext_optout = external dso_local hidden global i32, align 4 #0
@__dso_handle = hidden global ptr @__dso_handle, align 8
@__start_mysec = external hidden global i8
@g_alias = hidden alias i32, ptr @g_hidden

define ptr @read_reserved() {
; CHECK-LABEL: read_reserved:
; CHECK-NOT:   __dso_handle@GOTPCREL
; CHECK:       leaq __dso_handle(%rip), %rax
  ret ptr @__dso_handle
}

; A __start_ symbol may bound a custom section of DLS globals, in which case
; it is a DLS symbol and must be reached through the GOT.
define ptr @read_start() {
; CHECK-LABEL: read_start:
; CHECK:       movq __start_mysec@GOTPCREL(%rip), %rax
  ret ptr @__start_mysec
}

define i32 @read_all() {
; CHECK-LABEL: read_all:
; CHECK-DAG:   movq g_data@GOTPCREL(%rip), %r{{[a-z0-9]+}}
; CHECK-DAG:   movq g_bss@GOTPCREL(%rip), %r{{[a-z0-9]+}}
; CHECK-DAG:   movq g_hidden@GOTPCREL(%rip), %r{{[a-z0-9]+}}
; CHECK-DAG:   movq g_protected@GOTPCREL(%rip), %r{{[a-z0-9]+}}
; CHECK-DAG:   movq g_comdat@GOTPCREL(%rip), %r{{[a-z0-9]+}}
; CHECK-DAG:   movq g_common@GOTPCREL(%rip), %r{{[a-z0-9]+}}
; CHECK-DAG:   movq g_ro_pragma_mut@GOTPCREL(%rip), %r{{[a-z0-9]+}}
; CHECK-DAG:   movq g_ext_const@GOTPCREL(%rip), %r{{[a-z0-9]+}}
; CHECK-DAG:   movq g_ext_hidden@GOTPCREL(%rip), %r{{[a-z0-9]+}}
; CHECK-DAG:   movq g_avail_ext@GOTPCREL(%rip), %r{{[a-z0-9]+}}
; CHECK-DAG:   movq g_alias@GOTPCREL(%rip), %r{{[a-z0-9]+}}
; CHECK-DAG:   g_const(%rip)
; CHECK-DAG:   g_optout(%rip)
; CHECK-DAG:   g_data_pragma(%rip)
; CHECK-DAG:   .Lg_explicit$local(%rip)
; CHECK-DAG:   movq g_explicit_dlsdata@GOTPCREL(%rip), %r{{[a-z0-9]+}}
; CHECK-DAG:   g_ext_optout(%rip)
;
; I686-LABEL: read_all:
; I686-DAG:   g_data@GOT(
; I686-DAG:   g_bss@GOT(
; I686-DAG:   g_hidden@GOT(
; I686-DAG:   g_common@GOT(
; I686-DAG:   g_ext_const@GOT(
; I686-DAG:   g_optout@GOTOFF(
;
; STATIC-LABEL: read_all:
; STATIC-NOT: @GOTPCREL
;
; The dls module flag selects DLS for PIE code too.
; PIEDLS-LABEL: read_all:
; PIEDLS:      movq g_hidden@GOTPCREL(%rip)
;
; PIE-LABEL: read_all:
; PIE-NOT:   @GOTPCREL
; PIE:       g_hidden(%rip)
  %1 = load i32, ptr @g_data, align 4
  %2 = load i32, ptr @g_bss, align 4
  %3 = load i32, ptr @g_hidden, align 4
  %p = load i32, ptr @g_protected, align 4
  %cd = load i32, ptr @g_comdat, align 4
  %cm = load i32, ptr @g_common, align 4
  %rp = load i32, ptr @g_ro_pragma_mut, align 4
  %dp = load i32, ptr @g_data_pragma, align 4
  %4 = load i32, ptr @g_const, align 4
  %ec = load volatile i32, ptr @g_ext_const, align 4
  %5 = load i32, ptr @g_optout, align 4
  %6 = load i32, ptr @g_explicit, align 4
  %er = load i32, ptr @g_explicit_dlsdata, align 4
  %7 = load volatile i32, ptr @g_ext_hidden, align 4
  %8 = load volatile i32, ptr @g_avail_ext, align 4
  %9 = load i32, ptr @g_ext_optout, align 4
  %al = load volatile i32, ptr @g_alias, align 4
  %s1 = add i32 %1, %2
  %s2 = add i32 %s1, %3
  %s3 = add i32 %s2, %p
  %s4 = add i32 %s3, %cd
  %s5 = add i32 %s4, %cm
  %s6 = add i32 %s5, %rp
  %s7 = add i32 %s6, %dp
  %s8 = add i32 %s7, %4
  %s9 = add i32 %s8, %ec
  %s10 = add i32 %s9, %5
  %s11 = add i32 %s10, %6
  %s12 = add i32 %s11, %er
  %s13 = add i32 %s12, %7
  %s14 = add i32 %s13, %8
  %s15 = add i32 %s14, %9
  %s16 = add i32 %s15, %al
  ret i32 %s16
}

; NODATASEC: .section .dlsdata,"awD",@progbits
; NODATASEC: g_data:
; NODATASEC: .section .dlsbss,"awD",@nobits
; NODATASEC: g_bss:
; NODATASEC: .section .dlsdata,"awD",@progbits
; NODATASEC: g_hidden:
; NODATASEC: g_protected:
; NODATASEC: .section .dlsdata.g_comdat,"awDG",@progbits,g_comdat,comdat
; NODATASEC: .comm g_common,4,4
; NODATASEC: .section .dlsdata,"awD",@progbits
; NODATASEC: g_ro_pragma_mut:
; NODATASEC: .section .my_data,"aw",@progbits
; NODATASEC: g_data_pragma:
; NODATASEC: .data
; NODATASEC: g_optout:
; NODATASEC: .section .custom_data,"aw",@progbits
; NODATASEC: g_explicit:
; NODATASEC: .section .dlsdata.manual,"awD",@progbits
; NODATASEC: g_explicit_dlsdata:
; NODATASEC: .data
; NODATASEC: __dso_handle:

; DATASEC: .section .dlsdata.g_data,"awD",@progbits
; DATASEC: .section .dlsbss.g_bss,"awD",@nobits
; DATASEC: .section .dlsdata.g_hidden,"awD",@progbits
; DATASEC: .section .dlsdata.g_protected,"awD",@progbits
; DATASEC: .section .dlsdata.g_comdat,"awDG",@progbits,g_comdat,comdat
; DATASEC: .section .dlsdata.g_ro_pragma_mut,"awD",@progbits
; DATASEC: .section .my_data,"aw",@progbits
; DATASEC: .section .data.g_optout,"aw",@progbits
; DATASEC: .section .custom_data,"aw",@progbits
; DATASEC: .section .dlsdata.manual,"awD",@progbits
; DATASEC: .section .data.__dso_handle,"aw",@progbits

; LARGE-NOT: .ldata
; LARGE-NOT: .lbss
; LARGE: movabsq $g_data@GOT, %r{{[a-z0-9]+}}
; LARGE: .section .dlsdata,"awD",@progbits

; STATIC-NOT: ,"awD"
; STATIC-NOT: @GOTPCREL
; STATIC: movl g_data(%rip), %eax
; STATIC: .section .dlsdata.manual,"aw",@progbits

; PIE-NOT: ,"awD"
; PIE: .section .dlsdata.manual,"aw",@progbits

; PIEDLS: .section .dlsdata,"awD",@progbits

attributes #0 = { "no-dls" }
attributes #1 = { "rodata-section"=".my_rodata" }
attributes #2 = { "data-section"=".my_data" }

!llvm.module.flags = !{!0, !1, !2}
!0 = !{i32 8, !"PIC Level", i32 2}
!1 = !{i32 7, !"PIE Level", i32 0}
!2 = !{i32 1, !"dls", i32 1}
