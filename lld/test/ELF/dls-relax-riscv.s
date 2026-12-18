# REQUIRES: riscv
## Test DLS Phase-2 GOT-slot anchor sharing (-z dls) with +0x800 biased anchor
## slots, interaction with RISC-V call relaxation, and non-DLS direct
## PC-relative folding (-z nodls) on RISC-V.

# RUN: rm -rf %t && mkdir -p %t
# RUN: split-file %s %t

# RUN: llvm-mc -filetype=obj -triple=riscv64-unknown-linux-gnu -mattr=+relax %t/tu1.s -o %t/tu1.o
# RUN: llvm-mc -filetype=obj -triple=riscv64-unknown-linux-gnu -mattr=+relax %t/tu2.s -o %t/tu2.o

## 1. Relocatable link with -x preserves referenced .Ldls_got_* markers.
# RUN: ld.lld -r -x %t/tu1.o %t/tu2.o -o %t/merged.o
# RUN: llvm-readobj -r --symbols %t/merged.o | FileCheck %s --check-prefix=REL-OBJ

## 2. 40 hidden SHF_DLS globals across 2 TUs collapse to 1 8-byte .got slot
## containing +0x800 bias (in-place for DT_DLS_RELR, or r_addend = 0x800 for
## unpacked R_RISCV_DLS_RELATIVE), and .symtab elides .Ldls_got_* markers.
# RUN: ld.lld -shared -z dls -z dls-no-sentinel --pack-dyn-relocs=relr %t/tu1.o %t/tu2.o -o %t/dls-relr.so
# RUN: llvm-readelf -S -d -r -s -x .got %t/dls-relr.so | FileCheck %s --check-prefix=DLS-RELR
# RUN: llvm-objdump -d --no-show-raw-insn %t/dls-relr.so | FileCheck %s --check-prefix=DLS-DIS

## Default sentinel mode: unpacked R_RISCV_DLS_RELATIVE carries r_addend = 0x800!
# RUN: ld.lld -shared -z dls --pack-dyn-relocs=relr %t/tu1.o %t/tu2.o -o %t/dls-sentinel.so
# RUN: llvm-readelf -S -r %t/dls-sentinel.so | FileCheck %s --check-prefix=DLS-SENTINEL

## 3. -z nodls-relax keeps RISC-V call->jal relaxation active while disabling
## DLS GOT sharing (40 globals -> 320B .got, unbiased addends).
# RUN: ld.lld -shared -z dls -z dls-no-sentinel --pack-dyn-relocs=relr -z nodls-relax %t/tu1.o %t/tu2.o -o %t/dls-norelax.so
# RUN: llvm-readelf -S %t/dls-norelax.so | FileCheck %s --check-prefix=DLS-NORELAX
# RUN: llvm-objdump -d --no-show-raw-insn %t/dls-norelax.so | FileCheck %s --check-prefix=NORELAX-DIS

## 4. Test full 4 KiB [0, +4095] anchor span via +0x800 bias and nop folding
## ONLY when delta + field_off == 0x800 (imm12 == 0).
# RUN: llvm-mc -filetype=obj -triple=riscv64-unknown-linux-gnu -mattr=+relax %t/span4k.s -o %t/span4k.o
# RUN: ld.lld -shared -z dls -z dls-no-sentinel --pack-dyn-relocs=relr %t/span4k.o -o %t/span4k.so
# RUN: llvm-readelf -S %t/span4k.so | FileCheck %s --check-prefix=SPAN4K-SEC
# RUN: llvm-objdump -d --no-show-raw-insn %t/span4k.so | FileCheck %s --check-prefix=SPAN4K-DIS

## 5. Test -z nodls direct AUIPC folding (nop + auipc) and cross-hi20 multi-use
## zero-GOT fallback (auipc + addi) even after byte-deleting call relaxation!
# RUN: llvm-mc -filetype=obj -triple=riscv64-unknown-linux-gnu -mattr=+relax %t/nodls.s -o %t/nodls.o
# RUN: ld.lld -shared -z nodls %t/nodls.o -o %t/nodls.so
# RUN: llvm-readelf -S -r %t/nodls.so | FileCheck %s --check-prefix=NODLS-SEC
# RUN: llvm-objdump -d --no-show-raw-insn %t/nodls.so | FileCheck %s --check-prefix=NODLS-DIS

