# REQUIRES: x86
## Test GLIBC_ABI_DLS synthesis when linking against glibc libc.so.6.

# RUN: rm -rf %t && split-file %s %t
# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/libc.s -o %t/libc.o
# RUN: ld.lld -z dls -z dls-no-sentinel -shared --soname=libc.so.6 --version-script=%t/glibc.ver %t/libc.o -o %t/libc.so.6

## 1. Module with SHF_DLS calling a GLIBC_2.* symbol synthesizes GLIBC_ABI_DLS.
# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/with-call.s -o %t/with-call.o
# RUN: ld.lld -z dls -z dls-no-sentinel -shared %t/with-call.o %t/libc.so.6 -o %t/with-call.so
# RUN: llvm-readelf -d -V %t/with-call.so | FileCheck %s --check-prefix=CALL
# CALL:      0x000000006fffffff (VERNEEDNUM)         1
# CALL:      Version needs section '.gnu.version_r' contains 1 entries:
# CALL-NEXT:  Addr: {{.*}}
# CALL-NEXT:   0x0000: Version: 1  File: libc.so.6  Cnt: 2
# CALL-NEXT:   0x0010:   Name: GLIBC_2.34  Flags: none  Version: 2
# CALL-NEXT:   0x0020:   Name: GLIBC_ABI_DLS  Flags: none  Version: 3

## 2. Pure-data SHF_DLS DSO calling NO libc symbols still gets DT_NEEDED + GLIBC_ABI_DLS (even under --as-needed).
# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/pure-data.s -o %t/pure-data.o
# RUN: ld.lld -z dls -z dls-no-sentinel -shared --as-needed %t/pure-data.o %t/libc.so.6 -o %t/pure-data.so
# RUN: llvm-readelf -d -V %t/pure-data.so | FileCheck %s --check-prefix=PURE
# PURE:      (NEEDED)             Shared library: [libc.so.6]
# PURE:      (VERNEEDNUM)         1
# PURE:      Version needs section '.gnu.version_r' contains 1 entries:
# PURE-NEXT:  Addr: {{.*}}
# PURE-NEXT:   0x0000: Version: 1  File: libc.so.6  Cnt: 1
# PURE-NEXT:   0x0010:   Name: GLIBC_ABI_DLS  Flags: none  Version: 2

## 3. -z nodls, non-libc soname, or non-GLIBC_2.* libc omits GLIBC_ABI_DLS.
# RUN: ld.lld -shared -z nodls %t/with-call.o %t/libc.so.6 -o %t/nodls.so
# RUN: llvm-readelf -V %t/nodls.so | FileCheck %s --check-prefix=NOVER
# RUN: ld.lld -z dls -z dls-no-sentinel -shared --soname=ld-linux-x86-64.so.2 --version-script=%t/glibc.ver %t/libc.o -o %t/ld.so
# RUN: ld.lld -z dls -z dls-no-sentinel -shared %t/with-call.o %t/ld.so -o %t/notlibc.so
# RUN: llvm-readelf -V %t/notlibc.so | FileCheck %s --check-prefix=NOVER
# RUN: ld.lld -z dls -z dls-no-sentinel -shared --soname=libc.so --version-script=%t/other.ver %t/libc.o -o %t/bionic-libc.so
# RUN: ld.lld -z dls -z dls-no-sentinel -shared %t/with-call.o %t/bionic-libc.so -o %t/bionic.so
# RUN: llvm-readelf -V %t/bionic.so | FileCheck %s --check-prefix=NOVER
# NOVER-NOT: GLIBC_ABI_DLS

#--- libc.s
.globl puts
puts:
  ret

#--- glibc.ver
GLIBC_2.34 {
  puts;
};

#--- other.ver
LIBC_N {
  puts;
};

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

#--- pure-data.s
.section .dlsdata,"awD",@progbits
.balign 4
.globl g_pure
g_pure:
  .long 2
