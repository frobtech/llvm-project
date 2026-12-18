# REQUIRES: aarch64, x86
## Test target-independent diagnostics for invalid SHF_DLS flags, incompatible
## output section merging, illegal static PC-relative/GOTOFF/lo12 relocations,
## relocations in NOBITS .dlsbss, missing dynamic loader (-static / static
## -no-pie / --no-dynamic-linker), linker-script PT_DLS contiguity/ordering/
## missing-PHDR errors, and SHN_DLS in ET_REL inputs.

# RUN: rm -rf %t && split-file %s %t

## 1. Incompatible SHF_DLS section flags when merging into same output section.
# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/merge-mismatch.s -o %t/merge-mismatch.o
# RUN: not ld.lld -z dls -shared %t/merge-mismatch.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=MISMATCH
# MISMATCH: error: incompatible section flags for .custom

## 2. Invalid SHF_DLS input flags or types (EXECINSTR, TLS, missing WRITE,
## MERGE, SHT_NOTE, SHF_RELRO).
# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/bad-flags.s -o %t/bad-flags.o
# RUN: not ld.lld -z dls -shared %t/bad-flags.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=BADFLAGS
# BADFLAGS: error: {{.*}}: invalid section flags or type for SHF_DLS section .bad_exec
# BADFLAGS: error: {{.*}}: invalid section flags or type for SHF_DLS section .bad_tls
# BADFLAGS: error: {{.*}}: invalid section flags or type for SHF_DLS section .bad_ro
# BADFLAGS: error: {{.*}}: invalid section flags or type for SHF_DLS section .bad_merge
# BADFLAGS: error: {{.*}}: invalid section flags or type for SHF_DLS section .bad_note

# RUN: yaml2obj %t/bad-relro.yaml -o %t/bad-relro.o
# RUN: not ld.lld -z dls -shared %t/bad-relro.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=BADRELRO
# BADRELRO: error: {{.*}}: invalid section flags or type for SHF_DLS section .bad_relro

## 3. Direct PC-relative and GOTOFF relocations from .text to SHF_DLS symbols (x86-64).
# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/x86-bad-reloc.s -o %t/x86-bad-reloc.o
# RUN: not ld.lld -z dls -shared %t/x86-bad-reloc.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=X86BAD
# RUN: not ld.lld -z dls -pie %t/x86-bad-reloc.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=X86BAD
# X86BAD: error: relocation R_X86_64_PC32 cannot refer to DLS symbol: g_dls
# X86BAD: error: relocation R_X86_64_GOTOFF64 cannot refer to DLS symbol: g_dls

## 4. Direct ADRP + :lo12: relocations from .text to SHF_DLS symbols (AArch64).
# RUN: llvm-mc -filetype=obj -triple=aarch64 %t/aa64-bad-reloc.s -o %t/aa64-bad-reloc.o
# RUN: not ld.lld -z dls -shared %t/aa64-bad-reloc.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=AA64BAD
# AA64BAD: error: relocation R_AARCH64_ADR_PREL_PG_HI21 cannot refer to DLS symbol: g_dls
# AA64BAD: error: relocation R_AARCH64_ADD_ABS_LO12_NC cannot refer to DLS symbol: g_dls

## 5. PC-relative relocation inside .dlsdata targeting a non-SHF_DLS (.text) symbol.
# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/dlsdata-pcrel-text.s -o %t/dlsdata-pcrel-text.o
# RUN: not ld.lld -z dls -shared %t/dlsdata-pcrel-text.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=CROSSPC
# CROSSPC: error: PC-relative relocation R_X86_64_PC32 in DLS section cannot refer to non-DLS symbol: text_fn

## 6. PC-relative relocation inside .dlsdata targeting a GOT or PLT entry.
# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/dlsdata-pcrel-got.s -o %t/dlsdata-pcrel-got.o
# RUN: not ld.lld -z dls -shared %t/dlsdata-pcrel-got.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=CROSSGOT
# RUN: ld.lld -shared %t/dlsdata-pcrel-got.o -o /dev/null
# CROSSGOT: error: PC-relative relocation R_X86_64_GOTPCREL in DLS section cannot refer to the GOT or PLT
# CROSSGOT: error: PC-relative relocation R_X86_64_PLT32 in DLS section cannot refer to the GOT or PLT

