; RUN: llc -mtriple=x86_64-unknown-linux-gnu -relocation-model=pic -basic-block-sections=all -verify-machineinstrs < %s | FileCheck %s --check-prefix=BBSEC
; RUN: llc -mtriple=x86_64-unknown-linux-gnu -relocation-model=pic -basic-block-sections=all -filetype=obj < %s -o %t.o
; RUN: llc -mtriple=x86_64-unknown-linux-gnu -relocation-model=pic -enable-new-pm -verify-machineinstrs < %s | FileCheck %s --check-prefix=NEWPM

%struct.Pair = type { i32, i64, [4 x i32] }

@g_pair = hidden global %struct.Pair zeroinitializer, align 8

;; Under -basic-block-sections=all, BasicBlockSectionsPass places the loop body
;; in a different section from entry before X86DlsGotRelaxation runs in
;; addPreEmitPass2(). The pass must not propagate @DLS across section
;; boundaries and instead materializes the true address via self-leaq in entry.
define i32 @bbsec_loop_hoisted(i64 %n) !dbg !4 {
; BBSEC-LABEL: bbsec_loop_hoisted:
; BBSEC:       .Ldls_got_load[[L:[0-9_]+]]:
; BBSEC-NEXT:  movq g_pair@GOTPCREL(%rip), %[[R:[a-z0-9]+]]
; BBSEC-NEXT:  leaq .Ldls_got_load[[L]]@DLS(%[[R]]), %[[R]]
; BBSEC:       .section .text.bbsec_loop_hoisted
; BBSEC-NOT:   @DLS
;
; NEWPM-LABEL: bbsec_loop_hoisted:
; NEWPM:       .Ldls_got_load[[LN:[0-9_]+]]:
; NEWPM-NEXT:  movq g_pair@GOTPCREL(%rip), %[[RN:[a-z0-9]+]]
; NEWPM-NOT:   leaq .Ldls_got_load[[LN]]@DLS(%[[RN]]), %[[RN]]
; NEWPM:       .Ldls_got_load[[LN]]@DLS+16(%[[RN]],
entry:
  #dbg_value(ptr @g_pair, !6, !DIExpression(), !8)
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

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!3, !9, !10}
!0 = distinct !DICompileUnit(language: DW_LANG_C, file: !1,
                             producer: "test", isOptimized: true,
                             runtimeVersion: 0, emissionKind: FullDebug)
!1 = !DIFile(filename: "test.c", directory: "/")
!2 = !{}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "bbsec_loop_hoisted", scope: !1, file: !1,
                            line: 1, type: !5, scopeLine: 1,
                            spFlags: DISPFlagDefinition, unit: !0,
                            retainedNodes: !2)
!5 = !DISubroutineType(types: !2)
!6 = !DILocalVariable(name: "p", scope: !4, file: !1, line: 2, type: !7)
!7 = !DIDerivedType(tag: DW_TAG_pointer_type, baseType: null, size: 64)
!8 = !DILocation(line: 2, column: 1, scope: !4)
!9 = !{i32 8, !"PIC Level", i32 2}
!10 = !{i32 1, !"dls", i32 1}
