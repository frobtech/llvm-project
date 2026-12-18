; REQUIRES: x86-registered-target
; RUN: opt < %s -passes=rel-lookup-table-converter -relocation-model=pic -S | FileCheck %s --check-prefixes=CHECK,DLS
; RUN: sed '/"dls"/d; s/!{!0, !1}/!{!0}/' %s | opt -passes=rel-lookup-table-converter -relocation-model=pic -S | FileCheck %s --check-prefixes=CHECK,NODLS

;; With ELF Dynamically Linked Storage, a constant that is only declared here
;; may be defined in DLS, for example when it has a dynamic initializer. It is
;; then not at a fixed offset from the table, so a table that refers to it
;; cannot be made relative. A declaration with the "no-dls" attribute and a
;; constant that is defined here are not affected.

target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"

@ext_const = external hidden constant i32
@ext_const_no_dls = external hidden constant i32 #0
@def_const = hidden constant i32 7

@table_ext = internal unnamed_addr constant [2 x ptr] [ptr @ext_const, ptr @def_const]
@table_no_dls = internal unnamed_addr constant [2 x ptr] [ptr @ext_const_no_dls, ptr @def_const]
@table_def = internal unnamed_addr constant [2 x ptr] [ptr @def_const, ptr @def_const]

; DLS-DAG:   @table_ext = internal unnamed_addr constant [2 x ptr] [ptr @ext_const, ptr @def_const]
; NODLS-DAG: @table_ext.rel = internal unnamed_addr constant [2 x i32]
; CHECK-DAG: @table_no_dls.rel = internal unnamed_addr constant [2 x i32]
; CHECK-DAG: @table_def.rel = internal unnamed_addr constant [2 x i32]

define ptr @get_ext(i64 %i) {
  %p = getelementptr inbounds [2 x ptr], ptr @table_ext, i64 0, i64 %i
  %v = load ptr, ptr %p
  ret ptr %v
}

define ptr @get_no_dls(i64 %i) {
  %p = getelementptr inbounds [2 x ptr], ptr @table_no_dls, i64 0, i64 %i
  %v = load ptr, ptr %p
  ret ptr %v
}

define ptr @get_def(i64 %i) {
  %p = getelementptr inbounds [2 x ptr], ptr @table_def, i64 0, i64 %i
  %v = load ptr, ptr %p
  ret ptr %v
}

attributes #0 = { "no-dls" }

!llvm.module.flags = !{!0, !1}
!0 = !{i32 8, !"PIC Level", i32 2}
!1 = !{i32 1, !"dls", i32 1}
