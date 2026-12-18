; RUN: llc -mtriple=aarch64-unknown-linux-gnu -relocation-model=pic -verify-machineinstrs < %s | FileCheck %s
; RUN: llc -mtriple=aarch64-unknown-linux-gnu -relocation-model=pic -stop-before=aarch64-dls-got-relaxation < %s | llc -x mir -mtriple=aarch64-unknown-linux-gnu -relocation-model=pic -passes='machine-function(aarch64-dls-got-relaxation)' -o - | FileCheck %s --check-prefix=MIR-NEWPM
; RUN: llc -mtriple=aarch64-unknown-linux-gnu -relocation-model=pic -global-isel -verify-machineinstrs < %s | FileCheck %s --check-prefix=GISEL
; RUN: llc -mtriple=aarch64-unknown-linux-gnu -relocation-model=pic -aarch64-dls-relax-markers=0 -verify-machineinstrs < %s | FileCheck %s --check-prefix=DISABLED
; RUN: llc -mtriple=aarch64-unknown-linux-gnu -relocation-model=pic -filetype=obj < %s -o %t.o
; RUN: llvm-readelf -r -s %t.o | FileCheck %s --check-prefix=OBJ
; RUN: llc -mtriple=aarch64-unknown-linux-gnu -relocation-model=pic -enable-machine-outliner=always -filetype=obj < %s -o %t.outlined.o
; RUN: llvm-readelf -r -s %t.outlined.o | FileCheck %s --check-prefix=OBJ
; RUN: llc -mtriple=aarch64-unknown-linux-gnu -relocation-model=pic -basic-block-sections=all -verify-machineinstrs < %s | FileCheck %s --check-prefix=BBSEC

%struct.Block = type { i32, i64, <4 x i32>, <4 x i32> }

@g_blk = hidden global %struct.Block zeroinitializer, align 16
@g_other = hidden global i32 5, align 4
@g_self = hidden global ptr null, align 8
@g_pair64 = hidden global [2 x i64] zeroinitializer, align 8

declare void @sink(ptr)

;; Case 1: Scalar + 128-bit Q-register vector loads/stores fold in-place with
;; unscaled byte offsets in :dls_lo12: (e.g. +16 and +32 for <4 x i32>).
define i64 @case1_scalar_and_q128(<4 x i32> %vin) {
; CHECK-LABEL: case1_scalar_and_q128:
; CHECK:       .Ldls_got_page[[P0:[0-9_]+]]:
; CHECK-NEXT:  adrp x[[RP:[0-9]+]], :got:g_blk
; CHECK-NEXT:  .Ldls_got_load[[L0:[0-9_]+]]:
; CHECK-NEXT:  ldr x[[RL:[0-9]+]], [x[[RP]], :dls_got_lo12:.Ldls_got_page[[P0]]]
; CHECK-NOT:   add x[[RL]], x[[RL]], :dls_lo12:
; CHECK-DAG:   ldr x0, [x[[RL]], :dls_lo12:.Ldls_got_load[[L0]]+8]
; CHECK-DAG:   str q0, [x[[RL]], :dls_lo12:.Ldls_got_load[[L0]]+32]
; GISEL-LABEL: case1_scalar_and_q128:
; GISEL:       :dls_got_lo12:.Ldls_got_page
; GISEL:       :dls_lo12:.Ldls_got_load
; MIR-NEWPM-LABEL: name: case1_scalar_and_q128
; MIR-NEWPM:       target-flags(aarch64-nc, aarch64-prel) <mcsymbol .Ldls_got_page
; MIR-NEWPM:       target-flags(aarch64-prel) <mcsymbol .Ldls_got_load
; DISABLED-LABEL: case1_scalar_and_q128:
; DISABLED-NOT: .Ldls_got_
; DISABLED-NOT: :dls_
  %f1 = getelementptr inbounds nuw i8, ptr @g_blk, i64 8
  %v = load i64, ptr %f1, align 8
  %f3 = getelementptr inbounds nuw i8, ptr @g_blk, i64 32
  store <4 x i32> %vin, ptr %f3, align 16
  ret i64 %v
}

;; Case 1: Sub-pointer offset arithmetic (`&g_blk + 16`) folds into `add :dls_lo12:`.
define ptr @case1_field_addr() {
; CHECK-LABEL: case1_field_addr:
; CHECK:       .Ldls_got_page[[PA:[0-9_]+]]:
; CHECK-NEXT:  adrp x[[RPA:[0-9]+]], :got:g_blk
; CHECK-NEXT:  .Ldls_got_load[[LA:[0-9_]+]]:
; CHECK-NEXT:  ldr x[[RLA:[0-9]+]], [x[[RPA]], :dls_got_lo12:.Ldls_got_page[[PA]]]
; CHECK-NEXT:  add x0, x[[RLA]], :dls_lo12:.Ldls_got_load[[LA]]+16
  %p = getelementptr inbounds nuw i8, ptr @g_blk, i64 16
  ret ptr %p
}

;; Case 2: Tail call passing bare `&g_other` inserts `add x0, x0, :dls_lo12:`.
define void @case2_tailcall_escape() {
; CHECK-LABEL: case2_tailcall_escape:
; CHECK:       .Ldls_got_page[[PT:[0-9_]+]]:
; CHECK-NEXT:  adrp x0, :got:g_other
; CHECK-NEXT:  .Ldls_got_load[[LT:[0-9_]+]]:
; CHECK-NEXT:  ldr x0, [x0, :dls_got_lo12:.Ldls_got_page[[PT]]]
; CHECK-NEXT:  add x0, x0, :dls_lo12:.Ldls_got_load[[LT]]
; CHECK-NEXT:  b sink
  tail call void @sink(ptr nonnull @g_other)
  ret void
}

