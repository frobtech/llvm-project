; REQUIRES: x86
;; Under -z dls, a variable defined in a bitcode file may be in Dynamically
;; Linked Storage once it is compiled, so LTO must not be told that it is
;; local to the linkage unit. Otherwise ThinLTO marks its declaration
;; dso_local in a module that was compiled as PIE without DLS, and that module
;; refers to the variable directly, which cannot be linked. Without ThinLTO
;; the same objects link, since PIE code reaches external data through the
;; GOT. In regular LTO the merged module uses DLS throughout.

; RUN: rm -rf %t && split-file %s %t && cd %t
; RUN: opt -module-summary def.ll -o def.bc
; RUN: opt -module-summary user.ll -o user.bc
; RUN: llvm-as def.ll -o def.full.bc
; RUN: llvm-as user.ll -o user.full.bc

; RUN: ld.lld -pie -z dls def.bc user.bc -o thin.pie
; RUN: llvm-readelf -r -s thin.pie | FileCheck %s
; RUN: llvm-objdump -d --no-show-raw-insn thin.pie | FileCheck %s --check-prefix=DIS
; RUN: ld.lld -pie -z dls def.full.bc user.full.bc -o full.pie
; RUN: llvm-readelf -r -s full.pie | FileCheck %s

;; Without -z dls the storage is ordinary data, the linker says the variable
;; is local as usual, and the reference is direct.
; RUN: ld.lld -pie def.bc user.bc -o nodls.pie
; RUN: llvm-readelf -S -l nodls.pie | FileCheck %s --check-prefix=NODLS-SEC --implicit-check-not=.dls
; RUN: llvm-objdump -d --no-show-raw-insn nodls.pie | FileCheck %s --check-prefix=NODLS

; CHECK: R_X86_64_DLS_RELATIVE
; CHECK: OBJECT {{.*}} DLS shared_var

; DIS-LABEL: <read_var>:
; DIS-NEXT:    movq {{.*}}(%rip), %rax
; DIS-NEXT:    movl (%rax), %eax

; NODLS-SEC: .data PROGBITS
; NODLS-LABEL: <read_var>:
; NODLS-NEXT:  movl {{.*}}(%rip), %eax

;--- def.ll
target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"

;; A weak definition is not imported into the other module by ThinLTO, which
;; would bring the dls module flag along with it.
@shared_var = weak dso_local global i32 42, align 4

declare i32 @read_var()

define dso_local i32 @_start() {
  store volatile i32 1, ptr @shared_var, align 4
  %v = call i32 @read_var()
  ret i32 %v
}

!llvm.module.flags = !{!0, !1, !2}
!0 = !{i32 8, !"PIC Level", i32 2}
!1 = !{i32 7, !"PIE Level", i32 2}
!2 = !{i32 1, !"dls", i32 1}

;--- user.ll
target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"

@shared_var = external global i32, align 4

define dso_local i32 @read_var() noinline {
  %v = load volatile i32, ptr @shared_var, align 4
  ret i32 %v
}

!llvm.module.flags = !{!0, !1}
!0 = !{i32 8, !"PIC Level", i32 2}
!1 = !{i32 7, !"PIE Level", i32 2}
