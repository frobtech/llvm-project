# REQUIRES: aarch64
## Test DLS Phase-2 GOT-slot anchor sharing (-z dls), 128-bit Q-register and
## 8-bit B-register SIMD scale decoding, multi-anchor partitioning, and non-DLS
## direct PC-relative folding (-z nodls) on AArch64.

# RUN: rm -rf %t && mkdir -p %t
# RUN: split-file %s %t

# RUN: llvm-mc -filetype=obj -triple=aarch64-unknown-linux-gnu %t/tu1.s -o %t/tu1.o
# RUN: llvm-mc -filetype=obj -triple=aarch64-unknown-linux-gnu %t/tu2.s -o %t/tu2.o

## 1. Relocatable link with -x preserves referenced .Ldls_got_* markers.
# RUN: ld.lld -r -x %t/tu1.o %t/tu2.o -o %t/merged.o
# RUN: llvm-readobj -r --symbols %t/merged.o | FileCheck %s --check-prefix=REL-OBJ

## 2. 40 hidden SHF_DLS globals across 2 TUs collapse to 1 8-byte .got slot and
## 1 DT_DLS_RELR relocation, and .symtab elides .Ldls_got_* markers.
# RUN: ld.lld -shared -z dls -z dls-no-sentinel --pack-dyn-relocs=relr %t/tu1.o %t/tu2.o -o %t/dls.so
# RUN: llvm-readelf -S -d -r -s %t/dls.so | FileCheck %s --check-prefix=DLS-RELR
# RUN: llvm-objdump -d --no-show-raw-insn %t/dls.so | FileCheck %s --check-prefix=DLS-DIS

## 3. -z nodls-relax produces 40 individual GOT slots (320 bytes = 0x140).
# RUN: ld.lld -shared -z dls -z dls-no-sentinel --pack-dyn-relocs=relr -z nodls-relax %t/tu1.o %t/tu2.o -o %t/dls-norelax.so
# RUN: llvm-readelf -S %t/dls-norelax.so | FileCheck %s --check-prefix=DLS-NORELAX

## 4. Test SIMD 128-bit Q-register (16B aligned vs 8B-only aligned fallback to
## new 16B-relative anchor!), SIMD 8-bit B-register (1B scale), shared ADRP
## root, and >16 KiB multi-anchor partitioning.
# RUN: llvm-mc -filetype=obj -triple=aarch64-unknown-linux-gnu %t/simd_align.s -o %t/simd.o
# RUN: ld.lld -shared -z dls -z dls-no-sentinel --pack-dyn-relocs=relr %t/simd.o -o %t/simd.so
# RUN: llvm-readelf -S -r %t/simd.so | FileCheck %s --check-prefix=SIMD-SEC
# RUN: llvm-objdump -d --no-show-raw-insn %t/simd.so | FileCheck %s --check-prefix=SIMD-DIS

## 5. Test -z nodls direct ADRP folding (nop + adrp) and cross-page multi-use
## zero-GOT fallback (adrp + add :lo12:).
# RUN: llvm-mc -filetype=obj -triple=aarch64-unknown-linux-gnu %t/nodls.s -o %t/nodls.o
# RUN: ld.lld -shared -z nodls %t/nodls.o -o %t/nodls.so
# RUN: llvm-readelf -S -r %t/nodls.so | FileCheck %s --check-prefix=NODLS-SEC
# RUN: llvm-objdump -d --no-show-raw-insn %t/nodls.so | FileCheck %s --check-prefix=NODLS-DIS

## 5b. --fix-cortex-a53-843419: DLS GOT load patched into .text.patch keeps
## valid branch in .text and relocated imm12 in .text.patch (-z dls), and
## -z nodls uses secondary adrp + patched add instead of introducing a new adrp.
# RUN: llvm-mc -filetype=obj -triple=aarch64-unknown-linux-gnu %t/a53.s -o %t/a53.o
# RUN: ld.lld -shared -z dls -z dls-no-sentinel -Ttext=0x10000 --fix-cortex-a53-843419 %t/a53.o -o %t/a53-dls.so
# RUN: llvm-objdump -d --no-show-raw-insn %t/a53-dls.so | FileCheck %s --check-prefix=A53-DLS
# RUN: ld.lld -shared -z nodls -Ttext=0x10000 --fix-cortex-a53-843419 %t/a53.o -o %t/a53-nodls.so
# RUN: llvm-objdump -d --no-show-raw-insn %t/a53-nodls.so | FileCheck %s --check-prefix=A53-NODLS

