# REQUIRES: x86
## Order of dynamic relocations in .rela.dyn with DLS. Eligible DLS relative
## relocations are packed into .relr.dls.dyn. Unpacked R_*_DLS_RELATIVE
## relocations follow the R_*_RELATIVE prefix counted by DT_RELACOUNT and
## precede every symbolic relocation; R_*_IRELATIVE comes last. A loader that
## calls IFUNC resolvers while it applies symbolic or IRELATIVE relocations
## therefore sees every DLS pointer already relocated. This holds with
## -z combreloc (default), with -z nocombreloc, and with Android packed
## relocations.

# RUN: llvm-mc -filetype=obj -triple=x86_64 %s -o %t.o

# RUN: ld.lld -shared -z dls %t.o -o %t.so
# RUN: llvm-readelf -r -d %t.so | FileCheck %s --check-prefixes=CHECK,COUNT,IREL

# RUN: ld.lld -shared -z dls -z nocombreloc %t.o -o %t.nocomb.so
# RUN: llvm-readelf -r -d %t.nocomb.so | FileCheck %s --check-prefixes=CHECK,NOCOUNT,IREL

## With Android packed relocations, R_*_IRELATIVE is in .rela.plt instead.
# RUN: ld.lld -shared -z dls --pack-dyn-relocs=android %t.o -o %t.android.so
# RUN: llvm-readelf -r %t.android.so | FileCheck %s --check-prefixes=CHECK,ANDROID

## With -z pack-relative-relocs the R_*_RELATIVE prefix moves to .relr.dyn.
# RUN: ld.lld -shared -z dls -z pack-relative-relocs %t.o -o %t.relr.so
# RUN: llvm-readelf -r %t.relr.so | FileCheck %s --check-prefixes=RELR,IREL

# COUNT:       (RELACOUNT) 2
# NOCOUNT-NOT: RELACOUNT

# CHECK:       Relocation section '.rela.dyn'
# CHECK-NEXT:  Offset
# CHECK-NEXT:  R_X86_64_RELATIVE
# CHECK-NEXT:  R_X86_64_RELATIVE
# CHECK-NEXT:  R_X86_64_DLS_RELATIVE
# CHECK-NEXT:  R_X86_64_DLS_RELATIVE
# CHECK-NEXT:  R_X86_64_{{GLOB_DAT|64}} {{.*}} ext + 0
# CHECK-NEXT:  R_X86_64_{{GLOB_DAT|64}} {{.*}} ext + 0

# RELR:        Relocation section '.rela.dyn'
# RELR-NEXT:   Offset
# RELR-NEXT:   R_X86_64_DLS_RELATIVE
# RELR-NEXT:   R_X86_64_DLS_RELATIVE
# RELR-NEXT:   R_X86_64_{{GLOB_DAT|64}} {{.*}} ext + 0
# RELR-NEXT:   R_X86_64_{{GLOB_DAT|64}} {{.*}} ext + 0

# IREL-NEXT:   R_X86_64_IRELATIVE
# IREL-EMPTY:
# ANDROID-EMPTY:

# CHECK:       Relocation section '.relr.dls.dyn'
# RELR:        Relocation section '.relr.dyn'
# RELR:        Relocation section '.relr.dls.dyn'

# ANDROID:     Relocation section '.rela.plt'
# ANDROID:     R_X86_64_IRELATIVE

.text
.globl resolver
.type resolver,@function
resolver:
  ret

.type ifn,@gnu_indirect_function
.hidden ifn
.globl ifn
.set ifn, resolver

.globl use
.type use,@function
use:
  movq ext@GOTPCREL(%rip), %rax
  movq dv@GOTPCREL(%rip), %rax
  call ifn@PLT
  ret

## Ordinary writable data: two R_X86_64_RELATIVE and one symbolic relocation.
.data
.balign 8
local:
  .quad local
  .quad local+8
  .quad ext

## DLS data: an aligned pointer that is packed into .relr.dls.dyn (as is the
## GOT slot for dv), and two pointers at odd offsets that cannot be packed.
.section .dlsdata,"awD",@progbits
.balign 8
.globl dv
.hidden dv
dv:
  .quad dv
  .byte 0
  .quad dv+8
  .quad dv+16
