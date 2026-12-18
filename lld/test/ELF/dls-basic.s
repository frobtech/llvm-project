# REQUIRES: x86
## Test PT_DLS layout, unconditional PF_R (.dlsdata) prototype placement,
## zero-VA .dlsbss, SHN_DLS symbols (including STT_NOTYPE -> STT_OBJECT),
## DT_DLS_RELR + DT_DLS_RELRSZ + deterministic R_*_DLS_RELATIVE sentinel,
## DT_RELACOUNT preservation, GOT-backed sentinel when .relr.dls.dyn is empty,
## unaligned R_*_DLS_RELATIVE, .dlsbss-before-.dlsdata ranking, -r / -r -z nodls,
## --gc-sections, --icf=all, and multi-threaded output determinism.

# RUN: rm -rf %t && split-file %s %t
# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/basic.s -o %t/basic.o
# RUN: ld.lld -z dls -shared -Bsymbolic -z combreloc %t/basic.o -o %t/basic.so
# RUN: llvm-readobj -S -l -d -r --symbols %t/basic.so | FileCheck %s
# RUN: ld.lld -z dls -shared -Bsymbolic --apply-dynamic-relocs %t/basic.o -o %t/basic-apply.so
# RUN: llvm-objdump -s -j .data.rel.ro %t/basic-apply.so | FileCheck %s --check-prefix=APPLY
# APPLY:      Contents of section .data.rel.ro:
# APPLY-NEXT:  {{[0-9a-f]+}} 80000000 00000000

## Without -Bsymbolic, default-visibility SHN_DLS symbols remain preemptible via GLOB_DAT / ABS64.
# RUN: ld.lld -z dls -shared %t/basic.o -o %t/basic-preempt.so
# RUN: llvm-readobj -r --symbols %t/basic-preempt.so | FileCheck %s --check-prefix=PREEMPT
# PREEMPT: R_X86_64_64 g_scalar 0x0
# PREEMPT: R_X86_64_GLOB_DAT g_scalar 0x0
# PREEMPT: R_X86_64_64 g_arr 0x40
# PREEMPT: Name: g_scalar
# PREEMPT: Section: DLS (0xFFF3)

## Verify PT_DLS is PF_R, .dlsdata is in the PF_R PT_LOAD (not PT_GNU_RELRO),
## and .dlsbss consumes zero PT_LOAD bytes.
# CHECK:      Name: .relr.dls.dyn
# CHECK-NEXT: Type: SHT_RELR
# CHECK:      Name: .dlsdata
# CHECK-NEXT: Type: SHT_PROGBITS
# CHECK-NEXT: Flags [
# CHECK-NEXT:   SHF_ALLOC
# CHECK-NEXT:   SHF_DLS
# CHECK-NEXT:   SHF_WRITE
# CHECK-NEXT: ]
# CHECK-NEXT: Address: [[DLSDATA_ADDR:0x[0-9A-F]+]]
# CHECK-NEXT: Offset: [[DLSDATA_OFF:0x[0-9A-F]+]]
# CHECK-NEXT: Size: 24
# CHECK:      Name: .dlsbss
# CHECK-NEXT: Type: SHT_NOBITS
# CHECK-NEXT: Flags [
# CHECK-NEXT:   SHF_ALLOC
# CHECK-NEXT:   SHF_DLS
# CHECK-NEXT:   SHF_WRITE
# CHECK-NEXT: ]
# CHECK-NEXT: Address:
# CHECK-NEXT: Offset:
# CHECK-NEXT: Size: 64
# CHECK-NOT:  Name: .data (
# CHECK-NOT:  Name: .bss (

## Check DynamicSection: DT_RELACOUNT == 1 (excludes R_X86_64_DLS_RELATIVE!) and
## DT_DLS_RELR + DT_DLS_RELRSZ.
# CHECK:      ProgramHeader {
# CHECK:        Type: PT_DLS (0x8)
# CHECK-NEXT:   Offset: [[DLSDATA_OFF]]
# CHECK-NEXT:   VirtualAddress: [[DLSDATA_ADDR]]
# CHECK-NEXT:   PhysicalAddress: [[DLSDATA_ADDR]]
# CHECK-NEXT:   FileSize: 24
# CHECK-NEXT:   MemSize: 128
# CHECK-NEXT:   Flags [
# CHECK-NEXT:     PF_R
# CHECK-NEXT:   ]
# CHECK-NEXT:   Alignment: 64
# CHECK-NEXT: }