## 5b. FP load/store (LOAD-FP 0x07 / STORE-FP 0x27) relax cleanly via %dls_lo.
# RUN: llvm-mc -filetype=obj -triple=riscv64-unknown-linux-gnu -mattr=+f,+d,+relax %t/fp.s -o %t/fp.o
# RUN: ld.lld -shared -z dls -z dls-no-sentinel --pack-dyn-relocs=relr %t/fp.o -o %t/fp.so
# RUN: llvm-readelf -S %t/fp.so | FileCheck %s --check-prefix=FP-SEC
# RUN: llvm-objdump -d --no-show-raw-insn %t/fp.so | FileCheck %s --check-prefix=FP-DIS

## 5c. Out-of-range (>2 GiB gap) -z nodls reverts cleanly to real GOT slots
## and restores suppressed R_RISCV_PCREL_LO12_I load relocations.
# RUN: ld.lld -shared -z nodls -T %t/huge_gap.lds %t/nodls.o -o %t/nodls-far.so
# RUN: llvm-readelf -S -r %t/nodls-far.so | FileCheck %s --check-prefix=NODLS-FAR

## 5d. Multi-use -z nodls with addends outside signed 12-bit (+2048, +2052)
## sharing a single hi20 folds directly without a GOT slot.
# RUN: llvm-mc -filetype=obj -triple=riscv64-unknown-linux-gnu -mattr=+relax %t/nodls-large.s -o %t/nodls-large.o
# RUN: ld.lld -shared -z nodls %t/nodls-large.o -o %t/nodls-large.so
# RUN: llvm-readelf -S -r %t/nodls-large.so | FileCheck %s --check-prefix=NODLS-SEC
# RUN: llvm-objdump -d --no-show-raw-insn %t/nodls-large.so | FileCheck %s --check-prefix=NODLS-LARGE-DIS

## 5e. Objects assembled with -mattr=-relax (no R_RISCV_RELAX) still perform
## both -z dls anchor sharing and -z nodls direct PC-relative folding.
# RUN: llvm-mc -filetype=obj -triple=riscv64-unknown-linux-gnu -mattr=-relax %t/tu1.s -o %t/tu1-norelax.o
# RUN: llvm-mc -filetype=obj -triple=riscv64-unknown-linux-gnu -mattr=-relax %t/tu2.s -o %t/tu2-norelax.o
# RUN: ld.lld -shared -z dls -z dls-no-sentinel --pack-dyn-relocs=relr %t/tu1-norelax.o %t/tu2-norelax.o -o %t/dls-noattr.so
# RUN: llvm-readelf -S -d -r -s -x .got %t/dls-noattr.so | FileCheck %s --check-prefix=DLS-RELR
# RUN: llvm-objdump -d --no-show-raw-insn %t/dls-noattr.so | FileCheck %s --check-prefix=DLS-NOATTR-DIS
# RUN: llvm-mc -filetype=obj -triple=riscv64-unknown-linux-gnu -mattr=-relax %t/nodls.s -o %t/nodls-norelax.o
# RUN: ld.lld -shared -z nodls %t/nodls-norelax.o -o %t/nodls-noattr.so
# RUN: llvm-readelf -S -r %t/nodls-noattr.so | FileCheck %s --check-prefix=NODLS-SEC