## 5c. Out-of-range (>4 GiB gap) -z nodls reverts cleanly to a real GOT slot.
# RUN: ld.lld -shared -z nodls -T %t/huge_gap.lds %t/nodls.o -o %t/nodls-far.so
# RUN: llvm-readelf -S -r %t/nodls-far.so | FileCheck %s --check-prefix=NODLS-FAR

## 6. Malformed marker, unallocated scalar LDST12, shifted ADD12, and invalid
## literal-LDR diagnostics.
# RUN: llvm-mc -filetype=obj -triple=aarch64-unknown-linux-gnu %t/bad.s -o %t/bad.o
# RUN: not ld.lld -shared -z dls %t/bad.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=BAD
# RUN: llvm-mc -filetype=obj -triple=aarch64-unknown-linux-gnu %t/bad_unalloc_ldst.s -o %t/bad_unalloc_ldst.o
# RUN: not ld.lld -shared -z dls %t/bad_unalloc_ldst.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=BAD-UNALLOC
# RUN: llvm-mc -filetype=obj -triple=aarch64-unknown-linux-gnu %t/bad_sh1_add.s -o %t/bad_sh1_add.o
# RUN: not ld.lld -shared -z dls %t/bad_sh1_add.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=BAD-SH1
# RUN: llvm-mc -filetype=obj -triple=aarch64-unknown-linux-gnu %t/bad_lit.s -o %t/bad_lit.o
# RUN: not ld.lld -shared -z dls %t/bad_lit.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=BAD-LIT

## 7. Positive tests for prfm, ldrsw, ldrsb, and ldrsh with :dls_lo12:.
# RUN: llvm-mc -filetype=obj -triple=aarch64-unknown-linux-gnu %t/misc_ldst.s -o %t/misc_ldst.o
# RUN: ld.lld -shared -z dls -z dls-no-sentinel --pack-dyn-relocs=relr %t/misc_ldst.o -o %t/misc_ldst.so
# RUN: llvm-readelf -S %t/misc_ldst.so | FileCheck %s --check-prefix=MISC-SEC
# RUN: llvm-objdump -d --no-show-raw-insn %t/misc_ldst.so | FileCheck %s --check-prefix=MISC-DIS

## 8. Literal R_AARCH64_GOT_LD_PREL19 roots: DLS anchor sharing, unrelaxed
## -z nodls-relax, non-DLS direct ADR, non-DLS direct ADRP (>1 MiB), and
## --fix-cortex-a53-843419 fallback to GOT when >1 MiB.
# RUN: llvm-mc -filetype=obj -triple=aarch64-unknown-linux-gnu %t/lit.s -o %t/lit.o
# RUN: ld.lld -shared -z dls -z dls-no-sentinel --pack-dyn-relocs=relr %t/lit.o -o %t/lit-dls.so
# RUN: llvm-readelf -S -r %t/lit-dls.so | FileCheck %s --check-prefix=LIT-DLS-SEC
# RUN: llvm-objdump -d --no-show-raw-insn %t/lit-dls.so | FileCheck %s --check-prefix=LIT-DLS-DIS
# RUN: ld.lld -shared -z dls -z dls-no-sentinel -z nodls-relax %t/lit.o -o %t/lit-norelax.so
# RUN: llvm-readelf -S %t/lit-norelax.so | FileCheck %s --check-prefix=LIT-NORELAX-SEC
# RUN: llvm-objdump -d --no-show-raw-insn %t/lit-norelax.so | FileCheck %s --check-prefix=LIT-NORELAX-DIS
# RUN: ld.lld -shared -z nodls %t/lit.o -o %t/lit-adr.so
# RUN: llvm-readelf -S -r %t/lit-adr.so | FileCheck %s --check-prefix=LIT-NODLS-SEC
# RUN: llvm-objdump -d --no-show-raw-insn %t/lit-adr.so | FileCheck %s --check-prefix=LIT-ADR-DIS
# RUN: ld.lld -shared -z nodls -T %t/med_gap.lds %t/lit.o -o %t/lit-adrp.so
# RUN: llvm-readelf -S -r %t/lit-adrp.so | FileCheck %s --check-prefix=LIT-NODLS-SEC
# RUN: llvm-objdump -d --no-show-raw-insn %t/lit-adrp.so | FileCheck %s --check-prefix=LIT-ADRP-DIS
# RUN: ld.lld -shared -z nodls --fix-cortex-a53-843419 -T %t/med_gap.lds %t/lit.o -o %t/lit-a53.so
# RUN: llvm-readelf -S -r %t/lit-a53.so | FileCheck %s --check-prefix=LIT-A53-SEC
# RUN: llvm-objdump -d --no-show-raw-insn %t/lit-a53.so | FileCheck %s --check-prefix=LIT-A53-DIS

