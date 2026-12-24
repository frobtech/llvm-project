; RUN: llc -mtriple=aarch64-unknown-linux-gnu -relocation-model=pic -O3 < %s | FileCheck %s --check-prefixes=CHECK,NODATASEC
; RUN: llc -mtriple=aarch64-unknown-linux-gnu -relocation-model=pic -global-isel < %s | FileCheck %s --check-prefixes=CHECK,NODATASEC
; RUN: llc -mtriple=aarch64-unknown-linux-gnu -relocation-model=pic -data-sections -O3 < %s | FileCheck %s --check-prefixes=CHECK,DATASEC
; RUN: llc -mtriple=aarch64-unknown-linux-gnu -relocation-model=static < %s | FileCheck %s --check-prefix=STATIC
; RUN: sed 's/!"PIE Level", i32 0/!"PIE Level", i32 2/' %s | llc -mtriple=aarch64-unknown-linux-gnu -relocation-model=pic | FileCheck %s --check-prefix=PIEDLS
; RUN: sed 's/!"PIE Level", i32 0/!"PIE Level", i32 2/; /!"dls"/d; s/!{!0, !1, !2}/!{!0, !1}/' %s | llc -mtriple=aarch64-unknown-linux-gnu -relocation-model=pic | FileCheck %s --check-prefix=PIE

@g_data = dso_local global i32 42, align 4
@g_bss = internal global i32 0, align 4
@g_priv = private global i32 19, align 4
@g_hidden = hidden global i32 7, align 4
@g_common = common hidden global i32 0, align 4
@g_const = internal constant i32 99, align 4
@g_ext_const = external dso_local hidden constant i32, align 4
@g_optout1 = internal global i32 13, align 4 #0
@g_optout2 = internal global i32 17, align 4 #0
@g_mte = dso_local global i32 77, sanitize_memtag, align 16
@g_explicit = dso_local global i32 55, section ".custom_data", align 4
@g_tls = thread_local global i32 3, align 4
@g_ext_hidden = external dso_local hidden global i32, align 4
@g_avail_ext = available_externally dso_local hidden global i32 0, align 4
@g_ext_optout = external dso_local hidden global i32, align 4 #0

define i32 @read_all() {
; CHECK-LABEL: read_all:
; CHECK-DAG:   adrp x{{[0-9]+}}, :got:g_data
; CHECK-DAG:   ldr  x{{[0-9]+}}, [x{{[0-9]+}}, :got_lo12:g_data]
; CHECK-DAG:   adrp x{{[0-9]+}}, :got:g_bss
; CHECK-DAG:   ldr  x{{[0-9]+}}, [x{{[0-9]+}}, :got_lo12:g_bss]
; CHECK-DAG:   adrp x{{[0-9]+}}, :got:.Lg_priv
; CHECK-DAG:   ldr  x{{[0-9]+}}, [x{{[0-9]+}}, :got_lo12:.Lg_priv]
; CHECK-DAG:   adrp x{{[0-9]+}}, :got:g_hidden
; CHECK-DAG:   ldr  x{{[0-9]+}}, [x{{[0-9]+}}, :got_lo12:g_hidden]
; CHECK-DAG:   adrp x{{[0-9]+}}, :got:g_common
; CHECK-DAG:   ldr  x{{[0-9]+}}, [x{{[0-9]+}}, :got_lo12:g_common]
; CHECK-DAG:   adrp x{{[0-9]+}}, :got:g_ext_const
; CHECK-DAG:   ldr  x{{[0-9]+}}, [x{{[0-9]+}}, :got_lo12:g_ext_const]
; CHECK-DAG:   adrp x{{[0-9]+}}, :got:g_ext_hidden
; CHECK-DAG:   ldr  x{{[0-9]+}}, [x{{[0-9]+}}, :got_lo12:g_ext_hidden]
; CHECK-DAG:   adrp x{{[0-9]+}}, :got:g_avail_ext
; CHECK-DAG:   ldr  x{{[0-9]+}}, [x{{[0-9]+}}, :got_lo12:g_avail_ext]
; CHECK-DAG:   adrp x{{[0-9]+}}, g_const
; CHECK-DAG:   ldr  w{{[0-9]+}}, [x{{[0-9]+}}, :lo12:g_const]
; CHECK-DAG:   adrp x{{[0-9]+}}, g_optout1
; CHECK-DAG:   ldr  w{{[0-9]+}}, [x{{[0-9]+}}, :lo12:g_optout1]
; CHECK-DAG:   adrp x{{[0-9]+}}, g_optout2
; CHECK-DAG:   ldr  w{{[0-9]+}}, [x{{[0-9]+}}, :lo12:g_optout2]
; CHECK-DAG:   adrp x{{[0-9]+}}, .Lg_explicit$local
; CHECK-DAG:   ldr  w{{[0-9]+}}, [x{{[0-9]+}}, :lo12:.Lg_explicit$local]
; CHECK-DAG:   adrp x{{[0-9]+}}, g_ext_optout
; CHECK-DAG:   ldr  w{{[0-9]+}}, [x{{[0-9]+}}, :lo12:g_ext_optout]
;
; STATIC-LABEL: read_all:
; STATIC-NOT: :got:
;
; The dls module flag selects DLS for PIE code too.
; PIEDLS-LABEL: read_all:
; PIEDLS:      :got:g_hidden
;
; PIE-LABEL: read_all:
; PIE-NOT:   :got:g_data
; PIE-NOT:   :got:g_bss
; PIE-NOT:   :got:.Lg_priv
; PIE-NOT:   :got:g_hidden
; PIE:       adrp x{{[0-9]+}}, g_hidden
  %1 = load i32, ptr @g_data, align 4
  %2 = load i32, ptr @g_bss, align 4
  %p = load i32, ptr @g_priv, align 4
  %3 = load i32, ptr @g_hidden, align 4
  %cm = load i32, ptr @g_common, align 4
  %4 = load i32, ptr @g_const, align 4
  %ec = load volatile i32, ptr @g_ext_const, align 4
  %5 = load i32, ptr @g_optout1, align 4
  %o2 = load i32, ptr @g_optout2, align 4
  %6 = load i32, ptr @g_explicit, align 4
  %7 = load volatile i32, ptr @g_ext_hidden, align 4
  %8 = load volatile i32, ptr @g_avail_ext, align 4
  %9 = load i32, ptr @g_ext_optout, align 4
  %a0 = add i32 %1, %2
  %a = add i32 %a0, %p
  %b = add i32 %a, %3
  %bc = add i32 %b, %cm
  %c = add i32 %bc, %4
  %ce = add i32 %c, %ec
  %d = add i32 %ce, %5
  %d2 = add i32 %d, %o2
  %e = add i32 %d2, %6
  %f = add i32 %e, %7
  %g = add i32 %f, %8
  %h = add i32 %g, %9
  ret i32 %h
}

