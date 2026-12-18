; RUN: llc -mtriple=x86_64-unknown-linux-gnu -relocation-model=pic -emulated-tls < %s | FileCheck %s

;; The control variable that emulated TLS creates for a thread-local variable
;; is not placed in ELF Dynamically Linked Storage.

@tls_var = hidden thread_local global i32 5, align 4
@plain_var = hidden global i32 6, align 4

define ptr @get_tls() {
  %p = call ptr @llvm.threadlocal.address.p0(ptr @tls_var)
  ret ptr %p
}

declare ptr @llvm.threadlocal.address.p0(ptr)

; CHECK:     .section .dlsdata,"awD",@progbits
; CHECK:     plain_var:
; CHECK:     .data
; CHECK-NOT: .section
; CHECK:     __emutls_v.tls_var:

!llvm.module.flags = !{!0, !1}
!0 = !{i32 8, !"PIC Level", i32 2}
!1 = !{i32 1, !"dls", i32 1}
