# REQUIRES: aarch64
## Test AArch64 ADR_GOT_PAGE/LD64_GOT_LO12_NC relaxation suppression,
## PAuth R_AARCH64_AUTH_DLS_RELATIVE, .dlsbss-only compact file offsets,
## and $d mapping symbol preservation.

# RUN: rm -rf %t && split-file %s %t

## 1. AArch64: ADR_GOT_PAGE + LD64_GOT_LO12_NC stays adrp+ldr under -z dls,
## relaxes under -z nodls, and PAuth emits R_AARCH64_AUTH_DLS_RELATIVE.
# RUN: llvm-mc -filetype=obj -triple=aarch64 -mattr=+pauth %t/aarch64.s -o %t/aarch64.o
# RUN: ld.lld -z dls -pie %t/aarch64.o -o %t/aa64-dls
# RUN: llvm-objdump -D -j .text -j .dlsdata %t/aa64-dls | FileCheck %s --check-prefix=AA64-DLS-DIS
# RUN: llvm-readobj -l -r --symbols %t/aa64-dls | FileCheck %s --check-prefix=AA64-DLS
# AA64-DLS-DIS: <.dlsdata>:
# AA64-DLS-DIS-NEXT: .word 0x00000016
# AA64-DLS-DIS: adrp x0, 0x
# AA64-DLS-DIS-NEXT: ldr x0, [x0, #
# AA64-DLS:     Type: PT_DLS (0x8)
# AA64-DLS:     R_AARCH64_AUTH_DLS_RELATIVE - 0x4
# AA64-DLS:     R_AARCH64_AUTH_DLS_RELATIVE - 0x4
# AA64-DLS:     R_AARCH64_DLS_RELATIVE -
# AA64-DLS:     Name: $d
# AA64-DLS:     Type: None
# AA64-DLS-NOT: Section: DLS
# AA64-DLS:     Section: .dlsdata

# RUN: ld.lld -z dls -pie --apply-dynamic-relocs %t/aarch64.o -o %t/aa64-dls-apply
# RUN: llvm-objdump -s -j .data.rel.ro %t/aa64-dls-apply | FileCheck %s --check-prefix=AA64-DLS-APPLY
# AA64-DLS-APPLY:      Contents of section .data.rel.ro:
# AA64-DLS-APPLY-NEXT:  {{[0-9a-f]+}} 04000000 2a000020

# RUN: ld.lld -pie -z nodls %t/aarch64.o -o %t/aa64-nodls
# RUN: llvm-objdump -d %t/aa64-nodls | FileCheck %s --check-prefix=AA64-NODLS-DIS
# RUN: llvm-readobj -l -r %t/aa64-nodls | FileCheck %s --check-prefix=AA64-NODLS
# AA64-NODLS-DIS-NOT: ldr x0,
# AA64-NODLS-NOT: R_AARCH64_DLS_RELATIVE
# AA64-NODLS-NOT: R_AARCH64_AUTH_DLS_RELATIVE
# AA64-NODLS-NOT: PT_DLS

# RUN: llvm-mc -filetype=obj -triple=aarch64 %t/aarch64-bssonly.s -o %t/aa64-bssonly.o
# RUN: ld.lld -z dls -shared %t/aa64-bssonly.o -o %t/aa64-bssonly.so
# RUN: llvm-readelf -l %t/aa64-bssonly.so | FileCheck %s --check-prefix=AA64-BSSONLY
# AA64-BSSONLY: LOAD 0x000{{[0-9a-f][0-9a-f][0-9a-f]}} {{.*}} R E 0x10000
# AA64-BSSONLY: DLS 0x000000 0x0000000000000000 0x0000000000000000 0x000000 0x000010 R 0x10
# AA64-BSSONLY: 04 .dlsbss

#--- aarch64.s
.text
.globl _start
_start:
  adrp x0, :got:hidden_var
  ldr x0, [x0, :got_lo12:hidden_var]
  adrp x1, :got_auth:hidden_var_auth
  add x1, x1, :got_auth_lo12:hidden_var_auth
  ret

.section .dlsdata.hidden_var,"awD",@progbits
.balign 4
.globl hidden_var
.hidden hidden_var
hidden_var:
  .word 22

.section .dlsdata.hidden_var_auth,"awD",@progbits
.balign 4
.globl hidden_var_auth
.hidden hidden_var_auth
hidden_var_auth:
  .word 33

.section .data.rel.ro,"aw",@progbits
.balign 8
  .quad hidden_var_auth@AUTH(da,42)

#--- aarch64-bssonly.s
.text
.globl fn
fn:
  adrp x0, :got:bvar
  ldr x0, [x0, :got_lo12:bvar]
  ret

.section .dlsbss,"awD",@nobits
.balign 16
.globl bvar
.hidden bvar
bvar:
  .zero 16
