# REQUIRES: riscv
## Reject cross-domain RISC-V label differences mixing DLS and non-DLS symbols.

# RUN: rm -rf %t && split-file %s %t

# RUN: llvm-mc -filetype=obj -triple=riscv64 -mattr=+relax %t/rv64-bad-diff.s -o %t/rv64-bad-diff.o
# RUN: not ld.lld -z dls -shared %t/rv64-bad-diff.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=RVBAD
# RUN: yaml2obj %t/rv64-bad-uleb.yaml -o %t/rv64-bad-uleb.o
# RUN: not ld.lld -z dls -shared %t/rv64-bad-uleb.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=RVULEB

# RVBAD: error: {{.*}}: relocation R_RISCV_ADD32 cannot refer to DLS symbol: rv_sym
# RVBAD: error: {{.*}}: relocation R_RISCV_SUB32 cannot refer to DLS symbol: rv_sym
# RVULEB: error: {{.*}}: relocation R_RISCV_SET_ULEB128 cannot refer to DLS symbol: rv_sym
# RVULEB: error: {{.*}}: relocation R_RISCV_SUB_ULEB128 cannot refer to DLS symbol: rv_sym

#--- rv64-bad-diff.s
.text
.globl text_fn
text_fn:
  ret

.section .rodata,"a",@progbits
  .word rv_sym - text_fn
  .word text_fn - rv_sym

.section .dlsdata,"awD",@progbits
.globl rv_sym
.hidden rv_sym
rv_sym:
  .word 1

#--- rv64-bad-uleb.yaml
--- !ELF
FileHeader:
  Class:   ELFCLASS64
  Data:    ELFDATA2LSB
  Type:    ET_REL
  Machine: EM_RISCV
Sections:
  - Name:  .text
    Type:  SHT_PROGBITS
    Flags: [ SHF_ALLOC, SHF_EXECINSTR ]
    Size:  4
  - Name:  .rodata
    Type:  SHT_PROGBITS
    Flags: [ SHF_ALLOC ]
    Size:  8
  - Name:  .dlsdata
    Type:  SHT_PROGBITS
    Flags: [ SHF_ALLOC, SHF_WRITE, SHF_DLS ]
    Size:  4
  - Name:  .rela.rodata
    Type:  SHT_RELA
    Info:  .rodata
    Relocations:
      - Offset: 0
        Symbol: rv_sym
        Type:   R_RISCV_SET_ULEB128
      - Offset: 0
        Symbol: text_fn
        Type:   R_RISCV_SUB_ULEB128
      - Offset: 4
        Symbol: text_fn
        Type:   R_RISCV_SET_ULEB128
      - Offset: 4
        Symbol: rv_sym
        Type:   R_RISCV_SUB_ULEB128
Symbols:
  - Name:    text_fn
    Section: .text
    Binding: STB_GLOBAL
    Other:   [ STV_HIDDEN ]
  - Name:    rv_sym
    Section: .dlsdata
    Binding: STB_GLOBAL
    Other:   [ STV_HIDDEN ]