# REL-OBJ: R_AARCH64_DLS_GOT_LO12 .Ldls_got_page0
# REL-OBJ: R_AARCH64_DLS_LDST12 .Ldls_got_load19
# REL-OBJ: Name: .Ldls_got_page0

# DLS-RELR: .got PROGBITS {{[0-9a-f]+}} {{[0-9a-f]+}} 000008
# DLS-RELR: (DLS_RELRSZ) 8 (bytes)
# DLS-RELR: Relocation section '.relr.dls.dyn' at offset {{.*}} contains 1 entries:
# DLS-RELR-NOT: .Ldls_got_

# DLS-NORELAX: .got PROGBITS {{[0-9a-f]+}} {{[0-9a-f]+}} 000140

# DLS-DIS-LABEL: <read_tu1>:
# DLS-DIS-NEXT:    adrp x9, {{.*}}
# DLS-DIS-NEXT:    ldr x9, [x9, #{{.*}}]
# DLS-DIS-NEXT:    nop
# DLS-DIS-NEXT:    ldr w0, [x9]
# DLS-DIS-NEXT:    adrp x10, {{.*}}
# DLS-DIS-NEXT:    ldr x10, [x10, #{{.*}}]
# DLS-DIS-NEXT:    ldr w8, [x10, #0x4c]

## simd.o has:
## - q_aligned16 at off 0x20 (shares anchor_0 at 0x0: 0x20 % 16 == 0, ldr q0, [x9, #0x20], ldr b1, [x9, #0x23])
## - q_misaligned8 at off 0x48 (0x48 % 16 == 8 != 0 -> cannot use anchor_0, creates anchor_1 at 0x48 with delta = 0!)
## - far_var at off 0x20058 (> 65520 from 0x0 and > 16380 for 4B ldr w -> creates anchor_2!)
## Total: 3 anchors = 24 bytes (0x18) in .got!
# SIMD-SEC: .got PROGBITS {{[0-9a-f]+}} {{[0-9a-f]+}} 000018
# SIMD-DIS-LABEL: <test_simd>:
# SIMD-DIS:        ldr q0, [x9, #0x20]
# SIMD-DIS-NEXT:   str q0, [x9, #0x30]
# SIMD-DIS-NEXT:   ldr b1, [x9, #0x23]
# SIMD-DIS:        ldr q2, [x10]
# SIMD-DIS:        ldr w0, [x11]
# SIMD-DIS-NEXT:   ldr x12, [x11, #{{.*}}]
# SIMD-DIS-NEXT:   ldr w1, [x12, #0x4]

# NODLS-SEC: .got PROGBITS {{[0-9a-f]+}} {{[0-9a-f]+}} 000000
# NODLS-SEC: Relocation section '.rela.dyn' at offset {{.*}} contains 0 entries:
# NODLS-DIS-LABEL: <nodls_same_page>:
# NODLS-DIS-NEXT:    nop
# NODLS-DIS-NEXT:    adrp x9, {{.*}}
# NODLS-DIS-NEXT:    ldr w0, [x9{{.*}}]
# NODLS-DIS-NEXT:    ldr q0, [x9, #0x10]
# NODLS-DIS-LABEL: <nodls_cross_page>:
# NODLS-DIS-NEXT:    adrp x8, {{.*}}
# NODLS-DIS-NEXT:    add x9, x8, #{{.*}}
# NODLS-DIS-NEXT:    ldr w0, [x9]
# NODLS-DIS-NEXT:    ldr w1, [x9, #0xffc]

