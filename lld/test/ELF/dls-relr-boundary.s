# REQUIRES: x86
## In an SHT_RELR table, only an address entry is checked for whether it is
## in the PT_DLS image; the words a bitmap entry describes are relative to the
## memory that the address entry selected. So a bitmap never extends across
## the boundary of the PT_DLS image: the first relocated word on the other
## side gets a new address entry. This holds for DT_RELR and DT_DLS_RELR.

# RUN: llvm-mc -filetype=obj -triple=x86_64 %s -o %t.o
# RUN: echo 'SECTIONS { \
# RUN:   .dynsym : { *(.dynsym) } .gnu.hash : { *(.gnu.hash) } \
# RUN:   .hash : { *(.hash) } .dynstr : { *(.dynstr) } \
# RUN:   .rela.dyn : { *(.rela.dyn) } .relr.dyn : { *(.relr.dyn) } \
# RUN:   .relr.dls.dyn : { *(.relr.dls.dyn) } .text : { *(.text) } \
# RUN:   .dynamic : { *(.dynamic) } \
# RUN:   .data : { *(.data) } .dlsdata : { *(.dlsdata) } .data2 : { *(.data2) } }' > %t.lds
# RUN: ld.lld -shared -z dls -z dls-no-sentinel -z pack-relative-relocs -T %t.lds %t.o -o %t.so
# RUN: llvm-readelf -S -l -r %t.so | FileCheck %s

## The three sections are adjacent, with .dlsdata in the middle.
# CHECK:      .data    PROGBITS [[#%x,DATA:]]         {{[0-9a-f]+}} 000020 00 WA
# CHECK-NEXT: .dlsdata PROGBITS {{0*}}[[#%x,DATA+32]] {{[0-9a-f]+}} 000020 00 WAP
# CHECK-NEXT: .data2   PROGBITS {{0*}}[[#%x,DATA+64]] {{[0-9a-f]+}} 000020 00 WA

# CHECK:      DLS {{.*}} 0x{{0*}}[[#%x,DATA+32]] 0x{{0*}}[[#%x,DATA+32]] 0x000020 0x000020

## Relocations with non-DLS targets are at words 0 and 1 of each section.
## Without the boundary rule they would be one address entry and one bitmap.
## Instead each section gets its own address entry, followed by a bitmap for
## its second word only.
# CHECK:      Relocation section '.relr.dyn' at offset {{.*}} contains 6 entries:
# CHECK-NEXT: Index: Entry Address
# CHECK-NEXT: 0000: {{0*}}[[#%x,DATA]] {{0*}}[[#%x,DATA]]
# CHECK-NEXT: 0001: 0000000000000003 {{0*}}[[#%x,DATA+8]]
# CHECK-NEXT: 0002: {{0*}}[[#%x,DATA+32]] {{0*}}[[#%x,DATA+32]]
# CHECK-NEXT: 0003: 0000000000000003 {{0*}}[[#%x,DATA+40]]
# CHECK-NEXT: 0004: {{0*}}[[#%x,DATA+64]] {{0*}}[[#%x,DATA+64]]
# CHECK-NEXT: 0005: 0000000000000003 {{0*}}[[#%x,DATA+72]]

## Relocations with DLS targets are at words 2 and 3 of each section, likewise.
# CHECK:      Relocation section '.relr.dls.dyn' at offset {{.*}} contains 6 entries:
# CHECK-NEXT: Index: Entry Address
# CHECK-NEXT: 0000: {{0*}}[[#%x,DATA+16]] {{0*}}[[#%x,DATA+16]]
# CHECK-NEXT: 0001: 0000000000000003 {{0*}}[[#%x,DATA+24]]
# CHECK-NEXT: 0002: {{0*}}[[#%x,DATA+48]] {{0*}}[[#%x,DATA+48]]
# CHECK-NEXT: 0003: 0000000000000003 {{0*}}[[#%x,DATA+56]]
# CHECK-NEXT: 0004: {{0*}}[[#%x,DATA+80]] {{0*}}[[#%x,DATA+80]]
# CHECK-NEXT: 0005: 0000000000000003 {{0*}}[[#%x,DATA+88]]

.text
.globl f
f:
  ret

.data
.balign 8
nd:
  .quad nd
  .quad nd
  .quad dv
  .quad dv

.section .dlsdata,"awD",@progbits
.balign 8
.hidden dv
dv:
  .quad nd
  .quad nd
  .quad dv
  .quad dv

.section .data2,"aw",@progbits
.balign 8
  .quad nd
  .quad nd
  .quad dv
  .quad dv
