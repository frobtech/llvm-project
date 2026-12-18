# REQUIRES: aarch64
## Custom-named SHF_DLS sections are placed contiguously in PT_DLS, and
## __start_/__stop_ symbols for them are DLS symbols (SHN_DLS, arena offsets)
## reached through the GOT. --gc-sections keeps a C-identifier-named SHF_DLS
## section that is referenced through __start_/__stop_, and a direct reference
## to such a symbol is an error.

# RUN: rm -rf %t && split-file %s %t && cd %t
# RUN: llvm-mc -filetype=obj -triple=aarch64-unknown-linux main.s -o main.o
# RUN: llvm-mc -filetype=obj -triple=aarch64-unknown-linux direct.s -o direct.o

# RUN: ld.lld -z dls -shared main.o -o main.so
# RUN: llvm-readelf -S -l -s -r main.so | FileCheck %s

# CHECK:      Section Headers:
# CHECK:      my_mut    PROGBITS {{.*}} WAP
# CHECK-NEXT: other_mut PROGBITS {{.*}} WAP
# CHECK-NEXT: discard_mut PROGBITS {{.*}} WAP
# CHECK-NEXT: .dlsdata  PROGBITS {{.*}} WAP

# CHECK:      Program Headers:
# CHECK:      DLS 0x{{[0-9a-f]+}} 0x{{[0-9a-f]+}} 0x{{[0-9a-f]+}} 0x000010 0x000010 R 0x1
# CHECK:      Section to Segment mapping:
# CHECK:      my_mut other_mut discard_mut .dlsdata {{$}}

# CHECK:      R_AARCH64_DLS_RELATIVE 4{{$}}
# CHECK:      Relocation section '.relr.dls.dyn' at offset {{.*}} contains 1 entries:

# CHECK:      Symbol table '.dynsym'
# CHECK-DAG:  0000000000000000 0 OBJECT GLOBAL PROTECTED DLS __start_my_mut
# CHECK-DAG:  0000000000000004 0 OBJECT GLOBAL PROTECTED DLS __stop_my_mut
# CHECK-DAG:  0000000000000000 0 OBJECT GLOBAL DEFAULT DLS my_mut_var
# CHECK-DAG:  0000000000000004 0 OBJECT GLOBAL DEFAULT DLS other_var

# RUN: ld.lld -z dls -shared --gc-sections main.o -o gc.so
# RUN: llvm-readelf -S -l gc.so | FileCheck --check-prefix=GC %s

# GC:         Section Headers:
# GC:         my_mut PROGBITS {{.*}} WAP
# GC-NEXT:    other_mut PROGBITS {{.*}} WAP
# GC-NOT:     discard_mut
# GC-NOT:     .dlsdata
# GC:         Section to Segment mapping:
# GC:         my_mut other_mut {{$}}

# RUN: not ld.lld -z dls -shared main.o direct.o -o /dev/null 2>&1 | FileCheck --check-prefix=ERR %s
# ERR: error: relocation R_AARCH64_ADR_PREL_PG_HI21 cannot refer to DLS symbol: __start_my_mut

#--- main.s
.text
.globl get_bounds
get_bounds:
  adrp x0, :got:__start_my_mut
  ldr x0, [x0, :got_lo12:__start_my_mut]
  adrp x1, :got:__stop_my_mut
  ldr x1, [x1, :got_lo12:__stop_my_mut]
  ret

.section my_mut,"awD",@progbits
.globl my_mut_var
my_mut_var:
  .long 42

.section other_mut,"awD",@progbits
.globl other_var
other_var:
  .long 43

.section discard_mut,"awD",@progbits
discard_var:
  .long 44

.section .dlsdata,"awD",@progbits
dls_var:
  .long 45

#--- direct.s
.text
.globl get_direct
get_direct:
  adrp x0, __start_my_mut
  add x0, x0, :lo12:__start_my_mut
  ret
