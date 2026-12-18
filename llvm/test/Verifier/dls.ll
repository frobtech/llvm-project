; RUN: split-file %s %t
; RUN: llvm-as -disable-output %t/valid.ll
; RUN: not llvm-as -disable-output %t/zero.ll 2>&1 | FileCheck %s --check-prefix=ERR
; RUN: not llvm-as -disable-output %t/bad-val.ll 2>&1 | FileCheck %s --check-prefix=ERR
; RUN: not llvm-as -disable-output %t/bad-type.ll 2>&1 | FileCheck %s --check-prefix=ERR
; RUN: not llvm-as -disable-output %t/bad-str.ll 2>&1 | FileCheck %s --check-prefix=ERR

; ERR: dls metadata value must be i32 1

;--- valid.ll
!llvm.module.flags = !{!0}
!0 = !{i32 1, !"dls", i32 1}

;--- zero.ll
!llvm.module.flags = !{!0}
!0 = !{i32 1, !"dls", i32 0}

;--- bad-val.ll
!llvm.module.flags = !{!0}
!0 = !{i32 1, !"dls", i32 2}

;--- bad-type.ll
!llvm.module.flags = !{!0}
!0 = !{i32 1, !"dls", i64 1}

;--- bad-str.ll
!llvm.module.flags = !{!0}
!0 = !{i32 1, !"dls", !"yes"}