define i32 @read_mte() {
; CHECK-LABEL: read_mte:
; CHECK:       adrp x{{[0-9]+}}, :got:g_mte
; CHECK:       ldr  x{{[0-9]+}}, [x{{[0-9]+}}, :got_lo12:g_mte]
; STATIC-LABEL: read_mte:
  %m = load i32, ptr @g_mte, align 4
  ret i32 %m
}

; CHECK-NOT: _MergedGlobals

; NODATASEC: .section .dlsdata,"awD",@progbits
; NODATASEC: g_data:
; NODATASEC: .section .dlsbss,"awD",@nobits
; NODATASEC: g_bss:
; NODATASEC: .section .dlsdata,"awD",@progbits
; NODATASEC: g_hidden:
; NODATASEC: .comm g_common,4,4
; NODATASEC: .data
; NODATASEC: g_optout1:
; NODATASEC: g_optout2:
; NODATASEC: g_mte:
; NODATASEC: .section .custom_data,"aw",@progbits
; NODATASEC: g_explicit:
; NODATASEC: .section .tdata,"awT",@progbits
; NODATASEC: g_tls:

; DATASEC: .section .dlsdata.g_data,"awD",@progbits
; DATASEC: .section .dlsbss.g_bss,"awD",@nobits
; DATASEC: .section .dlsdata.g_hidden,"awD",@progbits
; DATASEC: .section .data.g_optout1,"aw",@progbits
; DATASEC: .section .data.g_optout2,"aw",@progbits
; DATASEC: .section .data.g_mte,"aw",@progbits
; DATASEC: .section .custom_data,"aw",@progbits
; DATASEC: .section .tdata.g_tls,"awT",@progbits

; STATIC-NOT: .dlsdata
; STATIC-NOT: .dlsbss

; PIE-NOT: .dlsdata
; PIE-NOT: .dlsbss

; PIEDLS: .section .dlsdata,"awD",@progbits

attributes #0 = { "no-dls" }

!llvm.module.flags = !{!0, !1, !2}
!0 = !{i32 8, !"PIC Level", i32 2}
!1 = !{i32 7, !"PIE Level", i32 0}
!2 = !{i32 1, !"dls", i32 1}
