# REQUIRES: x86
## Test relocation-driven elision of local STT_NOTYPE `.L` DLS marker symbols
## from final `.symtab` on x86-64:
## - Arbitrary `.L` names referenced solely by R_X86_64_DLS_DISP32 (`.L0`) are
##   dropped under `-z dls-relax`, `-z nodls-relax`, and `--no-relax`.
## - Unreferenced `.L` locals (`.Lunused`, `.Ldls_got_load0`), `.L` locals also
##   referenced by an unrelated relocation (`.Lalso_used`), `STT_FUNC` `.L`
##   locals (`.Lfunc`), and non-`.L` locals (`keep_local`, even when referenced
##   by R_X86_64_DLS_DISP32) are preserved.
## - `-r`, `--emit-relocs`, and `--discard-none` keep all marker symbols.

# RUN: llvm-mc -filetype=obj -triple=x86_64 -save-temp-labels --reloc-section-sym=none %s -o %t.o

# RUN: ld.lld -shared -z dls -z dls-relax %t.o -o %t-default.so
# RUN: llvm-readelf -s %t-default.so | FileCheck %s --check-prefix=STRIP --implicit-check-not='{{[[:space:]]}}.L0{{$}}'

# RUN: ld.lld -shared -z dls -z nodls-relax %t.o -o %t-nodlsrelax.so
# RUN: llvm-readelf -s %t-nodlsrelax.so | FileCheck %s --check-prefix=STRIP --implicit-check-not='{{[[:space:]]}}.L0{{$}}'

# RUN: ld.lld -shared -z dls --no-relax %t.o -o %t-norelax.so
# RUN: llvm-readelf -s %t-norelax.so | FileCheck %s --check-prefix=STRIP --implicit-check-not='{{[[:space:]]}}.L0{{$}}'

# RUN: ld.lld -shared -z dls --emit-relocs %t.o -o %t-emit.so
# RUN: llvm-readelf -s %t-emit.so | FileCheck %s --check-prefix=KEEP

# RUN: ld.lld -r %t.o -o %t-rel.o
# RUN: llvm-readelf -s %t-rel.o | FileCheck %s --check-prefix=KEEP

# RUN: ld.lld -shared -z dls --discard-none %t.o -o %t-discard-none.so
# RUN: llvm-readelf -s %t-discard-none.so | FileCheck %s --check-prefix=KEEP

# STRIP-DAG: {{[[:space:]]}}.Lunused{{$}}
# STRIP-DAG: {{[[:space:]]}}.Ldls_got_load0{{$}}
# STRIP-DAG: {{[[:space:]]}}.Lalso_used{{$}}
# STRIP-DAG: {{[[:space:]]}}.Lfunc{{$}}
# STRIP-DAG: {{[[:space:]]}}keep_local{{$}}

# KEEP-DAG: {{[[:space:]]}}.L0{{$}}
# KEEP-DAG: {{[[:space:]]}}.Lunused{{$}}
# KEEP-DAG: {{[[:space:]]}}.Ldls_got_load0{{$}}
# KEEP-DAG: {{[[:space:]]}}.Lalso_used{{$}}
# KEEP-DAG: {{[[:space:]]}}.Lfunc{{$}}
# KEEP-DAG: {{[[:space:]]}}keep_local{{$}}

.text
.globl _start
_start:
.L0:
  movq target_var@GOTPCREL(%rip), %rax
  movl .L0@DLS(%rax), %ecx

.Lalso_used:
  movq target_var@GOTPCREL(%rip), %rdx
  movl .Lalso_used@DLS(%rdx), %ecx

keep_local:
  movq target_var@GOTPCREL(%rip), %rsi
  movl keep_local@DLS(%rsi), %ecx

.Lunused:
.Ldls_got_load0:
  nop

.type .Lfunc, @function
.Lfunc:
  movq target_var@GOTPCREL(%rip), %rdi
  movl .Lfunc@DLS(%rdi), %eax
  ret

.section .data,"aw",@progbits
.quad .Lalso_used

.section .dlsdata,"awD",@progbits
.hidden target_var
.globl target_var
target_var:
  .long 7