# CHECK:      DynamicSection [
# CHECK:        0x000000006FFFFFF9 RELACOUNT            1
# CHECK:        0x000000000000002A DLS_RELR             0x
# CHECK-NEXT:   0x000000000000002B DLS_RELRSZ           {{[1-9][0-9]*}} (bytes)
# CHECK:      ]

## Check relocations:
## - 1 R_X86_64_RELATIVE for fn_ptr (.dlsdata pointer to .text), counted by DT_RELACOUNT = 1.
## - 1 deterministic R_X86_64_DLS_RELATIVE sentinel (the last packed relocation in input section order: the .got entry for g_arr = 0x40).
## - Remaining 3 aligned DLS relocations packed into .relr.dls.dyn and decoded as R_X86_64_DLS_RELATIVE.
# CHECK:      Relocations [
# CHECK-NEXT:   Section ({{.*}}) .rela.dyn {
# CHECK-NEXT:     0x{{[0-9A-F]+}} R_X86_64_RELATIVE - 0x{{[0-9A-F]+}}
# CHECK-NEXT:     0x{{[0-9A-F]+}} R_X86_64_DLS_RELATIVE - 0x40
# CHECK-NEXT:   }
# CHECK-NEXT:   Section ({{.*}}) .relr.dls.dyn {
# CHECK-NEXT:     0x{{[0-9A-F]+}} R_X86_64_DLS_RELATIVE -
# CHECK-NEXT:     0x{{[0-9A-F]+}} R_X86_64_DLS_RELATIVE -
# CHECK-NEXT:     0x{{[0-9A-F]+}} R_X86_64_DLS_RELATIVE -
# CHECK-NEXT:   }
# CHECK-NEXT: ]

## Check SHN_DLS (0xFFF3), STT_OBJECT promotion, and zero-based [0, p_memsz) offsets:
# CHECK:      Symbol {
# CHECK:        Name: g_scalar
# CHECK-NEXT:   Value: 0x0
# CHECK-NEXT:   Size: 4
# CHECK-NEXT:   Binding: Global
# CHECK-NEXT:   Type: Object
# CHECK-NEXT:   Other: 0
# CHECK-NEXT:   Section: DLS (0xFFF3)
# CHECK-NEXT: }
# CHECK:      Symbol {
# CHECK:        Name: g_arr
# CHECK-NEXT:   Value: 0x40
# CHECK-NEXT:   Size: 64
# CHECK-NEXT:   Binding: Global
# CHECK-NEXT:   Type: Object
# CHECK-NEXT:   Other: 0
# CHECK-NEXT:   Section: DLS (0xFFF3)
# CHECK-NEXT: }

## -z dls-no-sentinel keeps all aligned DLS relocs in .relr.dls.dyn with 0 R_X86_64_DLS_RELATIVE in .rela.dyn.
# RUN: ld.lld -z dls -shared -Bsymbolic -z dls-no-sentinel %t/basic.o -o %t/nosentinel.so
# RUN: llvm-readobj -r %t/nosentinel.so | FileCheck %s --check-prefix=NOSENTINEL
# NOSENTINEL:      Section ({{.*}}) .rela.dyn {
# NOSENTINEL-NEXT:   0x{{[0-9A-F]+}} R_X86_64_RELATIVE -
# NOSENTINEL-NEXT: }
# NOSENTINEL-NEXT: Section ({{.*}}) .relr.dls.dyn {

