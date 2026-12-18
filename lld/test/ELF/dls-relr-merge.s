# REQUIRES: x86
## Linker script attempting to merge .relr.dls.dyn into .relr.dyn is rejected.

# RUN: rm -rf %t && split-file %s %t
# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/valid.s -o %t/valid.o
# RUN: not ld.lld -z dls -shared --pack-dyn-relocs=relr -z dls-no-sentinel -T %t/relr-merge.lds %t/valid.o -o /dev/null 2>&1 | FileCheck %s
# RUN: ld.lld -shared --pack-dyn-relocs=relr -z nodls -T %t/relr-merge.lds %t/valid.o -o /dev/null
# CHECK: error: cannot merge .relr.dls.dyn with .relr.dyn in output section .relr.dyn

#--- valid.s
.text
.globl _start
_start:
.Llocal:
  movq rd1@GOTPCREL(%rip), %rax
  movq rb1@GOTPCREL(%rip), %rcx
  ret

.section .data,"aw",@progbits
.balign 8
  .quad .Llocal

.section .dlsdata,"awD",@progbits
.globl rd1
.hidden rd1
rd1:
  .long 1

.section .dlsbss,"awD",@nobits
.globl rb1
.hidden rb1
rb1:
  .zero 4

#--- relr-merge.lds
SECTIONS {
  .relr.dyn : { *(.relr.d*) }
  .dlsdata : { *(.dlsdata) }
  .dlsbss : { *(.dlsbss) }
  .text : { *(.text) }
  .got : { *(.got) }
  .data : { *(.data) }
  .dynamic : { *(.dynamic) }
}