## 6. Malformed marker, STT_SECTION marker, and opcode/funct3 diagnostics.
# RUN: llvm-mc -filetype=obj -triple=riscv64-unknown-linux-gnu %t/bad.s -o %t/bad.o
# RUN: not ld.lld -shared -z dls %t/bad.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=BAD
# RUN: llvm-mc -filetype=obj -triple=riscv64-unknown-linux-gnu %t/bad-opc.s -o %t/bad-opc.o
# RUN: not ld.lld -shared -z dls %t/bad-opc.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=BAD-OPC
# RUN: llvm-mc -filetype=obj -triple=riscv64-unknown-linux-gnu -mattr=+v %t/bad-vle.s -o %t/bad-vle.o
# RUN: not ld.lld -shared -z dls %t/bad-vle.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=BAD-OPC
# RUN: llvm-mc -filetype=obj -triple=riscv64-unknown-linux-gnu -mattr=+v %t/bad-vse.s -o %t/bad-vse.o
# RUN: not ld.lld -shared -z dls %t/bad-vse.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=BAD-OPC-S
# RUN: llvm-mc -filetype=obj -triple=riscv64-unknown-linux-gnu %t/bad-slli.s -o %t/bad-slli.o
# RUN: not ld.lld -shared -z dls %t/bad-slli.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=BAD-OPC
# RUN: llvm-mc -filetype=obj -triple=riscv64-unknown-linux-gnu %t/bad-andi.s -o %t/bad-andi.o
# RUN: not ld.lld -shared -z dls %t/bad-andi.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=BAD-OPC
# RUN: llvm-mc -filetype=obj -triple=riscv64-unknown-linux-gnu %t/bad-addiw.s -o %t/bad-addiw.o
# RUN: not ld.lld -shared -z dls %t/bad-addiw.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=BAD-OPC
# RUN: llvm-mc -filetype=obj -triple=riscv64-unknown-linux-gnu %t/bad-jalr.s -o %t/bad-jalr.o
# RUN: not ld.lld -shared -z dls %t/bad-jalr.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=BAD-OPC
# RUN: llvm-mc -filetype=obj -triple=riscv32-unknown-linux-gnu %t/bad-rv32-addiw.s -o %t/bad-rv32-addiw.o
# RUN: not ld.lld -shared -z dls %t/bad-rv32-addiw.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=BAD-OPC
# RUN: llvm-mc -filetype=obj -triple=riscv64-unknown-linux-gnu %t/bad-sec-hi.s -o %t/bad-sec-hi.o
# RUN: not ld.lld -shared -z dls %t/bad-sec-hi.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=BAD-SEC-HI
# RUN: llvm-mc -filetype=obj -triple=riscv64-unknown-linux-gnu %t/bad-sec-load.s -o %t/bad-sec-load.o
# RUN: not ld.lld -shared -z dls %t/bad-sec-load.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=BAD-SEC-LOAD

# REL-OBJ: R_RISCV_DLS_LO12_I .Ldls_got_load0
# REL-OBJ: Name: .Ldls_got_load0

## RISC-V .got has 1 reserved header word (_DYNAMIC) + 1 shared 8-byte anchor
## slot = 0x10 bytes total (vs 0x148 for 40 unrelaxed globals).
# DLS-RELR: .got PROGBITS {{[0-9a-f]+}} {{[0-9a-f]+}} 000010
# DLS-RELR: (DLS_RELRSZ) 8 (bytes)
# DLS-RELR: Relocation section '.relr.dls.dyn' at offset {{.*}} contains 1 entries:
# DLS-RELR-NOT: .Ldls_got_
## GOT[0] = _DYNAMIC, GOT[1] = off(anchor_0) + 0x800 = 0x0000000000000800 (LE: 00080000 00000000):
# DLS-RELR: Hex dump of section '.got':
# DLS-RELR-NEXT: 0x{{[0-9a-f]+}} {{[0-9a-f]+}} {{[0-9a-f]+}} 00080000 00000000

# DLS-SENTINEL-NOT: .relr.dls.dyn
# DLS-SENTINEL: .got PROGBITS {{[0-9a-f]+}} {{[0-9a-f]+}} 000010
# DLS-SENTINEL: R_RISCV_DLS_RELATIVE 800{{$}}

## Verify call helper relaxed to jal AND v0 (delta=0) encodes imm12 = -2048 (-0x800),
## NOT nop, while v19 (delta=0x4c) encodes -2048 + 76 = -1972!
# DLS-DIS-LABEL: <read_tu1>:
# DLS-DIS:         jal {{.*}} <helper>
# DLS-DIS-NEXT:    auipc a0, {{.*}}
# DLS-DIS-NEXT:    ld a0, {{.*}}(a0)
# DLS-DIS-NEXT:    addi a0, a0, -0x800
# DLS-DIS-NEXT:    lw a1, 0x0(a0)
# DLS-DIS-NEXT:    auipc a2, {{.*}}
# DLS-DIS-NEXT:    ld a2, {{.*}}(a2)
# DLS-DIS-NEXT:    lw a3, -0x7b4(a2)

