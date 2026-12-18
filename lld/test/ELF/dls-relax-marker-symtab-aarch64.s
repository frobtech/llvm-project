# REQUIRES: aarch64
## Test relocation-driven elision of local STT_NOTYPE `.L` DLS marker symbols
## from final `.symtab` on AArch64:
## - Arbitrary `.L` names referenced solely by R_AARCH64_DLS_{GOT_LO12,LDST12,
##   ADD12} (`.Lpage0`, `.Lload0`) are dropped under `-z dls-relax`,
##   `-z nodls-relax`, and `--no-relax`.
## - Unreferenced `.L` locals (`.Lunused`), `.L` locals also referenced by an
##   unrelated relocation (`.Lalso_used`), `STT_FUNC` `.L` locals (`.Lfunc`),
##   and non-`.L` locals (`keep_local`) are preserved.
## - `-r`, `--emit-relocs`, and `--discard-none` keep all marker symbols.

# RUN: llvm-mc -filetype=obj -triple=aarch64-unknown-linux-gnu -save-temp-labels --reloc-section-sym=none %s -o %t.o

# RUN: ld.lld -shared -z dls -z dls-relax %t.o -o %t-default.so
# RUN: llvm-readelf -s %t-default.so | FileCheck %s --check-prefix=STRIP --implicit-check-not='{{[[:space:]]}}.Lpage0{{$}}' --implicit-check-not='{{[[:space:]]}}.Lload0{{$}}' --implicit-check-not='{{[[:space:]]}}.Lload_lit{{$}}'

# RUN: ld.lld -shared -z dls -z nodls-relax %t.o -o %t-nodlsrelax.so
# RUN: llvm-readelf -s %t-nodlsrelax.so | FileCheck %s --check-prefix=STRIP --implicit-check-not='{{[[:space:]]}}.Lpage0{{$}}' --implicit-check-not='{{[[:space:]]}}.Lload0{{$}}' --implicit-check-not='{{[[:space:]]}}.Lload_lit{{$}}'

# RUN: ld.lld -shared -z dls --no-relax %t.o -o %t-norelax.so
# RUN: llvm-readelf -s %t-norelax.so | FileCheck %s --check-prefix=STRIP --implicit-check-not='{{[[:space:]]}}.Lpage0{{$}}' --implicit-check-not='{{[[:space:]]}}.Lload0{{$}}' --implicit-check-not='{{[[:space:]]}}.Lload_lit{{$}}'

# RUN: ld.lld -shared -z dls --emit-relocs %t.o -o %t-emit.so
# RUN: llvm-readelf -s %t-emit.so | FileCheck %s --check-prefix=KEEP

# RUN: ld.lld -r %t.o -o %t-rel.o
# RUN: llvm-readelf -s %t-rel.o | FileCheck %s --check-prefix=KEEP

# RUN: ld.lld -shared -z dls --discard-none %t.o -o %t-discard-none.so
# RUN: llvm-readelf -s %t-discard-none.so | FileCheck %s --check-prefix=KEEP

# STRIP-DAG: {{[[:space:]]}}.Lunused{{$}}
# STRIP-DAG: {{[[:space:]]}}.Lalso_used{{$}}
# STRIP-DAG: {{[[:space:]]}}.Lfunc{{$}}
# STRIP-DAG: {{[[:space:]]}}keep_page{{$}}
# STRIP-DAG: {{[[:space:]]}}keep_load{{$}}

# KEEP-DAG: {{[[:space:]]}}.Lpage0{{$}}
# KEEP-DAG: {{[[:space:]]}}.Lload0{{$}}
# KEEP-DAG: {{[[:space:]]}}.Lload_lit{{$}}
# KEEP-DAG: {{[[:space:]]}}.Lunused{{$}}
# KEEP-DAG: {{[[:space:]]}}.Lalso_used{{$}}
# KEEP-DAG: {{[[:space:]]}}.Lfunc{{$}}
# KEEP-DAG: {{[[:space:]]}}keep_page{{$}}
# KEEP-DAG: {{[[:space:]]}}keep_load{{$}}

.text
.globl _start
_start:
.Lpage0:
  adrp x9, :got:target_var
.Lload0:
  ldr x9, [x9, :dls_got_lo12:.Lpage0]
  ldr w8, [x9, :dls_lo12:.Lload0]
  add x8, x9, :dls_lo12:.Lload0

.Lload_lit:
  ldr x13, :got:target_var
  ldr w8, [x13, :dls_lo12:.Lload_lit]

.Lalso_used:
  adrp x10, :got:target_var
.Lload_keep:
  ldr x10, [x10, :dls_got_lo12:.Lalso_used]
  ldr w8, [x10, :dls_lo12:.Lload_keep]

keep_page:
  adrp x11, :got:target_var
keep_load:
  ldr x11, [x11, :dls_got_lo12:keep_page]
  ldr w8, [x11, :dls_lo12:keep_load]

.Lunused:
  nop

.type .Lfunc, @function
.Lfunc:
  adrp x12, :got:target_var
.Lload_func:
  ldr x12, [x12, :dls_got_lo12:.Lfunc]
  ldr w0, [x12, :dls_lo12:.Lload_func]
  ret

.section .data,"aw",@progbits
.xword .Lalso_used

.section .dlsdata,"awD",@progbits
.hidden target_var
.globl target_var
target_var:
  .word 7
