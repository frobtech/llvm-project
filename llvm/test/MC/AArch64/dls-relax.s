// RUN: split-file %s %t
// RUN: llvm-mc -triple=aarch64-unknown-linux-gnu -show-encoding %t/valid.s | FileCheck %s --check-prefix=ASM
// RUN: llvm-mc -filetype=obj -triple=aarch64-unknown-linux-gnu --reloc-section-sym=all %t/valid.s -o %t/valid.o
// RUN: llvm-readobj -r --symbols %t/valid.o | FileCheck %s --check-prefix=OBJ
// RUN: llvm-objcopy -X %t/valid.o %t/discard-locals.o
// RUN: llvm-readobj -r --symbols %t/discard-locals.o | FileCheck %s --check-prefix=OBJ
// RUN: llvm-objcopy -x %t/valid.o %t/discard-all.o
// RUN: llvm-readobj -r --symbols %t/discard-all.o | FileCheck %s --check-prefix=OBJ
// RUN: not llvm-mc -filetype=obj -triple=aarch64-unknown-linux-gnu %t/err64_ldst.s -o /dev/null 2>&1 | FileCheck %s --check-prefix=ERR64-LDST
// RUN: not llvm-mc -filetype=obj -triple=aarch64-unknown-linux-gnu %t/err64_add.s -o /dev/null 2>&1 | FileCheck %s --check-prefix=ERR64-ADD
// RUN: not llvm-mc -filetype=obj -triple=aarch64-unknown-linux-gnu_ilp32 %t/valid.s -o /dev/null 2>&1 | FileCheck %s --check-prefix=ERR32

//--- valid.s
.text
.globl test_aarch64_dls
test_aarch64_dls:
.dls_got_page0:
  adrp x9, :got:target_var
.dls_got_load0:
// ASM: ldr x9, [x9, :dls_got_lo12:.dls_got_page0] // encoding: [0x29,0bAAAAAA01,0b01AAAAAA,0xf9]
  ldr x9, [x9, :dls_got_lo12:.dls_got_page0]
// ASM: ldrb w8, [x9, :dls_lo12:.dls_got_load0+1]
  ldrb w8, [x9, :dls_lo12:.dls_got_load0+1]
// ASM: ldrh w8, [x9, :dls_lo12:.dls_got_load0+2]
  ldrh w8, [x9, :dls_lo12:.dls_got_load0+2]
// ASM: ldr w8, [x9, :dls_lo12:.dls_got_load0+4]
  ldr w8, [x9, :dls_lo12:.dls_got_load0+4]
// ASM: ldr x8, [x9, :dls_lo12:.dls_got_load0+8]
  ldr x8, [x9, :dls_lo12:.dls_got_load0+8]
// ASM: ldr q0, [x9, :dls_lo12:.dls_got_load0+16]
  ldr q0, [x9, :dls_lo12:.dls_got_load0+16]
// ASM: add x8, x9, :dls_lo12:.dls_got_load0+24
  add x8, x9, :dls_lo12:.dls_got_load0+24
  ret

// OBJ:      Relocations [
// OBJ-NEXT:   Section ({{.*}}) .rela.text {
// OBJ-NEXT:     0x0 R_AARCH64_ADR_GOT_PAGE target_var 0x0
// OBJ-NEXT:     0x4 R_AARCH64_DLS_GOT_LO12 .dls_got_page0 0x0
// OBJ-NEXT:     0x8 R_AARCH64_DLS_LDST12 .dls_got_load0 0x1
// OBJ-NEXT:     0xC R_AARCH64_DLS_LDST12 .dls_got_load0 0x2
// OBJ-NEXT:     0x10 R_AARCH64_DLS_LDST12 .dls_got_load0 0x4
// OBJ-NEXT:     0x14 R_AARCH64_DLS_LDST12 .dls_got_load0 0x8
// OBJ-NEXT:     0x18 R_AARCH64_DLS_LDST12 .dls_got_load0 0x10
// OBJ-NEXT:     0x1C R_AARCH64_DLS_ADD12 .dls_got_load0 0x18
// OBJ-NEXT:   }
// OBJ-NEXT: ]

// OBJ:      Name: .dls_got_page0 (
// OBJ-NEXT: Value: 0x0
// OBJ-NEXT: Size: 0
// OBJ-NEXT: Binding: Local
// OBJ-NEXT: Type: None
// OBJ:      Name: .dls_got_load0 (
// OBJ-NEXT: Value: 0x4
// OBJ-NEXT: Size: 0
// OBJ-NEXT: Binding: Local
// OBJ-NEXT: Type: None

// ERR32: error: relocation R_AARCH64_DLS_GOT_LO12 is not supported in ILP32
// ERR32: error: relocation R_AARCH64_DLS_LDST12 is not supported in ILP32
// ERR32: error: relocation R_AARCH64_DLS_ADD12 is not supported in ILP32

//--- err64_ldst.s
.text
.dls_got_page0:
// ERR64-LDST: error: invalid fixup for 32-bit load/store instruction
  ldr w9, [x9, :dls_got_lo12:.dls_got_page0]

//--- err64_add.s
.text
.dls_got_page0:
// ERR64-ADD: error: expected compatible register, symbol or integer in range [0, 4095]
  add x9, x9, :dls_got_lo12:.dls_got_page0