# DLS-NORELAX: .got PROGBITS {{[0-9a-f]+}} {{[0-9a-f]+}} 000148
# NORELAX-DIS-LABEL: <read_tu1>:
# NORELAX-DIS:       jal {{.*}} <helper>
# NORELAX-DIS:       lw a3, 0x0(a2)

## In span4k.o: s_start (0x0), s_mid (0x800), and s_end (0xffc) ALL share ONE
## anchor (GOT[0] header + GOT[1] anchor = 0x10 bytes)! And s_mid's `addi a2, a2, 0` folds to `nop`!
# SPAN4K-SEC: .got PROGBITS {{[0-9a-f]+}} {{[0-9a-f]+}} 000010
# SPAN4K-DIS-LABEL: <test_span4k>:
# SPAN4K-DIS-NEXT:   auipc a0, {{.*}}
# SPAN4K-DIS-NEXT:   ld a0, {{.*}}(a0)
# SPAN4K-DIS-NEXT:   lb a1, -0x800(a0)
# SPAN4K-DIS-NEXT:   auipc a2, {{.*}}
# SPAN4K-DIS-NEXT:   ld a2, {{.*}}(a2)
# SPAN4K-DIS-NEXT:   nop
# SPAN4K-DIS-NEXT:   lb a3, 0x0(a2)
# SPAN4K-DIS-NEXT:   auipc a4, {{.*}}
# SPAN4K-DIS-NEXT:   ld a4, {{.*}}(a4)
# SPAN4K-DIS-NEXT:   sb a1, 0x7ff(a4)

# NODLS-SEC: .got PROGBITS {{[0-9a-f]+}} {{[0-9a-f]+}} 000008
# NODLS-SEC: Relocation section '.rela.dyn' at offset {{.*}} contains 0 entries:
# NODLS-DIS-LABEL: <nodls_same_hi>:
# NODLS-DIS:         jal {{.*}} <nd_helper>
# NODLS-DIS-NEXT:    nop
# NODLS-DIS-NEXT:    auipc a0, {{.*}}
# NODLS-DIS-NEXT:    lw a1, {{.*}}(a0)
# NODLS-DIS-NEXT:    sw a1, {{.*}}(a0)
# NODLS-DIS-LABEL: <nodls_cross_hi>:
# NODLS-DIS-NEXT:    auipc a0, {{.*}}
# NODLS-DIS-NEXT:    addi a1, a0, {{.*}}
# NODLS-DIS-NEXT:    lw a2, 0x0(a1)
# NODLS-DIS-NEXT:    lw a3, 0x7fc(a1)

# FP-SEC: .got PROGBITS {{[0-9a-f]+}} {{[0-9a-f]+}} 000010
# FP-DIS-LABEL: <fp_rw>:
# FP-DIS:       flw fa0, -0x800(a0)
# FP-DIS-NEXT:  fsw fa0, -0x7fc(a0)
# FP-DIS-NEXT:  fld fa1, -0x7f8(a0)
# FP-DIS-NEXT:  fsd fa1, -0x7f0(a0)

# NODLS-FAR: .got PROGBITS {{[0-9a-f]+}} {{[0-9a-f]+}} 000018
# NODLS-FAR: R_RISCV_RELATIVE

# NODLS-LARGE-DIS-LABEL: <nodls_large_same_hi>:
# NODLS-LARGE-DIS-NEXT:    nop
# NODLS-LARGE-DIS-NEXT:    auipc a0, {{.*}}
# NODLS-LARGE-DIS-NEXT:    lw a1, -0x704(a0)
# NODLS-LARGE-DIS-NEXT:    sw a1, -0x700(a0)