# A53-DLS-LABEL: <a53_patchee>:
# A53-DLS:       10ff8: adrp x8,
# A53-DLS-NEXT:  10ffc: str x0, [sp]
# A53-DLS-NEXT:  11000: b 0x{{[0-9a-f]+}} <__CortexA53843419_11000>
# A53-DLS-LABEL: <__CortexA53843419_11000>:
# A53-DLS-NEXT:  ldr x8, [x8, #0x{{[1-9a-f][0-9a-f]*}}]
# A53-DLS-NEXT:  b 0x11004

# A53-NODLS-LABEL: <a53_patchee>:
# A53-NODLS:       10ff8: adrp x8,
# A53-NODLS-NEXT:  10ffc: str x0, [sp]
# A53-NODLS-NEXT:  11000: b 0x{{[0-9a-f]+}} <__CortexA53843419_11000>
# A53-NODLS-LABEL: <__CortexA53843419_11000>:
# A53-NODLS-NEXT:  add x8, x8, #0x{{[0-9a-f]+}}
# A53-NODLS-NEXT:  b 0x11004

# NODLS-FAR: .got PROGBITS {{[0-9a-f]+}} {{[0-9a-f]+}} 000010
# NODLS-FAR: R_AARCH64_RELATIVE

# BAD: error: {{.*}}: R_AARCH64_DLS_GOT_LO12 base register does not match target ADRP instruction

# BAD-UNALLOC: error: {{.*}}: invalid scalar load/store encoding for R_AARCH64_DLS_LDST12
# BAD-UNALLOC: error: {{.*}}: invalid scalar load/store encoding for R_AARCH64_DLS_LDST12

# BAD-SH1: error: {{.*}}: R_AARCH64_DLS_ADD12 must be used on an unshifted ADD (immediate) instruction

# BAD-LIT: error: {{.*}}: relocation R_AARCH64_DLS_LDST12 target '.Llit_w' must be a 64-bit literal LDR instruction not targeting XZR
# BAD-LIT: error: {{.*}}: relocation R_AARCH64_DLS_LDST12 target '.Llit_xzr' must be a 64-bit literal LDR instruction not targeting XZR

# MISC-SEC: .got PROGBITS {{[0-9a-f]+}} {{[0-9a-f]+}} 000008
# MISC-DIS-LABEL: <test_misc_ldst>:
# MISC-DIS:         prfm pldl1keep, [x9, #0x28]
# MISC-DIS-NEXT:    ldrsw x0, [x9, #0x24]
# MISC-DIS-NEXT:    ldrsb w1, [x9, #0x21]
# MISC-DIS-NEXT:    ldrsh x2, [x9, #0x22]

# LIT-DLS-SEC: .got PROGBITS {{[0-9a-f]+}} {{[0-9a-f]+}} 000008
# LIT-DLS-SEC: Relocation section '.relr.dls.dyn' at offset {{.*}} contains 1 entries:
# LIT-DLS-DIS-LABEL: <test_lit>:
# LIT-DLS-DIS-NEXT:    ldr x9, 0x[[GOTADDR:[0-9a-f]+]]
# LIT-DLS-DIS-NEXT:    nop
# LIT-DLS-DIS-NEXT:    ldr w0, [x9]
# LIT-DLS-DIS-NEXT:    ldr x10, 0x[[GOTADDR]]
# LIT-DLS-DIS-NEXT:    ldr w1, [x10, #0x8]
# LIT-DLS-DIS-NEXT:    add x2, x10, #0xc