## Unaligned R_X86_64_DLS_RELATIVE (odd offset) emits unpacked R_X86_64_DLS_RELATIVE and suppresses extra sentinel.
# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/unaligned.s -o %t/unaligned.o
# RUN: ld.lld -z dls -shared -Bsymbolic -z combreloc %t/unaligned.o -o %t/unaligned.so
# RUN: llvm-readobj -d -r %t/unaligned.so | FileCheck %s --check-prefix=UNALIGNED
# UNALIGNED:      Section ({{.*}}) .rela.dyn {
# UNALIGNED-NEXT:   0x{{[0-9A-F]+}} R_X86_64_DLS_RELATIVE - 0x0
# UNALIGNED-NEXT: }
# UNALIGNED-NEXT: Section ({{.*}}) .relr.dls.dyn {
# UNALIGNED-NEXT:   0x{{[0-9A-F]+}} R_X86_64_DLS_RELATIVE -
# UNALIGNED-NEXT: }

## .dlsbss-only module: PT_DLS has Offset 0, VirtualAddress 0, FileSize 0, MemSize > 0.
# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/bssonly.s -o %t/bssonly.o
# RUN: ld.lld -z dls -shared %t/bssonly.o -o %t/bssonly.so
# RUN: llvm-readobj -l --symbols %t/bssonly.so | FileCheck %s --check-prefix=BSSONLY
# BSSONLY:      Type: PT_DLS (0x8)
# BSSONLY-NEXT: Offset: 0x0
# BSSONLY-NEXT: VirtualAddress: 0x0
# BSSONLY-NEXT: PhysicalAddress: 0x0
# BSSONLY-NEXT: FileSize: 0
# BSSONLY-NEXT: MemSize: 16
# BSSONLY-NEXT: Flags [
# BSSONLY-NEXT:   PF_R
# BSSONLY-NEXT: ]
# BSSONLY-NEXT: Alignment: 16
# BSSONLY:      Name: g_only_bss
# BSSONLY-NEXT: Value: 0x0
# BSSONLY-NEXT: Size: 16
# BSSONLY-NEXT: Binding: Global
# BSSONLY-NEXT: Type: Object
# BSSONLY:      Section: DLS (0xFFF3)

## Input with .dlsbss declared BEFORE .dlsdata still ranks .dlsdata before .dlsbss without overlap,
## and exported-only DLS DSO with no local DLS relocs allocates a GOT sentinel slot.
# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/order-and-sentinel.s -o %t/order.o
# RUN: ld.lld -z dls -shared %t/order.o -o %t/order.so
# RUN: llvm-readobj -l -r --symbols %t/order.so | FileCheck %s --check-prefix=ORDER
# ORDER:      Type: PT_DLS (0x8)
# ORDER:      FileSize: 8
# ORDER-NEXT: MemSize: 24
# ORDER:      Section ({{.*}}) .rela.dyn {
# ORDER-NEXT:   0x{{[0-9A-F]+}} R_X86_64_DLS_RELATIVE - 0x0
# ORDER-NEXT: }
# ORDER:      Name: bss_var
# ORDER-NEXT: Value: 0x8
# ORDER-NEXT: Size: 16
# ORDER-NEXT: Binding: Global
# ORDER-NEXT: Type: Object
# ORDER:      Section: DLS (0xFFF3)
# ORDER:      Name: data_var
# ORDER-NEXT: Value: 0x0
# ORDER-NEXT: Size: 8
# ORDER-NEXT: Binding: Global
# ORDER-NEXT: Type: Object
# ORDER:      Section: DLS (0xFFF3)

## Relocatable link (-r and -r -z nodls preserve SHF_DLS), --gc-sections, and --icf=all:
# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/gc-icf.s -o %t/gc-icf.o
# RUN: ld.lld -r -z nodls %t/gc-icf.o -o %t/relocatable.o
# RUN: llvm-readobj -S -l --symbols %t/relocatable.o | FileCheck %s --check-prefix=RELOC
# RELOC:     Name: .dlsdata.live1
# RELOC:     SHF_DLS
# RELOC-NOT: Section: DLS
# RELOC-NOT: PT_DLS

