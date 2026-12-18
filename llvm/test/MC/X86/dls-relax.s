# RUN: split-file %s %t
# RUN: llvm-mc -triple=x86_64-unknown-linux-gnu -show-encoding %t/valid.s | FileCheck %s --check-prefix=ASM
# RUN: llvm-mc -filetype=obj -triple=x86_64-unknown-linux-gnu --reloc-section-sym=all %t/valid.s -o %t/valid.o
# RUN: llvm-readobj -r --symbols %t/valid.o | FileCheck %s --check-prefix=OBJ
# RUN: llvm-objcopy -X %t/valid.o %t/discard-locals.o
# RUN: llvm-readobj -r --symbols %t/discard-locals.o | FileCheck %s --check-prefix=OBJ
# RUN: llvm-objcopy -x %t/valid.o %t/discard-all.o
# RUN: llvm-readobj -r --symbols %t/discard-all.o | FileCheck %s --check-prefix=OBJ
# RUN: obj2yaml %t/valid.o | yaml2obj - | llvm-readobj -r %t/valid.o - | FileCheck %s --check-prefix=YAML
# RUN: not llvm-mc -filetype=obj -triple=x86_64-unknown-linux-gnu %t/err64.s -o /dev/null 2>&1 | FileCheck %s --check-prefix=ERR64
# RUN: not llvm-mc -filetype=obj -triple=x86_64-unknown-linux-gnux32 %t/errx32.s -o /dev/null 2>&1 | FileCheck %s --check-prefix=ERRX32
# RUN: not llvm-mc -filetype=obj -triple=i386-unknown-linux-gnu %t/err32.s -o /dev/null 2>&1 | FileCheck %s --check-prefix=ERR32

#--- valid.s
.text
.globl test_x86_dls
test_x86_dls:
.Ldls_got_load0:
  movq target_var@GOTPCREL(%rip), %rax
# ASM: movl .Ldls_got_load0@DLS(%rax), %ecx # encoding: [0x8b,0x88,A,A,A,A]
# ASM-NEXT: # fixup A - offset: 2, value: .Ldls_got_load0@DLS, kind: reloc_dls_disp32
  movl .Ldls_got_load0@DLS(%rax), %ecx
# ASM: movl $42, .Ldls_got_load0@DLS+16(%rax) # encoding: [0xc7,0x80,A,A,A,A,0x2a,0x00,0x00,0x00]
  movl $42, .Ldls_got_load0@DLS+16(%rax)
# ASM: leaq .Ldls_got_load0@DLS(%rax), %rax # encoding: [0x48,0x8d,0x80,A,A,A,A]
  leaq .Ldls_got_load0@DLS(%rax), %rax

.Ltemp_got_load:
  movq target_var@GOTPCREL(%rip), %r12
# ASM: movq .Ltemp_got_load@DLS+8(%r12), %rdx # encoding: [0x49,0x8b,0x94,0x24,A,A,A,A]
  movq .Ltemp_got_load@DLS+8(%r12), %rdx
  retq

# OBJ:      Relocations [
# OBJ-NEXT:   Section ({{.*}}) .rela.text {
# OBJ-NEXT:     0x3 R_X86_64_REX_GOTPCRELX target_var 0xFFFFFFFFFFFFFFFC
# OBJ-NEXT:     0x9 R_X86_64_DLS_DISP32 .Ldls_got_load0 0x0
# OBJ-NEXT:     0xF R_X86_64_DLS_DISP32 .Ldls_got_load0 0x10
# OBJ-NEXT:     0x1A R_X86_64_DLS_DISP32 .Ldls_got_load0 0x0
# OBJ-NEXT:     0x21 R_X86_64_REX_GOTPCRELX target_var 0xFFFFFFFFFFFFFFFC
# OBJ-NEXT:     0x29 R_X86_64_DLS_DISP32 .Ltemp_got_load 0x8
# OBJ-NEXT:   }
# OBJ-NEXT: ]

# OBJ:      Name: .Ldls_got_load0 (
# OBJ-NEXT: Value: 0x0
# OBJ-NEXT: Size: 0
# OBJ-NEXT: Binding: Local
# OBJ-NEXT: Type: None
# OBJ:      Name: .Ltemp_got_load (
# OBJ-NEXT: Value: 0x1E
# OBJ-NEXT: Size: 0
# OBJ-NEXT: Binding: Local
# OBJ-NEXT: Type: None

# YAML: R_X86_64_DLS_DISP32 .Ldls_got_load0 0x0
# YAML: R_X86_64_DLS_DISP32 .Ldls_got_load0 0x0

#--- err64.s
.text
.Ldls_got_load0:
# ERR64: error: unsupported relocation type
  movl .Ldls_got_load0@DLS(%rip), %eax
# ERR64: error: unsupported relocation type
  movl $.Ldls_got_load0@DLS, %eax
# ERR64: error: unsupported relocation type
  addq $.Ldls_got_load0@DLS+8, %rcx
# ERR64: error: unsupported relocation type
  .long .Ldls_got_load0@DLS
# ERR64: error: unsupported relocation type
  .quad .Ldls_got_load0@DLS
# ERR64: error: unsupported relocation type
  movl %fs:.Ldls_got_load0@DLS(%rax), %eax
# ERR64: error: unsupported relocation type
  movl .Ldls_got_load0@DLS(%eax), %ecx
# ERR64: error: unsupported relocation type
  movl .Ldls_got_load0@DLS(%esp), %ecx

#--- errx32.s
.text
.Ldls_got_load0:
# ERRX32: error: unsupported relocation type
  movl .Ldls_got_load0@DLS(%rax), %ecx

#--- err32.s
.text
.Ldls_got_load0:
# ERR32: error: unsupported relocation type
  movl .Ldls_got_load0@DLS(%eax), %ecx