# LIT-NORELAX-SEC: .got PROGBITS {{[0-9a-f]+}} {{[0-9a-f]+}} 000010
# LIT-NORELAX-DIS-LABEL: <test_lit>:
# LIT-NORELAX-DIS-NEXT:    ldr x9, 0x{{[0-9a-f]+}}
# LIT-NORELAX-DIS-NEXT:    add x9, x9, #0x0
# LIT-NORELAX-DIS-NEXT:    ldr w0, [x9]
# LIT-NORELAX-DIS-NEXT:    ldr x10, 0x{{[0-9a-f]+}}
# LIT-NORELAX-DIS-NEXT:    ldr w1, [x10]
# LIT-NORELAX-DIS-NEXT:    add x2, x10, #0x4

# LIT-NODLS-SEC: .got PROGBITS {{[0-9a-f]+}} {{[0-9a-f]+}} 000000
# LIT-NODLS-SEC: Relocation section '.rela.dyn' at offset {{.*}} contains 0 entries:
# LIT-ADR-DIS-LABEL: <test_lit>:
# LIT-ADR-DIS-NEXT:    adr x9, 0x{{[0-9a-f]+}}
# LIT-ADR-DIS-NEXT:    nop
# LIT-ADR-DIS-NEXT:    ldr w0, [x9]
# LIT-ADR-DIS-NEXT:    adr x10, 0x{{[0-9a-f]+}}
# LIT-ADR-DIS-NEXT:    ldr w1, [x10]
# LIT-ADR-DIS-NEXT:    add x2, x10, #0x4

# LIT-ADRP-DIS-LABEL: <test_lit>:
# LIT-ADRP-DIS-NEXT:    adrp x9, 0x400000
# LIT-ADRP-DIS-NEXT:    nop
# LIT-ADRP-DIS-NEXT:    ldr w0, [x9]
# LIT-ADRP-DIS-NEXT:    adrp x10, 0x400000
# LIT-ADRP-DIS-NEXT:    ldr w1, [x10, #0x8]
# LIT-ADRP-DIS-NEXT:    add x2, x10, #0xc

# LIT-A53-SEC: .got PROGBITS {{[0-9a-f]+}} {{[0-9a-f]+}} 000010
# LIT-A53-SEC: R_AARCH64_RELATIVE
# LIT-A53-DIS-LABEL: <test_lit>:
# LIT-A53-DIS-NEXT:    ldr x9, 0x{{[0-9a-f]+}}
# LIT-A53-DIS-NEXT:    nop
# LIT-A53-DIS-NEXT:    ldr w0, [x9]
# LIT-A53-DIS-NEXT:    ldr x10, 0x{{[0-9a-f]+}}
# LIT-A53-DIS-NEXT:    ldr w1, [x10]
# LIT-A53-DIS-NEXT:    add x2, x10, #0x4

#--- tu1.s
.text
.globl read_tu1
read_tu1:
.Ldls_got_page0:
  adrp x9, :got:v0
.Ldls_got_load0:
  ldr x9, [x9, :dls_got_lo12:.Ldls_got_page0]
  add x9, x9, :dls_lo12:.Ldls_got_load0
  ldr w0, [x9]

.Ldls_got_page19:
  adrp x10, :got:v19
.Ldls_got_load19:
  ldr x10, [x10, :dls_got_lo12:.Ldls_got_page19]
  ldr w8, [x10, :dls_lo12:.Ldls_got_load19]
  add w0, w0, w8

.irp i, 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18
.Ldls_got_page_\i:
  adrp x11, :got:v\i
.Ldls_got_load_\i:
  ldr x11, [x11, :dls_got_lo12:.Ldls_got_page_\i]
  ldr w8, [x11, :dls_lo12:.Ldls_got_load_\i]
  add w0, w0, w8
.endr
  ret

.section .dlsdata,"awD",@progbits
.p2align 2
.irp i, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19
.globl v\i
.hidden v\i
v\i:
  .word \i + 1
.endr

#--- tu2.s
.text
.globl read_tu2
read_tu2:
  mov w0, wzr
.irp i, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19
.Ldls_got_page_b\i:
  adrp x9, :got:b\i
.Ldls_got_load_b\i:
  ldr x9, [x9, :dls_got_lo12:.Ldls_got_page_b\i]
  ldr w8, [x9, :dls_lo12:.Ldls_got_load_b\i]
  add w0, w0, w8