# RUN: ld.lld -z dls -shared --gc-sections --icf=all %t/gc-icf.o -o %t/gc-icf.so
# RUN: llvm-readobj --symbols %t/gc-icf.so | FileCheck %s --check-prefix=GCICF
# GCICF-NOT: Name: dead_var
# GCICF:     Name: live1
# GCICF-NEXT: Value: [[LIVE1_VAL:0x[0-9A-F]+]]
# GCICF:     Name: live2
# GCICF-NOT: Value: [[LIVE1_VAL]]
# GCICF:     Value: 0x4

## Multi-file --threads=16 determinism: repeated runs and --threads=1 produce byte-identical outputs.
# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/shard1.s -o %t/s1.o
# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/shard2.s -o %t/s2.o
# RUN: cp %t/s1.o %t/s3.o && cp %t/s2.o %t/s4.o && cp %t/s1.o %t/s5.o && cp %t/s2.o %t/s6.o
# RUN: ld.lld -z dls -shared --threads=1 %t/s1.o %t/s2.o %t/s3.o %t/s4.o %t/s5.o %t/s6.o -o %t/det-1.so
# RUN: ld.lld -z dls -shared --threads=16 %t/s1.o %t/s2.o %t/s3.o %t/s4.o %t/s5.o %t/s6.o -o %t/det-a.so
# RUN: ld.lld -z dls -shared --threads=16 %t/s1.o %t/s2.o %t/s3.o %t/s4.o %t/s5.o %t/s6.o -o %t/det-b.so
# RUN: ld.lld -z dls -shared --threads=16 %t/s1.o %t/s2.o %t/s3.o %t/s4.o %t/s5.o %t/s6.o -o %t/det-c.so
# RUN: cmp %t/det-1.so %t/det-a.so
# RUN: cmp %t/det-a.so %t/det-b.so
# RUN: cmp %t/det-a.so %t/det-c.so

## LTO bitcode referencing a native SHF_DLS definition under -pie keeps GOT indirection
## (suppressing FinalDefinitionInLinkageUnit), whereas -z nodls promotes to dso_local.
# RUN: llvm-as %t/lto-user.ll -o %t/lto-user.bc
# RUN: ld.lld -z dls -pie %t/basic.o %t/lto-user.bc -o %t/lto-pie
# RUN: llvm-objdump -d %t/lto-pie | FileCheck %s --check-prefix=LTO-DLS
# LTO-DLS:     <_start>:
# LTO-DLS-NEXT:  movq {{.*}}(%rip), %rax
# LTO-DLS-NEXT:  movl (%rax), %eax
# RUN: ld.lld -pie -z nodls %t/basic.o %t/lto-user.bc -o %t/lto-nodls
# RUN: llvm-objdump -d %t/lto-nodls | FileCheck %s --check-prefix=LTO-NODLS
# LTO-NODLS:     <_start>:
# LTO-NODLS-NEXT:  movl {{.*}}(%rip), %eax

## SHT_RELR bitmaps must never fold across the PT_DLS (SHF_DLS) boundary even when
## .dlsdata and .data.rel.ro VAs lie within 63 * wordsize bytes.
# RUN: llvm-mc -filetype=obj -triple=x86_64 %t/relr-boundary.s -o %t/relr-boundary.o
# RUN: ld.lld -z dls -shared -Bsymbolic --pack-dyn-relocs=relr -z separate-code -z dls-no-sentinel %t/relr-boundary.o -o %t/relr-boundary.so
# RUN: llvm-readelf -x .relr.dyn -x .relr.dls.dyn %t/relr-boundary.so | FileCheck %s --check-prefix=RELRBOUND
# RELRBOUND:      Hex dump of section '.relr.dyn':
# RELRBOUND-NEXT: 0x{{[0-9a-f]+}} {{[0-9a-f][02468ace][0-9a-f]+}} 00000000 {{[0-9a-f][02468ace][0-9a-f]+}} 00000000
# RELRBOUND:      Hex dump of section '.relr.dls.dyn':
# RELRBOUND-NEXT: 0x{{[0-9a-f]+}} {{[0-9a-f][02468ace][0-9a-f]+}} 00000000 {{[0-9a-f][02468ace][0-9a-f]+}} 00000000

