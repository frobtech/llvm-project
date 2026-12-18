## Targets that do not define dlsRelativeRel report an error when a local
## DLS symbol requires an R_*_DLS_RELATIVE relocation.

# RUN: yaml2obj %s -o %t.o
# RUN: not ld.lld -z dls -shared %t.o -o /dev/null 2>&1 | FileCheck %s
# CHECK: error: target does not support R_*_DLS_RELATIVE relocations for symbol: dls_var

--- !ELF
FileHeader:
  Class:   ELFCLASS64
  Data:    ELFDATA2MSB
  Type:    ET_REL
  Machine: EM_SPARCV9
Sections:
  - Name:         .dlsdata
    Type:         SHT_PROGBITS
    Flags:        [ SHF_ALLOC, SHF_WRITE, SHF_DLS ]
    AddressAlign: 8
    Size:         8
  - Name:         .data
    Type:         SHT_PROGBITS
    Flags:        [ SHF_ALLOC, SHF_WRITE ]
    AddressAlign: 8
    Size:         8
  - Name:         .rela.data
    Type:         SHT_RELA
    Info:         .data
    Relocations:
      - Offset: 0
        Symbol: dls_var
        Type:   R_SPARC_64
Symbols:
  - Name:    dls_var
    Section: .dlsdata
    Binding: STB_GLOBAL
    Other:   [ STV_HIDDEN ]