# DLS-NOATTR-DIS-LABEL: <read_tu1>:
# DLS-NOATTR-DIS-NEXT:    auipc ra, {{.*}}
# DLS-NOATTR-DIS-NEXT:    jalr {{.*}}(ra)
# DLS-NOATTR-DIS-NEXT:    auipc a0, {{.*}}
# DLS-NOATTR-DIS-NEXT:    ld a0, {{.*}}(a0)
# DLS-NOATTR-DIS-NEXT:    addi a0, a0, -0x800
# DLS-NOATTR-DIS-NEXT:    lw a1, 0x0(a0)
# DLS-NOATTR-DIS-NEXT:    auipc a2, {{.*}}
# DLS-NOATTR-DIS-NEXT:    ld a2, {{.*}}(a2)
# DLS-NOATTR-DIS-NEXT:    lw a3, -0x7b4(a2)

# BAD: error: {{.*}}: target '.Ldls_got_load_bad' does not have an R_RISCV_PCREL_LO12_I GOT load
# BAD-OPC: error: {{.*}}: invalid instruction for R_RISCV_DLS_LO12_I
# BAD-OPC-S: error: {{.*}}: invalid instruction for R_RISCV_DLS_LO12_S
# BAD-SEC-HI: error: {{.*}}: GOT load must reference a local AUIPC marker in the same section
# BAD-SEC-LOAD: error: {{.*}}: relocation R_RISCV_DLS_LO12_I must reference a local marker symbol in the same section

#--- tu1.s
.text
.hidden helper
.globl helper
helper:
  ret

.globl read_tu1
read_tu1:
  call helper
.Ldls_got_hi0:
  auipc a0, %got_pcrel_hi(v0)
.Ldls_got_load0:
  ld a0, %pcrel_lo(.Ldls_got_hi0)(a0)
  addi a0, a0, %dls_lo(.Ldls_got_load0)
  lw a1, 0(a0)

.Ldls_got_hi19:
  auipc a2, %got_pcrel_hi(v19)
.Ldls_got_load19:
  ld a2, %pcrel_lo(.Ldls_got_hi19)(a2)
  lw a3, %dls_lo(.Ldls_got_load19)(a2)
  addw a0, a1, a3

.irp i, 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18
.Ldls_got_hi_\i:
  auipc a4, %got_pcrel_hi(v\i)
.Ldls_got_load_\i:
  ld a4, %pcrel_lo(.Ldls_got_hi_\i)(a4)
  lw a5, %dls_lo(.Ldls_got_load_\i)(a4)
  addw a0, a0, a5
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
  li a0, 0
.irp i, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19
.Ldls_got_hi_b\i:
  auipc a1, %got_pcrel_hi(b\i)
.Ldls_got_load_b\i:
  ld a1, %pcrel_lo(.Ldls_got_hi_b\i)(a1)
  lw a2, %dls_lo(.Ldls_got_load_b\i)(a1)
  addw a0, a0, a2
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

#--- span4k.s
.text
.globl test_span4k
test_span4k:
.Ldls_got_hi0:
  auipc a0, %got_pcrel_hi(s_start)
.Ldls_got_load0:
  ld a0, %pcrel_lo(.Ldls_got_hi0)(a0)
  lb a1, %dls_lo(.Ldls_got_load0)(a0)

.Ldls_got_hi1:
  auipc a2, %got_pcrel_hi(s_mid)
.Ldls_got_load1:
  ld a2, %pcrel_lo(.Ldls_got_hi1)(a2)
  addi a2, a2, %dls_lo(.Ldls_got_load1)
  lb a3, 0(a2)

.Ldls_got_hi2:
  auipc a4, %got_pcrel_hi(s_end)
.Ldls_got_load2:
  ld a4, %pcrel_lo(.Ldls_got_hi2)(a4)
  sb a1, %dls_lo(.Ldls_got_load2+3)(a4)
  ret

.section .dlsdata,"awD",@progbits
.hidden s_start, s_mid, s_end
s_start:
  .space 0x800
s_mid:
  .space 0x7fc
s_end:
  .space 4

#--- nodls.s
.text
.hidden nd_helper
.globl nd_helper
nd_helper:
  ret

.globl nodls_same_hi
nodls_same_hi:
  call nd_helper
.Ldls_got_hi0:
  auipc a0, %got_pcrel_hi(nd_same)