.endr
  ret

.section .dlsbss,"awD",@nobits
.p2align 2
.irp i, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19
.globl b\i
.hidden b\i
b\i:
  .zero 4
.endr

#--- simd_align.s
.text
.globl test_simd
test_simd:
.Ldls_got_page_base:
  adrp x8, :got:base_var
.Ldls_got_load_base:
  ldr x8, [x8, :dls_got_lo12:.Ldls_got_page_base]
  ldr x0, [x8, :dls_lo12:.Ldls_got_load_base]

## 16B-aligned global at 0x20: shares anchor_0 at 0x0!
.Ldls_got_page_q16:
  adrp x9, :got:q_aligned16
.Ldls_got_load_q16:
  ldr x9, [x9, :dls_got_lo12:.Ldls_got_page_q16]
  ldr q0, [x9, :dls_lo12:.Ldls_got_load_q16]
  str q0, [x9, :dls_lo12:.Ldls_got_load_q16+16]
  ldr b1, [x9, :dls_lo12:.Ldls_got_load_q16+3]

## 8B-only aligned global at 0x48 (0x48 % 16 == 8): starts anchor_1 at 0x48!
.Ldls_got_page_q8:
  adrp x10, :got:q_misaligned8
.Ldls_got_load_q8:
  ldr x10, [x10, :dls_got_lo12:.Ldls_got_page_q8]
  ldr q2, [x10, :dls_lo12:.Ldls_got_load_q8]

## Far global > 128 KiB away with shared ADRP root and two GOT loads!
.Ldls_got_page_far:
  adrp x11, :got:far_var
.Ldls_got_load_far0:
  ldr x11, [x11, :dls_got_lo12:.Ldls_got_page_far]
  ldr w0, [x11, :dls_lo12:.Ldls_got_load_far0]
.Ldls_got_load_far1:
  ldr x12, [x11, :dls_got_lo12:.Ldls_got_page_far]
  ldr w1, [x12, :dls_lo12:.Ldls_got_load_far1+4]
  ret

.section .dlsdata,"awD",@progbits
.p2align 4
.hidden base_var, q_aligned16, q_misaligned8, far_var
base_var:
  .quad 1
  .space 24
## Offset 0x20:
q_aligned16:
  .space 32
## Offset 0x40 + 8 = 0x48:
  .quad 0
q_misaligned8:
  .space 16
  .space 0x20000
far_var:
  .word 10, 20

#--- nodls.s
.text
.globl nodls_same_page
nodls_same_page:
.Ldls_got_page0:
  adrp x8, :got:nd_same
.Ldls_got_load0:
  ldr x9, [x8, :dls_got_lo12:.Ldls_got_page0]
  ldr w0, [x9, :dls_lo12:.Ldls_got_load0]
  ldr q0, [x9, :dls_lo12:.Ldls_got_load0+16]
  ret

.globl nodls_cross_page
nodls_cross_page:
.Ldls_got_page1:
  adrp x8, :got:nd_cross
.Ldls_got_load1:
  ldr x9, [x8, :dls_got_lo12:.Ldls_got_page1]
  ldr w0, [x9, :dls_lo12:.Ldls_got_load1]
  ldr w1, [x9, :dls_lo12:.Ldls_got_load1+4092]
  ret

.section .dlsdata,"awD",@progbits
.p2align 4
.hidden nd_same, nd_cross
nd_same:
  .space 64
## Force nd_cross + 4092 to cross a 4 KiB page boundary relative to nd_cross:
.p2align 12
  .space 64
nd_cross:
  .space 4096

#--- bad.s
.text
.globl bad_aarch64
bad_aarch64:
.Ldls_got_page0:
  adrp x8, :got:bad_sym
.Ldls_got_load0:
  ldr x9, [x10, :dls_got_lo12:.Ldls_got_page0]
  ret
.section .dlsdata,"awD",@progbits
.hidden bad_sym
bad_sym:
  .word 0

