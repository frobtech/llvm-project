# RUN: rm -rf %t && mkdir -p %t
# RUN: split-file %s %t
# RUN: llvm-mc -triple=riscv64 -mattr=-relax -show-encoding %t/valid.s | FileCheck %s --check-prefix=ASM
# RUN: llvm-mc -filetype=obj -triple=riscv64 -mattr=+relax --reloc-section-sym=all %t/valid.s -o %t/rv64.o
# RUN: llvm-readobj -r --symbols %t/rv64.o | FileCheck %s --check-prefix=OBJ
# RUN: llvm-objcopy -X %t/rv64.o %t/discard-locals.o
# RUN: llvm-readobj -r --symbols %t/discard-locals.o | FileCheck %s --check-prefix=OBJ
# RUN: llvm-objcopy -x %t/rv64.o %t/discard-all.o
# RUN: llvm-readobj -r --symbols %t/discard-all.o | FileCheck %s --check-prefix=OBJ
# RUN: llvm-mc -filetype=obj -triple=riscv32 -mattr=+relax --defsym RV32=1 %t/valid.s -o %t/rv32.o
# RUN: llvm-readobj -r --symbols %t/rv32.o | FileCheck %s --check-prefix=OBJ
# RUN: not llvm-mc -triple=riscv64 %t/invalid.s -o /dev/null 2>&1 | FileCheck %s --check-prefix=ERR

#--- valid.s
.text
.globl test_riscv_dls
test_riscv_dls:
.Ldls_got_hi0:
  auipc a0, %got_pcrel_hi(target_var)
.Ldls_got_load0:
.ifdef RV32
  lw a0, %pcrel_lo(.Ldls_got_hi0)(a0)
.else
  ld a0, %pcrel_lo(.Ldls_got_hi0)(a0)
.endif
# ASM: lw a1, %dls_lo(.Ldls_got_load0+4)(a0) # encoding: [0x83,0x25,0x05,0x00]
  lw a1, %dls_lo(.Ldls_got_load0+4)(a0)
# ASM: sw a1, %dls_lo(.Ldls_got_load0+8)(a0) # encoding: [0x23,0x20,0xb5,0x00]
  sw a1, %dls_lo(.Ldls_got_load0+8)(a0)
# ASM: addi a2, a0, %dls_lo(.Ldls_got_load0+12) # encoding: [0x13,0x06,0x05,0x00]
  addi a2, a0, %dls_lo(.Ldls_got_load0+12)
1:
  auipc a3, %got_pcrel_hi(target_var)
2:
.ifdef RV32
  lw a3, %pcrel_lo(1b)(a3)
.else
  ld a3, %pcrel_lo(1b)(a3)
.endif
# ASM: lw a4, %dls_lo([[L2:\.Ltmp[0-9]+]])(a3) # encoding: [0x03,0xa7,0x06,0x00]
  lw a4, %dls_lo(2b)(a3)
# ASM: sw a4, %dls_lo([[L2]]+4)(a3) # encoding: [0x23,0xa0,0xe6,0x00]
  sw a4, %dls_lo(2b+4)(a3)
  ret

# OBJ:      Relocations [
# OBJ-NEXT:   Section ({{.*}}) .rela.text {
# OBJ-NEXT:     0x0 R_RISCV_GOT_HI20 target_var 0x0
# OBJ-NEXT:     0x0 R_RISCV_RELAX - 0x0
# OBJ-NEXT:     0x4 R_RISCV_PCREL_LO12_I .Ldls_got_hi0 0x0
# OBJ-NEXT:     0x4 R_RISCV_RELAX - 0x0
# OBJ-NEXT:     0x8 R_RISCV_DLS_LO12_I .Ldls_got_load0 0x4
# OBJ-NEXT:     0xC R_RISCV_DLS_LO12_S .Ldls_got_load0 0x8
# OBJ-NEXT:     0x10 R_RISCV_DLS_LO12_I .Ldls_got_load0 0xC
# OBJ-NEXT:     0x14 R_RISCV_GOT_HI20 target_var 0x0
# OBJ-NEXT:     0x14 R_RISCV_RELAX - 0x0
# OBJ-NEXT:     0x18 R_RISCV_PCREL_LO12_I [[L1:\.Ltmp[0-9]+]] 0x0
# OBJ-NEXT:     0x18 R_RISCV_RELAX - 0x0
# OBJ-NEXT:     0x1C R_RISCV_DLS_LO12_I [[L2:\.Ltmp[0-9]+]] 0x0
# OBJ-NEXT:     0x20 R_RISCV_DLS_LO12_S [[L2]] 0x4
# OBJ-NEXT:   }
# OBJ-NEXT: ]

# OBJ:      Name: .Ldls_got_hi0 (
# OBJ-NEXT: Value: 0x0
# OBJ-NEXT: Size: 0
# OBJ-NEXT: Binding: Local
# OBJ-NEXT: Type: None
# OBJ:      Name: .Ldls_got_load0 (
# OBJ-NEXT: Value: 0x4
# OBJ-NEXT: Size: 0
# OBJ-NEXT: Binding: Local
# OBJ-NEXT: Type: None
# OBJ:      Name: [[L1]] (
# OBJ-NEXT: Value: 0x14
# OBJ-NEXT: Size: 0
# OBJ-NEXT: Binding: Local
# OBJ-NEXT: Type: None
# OBJ:      Name: [[L2]] (
# OBJ-NEXT: Value: 0x18
# OBJ-NEXT: Size: 0
# OBJ-NEXT: Binding: Local
# OBJ-NEXT: Type: None

#--- invalid.s
.text
.Ldls_got_load0:
  andi a0, a1, %dls_lo(.Ldls_got_load0)
  ori a0, a1, %dls_lo(.Ldls_got_load0)
  slli a0, a1, %dls_lo(.Ldls_got_load0)
  addiw a0, a1, %dls_lo(.Ldls_got_load0)
  jalr a0, %dls_lo(.Ldls_got_load0)(a1)

# ERR:      error: %dls_lo specifier is only valid for addi and scalar load/store instructions
# ERR-NEXT: andi a0, a1, %dls_lo(.Ldls_got_load0)
# ERR:      error: %dls_lo specifier is only valid for addi and scalar load/store instructions
# ERR-NEXT: ori a0, a1, %dls_lo(.Ldls_got_load0)
# ERR:      error: immediate must be an integer in the range [0, 63]
# ERR-NEXT: slli a0, a1, %dls_lo(.Ldls_got_load0)
# ERR:      error: %dls_lo specifier is only valid for addi and scalar load/store instructions
# ERR-NEXT: addiw a0, a1, %dls_lo(.Ldls_got_load0)
# ERR:      error: %dls_lo specifier is only valid for addi and scalar load/store instructions
# ERR-NEXT: jalr a0, %dls_lo(.Ldls_got_load0)(a1)