## 7. Relocation inside NOBITS .dlsbss section.
# RUN: yaml2obj %t/dlsbss-reloc.yaml -o %t/dlsbss-reloc.o
# RUN: not ld.lld -z dls -shared %t/dlsbss-reloc.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=NOBITSREL
# NOBITSREL: error: relocation R_X86_64_64 cannot be used in NOBITS DLS section .dlsbss

## 8. Static / non-dynamic links reject PT_DLS unless -z nodls is passed.
# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/valid-dls.s -o %t/valid.o
# RUN: not ld.lld -z dls -static %t/valid.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=NODYN
# RUN: not ld.lld -z dls -no-pie %t/valid.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=NODYN
# RUN: not ld.lld -z dls -pie --no-dynamic-linker %t/valid.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=NODYN
# RUN: ld.lld -static -z nodls %t/valid.o -o /dev/null
# NODYN: error: PT_DLS requires a dynamic loader; pass -z nodls

## 9. Linker script contiguity, PROGBITS-before-NOBITS ordering, and
## deduplicated missing-PHDR error.
# RUN: not ld.lld -z dls -z dls-no-sentinel -shared -T %t/rev.lds %t/valid.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=REV
# REV: error: PROGBITS SHF_DLS section .dlsdata cannot follow NOBITS SHF_DLS section

# RUN: not ld.lld -z dls -z dls-no-sentinel -shared -T %t/split.lds %t/valid.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=SPLIT
# SPLIT: error: SHF_DLS output sections must be contiguous; non-SHF_DLS section .data precedes .dlsbss

# RUN: not ld.lld -z dls -z dls-no-sentinel -shared -T %t/nophdr.lds %t/valid.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=NOPHDR
# NOPHDR: error: PT_DLS segment must cover all SHF_DLS output sections

# RUN: not ld.lld -z dls -z dls-no-sentinel -shared --no-check-sections -T %t/nophdr.lds %t/valid.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=NOPHDR-SYM
# NOPHDR-SYM:     error: {{.*}} has an SHF_DLS symbol but doesn't have a PT_DLS segment
# NOPHDR-SYM-NOT: has an SHF_DLS symbol

## 10. SHN_DLS symbol in ET_REL input is rejected.
# RUN: yaml2obj %t/etrel-shn-dls.yaml -o %t/etrel-shn.o
# RUN: not ld.lld -z dls -z dls-no-sentinel -shared %t/etrel-shn.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=ETREL
# ETREL: error: {{.*}}: SHN_DLS is not allowed in relocatable object

## 11. Linker-script PHDRS errors (duplicate PT_DLS, omitted PT_DLS with
## anonymous .dlsdata, writable PT_DLS FLAGS(6), empty PT_DLS) and --omagic.
# RUN: not ld.lld -z dls -z dls-no-sentinel -shared -T %t/dup-phdr.lds %t/valid.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=DUPPHDR
# DUPPHDR: error: at most one PT_DLS program header is allowed

# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/anon-dls.s -o %t/anon-dls.o
# RUN: not ld.lld -z dls -z dls-no-sentinel -shared -T %t/nophdr.lds %t/anon-dls.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=ANONNOPHDR
# ANONNOPHDR: error: PT_DLS segment must cover all SHF_DLS output sections

# RUN: not ld.lld -z dls -z dls-no-sentinel -shared -T %t/rw-dls-phdr.lds %t/valid.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=RWDLSPHDR
# RWDLSPHDR: error: PT_DLS segment flags must be PF_R

# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/no-dls.s -o %t/no-dls.o
# RUN: not ld.lld -z dls -z dls-no-sentinel -shared -T %t/empty-dls-phdr.lds %t/no-dls.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=EMPTYPHDR
# EMPTYPHDR: error: PT_DLS segment must have non-zero size and cover SHF_DLS output sections

# RUN: not ld.lld -z dls -z dls-no-sentinel -shared --omagic %t/valid.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=OMAGIC
# OMAGIC: error: PT_DLS initialization image must reside in a single read-only PT_LOAD segment

