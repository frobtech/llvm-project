# REQUIRES: x86
## When PT_DLS holds only SHT_NOBITS sections, DLS symbol values (arena
## offsets) must still respect each section's alignment relative to the
## p_align-aligned arena base, both with and without a SECTIONS command.
## Also verify empty SHF_DLS sections still produce p_memsz >= 1, and that
## misaligning the first SHF_DLS section below PT_DLS p_align is rejected.

# RUN: rm -rf %t && split-file %s %t

# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/nobits.s -o %t/nobits.o
# RUN: ld.lld -z dls -z dls-no-sentinel -shared %t/nobits.o -o %t/nobits.so
# RUN: llvm-readelf -l -s %t/nobits.so | FileCheck %s
# RUN: ld.lld -z dls -z dls-no-sentinel -shared -T %t/nobits.lds %t/nobits.o -o %t/nobits-lds.so
# RUN: llvm-readelf -l -s %t/nobits-lds.so | FileCheck %s

## my_bss (4 bytes, align 4) comes first; .dlsbss is 64-aligned.
# CHECK:      DLS 0x000000 0x0000000000000000 0x0000000000000000 0x000000 0x000080 R 0x40
# CHECK-DAG:  {{0+}}0 4 OBJECT GLOBAL DEFAULT DLS small
# CHECK-DAG:  {{0+}}40 64 OBJECT GLOBAL DEFAULT DLS big

## An empty SHF_DLS section still produces a valid PT_DLS with p_memsz == 1.
# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/empty.s -o %t/empty.o
# RUN: ld.lld -z dls -z dls-no-sentinel -shared %t/empty.o -o %t/empty.so
# RUN: llvm-readelf -l %t/empty.so | FileCheck %s --check-prefix=EMPTY
# EMPTY: DLS 0x000000 0x0000000000000000 0x0000000000000000 0x000000 0x000001 R 0x1
# EMPTY: Section to Segment mapping:
# EMPTY: {{[0-9]+}}     .dlsdata

## A linker script that places the first SHF_DLS section at an address not
## aligned to PT_DLS p_align is diagnosed.
# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/align-err.s -o %t/align-err.o
# RUN: not ld.lld -z dls -z dls-no-sentinel -shared -T %t/misalign.lds %t/align-err.o -o /dev/null 2>&1 \
# RUN:   | FileCheck %s --check-prefix=MISALIGN
# MISALIGN: error: first SHF_DLS output section .dlsdata address 0x1004 is not aligned to PT_DLS alignment 0x40

#--- nobits.s
.data
.quad 0

.section my_bss,"awD",@nobits
.balign 4
.globl small
.type small,@object
small:
.zero 4
.size small, 4

.section .dlsbss,"awD",@nobits
.balign 64
.globl big
.type big,@object
big:
.zero 64
.size big, 64

#--- nobits.lds
SECTIONS {
  .text : { *(.text) }
  .data : { *(.data) }
  my_bss : { *(my_bss) }
  .dlsbss : { *(.dlsbss) }
}

#--- empty.s
.section .dlsdata,"awD",@progbits

#--- align-err.s
.section .dlsdata,"awD",@progbits
.balign 4
  .long 1

.section .dlsbss,"awD",@nobits
.balign 64
  .zero 64

#--- misalign.lds
SECTIONS {
  .text : { *(.text) }
  .dlsdata 0x1004 : { *(.dlsdata) }
  .dlsbss : { *(.dlsbss) }
  .dynamic : { *(.dynamic) }
}
