; RUN: split-file %s %t
; RUN: opt -module-summary %t/def.ll -o %t/def.bc
; RUN: opt -module-summary %t/user.ll -o %t/user.bc
; RUN: llvm-dis %t/def.bc -o - | FileCheck %s --check-prefix=SUMMARY
; RUN: llvm-lto2 run %t/def.bc %t/user.bc -o %t/out -relocation-model=pic \
; RUN:   -r=%t/def.bc,shared_var,p \
; RUN:   -r=%t/def.bc,shared_alias,p \
; RUN:   -r=%t/def.bc,optout_var,p \
; RUN:   -r=%t/def.bc,const_var,p \
; RUN:   -r=%t/def.bc,def_fn,px \
; RUN:   -r=%t/user.bc,shared_var, \
; RUN:   -r=%t/user.bc,shared_alias, \
; RUN:   -r=%t/user.bc,optout_var, \
; RUN:   -r=%t/user.bc,const_var, \
; RUN:   -r=%t/user.bc,read_vars,px
; RUN: llvm-readelf -r %t/out.2 | FileCheck %s --check-prefix=USER

;; A module compiled as PIE without DLS refers to variables that a DLS module
;; defines. Nothing is imported between the two, so the user module is
;; compiled without the dls module flag and uses a direct reference for
;; anything ThinLTO marks dso_local. A variable that may be in DLS must
;; therefore not be dso_local in the module summary, even though its
;; definition is, or ThinLTO would propagate dso_local to the declaration in
;; the user module. The same goes for an alias to such a variable. Variables
;; that are never DLS keep it: constants and opted-out variables.

; SUMMARY-DAG: gv: (name: "shared_var", summaries: (variable: ({{.*}}dsoLocal: 0
; SUMMARY-DAG: gv: (name: "shared_alias", summaries: (alias: ({{.*}}dsoLocal: 0
; SUMMARY-DAG: gv: (name: "optout_var", summaries: (variable: ({{.*}}dsoLocal: 1
; SUMMARY-DAG: gv: (name: "const_var", summaries: (variable: ({{.*}}dsoLocal: 1
; SUMMARY-DAG: gv: (name: "def_fn", summaries: (function: ({{.*}}dsoLocal: 1

; USER-DAG: R_X86_64_REX_GOTPCRELX {{.*}} shared_var - 4
; USER-DAG: R_X86_64_REX_GOTPCRELX {{.*}} shared_alias - 4
; USER-DAG: R_X86_64_PC32 {{.*}} optout_var - 4
; USER-DAG: R_X86_64_PC32 {{.*}} const_var - 4

;--- def.ll
target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"

;; Weak definitions are not imported into the other module by ThinLTO, which
;; would bring the dls module flag along with them.
@shared_var = weak dso_local global i32 42, align 4
@optout_var = weak dso_local global i32 43, align 4 #0
@const_var = weak dso_local constant i32 44, align 4
@shared_alias = weak dso_local alias i32, ptr @shared_var

define dso_local i32 @def_fn() {
  store volatile i32 1, ptr @shared_var, align 4
  store volatile i32 2, ptr @optout_var, align 4
  %v = load volatile i32, ptr @shared_alias, align 4
  ret i32 %v
}

attributes #0 = { "no-dls" }

!llvm.module.flags = !{!0, !1, !2}
!0 = !{i32 8, !"PIC Level", i32 2}
!1 = !{i32 7, !"PIE Level", i32 2}
!2 = !{i32 1, !"dls", i32 1}

;--- user.ll
target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"

@shared_var = external global i32, align 4
@shared_alias = external global i32, align 4
@optout_var = external global i32, align 4
@const_var = external constant i32, align 4

define dso_local i32 @read_vars() {
  %a = load volatile i32, ptr @shared_var, align 4
  %b = load volatile i32, ptr @optout_var, align 4
  %c = load volatile i32, ptr @const_var, align 4
  %d = load volatile i32, ptr @shared_alias, align 4
  %s = add i32 %a, %b
  %t = add i32 %s, %c
  %u = add i32 %t, %d
  ret i32 %u
}

!llvm.module.flags = !{!0, !1}
!0 = !{i32 8, !"PIC Level", i32 2}
!1 = !{i32 7, !"PIE Level", i32 2}
