## Targets that do not define dlsRelativeRel report an error when a local
## DLS symbol requires an R_*_DLS_RELATIVE relocation, or when a fail-fast
## sentinel relocation is required without -z dls-no-sentinel.

# RUN: rm -rf %t && split-file %s %t

# RUN: yaml2obj %t/reloc.yaml -o %t/reloc.o
# RUN: not ld.lld -z dls -shared %t/reloc.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=RELOC
# RELOC: error: target does not support R_*_DLS_RELATIVE relocations for symbol: dls_var

# RUN: yaml2obj %t/sentinel.yaml -o %t/sentinel.o
# RUN: not ld.lld -z dls -shared %t/sentinel.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=SENTINEL
# SENTINEL: error: target does not support R_*_DLS_RELATIVE relocations
# RUN: ld.lld -z dls -z dls-no-sentinel -shared %t/sentinel.o -o /dev/null

#--- reloc.yaml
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

#--- sentinel.yaml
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
Symbols:
  - Name:    dls_exported
    Section: .dlsdata
    Binding: STB_GLOBAL
