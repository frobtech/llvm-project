# REQUIRES: x86
## Test cross-DSO linking / R_X86_64_COPY against exported SHN_DLS symbols at
## st_value == 0, and lazy DSO program-header parsing when no SHN_DLS symbols
## are present.

# RUN: rm -rf %t && split-file %s %t

## 1. Cross-DSO linking & R_X86_64_COPY against exported SHN_DLS symbol at
## st_value == 0: must place the copy into writable .bss (not .bss.rel.ro),
## bounded by PT_DLS.p_align (32), without colliding with non-SHN_DLS symbols
## at vaddr == 0.
# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/exporter.s -o %t/exporter.o
# RUN: ld.lld -z dls -z dls-no-sentinel -shared %t/exporter.o -o %t/libexp.so
# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/copy-exec.s -o %t/copy-exec.o
# RUN: ld.lld -z dls -z dls-no-sentinel -no-pie %t/copy-exec.o %t/libexp.so -o %t/copy-exec
# RUN: llvm-readobj -S -r --symbols %t/copy-exec | FileCheck %s --check-prefix=COPY
# COPY-NOT: Name: .bss.rel.ro
# COPY:     Name: .bss
# COPY:     AddressAlignment: 32
# COPY:     R_X86_64_COPY exported_dls 0x0
# COPY:     Name: exported_dls
# COPY-NOT: Name: zero_vaddr_sym

## 2. DSO without SHN_DLS symbols does not eagerly parse program headers.
# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/with-call.s -o %t/with-call.o
# RUN: yaml2obj %t/bad-phoff-dso.yaml -o %t/bad-phoff.so
# RUN: ld.lld -z dls -z dls-no-sentinel -shared %t/with-call.o %t/bad-phoff.so -o /dev/null

#--- exporter.s
.globl zero_vaddr_sym
zero_vaddr_sym = __ehdr_start

.section .dlsdata,"awD",@progbits
.balign 32
.globl exported_dls
.type exported_dls, @object
.size exported_dls, 8
exported_dls:
  .quad 0x1122334455667788

#--- copy-exec.s
.text
.globl _start
_start:
  movq exported_dls, %rax
  ret

#--- with-call.s
.text
.globl entry
entry:
  call puts@PLT
  ret

.section .dlsdata,"awD",@progbits
.balign 4
.globl g_val
g_val:
  .long 1

#--- bad-phoff-dso.yaml
--- !ELF
FileHeader:
  Class:      ELFCLASS64
  Data:       ELFDATA2LSB
  Type:       ET_DYN
  Machine:    EM_X86_64
  EPhOff:     0xdeadbeef
  EPhNum:     1
  EPhEntSize: 56
Sections:
  - Name:  .dynsym
    Type:  SHT_DYNSYM
    Flags: [ SHF_ALLOC ]
    Link:  .dynstr
  - Name:  .dynstr
    Type:  SHT_STRTAB
    Flags: [ SHF_ALLOC ]
  - Name:  .text
    Type:  SHT_PROGBITS
    Flags: [ SHF_ALLOC, SHF_EXECINSTR ]
    Size:  4
DynamicSymbols:
  - Name:    puts
    Type:    STT_FUNC
    Section: .text
    Binding: STB_GLOBAL
