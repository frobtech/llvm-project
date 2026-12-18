# REQUIRES: riscv
## Test RISC-V DLS linking: GOT_HI20 + R_RISCV_DLS_RELATIVE, intra-DLS
## ADD32/SUB32 and SET_ULEB128/SUB_ULEB128 label differences, and -z nodls.

# RUN: llvm-mc -filetype=obj -triple=riscv64 -mattr=+relax %s -o %t.o
# RUN: ld.lld -z dls -pie %t.o -o %t-dls
# RUN: llvm-objdump -d -s -j .rodata -j .text %t-dls | FileCheck %s --check-prefix=RV64-DLS-DIS
# RUN: llvm-readobj -l -r --symbols %t-dls | FileCheck %s --check-prefix=RV64-DLS

# RV64-DLS-DIS: Contents of section .rodata:
# RV64-DLS-DIS-NEXT: {{[0-9a-f]+}} 04000000 04
# RV64-DLS-DIS: auipc a0,
# RV64-DLS-DIS-NEXT: ld a0, {{.*}}(a0)

# RV64-DLS:     Type: PT_DLS (0x8)
# RV64-DLS:     R_RISCV_DLS_RELATIVE - 0x0
# RV64-DLS:     Name: hidden_var
# RV64-DLS:     Section: DLS (0xFFF3)

# RUN: ld.lld -pie -z nodls %t.o -o %t-nodls
# RUN: llvm-readobj -S -l -r %t-nodls | FileCheck %s --check-prefix=RV64-NODLS

# RV64-NODLS-NOT: Name: .dlsdata
# RV64-NODLS:     Name: .data
# RV64-NODLS-NOT: PT_DLS
# RV64-NODLS-NOT: R_RISCV_DLS_RELATIVE
# RV64-NODLS:     R_RISCV_RELATIVE

.text
.globl _start
_start:
.Lpcrel_hi0:
  auipc a0, %got_pcrel_hi(hidden_var)
  ld a0, %pcrel_lo(.Lpcrel_hi0)(a0)
  ret

.section .rodata,"a",@progbits
  .word hidden_var2 - hidden_var
  .uleb128 hidden_var2 - hidden_var

.section .dlsdata,"awD",@progbits
.balign 4
.globl hidden_var, hidden_var2
.hidden hidden_var
.hidden hidden_var2
hidden_var:
  .word 33
hidden_var2:
  .word 44
