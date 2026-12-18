# REQUIRES: aarch64
## Test DLS Phase-2 GOT-slot anchor sharing (-z dls), 128-bit Q-register and
## 8-bit B-register SIMD scale decoding, multi-anchor partitioning, and non-DLS
## direct PC-relative folding (-z nodls) on AArch64.

# RUN: rm -rf %t && mkdir -p %t
# RUN: split-file %s %t

# RUN: llvm-mc -filetype=obj -triple=aarch64-unknown-linux-gnu %t/tu1.s -o %t/tu1.o
# RUN: llvm-mc -filetype=obj -triple=aarch64-unknown-linux-gnu %t/tu2.s -o %t/tu2.o

## 1. Relocatable link with -x preserves referenced .dls_got_* markers.
# RUN: ld.lld -r -x %t/tu1.o %t/tu2.o -o %t/merged.o
# RUN: llvm-readobj -r --symbols %t/merged.o | FileCheck %s --check-prefix=REL-OBJ

## 2. 40 hidden SHF_DLS globals across 2 TUs collapse to 1 8-byte .got slot and
## 1 DT_DLS_RELR relocation, and .symtab elides .dls_got_* markers.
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

## 6. Malformed marker diagnostic.
# RUN: llvm-mc -filetype=obj -triple=aarch64-unknown-linux-gnu %t/bad.s -o %t/bad.o
# RUN: not ld.lld -shared -z dls %t/bad.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=BAD

# REL-OBJ: R_AARCH64_DLS_GOT_LO12 .dls_got_page0
# REL-OBJ: R_AARCH64_DLS_LDST12 .dls_got_load19
# REL-OBJ: Name: .dls_got_page0

# DLS-RELR: .got PROGBITS {{[0-9a-f]+}} {{[0-9a-f]+}} 000008
# DLS-RELR: (DLS_RELRSZ) 8 (bytes)
# DLS-RELR: Relocation section '.relr.dls.dyn' at offset {{.*}} contains 1 entries:
# DLS-RELR-NOT: .dls_got_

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

#--- tu1.s
.text
.globl read_tu1
read_tu1:
.dls_got_page0:
  adrp x9, :got:v0
.dls_got_load0:
  ldr x9, [x9, :dls_got_lo12:.dls_got_page0]
  add x9, x9, :dls_lo12:.dls_got_load0
  ldr w0, [x9]

.dls_got_page19:
  adrp x10, :got:v19
.dls_got_load19:
  ldr x10, [x10, :dls_got_lo12:.dls_got_page19]
  ldr w8, [x10, :dls_lo12:.dls_got_load19]
  add w0, w0, w8

.irp i, 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18
.dls_got_page_\i:
  adrp x11, :got:v\i
.dls_got_load_\i:
  ldr x11, [x11, :dls_got_lo12:.dls_got_page_\i]
  ldr w8, [x11, :dls_lo12:.dls_got_load_\i]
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
.dls_got_page_b\i:
  adrp x9, :got:b\i
.dls_got_load_b\i:
  ldr x9, [x9, :dls_got_lo12:.dls_got_page_b\i]
  ldr w8, [x9, :dls_lo12:.dls_got_load_b\i]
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
.dls_got_page_base:
  adrp x8, :got:base_var
.dls_got_load_base:
  ldr x8, [x8, :dls_got_lo12:.dls_got_page_base]
  ldr x0, [x8, :dls_lo12:.dls_got_load_base]

## 16B-aligned global at 0x20: shares anchor_0 at 0x0!
.dls_got_page_q16:
  adrp x9, :got:q_aligned16
.dls_got_load_q16:
  ldr x9, [x9, :dls_got_lo12:.dls_got_page_q16]
  ldr q0, [x9, :dls_lo12:.dls_got_load_q16]
  str q0, [x9, :dls_lo12:.dls_got_load_q16+16]
  ldr b1, [x9, :dls_lo12:.dls_got_load_q16+3]

## 8B-only aligned global at 0x48 (0x48 % 16 == 8): starts anchor_1 at 0x48!
.dls_got_page_q8:
  adrp x10, :got:q_misaligned8
.dls_got_load_q8:
  ldr x10, [x10, :dls_got_lo12:.dls_got_page_q8]
  ldr q2, [x10, :dls_lo12:.dls_got_load_q8]

## Far global > 128 KiB away with shared ADRP root and two GOT loads!
.dls_got_page_far:
  adrp x11, :got:far_var
.dls_got_load_far0:
  ldr x11, [x11, :dls_got_lo12:.dls_got_page_far]
  ldr w0, [x11, :dls_lo12:.dls_got_load_far0]
.dls_got_load_far1:
  ldr x12, [x11, :dls_got_lo12:.dls_got_page_far]
  ldr w1, [x12, :dls_lo12:.dls_got_load_far1+4]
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
.dls_got_page0:
  adrp x8, :got:nd_same
.dls_got_load0:
  ldr x9, [x8, :dls_got_lo12:.dls_got_page0]
  ldr w0, [x9, :dls_lo12:.dls_got_load0]
  ldr q0, [x9, :dls_lo12:.dls_got_load0+16]
  ret

.globl nodls_cross_page
nodls_cross_page:
.dls_got_page1:
  adrp x8, :got:nd_cross
.dls_got_load1:
  ldr x9, [x8, :dls_got_lo12:.dls_got_page1]
  ldr w0, [x9, :dls_lo12:.dls_got_load1]
  ldr w1, [x9, :dls_lo12:.dls_got_load1+4092]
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
.dls_got_page0:
  adrp x8, :got:bad_sym
.dls_got_load0:
  ldr x9, [x10, :dls_got_lo12:.dls_got_page0]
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
.dls_got_page_a53:
  adrp x8, :got:a53_var
  str x0, [sp]
.dls_got_load_a53:
  ldr x8, [x8, :dls_got_lo12:.dls_got_page_a53]
  ldr w0, [x8, :dls_lo12:.dls_got_load_a53]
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
