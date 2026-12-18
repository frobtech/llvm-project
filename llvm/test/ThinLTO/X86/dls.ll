; RUN: split-file %s %t
; RUN: opt -module-summary %t/a.ll -o %t/a.bc
; RUN: opt -module-summary %t/b.ll -o %t/b.bc
; RUN: opt -module-summary %t/c_noflag.ll -o %t/c_noflag.bc
; RUN: llvm-lto2 run %t/a.bc %t/b.bc %t/c_noflag.bc -o %t/out -relocation-model=pic \
; RUN:   -r=%t/a.bc,caller,px \
; RUN:   -r=%t/a.bc,callee,l \
; RUN:   -r=%t/a.bc,nondls_helper,l \
; RUN:   -r=%t/a.bc,g_optout,l \
; RUN:   -r=%t/a.bc,odr_var,l \
; RUN:   -r=%t/a.bc,weak_var,l \
; RUN:   -r=%t/b.bc,callee,pl \
; RUN:   -r=%t/b.bc,g_optout,pl \
; RUN:   -r=%t/b.bc,odr_var,pl \
; RUN:   -r=%t/b.bc,weak_var,pl \
; RUN:   -r=%t/c_noflag.bc,mixed_caller,px \
; RUN:   -r=%t/c_noflag.bc,nondls_helper,pl \
; RUN:   -r=%t/c_noflag.bc,g_nondls,pl \
; RUN:   -r=%t/c_noflag.bc,odr_var,l \
; RUN:   -r=%t/c_noflag.bc,weak_var,l \
; RUN:   -r=%t/c_noflag.bc,callee,l
; RUN: llvm-readelf -r %t/out.1 | FileCheck %s --check-prefix=IMPORTER
; RUN: llvm-readelf -S %t/out.2 | FileCheck %s --check-prefix=DEFINER
; RUN: llvm-readelf -S -r %t/out.3 | FileCheck %s --check-prefix=MIXED
; RUN: llvm-link %t/b.bc %t/c_noflag.bc | llc -mtriple=x86_64-unknown-linux-gnu -relocation-model=pic -data-sections | FileCheck %s --check-prefix=MERGED
; RUN: llvm-link %t/c_noflag.bc %t/b.bc | llc -mtriple=x86_64-unknown-linux-gnu -relocation-model=pic -data-sections | FileCheck %s --check-prefix=MERGED

;; Verify that ThinLTO function importing accesses promoted/imported DLS
;; globals (and ODR/weak globals whose non-prevailing copy lived in a non-DLS
;; module) via GOT relocations rather than PC-relative relocations, while
;; propagating explicit "no-dls" from exact definitions onto bare declarations.
; IMPORTER-DAG: R_X86_64_REX_GOTPCRELX {{.*}} counter.llvm.
; IMPORTER-DAG: R_X86_64_REX_GOTPCRELX {{.*}} odr_var
; IMPORTER-DAG: R_X86_64_REX_GOTPCRELX {{.*}} weak_var
; IMPORTER-DAG: R_X86_64_PC32 {{.*}} g_optout - 4

; DEFINER: .dlsbss NOBITS {{[0-9a-f]+}} {{[0-9a-f]+}} {{[0-9a-f]+}} 00 WAP

;; Verify that importing from a DLS module into a module compiled WITHOUT
;; !"dls" keeps the destination module's own definitions in .bss (not .dlsbss)
;; while still accessing imported DLS globals via GOT.
; MIXED-NOT: .dlsdata
; MIXED-NOT: .dlsbss
; MIXED: .bss NOBITS {{[0-9a-f]+}} {{[0-9a-f]+}} {{[0-9a-f]+}} 00 WA
; MIXED: R_X86_64_REX_GOTPCRELX {{.*}} counter.llvm.

;; Verify Regular LTO / llvm-link merging in EITHER module order keeps
;; c_noflag's g_nondls in .bss while placing b's counter in .dlsbss and
;; accessing odr_var via GOT.
; MERGED-DAG: movq odr_var@GOTPCREL(%rip)
; MERGED-DAG: .section .dlsbss.counter,"awD",@nobits
; MERGED-DAG: .section .bss.g_nondls,"aw",@nobits

;--- a.ll
target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"

declare hidden i32 @callee()
declare hidden i32 @nondls_helper()
@g_optout = external hidden global i32, align 4
@odr_var = linkonce_odr hidden global i32 0, align 4
@weak_var = weak hidden global i32 0, align 4

define i32 @caller() {
  %v1 = call i32 @callee()
  %v2 = call i32 @nondls_helper()
  %o = load volatile i32, ptr @odr_var, align 4
  %w = load volatile i32, ptr @weak_var, align 4
  %s1 = add i32 %v1, %v2
  %s2 = add i32 %s1, %o
  %s3 = add i32 %s2, %w
  ret i32 %s3
}

!llvm.module.flags = !{!0, !1, !2}
!0 = !{i32 8, !"PIC Level", i32 2}
!1 = !{i32 7, !"PIE Level", i32 0}
!2 = !{i32 1, !"dls", i32 1}

;--- b.ll
target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"

@counter = internal global i32 0, align 4
@g_optout = hidden global i32 7, align 4 #0
@odr_var = linkonce_odr hidden global i32 0, align 4
@weak_var = hidden global i32 0, align 4

define hidden i32 @callee() {
  %c = load volatile i32, ptr @counter, align 4
  %inc = add i32 %c, 1
  store volatile i32 %inc, ptr @counter, align 4
  %o = load volatile i32, ptr @g_optout, align 4
  %sum = add i32 %inc, %o
  ret i32 %sum
}

attributes #0 = { "no-dls" }

!llvm.module.flags = !{!0, !1, !2}
!0 = !{i32 8, !"PIC Level", i32 2}
!1 = !{i32 7, !"PIE Level", i32 0}
!2 = !{i32 1, !"dls", i32 1}

;--- c_noflag.ll
target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"

@g_nondls = hidden global i32 0, align 4
@odr_var = linkonce_odr hidden global i32 0, align 4
@weak_var = weak hidden global i32 0, align 4
declare hidden i32 @callee()

define hidden i32 @nondls_helper() {
  %o = load volatile i32, ptr @odr_var, align 4
  %w = load volatile i32, ptr @weak_var, align 4
  %sum = add i32 %o, %w
  ret i32 %sum
}

define i32 @mixed_caller() {
  %v = call i32 @callee()
  %x = load volatile i32, ptr @g_nondls, align 4
  %sum = add i32 %v, %x
  ret i32 %sum
}

!llvm.module.flags = !{!0, !1}
!0 = !{i32 8, !"PIC Level", i32 2}
!1 = !{i32 7, !"PIE Level", i32 0}