.Ldls_got_load0:
  ld a0, %pcrel_lo(.Ldls_got_hi0)(a0)
  lw a1, %dls_lo(.Ldls_got_load0)(a0)
  sw a1, %dls_lo(.Ldls_got_load0+4)(a0)
  ret

.globl nodls_cross_hi
nodls_cross_hi:
.Ldls_got_hi1:
  auipc a0, %got_pcrel_hi(nd_cross)
.Ldls_got_load1:
  ld a1, %pcrel_lo(.Ldls_got_hi1)(a0)
  lw a2, %dls_lo(.Ldls_got_load1)(a1)
  lw a3, %dls_lo(.Ldls_got_load1+2044)(a1)
  ret

.section .dlsdata,"awD",@progbits
.p2align 12
.hidden nd_same, nd_cross
nd_same:
  .word 1, 2
## Place nd_cross near +0x700 mod 4096 so +0 and +2044 straddle the +0x800 hi20 boundary!
  .space 0x700
nd_cross:
  .space 2048

#--- bad.s
.text
.globl bad_riscv
bad_riscv:
.Ldls_got_load_bad:
  nop
  lw a0, %dls_lo(.Ldls_got_load_bad)(a0)
  ret

#--- fp.s
.text
.globl fp_rw
fp_rw:
.Ldls_got_hi_fp:
  auipc a0, %got_pcrel_hi(fp_buf)
.Ldls_got_load_fp:
  ld a0, %pcrel_lo(.Ldls_got_hi_fp)(a0)
  flw fa0, %dls_lo(.Ldls_got_load_fp)(a0)
  fsw fa0, %dls_lo(.Ldls_got_load_fp+4)(a0)
  fld fa1, %dls_lo(.Ldls_got_load_fp+8)(a0)
  fsd fa1, %dls_lo(.Ldls_got_load_fp+16)(a0)
  ret

.section .dlsdata,"awD",@progbits
.p2align 3
.hidden fp_buf
fp_buf:
  .space 24

#--- huge_gap.lds
SECTIONS {
  .text 0x10000 : { *(.text) }
  .data 0x100000000 : { *(.dlsdata*) *(.data*) }
}

#--- bad-opc.s
.text
.globl bad_opc
bad_opc:
.Ldls_got_hi_b:
  auipc a0, %got_pcrel_hi(b_sym)
.Ldls_got_load_b:
  ld a0, %pcrel_lo(.Ldls_got_hi_b)(a0)
  .reloc ., R_RISCV_DLS_LO12_I, .Ldls_got_load_b
  add a1, a0, a2
  ret

.section .dlsdata,"awD",@progbits
.hidden b_sym
b_sym:
  .word 1

#--- nodls-large.s
.text
.p2align 12
.globl nodls_large_same_hi
nodls_large_same_hi:
.Ldls_got_hi_lg:
  auipc a0, %got_pcrel_hi(nd_large)
.Ldls_got_load_lg:
  ld a0, %pcrel_lo(.Ldls_got_hi_lg)(a0)
  lw a1, %dls_lo(.Ldls_got_load_lg+2048)(a0)
  sw a1, %dls_lo(.Ldls_got_load_lg+2052)(a0)
  ret

.section .dlsdata,"awD",@progbits
.p2align 12
.hidden nd_large
## Place nd_large at +0x100 mod 4096 so +2048 and +2052 relative to pcLoad (+4)
## stay on the same side of the +0x800 hi20 rounding boundary.
  .space 0x100
nd_large:
  .space 2056

#--- bad-vle.s
.text
.globl bad_vle
bad_vle:
.Ldls_got_hi_vle:
  auipc a0, %got_pcrel_hi(vle_sym)
.Ldls_got_load_vle:
  ld a0, %pcrel_lo(.Ldls_got_hi_vle)(a0)
  .reloc ., R_RISCV_DLS_LO12_I, .Ldls_got_load_vle
  vle32.v v8, (a0)
  ret

.section .dlsdata,"awD",@progbits
.hidden vle_sym
vle_sym:
  .word 1

#--- bad-vse.s
.text
.globl bad_vse
bad_vse:
.Ldls_got_hi_vse:
  auipc a0, %got_pcrel_hi(vse_sym)
