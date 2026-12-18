; RUN: split-file %s %t
; RUN: llvm-link -S %t/dls.ll %t/plain.ll | FileCheck %s --check-prefix=DLS-FIRST
; RUN: llvm-link -S %t/plain.ll %t/dls.ll | FileCheck %s --check-prefix=PLAIN-FIRST

; DLS-FIRST-DAG: @g_dls = global i32 1{{$}}
; DLS-FIRST-DAG: @odr_shared = linkonce_odr hidden global i32 10{{$}}
; DLS-FIRST-DAG: @g_plain = global i32 2 #[[PLACEMENT:[0-9]+]]
; DLS-FIRST-DAG: @ext_decl = external hidden global i32{{$}}
; DLS-FIRST: attributes #[[PLACEMENT]] = { "no-dls-placement" }
; DLS-FIRST: !{i32 1, !"dls", i32 1}

; PLAIN-FIRST-DAG: @g_plain = global i32 2 #[[PLACEMENT:[0-9]+]]
; PLAIN-FIRST-DAG: @odr_shared = linkonce_odr hidden global i32 10 #[[PLACEMENT]]
; PLAIN-FIRST-DAG: @g_dls = global i32 1{{$}}
; PLAIN-FIRST-DAG: @ext_decl = external hidden global i32{{$}}
; PLAIN-FIRST: attributes #[[PLACEMENT]] = { "no-dls-placement" }
; PLAIN-FIRST: !{i32 1, !"dls", i32 1}

;--- dls.ll
@g_dls = global i32 1
@odr_shared = linkonce_odr hidden global i32 10
@ext_decl = external hidden global i32

define i32 @use_dls() {
  %a = load i32, ptr @odr_shared
  %b = load i32, ptr @ext_decl
  %s = add i32 %a, %b
  ret i32 %s
}

!llvm.module.flags = !{!0}
!0 = !{i32 1, !"dls", i32 1}

;--- plain.ll
@g_plain = global i32 2
@odr_shared = linkonce_odr hidden global i32 10
@ext_decl = external hidden global i32

define i32 @use_plain() {
  %a = load i32, ptr @odr_shared
  %b = load i32, ptr @ext_decl
  %s = add i32 %a, %b
  ret i32 %s
}
