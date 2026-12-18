# REQUIRES: x86
## Test -z dls-relax / -z nodls-relax flag acceptance and stripping of local
## STT_NOTYPE .dls_got_* marker symbols from final .symtab (while preserving
## them under --emit-relocs, -r, and --discard-none).

# RUN: llvm-mc -filetype=obj -triple=x86_64 %s -o %t.o

# RUN: ld.lld -shared -z dls-relax %t.o -o %t-default.so
# RUN: llvm-readelf -s %t-default.so | FileCheck %s --check-prefix=STRIP

# RUN: ld.lld -shared -z nodls-relax %t.o -o %t-norelax.so
# RUN: llvm-readelf -s %t-norelax.so | FileCheck %s --check-prefix=STRIP

# RUN: ld.lld -shared --emit-relocs %t.o -o %t-emit.so
# RUN: llvm-readelf -s %t-emit.so | FileCheck %s --check-prefix=KEEP

# RUN: ld.lld -r %t.o -o %t-rel.o
# RUN: llvm-readelf -s %t-rel.o | FileCheck %s --check-prefix=KEEP

# RUN: ld.lld -shared --discard-none %t.o -o %t-discard-none.so
# RUN: llvm-readelf -s %t-discard-none.so | FileCheck %s --check-prefix=KEEP

# STRIP-NOT: .dls_got_load0
# STRIP-NOT: .dls_got_page0
# STRIP-NOT: .dls_got_hi0
# STRIP:     keep_local
# STRIP:     .dls_got_func

# KEEP-DAG: .dls_got_load0
# KEEP-DAG: .dls_got_page0
# KEEP-DAG: .dls_got_hi0
# KEEP-DAG: .dls_got_func
# KEEP-DAG: keep_local

.text
.globl _start
_start:
.dls_got_load0:
.dls_got_page0:
.dls_got_hi0:
keep_local:
  nop
.type .dls_got_func, @function
.dls_got_func:
  ret
