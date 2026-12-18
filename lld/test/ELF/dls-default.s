# REQUIRES: x86
## DLS needs support in the dynamic loader, so a final link reduces SHF_DLS
## sections to ordinary data unless -z dls is given: the flag is dropped and
## .dlsdata[.*] and .dlsbss[.*] are renamed to .data[.*] and .bss[.*].
## A relocatable link always preserves SHF_DLS and accepts both options.

# RUN: llvm-mc -filetype=obj -triple=x86_64 %s -o %t.o

# RUN: ld.lld -shared %t.o -o %t.so
# RUN: llvm-readelf -S -l -r -d %t.so | FileCheck %s --check-prefix=NODLS \
# RUN:   --implicit-check-not=.dls --implicit-check-not=' WAP ' \
# RUN:   --implicit-check-not=DLS_ --implicit-check-not='{{^ +DLS }}'
# RUN: ld.lld -shared -z nodls %t.o -o %t.nodls.so
# RUN: cmp %t.so %t.nodls.so
# RUN: ld.lld -shared -z dls -z nodls %t.o -o %t.last.so
# RUN: cmp %t.so %t.last.so
# RUN: ld.lld -pie %t.o -o %t.pie
# RUN: llvm-readelf -S -l -r -d %t.pie | FileCheck %s --check-prefix=NODLS \
# RUN:   --implicit-check-not=.dls --implicit-check-not=' WAP ' \
# RUN:   --implicit-check-not=DLS_ --implicit-check-not='{{^ +DLS }}'

# NODLS: .data  PROGBITS {{.*}} 000018 00 WA
# NODLS: custom PROGBITS {{.*}} 000008 00 WA
# NODLS: .bss   NOBITS   {{.*}} 000010 00 WA

## The renamed sections have exactly the names a non-DLS compile would use.
# RUN: echo 'SECTIONS { .text : { *(.text) } d0 : { *(.data) } d1 : { *(.data.one) } d2 : { *(.data.two.x) } b0 : { *(.bss) } b1 : { *(.bss.one) } custom : { *(custom) } }' > %t.lds
# RUN: ld.lld -shared --threads=4 -T %t.lds %t.o %t.o -z muldefs -o %t.lds.so
# RUN: llvm-readelf -S %t.lds.so | FileCheck %s --check-prefix=NAMES

# NAMES:      d0     PROGBITS {{.*}} 000010 00 WA
# NAMES-NEXT: d1     PROGBITS {{.*}} 000010 00 WA
# NAMES-NEXT: d2     PROGBITS {{.*}} 000010 00 WA
# NAMES-NEXT: b0     NOBITS   {{.*}} 000010 00 WA
# NAMES-NEXT: b1     NOBITS   {{.*}} 000010 00 WA
# NAMES-NEXT: custom PROGBITS {{.*}} 000010 00 WA
# NAMES-NOT:  .dls

## -z dls keeps them.
# RUN: ld.lld -shared -z dls -z dls-no-sentinel %t.o -o %t.dls.so
# RUN: llvm-readelf -S -l %t.dls.so | FileCheck %s --check-prefix=DLS
# RUN: ld.lld -shared -z nodls -z dls -z dls-no-sentinel %t.o -o %t.dls2.so
# RUN: cmp %t.dls.so %t.dls2.so

# DLS: .dlsdata PROGBITS {{.*}} WAP
# DLS: custom   PROGBITS {{.*}} WAP
# DLS: .dlsbss  NOBITS   {{.*}} WAP
# DLS: {{^}}  DLS {{.*}} R

## -r preserves SHF_DLS whichever option is given, without diagnostics.
# RUN: ld.lld -r %t.o -o %t.r.o 2>&1 | count 0
# RUN: ld.lld -r -z nodls %t.o -o %t.r1.o 2>&1 | count 0
# RUN: ld.lld -r -z dls %t.o -o %t.r2.o 2>&1 | count 0
# RUN: cmp %t.r.o %t.r1.o
# RUN: cmp %t.r.o %t.r2.o
# RUN: llvm-readelf -S %t.r.o | FileCheck %s --check-prefix=RELOC

# RELOC: .dlsdata       PROGBITS {{.*}} WAP
# RELOC: .dlsdata.one   PROGBITS {{.*}} WAP
# RELOC: .dlsdata.two.x PROGBITS {{.*}} WAP
# RELOC: .dlsbss        NOBITS   {{.*}} WAP
# RELOC: .dlsbss.one    NOBITS   {{.*}} WAP
# RELOC: custom         PROGBITS {{.*}} WAP

.text
.globl _start
_start:
  movq v@GOTPCREL(%rip), %rax
  ret

.section .dlsdata,"awD",@progbits
.globl v
v:
  .quad 1
.section .dlsdata.one,"awD",@progbits
  .quad 2
.section .dlsdata.two.x,"awD",@progbits
  .quad 3
.section .dlsbss,"awD",@nobits
  .quad 0
.section .dlsbss.one,"awD",@nobits
  .quad 0
.section custom,"awD",@progbits
  .quad 4