## 12. Forbidden symbol types (STT_FUNC, STT_TLS) defined in SHF_DLS sections.
# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/bad-symtype.s -o %t/bad-symtype.o
# RUN: not ld.lld -z dls -z dls-no-sentinel -shared %t/bad-symtype.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=BADSYMTYPE
# BADSYMTYPE-DAG: error: {{.*}}: invalid symbol type for SHN_DLS symbol: bad_func
# BADSYMTYPE-DAG: error: {{.*}}: invalid symbol type for SHN_DLS symbol: bad_tls

## 13. Discarded SHF_DLS sections under --gc-sections do not trigger false
## .relr.dls.dyn merge errors.
# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/gc-dead-dls.s -o %t/gc-dead-dls.o
# RUN: ld.lld -z dls -shared --gc-sections --pack-dyn-relocs=relr -T %t/relr-merge.lds %t/gc-dead-dls.o -o /dev/null

#--- merge-mismatch.s
.section .custom,"awD",@progbits
  .long 1
.section .custom,"aw",@progbits,unique,1
  .long 2

#--- bad-flags.s
.section .bad_exec,"axD",@progbits
  nop
.section .bad_tls,"awTD",@progbits
  .long 0
.section .bad_ro,"aD",@progbits
  .long 0
.section .bad_merge,"awMD",@progbits,4
  .long 0
.section .bad_note,"awD",@note
  .long 0

#--- bad-relro.yaml
--- !ELF
FileHeader:
  Class:   ELFCLASS64
  Data:    ELFDATA2LSB
  Type:    ET_REL
  Machine: EM_X86_64
Sections:
  - Name:    .bad_relro
    Type:    SHT_PROGBITS
    ShFlags: 0x6003
    Size:    4

#--- x86-bad-reloc.s
.text
.globl _start
_start:
  movl g_dls(%rip), %eax
  movabsq $g_dls@GOTOFF, %rax
  ret

.section .dlsdata,"awD",@progbits
.balign 4
.globl g_dls
.hidden g_dls
g_dls:
  .long 1

#--- aa64-bad-reloc.s
.text
.globl _start
_start:
  adrp x0, g_dls
  add x0, x0, :lo12:g_dls
  ret

.section .dlsdata,"awD",@progbits
.balign 4
.globl g_dls
.hidden g_dls
g_dls:
  .word 1

#--- dlsdata-pcrel-text.s
.text
.globl text_fn
.hidden text_fn
text_fn:
  ret

.section .dlsdata,"awD",@progbits
  .long text_fn - .

#--- dlsdata-pcrel-got.s
.text
.globl fn
fn:
  ret

.data
.globl var
var:
  .quad 0

.section .dlsdata,"awD",@progbits
  .long var@GOTPCREL
  .long fn@PLT - .

#--- valid-dls.s
.text
.globl _start
_start:
.Llocal:
  movq rd1@GOTPCREL(%rip), %rax
  movq rb1@GOTPCREL(%rip), %rcx
  ret

.section .data,"aw",@progbits
.balign 8
  .quad .Llocal

.section .dlsdata,"awD",@progbits
.globl rd1
rd1:
  .long 1

.section .dlsbss,"awD",@nobits
.globl rb1
rb1:
  .zero 4

#--- rev.lds
SECTIONS {
  .text : { *(.text) }
  .dlsbss : { *(.dlsbss) }
  .dlsdata : { *(.dlsdata) }
  .dynamic : { *(.dynamic) }
}

#--- split.lds
SECTIONS {
  .text : { *(.text) }
  .dlsdata : { *(.dlsdata) }
  .data : { *(.data) }
  .dlsbss : { *(.dlsbss) }
  .dynamic : { *(.dynamic) }
}

#--- nophdr.lds
PHDRS {
  ro PT_LOAD FLAGS(4);
  rx PT_LOAD FLAGS(5);
  rw PT_LOAD FLAGS(6);
  dyn PT_DYNAMIC FLAGS(6);
}
SECTIONS {
  .dlsdata : { *(.dlsdata) } :ro
  .dlsbss : { *(.dlsbss) } :ro
  .text : { *(.text) } :rx
  .got : { *(.got) } :rw
  .data : { *(.data) } :rw
  .dynamic : { *(.dynamic) } :rw :dyn
}

