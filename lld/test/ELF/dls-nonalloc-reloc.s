# REQUIRES: x86
## Test static address-width absolute relocations in non-SHF_ALLOC sections
## targeting SHF_DLS symbols (gABI): encode zero-based DLS byte offset with MSB
## set on LP64 (R_X86_64_64), i386 (R_386_32), and ILP32 (R_X86_64_32), handle
## STT_SECTION symbols, resolve normally under -z nodls, and reject negative or
## >= 0x7fff...fffe offsets.

# RUN: rm -rf %t && split-file %s %t

## 1. LP64 (x86_64, R_X86_64_64): symbol, symbol+addend, STT_SECTION+addend,
## max valid offset (0x7ffffffffffffffd), and non-DLS symbol.
# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/lp64.s -o %t/lp64.o
# RUN: ld.lld -z dls -shared %t/lp64.o -o %t/lp64.so
# RUN: llvm-objdump -s -j .meta %t/lp64.so | FileCheck %s --check-prefix=LP64
# LP64:      Contents of section .meta:
# LP64-NEXT:  0000 00000000 00000080 0c000000 00000080
# LP64-NEXT:  0010 04000000 00000080 fdffffff ffffffff
# LP64-NEXT:  0020 {{[0-9a-f]{8} [0-9a-f]{7}[0-7]}}

## Under -z nodls, the same relocations resolve to ordinary PT_LOAD VAs (MSB clear).
# RUN: ld.lld -z nodls -shared %t/lp64.o -o %t/lp64-nodls.so
# RUN: llvm-objdump -s -j .meta %t/lp64-nodls.so | FileCheck %s --check-prefix=LP64-NODLS
# LP64-NODLS:      Contents of section .meta:
# LP64-NODLS-NEXT:  0000 {{[0-9a-f]{8} [0-9a-f]{7}[0-7]}}

## 2. i386 (R_386_32): symbol, symbol-4, STT_SECTION+8, and max valid 0x7ffffffd.
# RUN: llvm-mc -filetype=obj -triple=i386 %t/i386.s -o %t/i386.o
# RUN: ld.lld -z dls -shared %t/i386.o -o %t/i386.so
# RUN: llvm-objdump -s -j .meta %t/i386.so | FileCheck %s --check-prefix=I386
# I386:      Contents of section .meta:
# I386-NEXT:  0000 00000080 04000080 08000080 fdffffff

## 3. ILP32 x32 (R_X86_64_32): symbol, symbol+4, STT_SECTION+8, and max valid 0x7ffffffd.
# RUN: llvm-mc -filetype=obj -triple=x86_64-gnux32 %t/x32.s -o %t/x32.o
# RUN: ld.lld -z dls -shared %t/x32.o -o %t/x32.so
# RUN: llvm-objdump -s -j .meta %t/x32.so | FileCheck %s --check-prefix=X32
# X32:      Contents of section .meta:
# X32-NEXT:  0000 00000080 0c000080 08000080 fdffffff

## 4. Overflow errors: negative offset and >= maxOff (0x7fff...fffe) on LP64 and i386.
# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/lp64-err.s -o %t/lp64-err.o
# RUN: not ld.lld -z dls -shared %t/lp64-err.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=ERR64
# ERR64: error: {{.*}}:(.meta+0x0): relocation R_X86_64_64 out of range for DLS symbol 'dls_a'
# ERR64: error: {{.*}}:(.meta+0x8): relocation R_X86_64_64 out of range for DLS symbol 'dls_a'

# RUN: llvm-mc -filetype=obj -triple=i386 %t/i386-err.s -o %t/i386-err.o
# RUN: not ld.lld -z dls -shared %t/i386-err.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=ERR32
# ERR32: error: {{.*}}:(.meta+0x0): relocation R_386_32 out of range for DLS symbol 'dls_a'
# ERR32: error: {{.*}}:(.meta+0x4): relocation R_386_32 out of range for DLS symbol 'dls_a'

#--- lp64.s
.section .rodata,"a",@progbits
.globl ro_sym
ro_sym:
  .quad 0

.section .dlsdata,"awD",@progbits
.balign 8
.globl dls_a, dls_b
dls_a:
  .quad 1
dls_b:
  .quad 2
.Lsec_inner:
  .quad 3

.section .meta,"",@progbits
  .quad dls_a
  .quad dls_b + 4
  .quad .dlsdata + 4
  .quad dls_a + 0x7ffffffffffffffd
  .quad ro_sym

#--- i386.s
.section .dlsdata,"awD",@progbits
.balign 4
.globl dls_a, dls_b
dls_a:
  .long 1
  .long 2
dls_b:
  .long 3

.section .meta,"",@progbits
  .long dls_a
  .long dls_b - 4
  .long .dlsdata + 8
  .long dls_a + 0x7ffffffd

#--- x32.s
.section .dlsdata,"awD",@progbits
.balign 4
.globl dls_a, dls_b
dls_a:
  .long 1
  .long 2
dls_b:
  .long 3

.section .meta,"",@progbits
  .long dls_a
  .long dls_b + 4
  .long .dlsdata + 8
  .long dls_a + 0x7ffffffd

#--- lp64-err.s
.section .dlsdata,"awD",@progbits
.balign 8
.globl dls_a
dls_a:
  .quad 1

.section .meta,"",@progbits
  .quad dls_a - 1
  .quad dls_a + 0x7ffffffffffffffe

#--- i386-err.s
.section .dlsdata,"awD",@progbits
.balign 4
.globl dls_a
dls_a:
  .long 1

.section .meta,"",@progbits
  .long dls_a - 1
  .long dls_a + 0x7ffffffe
