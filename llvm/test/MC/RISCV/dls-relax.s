# RUN: llvm-mc -triple=riscv64 -mattr=-relax -show-encoding %s | FileCheck %s --check-prefix=ASM
# RUN: llvm-mc -filetype=obj -triple=riscv64 -mattr=+relax --reloc-section-sym=all %s -o %t.rv64.o
# RUN: llvm-readobj -r --symbols %t.rv64.o | FileCheck %s --check-prefix=OBJ
# RUN: llvm-objcopy -X %t.rv64.o %t.discard-locals.o
# RUN: llvm-readobj -r --symbols %t.discard-locals.o | FileCheck %s --check-prefix=OBJ
# RUN: llvm-objcopy -x %t.rv64.o %t.discard-all.o
# RUN: llvm-readobj -r --symbols %t.discard-all.o | FileCheck %s --check-prefix=OBJ
# RUN: llvm-mc -filetype=obj -triple=riscv32 -mattr=+relax --defsym RV32=1 %s -o %t.rv32.o
# RUN: llvm-readobj -r --symbols %t.rv32.o | FileCheck %s --check-prefix=OBJ

.text
.globl test_riscv_dls
test_riscv_dls:
.dls_got_hi0:
  auipc a0, %got_pcrel_hi(target_var)
.dls_got_load0:
.ifdef RV32
  lw a0, %pcrel_lo(.dls_got_hi0)(a0)
.else
  ld a0, %pcrel_lo(.dls_got_hi0)(a0)
.endif
# ASM: lw a1, %dls_lo(.dls_got_load0+4)(a0) # encoding: [0x83,0x25,0x05,0x00]
  lw a1, %dls_lo(.dls_got_load0+4)(a0)
# ASM: sw a1, %dls_lo(.dls_got_load0+8)(a0) # encoding: [0x23,0x20,0xb5,0x00]
  sw a1, %dls_lo(.dls_got_load0+8)(a0)
# ASM: addi a2, a0, %dls_lo(.dls_got_load0+12) # encoding: [0x13,0x06,0x05,0x00]
  addi a2, a0, %dls_lo(.dls_got_load0+12)
  ret

# OBJ:      Relocations [
# OBJ-NEXT:   Section ({{.*}}) .rela.text {
# OBJ-NEXT:     0x0 R_RISCV_GOT_HI20 target_var 0x0
# OBJ-NEXT:     0x0 R_RISCV_RELAX - 0x0
# OBJ-NEXT:     0x4 R_RISCV_PCREL_LO12_I .dls_got_hi0 0x0
# OBJ-NEXT:     0x4 R_RISCV_RELAX - 0x0
# OBJ-NEXT:     0x8 R_RISCV_DLS_LO12_I .dls_got_load0 0x4
# OBJ-NEXT:     0xC R_RISCV_DLS_LO12_S .dls_got_load0 0x8
# OBJ-NEXT:     0x10 R_RISCV_DLS_LO12_I .dls_got_load0 0xC
# OBJ-NEXT:   }
# OBJ-NEXT: ]

# OBJ:      Name: .dls_got_hi0 (
# OBJ-NEXT: Value: 0x0
# OBJ-NEXT: Size: 0
# OBJ-NEXT: Binding: Local
# OBJ-NEXT: Type: None
# OBJ:      Name: .dls_got_load0 (
# OBJ-NEXT: Value: 0x4
# OBJ-NEXT: Size: 0
# OBJ-NEXT: Binding: Local
# OBJ-NEXT: Type: None
