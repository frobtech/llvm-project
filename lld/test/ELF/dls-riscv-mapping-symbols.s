# REQUIRES: riscv
## RISC-V mapping symbols in an SHF_DLS section, including the $x<isa> form,
## keep their output section index instead of becoming SHN_DLS symbols.

# RUN: llvm-mc -filetype=obj -triple=riscv64 %s -o %t.o
# RUN: ld.lld -z dls -shared %t.o -o %t.so
# RUN: llvm-readelf -S -s %t.so | FileCheck %s

# CHECK:      [[#%u,IDX:]]] .dlsdata
# CHECK:      NOTYPE LOCAL DEFAULT [[#IDX]] $d
# CHECK-NEXT: NOTYPE LOCAL DEFAULT [[#IDX]] $xrv64i2p1_zba1p0
# CHECK-NEXT: NOTYPE LOCAL DEFAULT [[#IDX]] $d
# CHECK:      NOTYPE GLOBAL DEFAULT DLS v

.text
.globl _start
_start:
  ret

.section .dlsdata,"awD",@progbits
.balign 4
.globl v
v:
  .word 1
.option push
.option arch, +zba
  sh1add a0, a0, a1
.option pop
  .word 2
