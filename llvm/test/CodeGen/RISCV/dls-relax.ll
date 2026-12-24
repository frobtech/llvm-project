; RUN: llc -mtriple=riscv64-unknown-linux-gnu -mattr=+c -relocation-model=pic -verify-machineinstrs < %s | FileCheck %s
; RUN: llc -mtriple=riscv64-unknown-linux-gnu -mattr=+c -relocation-model=pic -enable-new-pm -verify-machineinstrs < %s | FileCheck %s
; RUN: llc -mtriple=riscv64-unknown-linux-gnu -mattr=+c -relocation-model=pic -riscv-dls-relax-markers=0 -verify-machineinstrs < %s | FileCheck %s --check-prefix=DISABLED
; RUN: llc -mtriple=riscv64-unknown-linux-gnu -mattr=+c -relocation-model=pic -filetype=obj < %s -o %t.o
; RUN: llvm-readelf -r -s %t.o | FileCheck %s --check-prefix=OBJ
; RUN: llc -mtriple=riscv64-unknown-linux-gnu -mattr=+c -relocation-model=pic -enable-machine-outliner=always -filetype=obj < %s -o %t.outlined.o
; RUN: llvm-readelf -r -s %t.outlined.o | FileCheck %s --check-prefix=OBJ
; RUN: sed -e 's/, !1//' -e '/!"dls"/d' %s | llc -mtriple=riscv64-unknown-linux-gnu -mattr=+c -relocation-model=pic -enable-machine-outliner=always | FileCheck %s --check-prefix=NODLS-OUTLINE

%struct.Rec = type { i32, i64, i32 }

@g_rec = hidden global %struct.Rec zeroinitializer, align 8
@g_other = hidden global i32 3, align 4
@g_self = hidden global ptr null, align 8

declare void @sink(ptr)

;; Case 1: I-type load and S-type store fold in-place to %dls_lo(...) and stay
;; uncompressed 32-bit instructions even under +c.
define i64 @case1_load_and_store(i32 %v) {
; CHECK-LABEL: case1_load_and_store:
; CHECK:       .Ldls_got_hi[[H0:[0-9_]+]]:
; CHECK-NEXT:  auipc [[RH:[a-z0-9]+]], %got_pcrel_hi(g_rec)
; CHECK-NEXT:  .Ldls_got_load[[L0:[0-9_]+]]:
; CHECK-NEXT:  ld [[RL:[a-z0-9]+]], %pcrel_lo(.Ldls_got_hi[[H0]])([[RH]])
; CHECK-NOT:   addi [[RL]], [[RL]], %dls_lo(
; CHECK-DAG:   sw {{[a-z0-9]+}}, %dls_lo(.Ldls_got_load[[L0]]+16)([[RL]])
; CHECK-DAG:   ld {{[a-z0-9]+}}, %dls_lo(.Ldls_got_load[[L0]]+8)([[RL]])
; DISABLED-LABEL: case1_load_and_store:
; DISABLED-NOT: .Ldls_got_
; DISABLED-NOT: %dls_lo
  %f2 = getelementptr inbounds nuw i8, ptr @g_rec, i64 16
  store i32 %v, ptr %f2, align 8
  %f1 = getelementptr inbounds nuw i8, ptr @g_rec, i64 8
  %res = load i64, ptr %f1, align 8
  ret i64 %res
}

;; Case 2: Tail call passing bare `&g_other` inserts `addi a0, a0, %dls_lo(...)`.
define void @case2_tailcall_escape() {
; CHECK-LABEL: case2_tailcall_escape:
; CHECK:       .Ldls_got_hi[[HT:[0-9_]+]]:
; CHECK-NEXT:  auipc a0, %got_pcrel_hi(g_other)
; CHECK-NEXT:  .Ldls_got_load[[LT:[0-9_]+]]:
; CHECK-NEXT:  ld a0, %pcrel_lo(.Ldls_got_hi[[HT]])(a0)
; CHECK-NEXT:  addi a0, a0, %dls_lo(.Ldls_got_load[[LT]])
; CHECK-NEXT:  tail sink
  tail call void @sink(ptr nonnull @g_other)
  ret void
}

;; Case 2: Self-address store (`g_self = &g_self`) materializes exact `&g_self`.
define void @case2_self_store() {
; CHECK-LABEL: case2_self_store:
; CHECK:       .Ldls_got_hi[[HS:[0-9_]+]]:
; CHECK-NEXT:  auipc [[RHS:[a-z0-9]+]], %got_pcrel_hi(g_self)
; CHECK-NEXT:  .Ldls_got_load[[LS:[0-9_]+]]:
; CHECK-NEXT:  ld [[RLS:[a-z0-9]+]], %pcrel_lo(.Ldls_got_hi[[HS]])([[RHS]])
; CHECK-NEXT:  addi [[RLS]], [[RLS]], %dls_lo(.Ldls_got_load[[LS]])
; CHECK-NEXT:  {{c\.sd|sd}} [[RLS]], 0([[RLS]])
  store ptr @g_self, ptr @g_self, align 8
  ret void
}

define i32 @outline_cand_a(i32 %x) minsize {
  %v = load i32, ptr @g_rec, align 8
  %a = add i32 %v, %x
  %f1 = getelementptr inbounds nuw i8, ptr @g_rec, i64 8
  %v2 = load i64, ptr %f1, align 8
  %t = trunc i64 %v2 to i32
  %r = xor i32 %a, %t
  ret i32 %r
}

define i32 @outline_cand_b(i32 %x) minsize {
  %v = load i32, ptr @g_rec, align 8
  %a = add i32 %v, %x
  %f1 = getelementptr inbounds nuw i8, ptr @g_rec, i64 8
  %v2 = load i64, ptr %f1, align 8
  %t = trunc i64 %v2 to i32
  %r = xor i32 %a, %t
  ret i32 %r
}

define i32 @outline_cand_c(i32 %x) minsize {
  %v = load i32, ptr @g_rec, align 8
  %a = add i32 %v, %x
  %f1 = getelementptr inbounds nuw i8, ptr @g_rec, i64 8
  %v2 = load i64, ptr %f1, align 8
  %t = trunc i64 %v2 to i32
  %r = xor i32 %a, %t
  ret i32 %r
}

; NODLS-OUTLINE-LABEL: outline_cand_a:
; NODLS-OUTLINE:       auipc {{[a-z0-9]+}}, %pcrel_hi(g_rec)
; NODLS-OUTLINE:       tail OUTLINED_FUNCTION_0
; NODLS-OUTLINE-LABEL: outline_cand_b:
; NODLS-OUTLINE:       tail OUTLINED_FUNCTION_0
; NODLS-OUTLINE-LABEL: outline_cand_c:
; NODLS-OUTLINE:       tail OUTLINED_FUNCTION_0
; NODLS-OUTLINE-LABEL: OUTLINED_FUNCTION_0:

; OBJ: R_RISCV_GOT_HI20 {{.*}} g_rec + 0
; OBJ: R_RISCV_PCREL_LO12_I {{.*}} .Ldls_got_hi0 + 0
; OBJ: R_RISCV_DLS_LO12_I {{.*}} .Ldls_got_load0 + 8
; OBJ: R_RISCV_DLS_LO12_S {{.*}} .Ldls_got_load0 + 10
; OBJ: LOCAL DEFAULT {{[0-9]+}} .Ldls_got_hi0
; OBJ: LOCAL DEFAULT {{[0-9]+}} .Ldls_got_load0

!llvm.module.flags = !{!0, !1}
!0 = !{i32 8, !"PIC Level", i32 2}
!1 = !{i32 1, !"dls", i32 1}
