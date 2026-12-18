# REQUIRES: x86
## Test x86-64 GOT relaxation suppression under -z dls vs GOT-to-PC-relative
## relaxation re-enablement under -z nodls, x86-64 GOT64 large model, and
## i386 GOT32X with R_386_DLS_RELATIVE.

# RUN: rm -rf %t && split-file %s %t

## 1. x86-64: REX_GOTPCRELX and GOT64 (large code model) work under -z dls;
## REX_GOTPCRELX relaxes to leaq under -z nodls.
# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/x86_64.s -o %t/x86_64.o
# RUN: ld.lld -z dls -pie %t/x86_64.o -o %t/x86_64-dls
# RUN: llvm-objdump -d %t/x86_64-dls | FileCheck %s --check-prefix=X64-DLS-DIS
# RUN: llvm-readobj -l -r --symbols %t/x86_64-dls | FileCheck %s --check-prefix=X64-DLS
# X64-DLS-DIS: movq {{.*}}(%rip), %rax
# X64-DLS-DIS: movabsq ${{[-0-9xA-Fa-f]+}}, %rdx
# X64-DLS:     Type: PT_DLS (0x8)
# X64-DLS:     R_X86_64_DLS_RELATIVE - 0x4
# X64-DLS:     Section ({{.*}}) .relr.dls.dyn {
# X64-DLS:     Name: hidden_var
# X64-DLS:     Section: DLS (0xFFF3)

# RUN: ld.lld -pie -z nodls %t/x86_64.o -o %t/x86_64-nodls
# RUN: llvm-objdump -d %t/x86_64-nodls | FileCheck %s --check-prefix=X64-NODLS-DIS
# RUN: llvm-readobj -S -l -r %t/x86_64-nodls | FileCheck %s --check-prefix=X64-NODLS
# X64-NODLS-DIS: leaq {{.*}}(%rip), %rax
# X64-NODLS-NOT: Name: .dlsdata
# X64-NODLS-NOT: Name: .dlsbss
# X64-NODLS:     Name: .data
# X64-NODLS:     Name: .bss
# X64-NODLS-NOT: R_X86_64_DLS_RELATIVE
# X64-NODLS-NOT: PT_DLS

## 2. 32-bit i386 (GOT32X + R_386_DLS_RELATIVE).
# RUN: llvm-mc -filetype=obj -triple=i686 %t/i386.s -o %t/i386.o
# RUN: ld.lld -z dls -shared %t/i386.o -o %t/i386.so
# RUN: ld.lld -z dls -shared --no-apply-dynamic-relocs %t/i386.o -o /dev/null
# RUN: llvm-readobj -r %t/i386.so | FileCheck %s --check-prefix=I386
# I386: R_386_DLS_RELATIVE -
# I386: Section ({{.*}}) .relr.dls.dyn {
# I386:   R_386_DLS_RELATIVE -

#--- x86_64.s
.text
.globl _start
_start:
  movq hidden_var@GOTPCREL(%rip), %rax
  movq hidden_bss@GOTPCREL(%rip), %rcx
  leaq _GLOBAL_OFFSET_TABLE_(%rip), %r11
  movabsq $hidden_var@GOT, %rdx
  ret

.section .dlsdata.hidden_var,"awD",@progbits
.balign 4
.globl hidden_var
.hidden hidden_var
hidden_var:
  .long 11

.section .dlsbss.hidden_bss,"awD",@nobits
.balign 4
.globl hidden_bss
.hidden hidden_bss
hidden_bss:
  .zero 4

#--- i386.s
.text
.globl get_v32
get_v32:
  call .Lgetpc
.Lgetpc:
  popl %ebx
  addl $_GLOBAL_OFFSET_TABLE_+(. - .Lgetpc), %ebx
  movl v32@GOT(%ebx), %eax
  ret

.section .dlsdata,"awD",@progbits
.balign 4
.globl v32
.hidden v32
v32:
  .long v32