;; Case 2: Storing `&g_self` into `g_self` uses r_ptr as both value and base.
define void @case2_self_store() {
; CHECK-LABEL: case2_self_store:
; CHECK:       .Ldls_got_page[[PS:[0-9_]+]]:
; CHECK-NEXT:  adrp x[[RPS:[0-9]+]], :got:g_self
; CHECK-NEXT:  .Ldls_got_load[[LS:[0-9_]+]]:
; CHECK-NEXT:  ldr x[[RLS:[0-9]+]], [x[[RPS]], :dls_got_lo12:.Ldls_got_page[[PS]]]
; CHECK-NEXT:  add x[[RLS]], x[[RLS]], :dls_lo12:.Ldls_got_load[[LS]]
; CHECK-NEXT:  str x[[RLS]], [x[[RLS]]]
  store ptr @g_self, ptr @g_self, align 8
  ret void
}

;; Case 2: `ldp` load-pair has 7-bit signed immediate and falls back to `add`.
define i64 @case2_ldp_fallback() {
; CHECK-LABEL: case2_ldp_fallback:
; CHECK:       .Ldls_got_page[[PL:[0-9_]+]]:
; CHECK-NEXT:  adrp x[[RPL:[0-9]+]], :got:g_pair64
; CHECK-NEXT:  .Ldls_got_load[[LL:[0-9_]+]]:
; CHECK-NEXT:  ldr x[[RLL:[0-9]+]], [x[[RPL]], :dls_got_lo12:.Ldls_got_page[[PL]]]
; CHECK-NEXT:  add x[[RLL]], x[[RLL]], :dls_lo12:.Ldls_got_load[[LL]]
; CHECK-NEXT:  ldp x[[A:[0-9]+]], x[[B:[0-9]+]], [x[[RLL]]]
  %a = load i64, ptr @g_pair64, align 8
  %p1 = getelementptr inbounds nuw i8, ptr @g_pair64, i64 8
  %b = load i64, ptr %p1, align 8
  %s = add i64 %a, %b
  ret i64 %s
}

;; Two minsize functions accessing the same DLS global must never have their
;; .Ldls_got_* marker roots or :dls_lo12: instructions outlined across sections.
define i32 @outline_cand_a(i32 %x) minsize {
  %v = load i32, ptr @g_blk, align 16
  %a = add i32 %v, %x
  %f1 = getelementptr inbounds nuw i8, ptr @g_blk, i64 8
  %v2 = load i64, ptr %f1, align 8
  %t = trunc i64 %v2 to i32
  %r = xor i32 %a, %t
  ret i32 %r
}

define i32 @outline_cand_b(i32 %x) minsize {
  %v = load i32, ptr @g_blk, align 16
  %a = add i32 %v, %x
  %f1 = getelementptr inbounds nuw i8, ptr @g_blk, i64 8
  %v2 = load i64, ptr %f1, align 8
  %t = trunc i64 %v2 to i32
  %r = xor i32 %a, %t
  ret i32 %r
}

;; Under -basic-block-sections=all, marker symbols emitted in the entry section
;; must never be referenced by :dls_got_lo12: / :dls_lo12: relocations in a
;; split basic-block section.
define i32 @bbsec_cross_section(i1 %cond) {
; BBSEC-LABEL: bbsec_cross_section:
; BBSEC:       .Ldls_got_page[[PB:[0-9_]+]]:
; BBSEC-NEXT:  adrp x[[RPB:[0-9]+]], :got:g_blk
; BBSEC:       .Ldls_got_load[[LB:[0-9_]+]]:
; BBSEC-NEXT:  ldr x[[RLB:[0-9]+]], [x[[RPB]], :dls_got_lo12:.Ldls_got_page[[PB]]]
; BBSEC-NEXT:  add x[[RLB]], x[[RLB]], :dls_lo12:.Ldls_got_load[[LB]]
; BBSEC:       .section .text.bbsec_cross_section,"ax",@progbits,unique,
; BBSEC-NEXT:  bbsec_cross_section.__part.
; BBSEC-NOT:   :dls_got_lo12:.Ldls_got_page[[PB]]
; BBSEC-NOT:   :dls_lo12:.Ldls_got_load[[LB]]
entry:
  %v0 = load volatile i32, ptr @g_blk, align 16
  br i1 %cond, label %left, label %right

left:
  %f1 = getelementptr inbounds nuw i8, ptr @g_blk, i64 8
  %v1 = load volatile i64, ptr %f1, align 8
  %t1 = trunc i64 %v1 to i32
  %r1 = add i32 %v0, %t1
  ret i32 %r1

right:
  ret i32 %v0
}

; OBJ: R_AARCH64_ADR_GOT_PAGE {{.*}} g_blk + 0
; OBJ: R_AARCH64_DLS_GOT_LO12 {{.*}} .Ldls_got_page0 + 0
; OBJ: R_AARCH64_DLS_LDST12 {{.*}} .Ldls_got_load0 + 8
; OBJ: R_AARCH64_DLS_LDST12 {{.*}} .Ldls_got_load0 + 20
; OBJ: R_AARCH64_DLS_ADD12 {{.*}} .Ldls_got_load1 + 10
; OBJ: LOCAL DEFAULT {{[0-9]+}} .Ldls_got_page0
; OBJ: LOCAL DEFAULT {{[0-9]+}} .Ldls_got_load0

!llvm.module.flags = !{!0, !1}
!0 = !{i32 8, !"PIC Level", i32 2}
!1 = !{i32 1, !"dls", i32 1}