#--- dlsbss-reloc.yaml
--- !ELF
FileHeader:
  Class:   ELFCLASS64
  Data:    ELFDATA2LSB
  Type:    ET_REL
  Machine: EM_X86_64
Sections:
  - Name:         .dlsbss
    Type:         SHT_NOBITS
    Flags:        [ SHF_ALLOC, SHF_WRITE, SHF_DLS ]
    AddressAlign: 8
    Size:         8
  - Name:         .rela.dlsbss
    Type:         SHT_RELA
    Info:         .dlsbss
    Relocations:
      - Offset: 0
        Symbol: sym
        Type:   R_X86_64_64
Symbols:
  - Name:    sym
    Section: .dlsbss
    Binding: STB_GLOBAL

#--- etrel-shn-dls.yaml
--- !ELF
FileHeader:
  Class:   ELFCLASS64
  Data:    ELFDATA2LSB
  Type:    ET_REL
  Machine: EM_X86_64
Symbols:
  - Name:    bad_sym
    Index:   SHN_DLS
    Value:   0x10
    Binding: STB_GLOBAL

#--- anon-dls.s
.text
.globl _start
_start:
  ret

.section .dlsdata,"awD",@progbits
  .long 1

#--- no-dls.s
.text
.globl _start
_start:
  ret

#--- dup-phdr.lds
PHDRS {
  ro PT_LOAD FLAGS(4);
  rx PT_LOAD FLAGS(5);
  rw PT_LOAD FLAGS(6);
  dls1 PT_DLS FLAGS(4);
  dls2 PT_DLS FLAGS(4);
  dyn PT_DYNAMIC FLAGS(6);
}
SECTIONS {
  .dlsdata : { *(.dlsdata) } :ro :dls1 :dls2
  .dlsbss : { *(.dlsbss) } :dls1 :dls2
  .text : { *(.text) } :rx
  .got : { *(.got) } :rw
  .data : { *(.data) } :rw
  .dynamic : { *(.dynamic) } :rw :dyn
}

#--- rw-dls-phdr.lds
PHDRS {
  ro PT_LOAD FLAGS(4);
  rx PT_LOAD FLAGS(5);
  rw PT_LOAD FLAGS(6);
  dls PT_DLS FLAGS(6);
  dyn PT_DYNAMIC FLAGS(6);
}
SECTIONS {
  .dlsdata : { *(.dlsdata) } :ro :dls
  .dlsbss : { *(.dlsbss) } :dls
  .text : { *(.text) } :rx
  .got : { *(.got) } :rw
  .data : { *(.data) } :rw
  .dynamic : { *(.dynamic) } :rw :dyn
}

#--- empty-dls-phdr.lds
PHDRS {
  rx PT_LOAD FLAGS(5);
  rw PT_LOAD FLAGS(6);
  dls PT_DLS FLAGS(4);
  dyn PT_DYNAMIC FLAGS(6);
}
SECTIONS {
  .text : { *(.text) } :rx
  .dynamic : { *(.dynamic) } :rw :dyn
}

#--- bad-symtype.s
.section .dlsdata,"awD",@progbits
.globl bad_func
.type bad_func, @function
bad_func:
  .long 1
.globl bad_tls
.type bad_tls, @tls_object
bad_tls:
  .long 2

#--- relr-merge.lds
SECTIONS {
  .relr.dyn : { *(.relr.d*) }
  .dlsdata : { *(.dlsdata) }
  .dlsbss : { *(.dlsbss) }
  .text : { *(.text) }
  .got : { *(.got) }
  .data : { *(.data) }
  .dynamic : { *(.dynamic) }
}

#--- gc-dead-dls.s
.text
.globl live_fn
live_fn:
  ret

.section .data,"aw",@progbits
.balign 8
.globl live_ptr
live_ptr:
  .quad live_fn

.section .dlsdata.dead,"awD",@progbits
.balign 8
dead_dls:
  .quad dead_dls
