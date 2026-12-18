# REQUIRES: x86
## Test -z dls-relax / -z nodls-relax flag acceptance and verify that local
## `.L` symbols (even ones named `.Ldls_got_*`) are not dropped from `.symtab`
## by name prefix when no DLS relaxation relocation references them.

# RUN: llvm-mc -filetype=obj -triple=x86_64 -save-temp-labels %s -o %t.o

# RUN: ld.lld -shared -z dls-relax %t.o -o %t-default.so
# RUN: llvm-readelf -s %t-default.so | FileCheck %s --check-prefix=KEEP

# RUN: ld.lld -shared -z nodls-relax %t.o -o %t-norelax.so
# RUN: llvm-readelf -s %t-norelax.so | FileCheck %s --check-prefix=KEEP

# KEEP-DAG: .Lunused
# KEEP-DAG: .Ldls_got_load0
# KEEP-DAG: .Lfunc
# KEEP-DAG: keep_local

.text
.globl _start
_start:
.Lunused:
.Ldls_got_load0:
keep_local:
  nop
.type .Lfunc, @function
.Lfunc:
  ret
