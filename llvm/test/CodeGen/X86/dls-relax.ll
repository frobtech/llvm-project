; RUN: llc -mtriple=x86_64-unknown-linux-gnu -relocation-model=pic -verify-machineinstrs < %s | FileCheck %s
; RUN: llc -mtriple=x86_64-unknown-linux-gnu -relocation-model=pic -enable-new-pm -verify-machineinstrs < %s | FileCheck %s
; RUN: llc -mtriple=x86_64-unknown-linux-gnu -relocation-model=pic -x86-dls-relax-markers=0 -verify-machineinstrs < %s | FileCheck %s --check-prefix=DISABLED
; RUN: llc -mtriple=x86_64-unknown-linux-gnu -relocation-model=pic -filetype=obj < %s -o %t.o
; RUN: llvm-readelf -r -s %t.o | FileCheck %s --check-prefix=OBJ

%struct.Pair = type { i32, i64, [4 x i32] }

@g_pair = hidden global %struct.Pair zeroinitializer, align 8
@g_other = hidden global i32 7, align 4
@g_self = hidden global ptr null, align 8
@g_optout = hidden global i32 9, align 4 #0
@g_ro = internal constant i32 11, align 4

declare void @sink(ptr)

;; Case 1: Multiple direct memory/field uses fold in-place with 0 extra insns.
define i64 @case1_struct_fields(i32 %x) {
; CHECK-LABEL: case1_struct_fields:
; CHECK:       .Ldls_got_load[[L0:[0-9_]+]]:
; CHECK-NEXT:  movq g_pair@GOTPCREL(%rip), %[[R:[a-z0-9]+]]
; CHECK-NOT:   leaq .Ldls_got_load[[L0]]@DLS
; CHECK-DAG:   movl %edi, .Ldls_got_load[[L0]]@DLS(%[[R]])
; CHECK-DAG:   movq .Ldls_got_load[[L0]]@DLS+8(%[[R]]), %rax
; CHECK-DAG:   addq $4, %rax
; DISABLED-LABEL: case1_struct_fields:
; DISABLED-NOT: .Ldls_got_load
; DISABLED-NOT: @DLS
  store i32 %x, ptr @g_pair, align 8
  %f1 = getelementptr inbounds nuw i8, ptr @g_pair, i64 8
  %v = load i64, ptr %f1, align 8
  %res = add i64 %v, 4
  ret i64 %res
}

;; Case 1: Loop-hoisted GOT pointer stays invariant across loop backedge.
define i32 @case1_loop_hoisted(i64 %n) {
; CHECK-LABEL: case1_loop_hoisted:
; CHECK:       .Ldls_got_load[[LL:[0-9_]+]]:
; CHECK-NEXT:  movq g_pair@GOTPCREL(%rip), %[[RL:[a-z0-9]+]]
; CHECK-NOT:   leaq .Ldls_got_load[[LL]]@DLS(%[[RL]]), %[[RL]]
; CHECK:       .Ldls_got_load[[LL]]@DLS+16(%[[RL]],
entry:
  %cmp0 = icmp eq i64 %n, 0
  br i1 %cmp0, label %exit, label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %inc, %loop ]
  %sum = phi i32 [ 0, %entry ], [ %add, %loop ]
  %idx = and i64 %i, 3
  %arr = getelementptr inbounds nuw i8, ptr @g_pair, i64 16
  %ep = getelementptr inbounds [4 x i32], ptr %arr, i64 0, i64 %idx
  %val = load volatile i32, ptr %ep, align 4
  %add = add i32 %sum, %val
  %inc = add nuw i64 %i, 1
  %done = icmp eq i64 %inc, %n
  br i1 %done, label %exit, label %loop

exit:
  %res = phi i32 [ 0, %entry ], [ %add, %loop ]
  ret i32 %res
}

;; Case 2: Bare pointer passed to a tail call inserts flag-preserving leaq.
define void @case2_tailcall_escape() {
; CHECK-LABEL: case2_tailcall_escape:
; CHECK:       .Ldls_got_load[[LT:[0-9_]+]]:
; CHECK-NEXT:  movq g_other@GOTPCREL(%rip), %rdi
; CHECK-NEXT:  leaq .Ldls_got_load[[LT]]@DLS(%rdi), %rdi
; CHECK-NEXT:  jmp sink
  tail call void @sink(ptr nonnull @g_other)
  ret void
}

;; Case 2: Storing a global's own address into itself uses r_ptr twice (value
;; and base), so it must materialize the exact variable address via leaq.
define void @case2_self_store() {
; CHECK-LABEL: case2_self_store:
; CHECK:       .Ldls_got_load[[LS:[0-9_]+]]:
; CHECK-NEXT:  movq g_self@GOTPCREL(%rip), %[[RS:[a-z0-9]+]]
; CHECK-NEXT:  leaq .Ldls_got_load[[LS]]@DLS(%[[RS]]), %[[RS]]
; CHECK-NEXT:  movq %[[RS]], (%[[RS]])
  store ptr @g_self, ptr @g_self, align 8
  ret void
}

;; Case 2: CFG diamond merging two different DLS pointers forces leaq on both.
define i32 @case2_phi_merge(i1 %cond) {
; CHECK-LABEL: case2_phi_merge:
; CHECK:       .Ldls_got_load[[LP1:[0-9_]+]]:
; CHECK-NEXT:  movq {{g_pair|g_other}}@GOTPCREL(%rip), %[[RP1:[a-z0-9]+]]
; CHECK-NEXT:  leaq .Ldls_got_load[[LP1]]@DLS(%[[RP1]]), %[[RP1]]
; CHECK:       .Ldls_got_load[[LP2:[0-9_]+]]:
; CHECK-NEXT:  movq {{g_pair|g_other}}@GOTPCREL(%rip), %[[RP2:[a-z0-9]+]]
; CHECK-NEXT:  leaq .Ldls_got_load[[LP2]]@DLS(%[[RP2]]), %[[RP2]]
entry:
  br i1 %cond, label %t, label %f

t:
  br label %join

f:
  br label %join

join:
  %p = phi ptr [ @g_pair, %t ], [ @g_other, %f ]
  call void @sink(ptr %p)
  %v = load volatile i32, ptr %p, align 4
  ret i32 %v
}

;; Non-DLS globals (no-dls attribute and read-only constants) are untouched.
define i32 @non_dls_untouched() {
; CHECK-LABEL: non_dls_untouched:
; CHECK-NOT:   .Ldls_got_load
; CHECK-DAG:   g_optout(%rip)
; CHECK-DAG:   g_ro(%rip)
  %a = load i32, ptr @g_optout, align 4
  %b = load i32, ptr @g_ro, align 4
  %s = add i32 %a, %b
  ret i32 %s
}

; OBJ: R_X86_64_REX_GOTPCRELX {{.*}} g_pair - 4
; OBJ: R_X86_64_DLS_DISP32 {{.*}} .Ldls_got_load0 + 0
; OBJ: R_X86_64_DLS_DISP32 {{.*}} .Ldls_got_load0 + 8
; OBJ: LOCAL DEFAULT {{[0-9]+}} .Ldls_got_load0

attributes #0 = { "no-dls" }

!llvm.module.flags = !{!0, !1}
!0 = !{i32 8, !"PIC Level", i32 2}
!1 = !{i32 1, !"dls", i32 1}
