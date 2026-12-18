; RUN: opt -passes='global-merge<max-offset=100>' -S -o - %s | FileCheck %s --check-prefix=DLS
; RUN: sed '/!"dls"/d; s/!{!0, !1}/!{!0}/' %s | opt -passes='global-merge<max-offset=100>' -S -o - | FileCheck %s --check-prefix=NODLS

; Under DLS, globals opted out with "no-dls" or "no-dls-placement" are not
; merged, since the merged global would lose the attribute and become DLS
; storage. Without the dls module flag, the attributes do not matter.

target datalayout = "e-p:64:64"
target triple = "x86_64-unknown-linux-gnu"

; DLS-DAG: @_MergedGlobals = private global <{ i32, i32 }> <{ i32 1, i32 2 }>, align 4
; DLS-DAG: @optout1 = internal global i32 3, align 4 #0
; DLS-DAG: @optout2 = internal global i32 4, align 4 #1

; NODLS-DAG: @_MergedGlobals = private global <{ i32, i32, i32, i32 }> <{ i32 1, i32 2, i32 3, i32 4 }>, align 4
; NODLS-DAG: @optout1 = internal alias i32, getelementptr inbounds (i8, ptr @_MergedGlobals, i64 8)
; NODLS-DAG: @optout2 = internal alias i32, getelementptr inbounds (i8, ptr @_MergedGlobals, i64 12)

@plain1 = internal global i32 1, align 4
@plain2 = internal global i32 2, align 4
@optout1 = internal global i32 3, align 4 #0
@optout2 = internal global i32 4, align 4 #1

define void @use() {
  store i32 10, ptr @plain1, align 4
  store i32 20, ptr @plain2, align 4
  store i32 30, ptr @optout1, align 4
  store i32 40, ptr @optout2, align 4
  ret void
}

attributes #0 = { "no-dls" }
attributes #1 = { "no-dls-placement" }

!llvm.module.flags = !{!0, !1}
!0 = !{i32 8, !"PIC Level", i32 2}
!1 = !{i32 1, !"dls", i32 1}
