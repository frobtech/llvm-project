; RUN: llc -mtriple=riscv64-unknown-linux-gnu -relocation-model=pic < %s | FileCheck %s --check-prefixes=CHECK,NODATASEC
; RUN: llc -mtriple=riscv64-unknown-linux-gnu -relocation-model=pic -global-isel < %s | FileCheck %s --check-prefixes=CHECK,NODATASEC
; RUN: llc -mtriple=riscv64-unknown-linux-gnu -relocation-model=pic -data-sections < %s | FileCheck %s --check-prefixes=CHECK,DATASEC
; RUN: sed 's/^!llvm\.module\.flags = !{!0, !1, !2}/!llvm.module.flags = !{!0, !1, !2, !3}\n!3 = !{i32 8, !"SmallDataLimit", i32 8}/' %s | llc -mtriple=riscv64-unknown-linux-gnu -relocation-model=pic | FileCheck %s --check-prefixes=CHECK,SDATA
; RUN: sed 's/!"PIE Level", i32 0/!"PIE Level", i32 2/' %s | llc -mtriple=riscv64-unknown-linux-gnu -relocation-model=pic | FileCheck %s --check-prefix=PIEDLS
; RUN: sed 's/!"PIE Level", i32 0/!"PIE Level", i32 2/; /!"dls"/d; s/!{!0, !1, !2}/!{!0, !1}/' %s | llc -mtriple=riscv64-unknown-linux-gnu -relocation-model=pic | FileCheck %s --check-prefix=PIE

@g_data = dso_local global i32 42, align 4
@g_bss = internal global i32 0, align 4
@g_hidden = hidden global i32 7, align 4
@g_common = common hidden global i32 0, align 4
@g_const = internal constant i32 99, align 4
@g_ext_const = external dso_local hidden constant i32, align 4
@g_optout = internal global i32 13, align 4 #0
@g_explicit = dso_local global i32 55, section ".custom_data", align 4
@g_ext_hidden = external dso_local hidden global i32, align 4
@g_avail_ext = available_externally dso_local hidden global i32 0, align 4
@g_ext_optout = external dso_local hidden global i32, align 4 #0

define i32 @read_all() {
; CHECK-LABEL: read_all:
; CHECK-DAG:   auipc {{[a-z0-9]+}}, %got_pcrel_hi(g_data)
; CHECK-DAG:   auipc {{[a-z0-9]+}}, %got_pcrel_hi(g_bss)
; CHECK-DAG:   auipc {{[a-z0-9]+}}, %got_pcrel_hi(g_hidden)
; CHECK-DAG:   auipc {{[a-z0-9]+}}, %got_pcrel_hi(g_common)
; CHECK-DAG:   auipc {{[a-z0-9]+}}, %got_pcrel_hi(g_ext_const)
; CHECK-DAG:   auipc {{[a-z0-9]+}}, %got_pcrel_hi(g_ext_hidden)
; CHECK-DAG:   auipc {{[a-z0-9]+}}, %got_pcrel_hi(g_avail_ext)
; CHECK-DAG:   auipc {{[a-z0-9]+}}, %pcrel_hi(g_const)
; CHECK-DAG:   auipc {{[a-z0-9]+}}, %pcrel_hi(g_optout)
; CHECK-DAG:   auipc {{[a-z0-9]+}}, %pcrel_hi(.Lg_explicit$local)
; CHECK-DAG:   auipc {{[a-z0-9]+}}, %pcrel_hi(g_ext_optout)
;
; The dls module flag selects DLS for PIE code too.
; PIEDLS-LABEL: read_all:
; PIEDLS:      %got_pcrel_hi(g_hidden)
;
; PIE-LABEL: read_all:
; PIE-NOT:   %got_pcrel_hi(g_data)
; PIE-NOT:   %got_pcrel_hi(g_bss)
; PIE-NOT:   %got_pcrel_hi(g_hidden)
; PIE:       auipc {{[a-z0-9]+}}, %pcrel_hi({{\.L_MergedGlobals|g_hidden}})
; PIE:       auipc {{[a-z0-9]+}}, %pcrel_hi(g_ext_hidden)
  %1 = load i32, ptr @g_data, align 4
  %2 = load i32, ptr @g_bss, align 4
  %3 = load i32, ptr @g_hidden, align 4
  %cm = load i32, ptr @g_common, align 4
  %4 = load i32, ptr @g_const, align 4
  %ec = load volatile i32, ptr @g_ext_const, align 4
  %5 = load i32, ptr @g_optout, align 4
  %6 = load i32, ptr @g_explicit, align 4
  %7 = load volatile i32, ptr @g_ext_hidden, align 4
  %8 = load volatile i32, ptr @g_avail_ext, align 4
  %9 = load i32, ptr @g_ext_optout, align 4
  %a = add i32 %1, %2
  %b = add i32 %a, %3
  %bc = add i32 %b, %cm
  %c = add i32 %bc, %4
  %ce = add i32 %c, %ec
  %d = add i32 %ce, %5
  %e = add i32 %d, %6
  %f = add i32 %e, %7
  %g = add i32 %f, %8
  %h = add i32 %g, %9
  ret i32 %h
}

; NODATASEC: .section .dlsdata,"awD",@progbits
; NODATASEC: g_data:
; NODATASEC: .section .dlsbss,"awD",@nobits
; NODATASEC: g_bss:
; NODATASEC: .section .dlsdata,"awD",@progbits
; NODATASEC: g_hidden:
; NODATASEC: .comm g_common,4,4
; NODATASEC: .data
; NODATASEC: g_optout:
; NODATASEC: .section .custom_data,"aw",@progbits
; NODATASEC: g_explicit:

; DATASEC: .section .dlsdata.g_data,"awD",@progbits
; DATASEC: .section .dlsbss.g_bss,"awD",@nobits
; DATASEC: .section .dlsdata.g_hidden,"awD",@progbits
; DATASEC: .section .data.g_optout,"aw",@progbits
; DATASEC: .section .custom_data,"aw",@progbits

; SDATA: .section .dlsdata,"awD",@progbits
; SDATA: g_data:
; SDATA: .section .dlsbss,"awD",@nobits
; SDATA: g_bss:
; SDATA: .section .sdata,"aw",@progbits
; SDATA: g_optout:

; PIE-NOT: .dlsdata
; PIE-NOT: .dlsbss

; PIEDLS: .section .dlsdata,"awD",@progbits

attributes #0 = { "no-dls" }

!llvm.module.flags = !{!0, !1, !2}
!0 = !{i32 8, !"PIC Level", i32 2}
!1 = !{i32 7, !"PIE Level", i32 0}
!2 = !{i32 1, !"dls", i32 1}
