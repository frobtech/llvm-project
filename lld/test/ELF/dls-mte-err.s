# REQUIRES: aarch64
## MTE-tagged SHF_DLS symbols (local and global) are rejected under -z dls.

# RUN: llvm-mc -filetype=obj -triple=aarch64 -mattr=+mte %s -o %t.o
# RUN: not ld.lld -z dls -shared -z memtag-mode=sync --android-memtag-note %t.o -o /dev/null 2>&1 | FileCheck %s
# RUN: ld.lld -shared -z nodls -z memtag-mode=sync --android-memtag-note %t.o -o /dev/null

# CHECK-DAG: error: DLS symbol 'local_mte_dls' cannot be MTE-tagged
# CHECK-DAG: error: DLS symbol 'global_mte_dls' cannot be MTE-tagged

.section .dlsdata,"awD",@progbits
.p2align 4
.memtag local_mte_dls
.type local_mte_dls, @object
.size local_mte_dls, 16
local_mte_dls:
  .zero 16

.globl global_mte_dls
.memtag global_mte_dls
.type global_mte_dls, @object
.size global_mte_dls, 16
global_mte_dls:
  .zero 16
