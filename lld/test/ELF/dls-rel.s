# REQUIRES: x86
## -z rel with DLS: dynamic relocations become SHT_REL and their addends are
## written in place. For a DLS target the implicit addend is an offset into
## the DLS arena, whether the relocated location is DLS or not, and for a
## relocated location in .dlsdata the addend is written into the DLS
## initialization image.

# RUN: llvm-mc -filetype=obj -triple=x86_64 %s -o %t.o
# RUN: ld.lld -shared -z dls -z rel -z nopack-relative-relocs %t.o -o %t.so
# RUN: llvm-readelf -S -r -x .dlsdata -x .data -x .got %t.so | FileCheck %s --check-prefixes=CHECK,NOPACK
# RUN: ld.lld -shared -z dls -z rel -z pack-relative-relocs %t.o -o %t.relr.so
# RUN: llvm-readelf -S -r -x .dlsdata -x .data -x .got %t.relr.so | FileCheck %s --check-prefixes=CHECK,PACK

# CHECK:       .dlsdata PROGBITS 0000000000000[[#%x,DLS:]]
# CHECK:       .data    PROGBITS 000000000000[[#%x,DATA:]]

# CHECK:       Relocation section '.rel.dyn'
# CHECK-NEXT:  Offset
## Non-DLS targets use R_X86_64_RELATIVE even at DLS locations.
# NOPACK-NEXT: {{0*}}[[#DLS+16]] {{.*}} R_X86_64_RELATIVE
# CHECK-NEXT:  {{0*}}[[#DLS+41]] {{.*}} R_X86_64_RELATIVE
# NOPACK-NEXT: {{0*}}[[#DATA+8]] {{.*}} R_X86_64_RELATIVE
## DLS targets at odd offsets cannot be packed.
# CHECK-NEXT:  {{0*}}[[#DLS+33]] {{.*}} R_X86_64_DLS_RELATIVE
# CHECK-NEXT:  {{0*}}[[#DATA+17]] {{.*}} R_X86_64_DLS_RELATIVE
# CHECK-NEXT:  {{0*}}[[#DLS+24]] {{.*}} R_X86_64_64 {{.*}} ext
# CHECK-NEXT:  R_X86_64_GLOB_DAT {{.*}} ext
# CHECK-NEXT:  {{0*}}[[#DLS+8]] {{.*}} R_X86_64_64 {{.*}} use
# CHECK-EMPTY:

# PACK:        Relocation section '.relr.dyn' {{.*}} contains 2 entries:
# PACK:        0000: {{0*}}[[#DLS+16]]
# PACK-NEXT:   0001: {{0*}}[[#DATA+8]]

## The aligned DLS targets: dv+0, the GOT slot for dv, and ndls+0.
# CHECK:       Relocation section '.relr.dls.dyn' {{.*}} contains 3 entries:
# CHECK:       0000: {{0*}}[[#DLS]]
# CHECK:       0002: {{0*}}[[#DATA]]

## dv+0: arena offset 16. dv+16: link-time address of ndls+8. dv+24: addend 5.
## dv+33: arena offset 40. dv+41: link-time address of ndls+16.
# CHECK:       Hex dump of section '.dlsdata':
# CHECK-NEXT:  10000000 00000000 00000000 00000000
# CHECK-NEXT:  {{[0-9a-f]+}}0000 00000000 05000000 00000000
# CHECK-NEXT:  00280000 00000000 00{{[0-9a-f]+}}00 00000000
# CHECK-NEXT:  00

## The GOT slot for dv holds arena offset 0, and the slot for ext is zero.
# CHECK:       Hex dump of section '.got':
# CHECK-NEXT:  00000000 00000000 00000000 00000000

## ndls+0: arena offset 24. ndls+8: its own address. ndls+17: arena offset 32.
# CHECK:       Hex dump of section '.data':
# CHECK-NEXT:  18000000 00000000 {{[0-9a-f]+}}0000 00000000
# CHECK-NEXT:  00200000 00000000 00

.text
.globl use
.type use,@function
use:
  movq dv@GOTPCREL(%rip), %rax
  movq ext@GOTPCREL(%rip), %rax
  ret

.data
.balign 8
ndls:
  .quad dv+24
  .quad ndls+8
  .byte 0
  .quad dv+32

.section .dlsdata,"awD",@progbits
.balign 8
.globl dv
.hidden dv
dv:
  .quad dv+16
  .quad use
  .quad ndls+8
  .quad ext+5
  .byte 0
  .quad dv+40
  .quad ndls+16