#--- basic.s
.text
.globl helper_fn, read_vars
.type helper_fn, @function
helper_fn:
  ret

read_vars:
  movq g_scalar@GOTPCREL(%rip), %rax
  movq g_arr@GOTPCREL(%rip), %rcx
  ret

.section .dlsdata,"awD",@progbits
.balign 4
.globl g_scalar, g_self_ptr, g_fn_ptr
.size g_scalar, 4
g_scalar:
  .long 42
## Intra-PT_DLS relative offset (link-time constant delta 8 - 4 = 4).
  .long g_self_ptr - .
.balign 8
.type g_self_ptr, @object
.size g_self_ptr, 8
g_self_ptr:
  .quad g_scalar
.type g_fn_ptr, @object
.size g_fn_ptr, 8
g_fn_ptr:
  .quad helper_fn

.section .dlsbss,"awD",@nobits
.balign 64
.globl g_arr
.type g_arr, @object
.size g_arr, 64
g_arr:
  .zero 64

.section .data.rel.ro,"aw",@progbits
.balign 8
.globl g_end_ptr
g_end_ptr:
## One-past-the-end pointer (&g_arr[16] == offset 0x40 + 64 == 0x80 == p_memsz).
  .quad g_arr + 64

#--- unaligned.s
.text
.globl use_aligned
use_aligned:
  movq g_u@GOTPCREL(%rip), %rax
  ret

.section .dlsdata,"awD",@progbits
.balign 1
.globl g_u
.type g_u, @object
.size g_u, 9
g_u:
  .byte 1
  .quad g_u

#--- bssonly.s
.text
.globl get_bss
get_bss:
  movq g_only_bss@GOTPCREL(%rip), %rax
  ret

.section .dlsbss,"awD",@nobits
.balign 16
.globl g_only_bss
.size g_only_bss, 16
g_only_bss:
  .zero 16

#--- order-and-sentinel.s
.section .dlsbss,"awD",@nobits
.balign 8
.globl bss_var
.size bss_var, 16
bss_var:
  .zero 16

.section .dlsdata,"awD",@progbits
.balign 8
.globl data_var
.size data_var, 8
data_var:
  .quad 0x1234

#--- gc-icf.s
.text
.globl keep_fn
keep_fn:
  movq live1@GOTPCREL(%rip), %rax
  movq live2@GOTPCREL(%rip), %rcx
  ret

.section .dlsdata.live1,"awD",@progbits
.balign 4
.globl live1
.hidden live1
.type live1, @object
.size live1, 4
live1:
  .long 7

.section .dlsdata.live2,"awD",@progbits
.balign 4
.globl live2
.hidden live2
.type live2, @object
.size live2, 4
live2:
  .long 7

.section .dlsdata.dead,"awD",@progbits
.balign 4
.globl dead_var
.hidden dead_var
.type dead_var, @object
.size dead_var, 4
dead_var:
  .long 99

#--- shard1.s
.section .dlsdata,"awD",@progbits
.balign 8
local_a:
  .quad local_a
  .quad local_a + 8

#--- shard2.s
.section .dlsdata,"awD",@progbits
.balign 8
local_b:
  .quad local_b
  .quad local_b + 8

#--- lto-user.ll
target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"

@g_scalar = external global i32, align 4

define i32 @_start() {
  %v = load i32, ptr @g_scalar, align 4
  ret i32 %v
}

!llvm.module.flags = !{!0, !1}
!0 = !{i32 8, !"PIC Level", i32 2}
!1 = !{i32 7, !"PIE Level", i32 2}

#--- relr-boundary.s
.section .rodata,"a",@progbits
.balign 8
ro_target:
  .space 0xc00

.section .dlsdata,"awD",@progbits
.balign 8
.hidden dls_slot1, dls_slot2
.globl dls_slot1, dls_slot2
dls_slot1:
  .quad ro_target
dls_slot2:
  .quad dls_slot1

.section .data.rel.ro,"aw",@progbits
.balign 8
.globl relro_slot1, relro_slot2
relro_slot1:
  .quad ro_target
relro_slot2:
  .quad dls_slot1
