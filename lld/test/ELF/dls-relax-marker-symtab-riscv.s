# REQUIRES: riscv
## Test relocation-driven elision of local STT_NOTYPE `.L` DLS marker symbols
## from final `.symtab` on RISC-V:
## - Arbitrary `.L` names referenced by R_RISCV_DLS_LO12_{I,S} (`.Lload0`) and
##   the paired R_RISCV_PCREL_LO12_I on the GOT load of a recognized DLS
##   sequence (`.Lhi0`) are dropped under `-z dls-relax`, `-z nodls-relax`, and
##   `--no-relax`.
## - Unreferenced `.L` locals (`.Lunused`), unrelated non-DLS
##   R_RISCV_PCREL_LO12_I labels (`.Lpcrel_other`), `.L` AUIPC markers also
##   referenced by an unmarked R_RISCV_PCREL_LO12_I (`.Lhi_shared`), `.L` load
##   markers also referenced by an unrelated relocation (`.Lalso_used`),
##   `STT_FUNC` `.L` locals (`.Lfunc`), and non-`.L` locals (`keep_hi`,
##   `keep_load`) are preserved.
## - `-r`, `--emit-relocs`, and `--discard-none` keep all marker symbols.

# RUN: llvm-mc -filetype=obj -triple=riscv64 -save-temp-labels --reloc-section-sym=none %s -o %t.o

# RUN: ld.lld -shared -z dls -z dls-relax %t.o -o %t-default.so
# RUN: llvm-readelf -s %t-default.so | FileCheck %s --check-prefix=STRIP --implicit-check-not='{{[[:space:]]}}.Lhi0{{$}}' --implicit-check-not='{{[[:space:]]}}.Lload0{{$}}'

# RUN: ld.lld -shared -z dls -z nodls-relax %t.o -o %t-nodlsrelax.so
# RUN: llvm-readelf -s %t-nodlsrelax.so | FileCheck %s --check-prefix=STRIP --implicit-check-not='{{[[:space:]]}}.Lhi0{{$}}' --implicit-check-not='{{[[:space:]]}}.Lload0{{$}}'

# RUN: ld.lld -shared -z dls --no-relax %t.o -o %t-norelax.so
# RUN: llvm-readelf -s %t-norelax.so | FileCheck %s --check-prefix=STRIP --implicit-check-not='{{[[:space:]]}}.Lhi0{{$}}' --implicit-check-not='{{[[:space:]]}}.Lload0{{$}}'

# RUN: ld.lld -shared -z dls --emit-relocs %t.o -o %t-emit.so
# RUN: llvm-readelf -s %t-emit.so | FileCheck %s --check-prefix=KEEP

# RUN: ld.lld -r %t.o -o %t-rel.o
# RUN: llvm-readelf -s %t-rel.o | FileCheck %s --check-prefix=KEEP

# RUN: ld.lld -shared -z dls --discard-none %t.o -o %t-discard-none.so
# RUN: llvm-readelf -s %t-discard-none.so | FileCheck %s --check-prefix=KEEP

# STRIP-DAG: {{[[:space:]]}}.Lunused{{$}}
# STRIP-DAG: {{[[:space:]]}}.Lpcrel_other{{$}}
# STRIP-DAG: {{[[:space:]]}}.Lhi_shared{{$}}
# STRIP-DAG: {{[[:space:]]}}.Lalso_used{{$}}
# STRIP-DAG: {{[[:space:]]}}.Lfunc{{$}}
# STRIP-DAG: {{[[:space:]]}}keep_hi{{$}}
# STRIP-DAG: {{[[:space:]]}}keep_load{{$}}

# KEEP-DAG: {{[[:space:]]}}.Lhi0{{$}}
# KEEP-DAG: {{[[:space:]]}}.Lload0{{$}}
# KEEP-DAG: {{[[:space:]]}}.Lunused{{$}}
# KEEP-DAG: {{[[:space:]]}}.Lpcrel_other{{$}}
# KEEP-DAG: {{[[:space:]]}}.Lhi_shared{{$}}
# KEEP-DAG: {{[[:space:]]}}.Lalso_used{{$}}
# KEEP-DAG: {{[[:space:]]}}.Lfunc{{$}}
# KEEP-DAG: {{[[:space:]]}}keep_hi{{$}}
# KEEP-DAG: {{[[:space:]]}}keep_load{{$}}

.text
.globl _start
_start:
.Lhi0:
  auipc a0, %got_pcrel_hi(target_var)
.Lload0:
  ld a0, %pcrel_lo(.Lhi0)(a0)
  lw a1, %dls_lo(.Lload0)(a0)
  sw a1, %dls_lo(.Lload0)(a0)

.Lpcrel_other:
  auipc a2, %pcrel_hi(plain_var)
  lw a2, %pcrel_lo(.Lpcrel_other)(a2)

.Lhi_shared:
  auipc a3, %got_pcrel_hi(target_var)
.Lload_shared:
  ld a4, %pcrel_lo(.Lhi_shared)(a3)
  lw a5, %dls_lo(.Lload_shared)(a4)
  ld a3, %pcrel_lo(.Lhi_shared)(a3)

.Lhi_also:
  auipc a6, %got_pcrel_hi(target_var)
.Lalso_used:
  ld a6, %pcrel_lo(.Lhi_also)(a6)
  lw a7, %dls_lo(.Lalso_used)(a6)

keep_hi:
  auipc t0, %got_pcrel_hi(target_var)
keep_load:
  ld t0, %pcrel_lo(keep_hi)(t0)
  lw t1, %dls_lo(keep_load)(t0)

.Lunused:
  nop

.type .Lfunc, @function
.Lfunc:
  auipc t2, %got_pcrel_hi(target_var)
.Lload_func:
  ld t2, %pcrel_lo(.Lfunc)(t2)
  lw a0, %dls_lo(.Lload_func)(t2)
  ret

.section .data,"aw",@progbits
.hidden plain_var
.globl plain_var
plain_var:
  .word 3
.quad .Lalso_used

.section .dlsdata,"awD",@progbits
.hidden target_var
.globl target_var
target_var:
  .word 7
