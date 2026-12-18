; REQUIRES: aarch64-registered-target

;; A global that HWASan instruments is not placed in ELF Dynamically Linked
;; Storage. A module without the "dls" flag does not get the attribute.

; RUN: opt -passes=hwasan -S < %s | FileCheck %s --check-prefix=IR
; RUN: opt -passes=hwasan < %s | llc -mtriple=aarch64-linux-android34 -relocation-model=pic | FileCheck %s --check-prefix=ASM
; RUN: sed '/"dls"/d; s/!{!0, !1, !2}/!{!0, !1}/' %s | opt -passes=hwasan -S | FileCheck %s --check-prefix=NODLS

; NODLS: @hw_global.hwasan = private global
; NODLS-NOT: "no-dls"

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-android34"

@hw_global = global i32 42, align 4

define ptr @get_hw() sanitize_hwaddress {
  ret ptr @hw_global
}

; IR: @hw_global.hwasan = private global {{.*}} #[[ATTR:[0-9]+]]
; IR: attributes #[[ATTR]] = { "no-dls" }

; ASM-NOT: .dlsdata
; ASM-NOT: .dlsbss
; ASM: .data
; ASM: .Lhw_global.hwasan:
; ASM: .section hwasan_globals,"ao",@progbits,.Lhw_global.hwasan

!llvm.module.flags = !{!0, !1, !2}
!0 = !{i32 8, !"PIC Level", i32 2}
!1 = !{i32 7, !"PIE Level", i32 0}
!2 = !{i32 1, !"dls", i32 1}