.Ldls_got_load_vse:
  ld a0, %pcrel_lo(.Ldls_got_hi_vse)(a0)
  .reloc ., R_RISCV_DLS_LO12_S, .Ldls_got_load_vse
  vse32.v v8, (a0)
  ret

.section .dlsdata,"awD",@progbits
.hidden vse_sym
vse_sym:
  .word 1

#--- bad-slli.s
.text
.globl bad_slli
bad_slli:
.Ldls_got_hi_slli:
  auipc a0, %got_pcrel_hi(slli_sym)
.Ldls_got_load_slli:
  ld a0, %pcrel_lo(.Ldls_got_hi_slli)(a0)
  .reloc ., R_RISCV_DLS_LO12_I, .Ldls_got_load_slli
  slli a1, a0, 1
  ret

.section .dlsdata,"awD",@progbits
.hidden slli_sym
slli_sym:
  .word 1

#--- bad-andi.s
.text
.globl bad_andi
bad_andi:
.Ldls_got_hi_andi:
  auipc a0, %got_pcrel_hi(andi_sym)
.Ldls_got_load_andi:
  ld a0, %pcrel_lo(.Ldls_got_hi_andi)(a0)
  .reloc ., R_RISCV_DLS_LO12_I, .Ldls_got_load_andi
  andi a1, a0, 0
  ret

.section .dlsdata,"awD",@progbits
.hidden andi_sym
andi_sym:
  .word 1

#--- bad-addiw.s
.text
.globl bad_addiw
bad_addiw:
.Ldls_got_hi_addiw:
  auipc a0, %got_pcrel_hi(addiw_sym)
.Ldls_got_load_addiw:
  ld a0, %pcrel_lo(.Ldls_got_hi_addiw)(a0)
  .reloc ., R_RISCV_DLS_LO12_I, .Ldls_got_load_addiw
  addiw a1, a0, 0
  ret

.section .dlsdata,"awD",@progbits
.hidden addiw_sym
addiw_sym:
  .word 1

#--- bad-jalr.s
.text
.globl bad_jalr
bad_jalr:
.Ldls_got_hi_jalr:
  auipc a0, %got_pcrel_hi(jalr_sym)
.Ldls_got_load_jalr:
  ld a0, %pcrel_lo(.Ldls_got_hi_jalr)(a0)
  .reloc ., R_RISCV_DLS_LO12_I, .Ldls_got_load_jalr
  jalr x0, 0(a0)
  ret

.section .dlsdata,"awD",@progbits
.hidden jalr_sym
jalr_sym:
  .word 1

#--- bad-rv32-addiw.s
.text
.globl bad_rv32_addiw
bad_rv32_addiw:
.Ldls_got_hi_w32:
  auipc a0, %got_pcrel_hi(w32_sym)
.Ldls_got_load_w32:
  lw a0, %pcrel_lo(.Ldls_got_hi_w32)(a0)
  .reloc ., R_RISCV_DLS_LO12_I, .Ldls_got_load_w32
  ## Encodes RV64 `addiw a1, a0, 0` (opcode 0x1b, funct3 0, rs1 a0, rd a1).
  .word 0x0005059b
  ret

.section .dlsdata,"awD",@progbits
.hidden w32_sym
w32_sym:
  .word 1

#--- bad-sec-hi.s
.text
  auipc a0, %got_pcrel_hi(sec_hi_sym)
.Ldls_got_load_sh:
  .reloc ., R_RISCV_PCREL_LO12_I, .text
  ld a0, 0(a0)
  lw a1, %dls_lo(.Ldls_got_load_sh)(a0)
  ret

.section .dlsdata,"awD",@progbits
.hidden sec_hi_sym
sec_hi_sym:
  .word 1

#--- bad-sec-load.s
.text
  .reloc ., R_RISCV_PCREL_LO12_I, .Ldls_got_hi_sl
  ld a0, 0(a0)
  .reloc ., R_RISCV_DLS_LO12_I, .text
  lw a1, 0(a0)
  ret
.Ldls_got_hi_sl:
  auipc a0, %got_pcrel_hi(sec_load_sym)

.section .dlsdata,"awD",@progbits
.hidden sec_load_sym
sec_load_sym:
  .word 1