#--- a53.s
.text
.p2align 12
.space 0xff8
.globl a53_patchee
a53_patchee:
.Ldls_got_page_a53:
  adrp x8, :got:a53_var
  str x0, [sp]
.Ldls_got_load_a53:
  ldr x8, [x8, :dls_got_lo12:.Ldls_got_page_a53]
  ldr w0, [x8, :dls_lo12:.Ldls_got_load_a53]
  ret

.section .dlsdata,"awD",@progbits
.p2align 3
.hidden a53_var
a53_var:
  .word 42

#--- huge_gap.lds
SECTIONS {
  .text 0x10000 : { *(.text) }
  .data 0x200000000 : { *(.dlsdata*) *(.data*) }
}

#--- med_gap.lds
SECTIONS {
  .text 0x10000 : { *(.text) }
  .got : { *(.got) }
  .data 0x400000 : { *(.dlsdata*) *(.data*) }
}

#--- bad_unalloc_ldst.s
.text
.globl bad_unalloc
bad_unalloc:
.Lpage_u:
  adrp x9, :got:u_sym
.Lload_u:
  ldr x9, [x9, :dls_got_lo12:.Lpage_u]
  .reloc ., R_AARCH64_DLS_LDST12, .Lload_u
  .word 0xb9c00120
  .reloc ., R_AARCH64_DLS_LDST12, .Lload_u
  .word 0xf9c00120
  ret
.section .dlsdata,"awD",@progbits
.hidden u_sym
u_sym:
  .word 0

#--- bad_sh1_add.s
.text
.globl bad_sh1
bad_sh1:
.Lpage_sh:
  adrp x9, :got:sh_sym
.Lload_sh:
  ldr x9, [x9, :dls_got_lo12:.Lpage_sh]
  .reloc ., R_AARCH64_DLS_ADD12, .Lload_sh
  .word 0x91400128
  ret
.section .dlsdata,"awD",@progbits
.hidden sh_sym
sh_sym:
  .word 0

#--- bad_lit.s
.text
.globl bad_lit_roots
bad_lit_roots:
.Llit_w:
  .reloc ., R_AARCH64_GOT_LD_PREL19, lit_bad_sym
  .word 0x18000009
  ldr w0, [x9, :dls_lo12:.Llit_w]
.Llit_xzr:
  .reloc ., R_AARCH64_GOT_LD_PREL19, lit_bad_sym
  .word 0x5800001f
  ldr w0, [x9, :dls_lo12:.Llit_xzr]
  ret
.section .dlsdata,"awD",@progbits
.hidden lit_bad_sym
lit_bad_sym:
  .word 0

#--- misc_ldst.s
.text
.globl test_misc_ldst
test_misc_ldst:
.Lpage_m0:
  adrp x8, :got:m_base
.Lload_m0:
  ldr x8, [x8, #:dls_got_lo12:.Lpage_m0]
  ldr x0, [x8, #:dls_lo12:.Lload_m0]
.Lpage_m1:
  adrp x9, :got:m_target
.Lload_m1:
  ldr x9, [x9, #:dls_got_lo12:.Lpage_m1]
  prfm pldl1keep, [x9, #:dls_lo12:.Lload_m1+8]
  ldrsw x0, [x9, #:dls_lo12:.Lload_m1+4]
  ldrsb w1, [x9, #:dls_lo12:.Lload_m1+1]
  ldrsh x2, [x9, #:dls_lo12:.Lload_m1+2]
  ret
.section .dlsdata,"awD",@progbits
.p2align 4
.hidden m_base, m_target
m_base:
  .space 32
m_target:
  .space 16

#--- lit.s
.text
.globl test_lit
test_lit:
.Llit_load0:
  ldr x9, :got:lit_v0
  add x9, x9, #:dls_lo12:.Llit_load0
  ldr w0, [x9]
.Llit_load1:
  ldr x10, :got:lit_v1
  ldr w1, [x10, #:dls_lo12:.Llit_load1]
  add x2, x10, #:dls_lo12:.Llit_load1+4
  ret
.section .dlsdata,"awD",@progbits
.p2align 12
.hidden lit_v0, lit_v1
lit_v0:
  .quad 1
lit_v1:
  .quad 2
