# REQUIRES: x86
## Test DLS Phase-2 GOT-slot anchor sharing (-z dls) and non-DLS direct
## RIP-relative folding (-z nodls) on x86-64.

# RUN: rm -rf %t && mkdir -p %t
# RUN: split-file %s %t

# RUN: llvm-mc -filetype=obj -triple=x86_64-unknown-linux-gnu %t/tu1.s -o %t/tu1.o
# RUN: llvm-mc -filetype=obj -triple=x86_64-unknown-linux-gnu %t/tu2.s -o %t/tu2.o

## 1. Test ld -r -X and ld -r -x preserve referenced .Ldls_got_load* markers.
# RUN: ld.lld -r -X %t/tu1.o %t/tu2.o -o %t/merged-X.o
# RUN: ld.lld -r -x %t/tu1.o %t/tu2.o -o %t/merged-x.o
# RUN: llvm-readobj -r --symbols %t/merged-x.o | FileCheck %s --check-prefix=REL-OBJ

## 2. 40 hidden SHF_DLS globals across 2 TUs collapse to 1 8-byte .got slot and
## 1 DT_DLS_RELR relocation (or 1 sentinel R_X86_64_DLS_RELATIVE), and .symtab
## elides .Ldls_got_* markers.
# RUN: ld.lld -shared -z dls -z dls-no-sentinel --pack-dyn-relocs=relr %t/tu1.o %t/tu2.o -o %t/dls-relr.so
# RUN: llvm-readelf -S -d -r -s %t/dls-relr.so | FileCheck %s --check-prefix=DLS-RELR
# RUN: llvm-objdump -d --no-show-raw-insn %t/dls-relr.so | FileCheck %s --check-prefix=DLS-DIS

## Verify linking from the `ld -r -x` relocatable object produces identical relaxation.
# RUN: ld.lld -shared -z dls -z dls-no-sentinel --pack-dyn-relocs=relr %t/merged-x.o -o %t/dls-from-r.so
# RUN: llvm-readelf -S -r %t/dls-from-r.so | FileCheck %s --check-prefix=DLS-FROM-R

## Default sentinel mode: the single anchor relocation is peeled into .rela.dyn
## and .relr.dls.dyn is omitted completely.
# RUN: ld.lld -shared -z dls --pack-dyn-relocs=relr %t/tu1.o %t/tu2.o -o %t/dls-sentinel.so
# RUN: llvm-readelf -S -r %t/dls-sentinel.so | FileCheck %s --check-prefix=DLS-SENTINEL

## --emit-relocs and --discard-none retain .Ldls_got_* in .symtab.
# RUN: ld.lld -shared -z dls --emit-relocs %t/tu1.o %t/tu2.o -o %t/dls-emitrelocs.so
# RUN: llvm-readelf -s %t/dls-emitrelocs.so | FileCheck %s --check-prefix=EMIT-RELOCS
# RUN: ld.lld -shared -z dls --discard-none %t/tu1.o %t/tu2.o -o %t/dls-discardnone.so
# RUN: llvm-readelf -s %t/dls-discardnone.so | FileCheck %s --check-prefix=EMIT-RELOCS

## 3. -z nodls-relax disables DLS GOT sharing cleanly (40 globals -> 320B .got).
# RUN: ld.lld -shared -z dls -z dls-no-sentinel --pack-dyn-relocs=relr -z nodls-relax %t/tu1.o %t/tu2.o -o %t/dls-norelax.so
# RUN: llvm-readelf -S -d %t/dls-norelax.so | FileCheck %s --check-prefix=DLS-NORELAX

## 4. -z nodls folds direct uses to (%rip) with 7-byte nop at .Ldls_got_load,
## and falls back to `leaq target(%rip)` when a group contains SIB/%r12 uses,
## allocating 0 bytes of .got in both cases.
# RUN: llvm-mc -filetype=obj -triple=x86_64-unknown-linux-gnu %t/nodls.s -o %t/nodls.o
# RUN: ld.lld -shared -z nodls %t/nodls.o -o %t/nodls.so
# RUN: llvm-readelf -S -r %t/nodls.so | FileCheck %s --check-prefix=NODLS-SEC
# RUN: llvm-objdump -d %t/nodls.so | FileCheck %s --check-prefix=NODLS-DIS

## 5. Preemptible DLS symbols stay on their own GOT[sym] with delta = 0.
# RUN: llvm-mc -filetype=obj -triple=x86_64-unknown-linux-gnu %t/preempt.s -o %t/preempt.o
# RUN: ld.lld -shared -z dls %t/preempt.o -o %t/preempt.so
# RUN: llvm-readelf -r %t/preempt.so | FileCheck %s --check-prefix=PREEMPT
# RUN: llvm-objdump -d --no-show-raw-insn %t/preempt.so | FileCheck %s --check-prefix=PREEMPT-DIS

## 6. Malformed marker diagnostic.
# RUN: llvm-mc -filetype=obj -triple=x86_64-unknown-linux-gnu %t/bad.s -o %t/bad.o
# RUN: not ld.lld -shared -z dls %t/bad.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=BAD

## 7. __start_<sec> and __stop_<sec> symbols for an SHF_DLS section share the
## single PT_DLS anchor GOT slot with exact intra-PT_DLS start/end deltas.
# RUN: llvm-mc -filetype=obj -triple=x86_64-unknown-linux-gnu %t/startstop.s -o %t/startstop.o
# RUN: ld.lld -shared -z dls %t/startstop.o -o %t/startstop.so
# RUN: llvm-readelf -S %t/startstop.so | FileCheck %s --check-prefix=STARTSTOP-SEC
# RUN: llvm-objdump -d --no-show-raw-insn %t/startstop.so | FileCheck %s --check-prefix=STARTSTOP-DIS

## 8. Regression test: trailing 0x66 / 0x48 immediate bytes in intervening
## instructions must never be misread as prefixes of a dependent instruction,
## and prefix-padded GOT loads degrade gracefully without error.
# RUN: llvm-mc -filetype=obj -triple=x86_64-unknown-linux-gnu %t/prefix_hazard.s -o %t/prefix_hazard.o
# RUN: ld.lld -shared -z nodls %t/prefix_hazard.o -o %t/prefix_hazard_nodls.so
# RUN: llvm-objdump -d --no-show-raw-insn %t/prefix_hazard_nodls.so | FileCheck %s --check-prefix=PFX-NODLS
# RUN: ld.lld -shared -z dls %t/prefix_hazard.o -o %t/prefix_hazard_dls.so
# RUN: llvm-objdump -d --no-show-raw-insn %t/prefix_hazard_dls.so | FileCheck %s --check-prefix=PFX-DLS

## 9. Regression test: output-section ALIGN() in a linker script cleanly
## declines static intra-PT_DLS offset prediction (using per-symbol GOT slots),
## while a plain linker script without ALIGN() still shares the anchor slot.
# RUN: llvm-mc -filetype=obj -triple=x86_64-unknown-linux-gnu %t/script_align.s -o %t/script_align.o
# RUN: ld.lld -shared -z dls -z dls-no-sentinel --pack-dyn-relocs=relr -T %t/align.lds %t/script_align.o -o %t/script_align.so
# RUN: llvm-readelf -S %t/script_align.so | FileCheck %s --check-prefix=ALIGN-LDS
# RUN: ld.lld -shared -z dls -z dls-no-sentinel --pack-dyn-relocs=relr -T %t/plain.lds %t/script_align.o -o %t/script_plain.so
# RUN: llvm-readelf -S %t/script_plain.so | FileCheck %s --check-prefix=PLAIN-LDS
# RUN: ld.lld -shared -z dls -z dls-no-sentinel --section-start=.dlsdata=0x20000 --section-start=.dlsbss=0x30000 %t/tu1.o %t/tu2.o -o %t/secstart.so
# RUN: llvm-readelf -S %t/secstart.so | FileCheck %s --check-prefix=DLS-NORELAX

## 10. Regression test: >2 GiB non-DLS PC-relative overflow falls back cleanly
## to a real GOT entry under default flags, and crafted 64-bit addends outside
## int32_t are rejected without signed overflow UB.
# RUN: ld.lld -shared -z nodls -T %t/huge_gap.lds %t/nodls.o -o %t/huge_gap.so
# RUN: llvm-readelf -S -r %t/huge_gap.so | FileCheck %s --check-prefix=HUGE-GAP-SEC
# RUN: llvm-objdump -d --no-show-raw-insn %t/huge_gap.so | FileCheck %s --check-prefix=HUGE-GAP-DIS
# RUN: ld.lld -shared -z nodls -z nodls-relax -T %t/huge_gap.lds %t/nodls.o -o %t/huge_gap_ok.so
# RUN: llvm-mc -filetype=obj -triple=x86_64-unknown-linux-gnu %t/bad_addend.s -o %t/bad_addend.o
# RUN: not ld.lld -shared -z dls %t/bad_addend.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=BAD-ADDEND

## 11. Negative tests for contiguous dependent instruction validation: base
## register mismatch (also verified under -z nodls-relax), rPtr used as SIB
## index, and RIP-relative / base-less .reloc R_X86_64_DLS_DISP32 operands.
# RUN: llvm-mc -filetype=obj -triple=x86_64-unknown-linux-gnu %t/bad_base.s -o %t/bad_base.o
# RUN: not ld.lld -shared -z dls %t/bad_base.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=BAD-BASE
# RUN: not ld.lld -shared -z dls -z nodls-relax %t/bad_base.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=BAD-BASE
# RUN: llvm-mc -filetype=obj -triple=x86_64-unknown-linux-gnu %t/bad_index.s -o %t/bad_index.o
# RUN: not ld.lld -shared -z dls %t/bad_index.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=BAD-INDEX
# RUN: llvm-mc -filetype=obj -triple=x86_64-unknown-linux-gnu %t/bad_riprel.s -o %t/bad_riprel.o
# RUN: not ld.lld -shared -z dls %t/bad_riprel.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=BAD-MOD
# RUN: llvm-mc -filetype=obj -triple=x86_64-unknown-linux-gnu %t/bad_baseless.s -o %t/bad_baseless.o
# RUN: not ld.lld -shared -z nodls %t/bad_baseless.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=BAD-MOD
# RUN: llvm-mc -filetype=obj -triple=x86_64-unknown-linux-gnu %t/bad_section_sym.s -o %t/bad_section_sym.o
# RUN: not ld.lld -shared -z dls %t/bad_section_sym.o -o /dev/null 2>&1 | FileCheck %s --check-prefix=BAD-SEC-SYM

## 12. Positive -z nodls tests: %r12 escaping self-leaq folds to 8-byte nop
## under secondary lea fallback, 66 48 c7 / 66 48 81 preserve 4-byte immediate
## sizing (REX.W overrides 0x66), and mid-chain rPtr clobber declines primary
## RIP-relative folding.
# RUN: llvm-mc -filetype=obj -triple=x86_64-unknown-linux-gnu %t/nodls_extra.s -o %t/nodls_extra.o
# RUN: ld.lld -shared -z nodls %t/nodls_extra.o -o %t/nodls_extra.so
# RUN: llvm-readelf -S -r %t/nodls_extra.so | FileCheck %s --check-prefix=NODLS-EXTRA-SEC
# RUN: llvm-objdump -d %t/nodls_extra.so | FileCheck %s --check-prefix=NODLS-EXTRA-DIS

# REL-OBJ: R_X86_64_DLS_DISP32 .Ldls_got_load0
# REL-OBJ: Name: .Ldls_got_load0

# DLS-RELR: .got PROGBITS {{[0-9a-f]+}} {{[0-9a-f]+}} 000008
# DLS-RELR: (DLS_RELRSZ) 8 (bytes)
# DLS-RELR: Relocation section '.relr.dls.dyn' at offset {{.*}} contains 1 entries:
# DLS-RELR-NOT: .Ldls_got_

# DLS-FROM-R: .got PROGBITS {{[0-9a-f]+}} {{[0-9a-f]+}} 000008
# DLS-FROM-R: Relocation section '.relr.dls.dyn' at offset {{.*}} contains 1 entries:

# DLS-SENTINEL-NOT: .relr.dls.dyn
# DLS-SENTINEL: .got PROGBITS {{[0-9a-f]+}} {{[0-9a-f]+}} 000008
# DLS-SENTINEL: R_X86_64_DLS_RELATIVE 0{{$}}

# EMIT-RELOCS: .Ldls_got_load0

# DLS-NORELAX: .got PROGBITS {{[0-9a-f]+}} {{[0-9a-f]+}} 000140

## Verify delta=0 Case-2 leaq folds to nop, and later globals get exact byte deltas.
# DLS-DIS-LABEL: <read_tu1>:
# DLS-DIS-NEXT:    movq {{.*}}(%rip), %rax
# DLS-DIS-NEXT:    nopl (%rax)
# DLS-DIS-NEXT:    movl (%rax), %ecx
# DLS-DIS-NEXT:    movq {{.*}}(%rip), %rdx
# DLS-DIS-NEXT:    addl 0x4c(%rdx), %ecx
# DLS-DIS-LABEL: <read_tu2>:
# DLS-DIS-NEXT:    movq {{.*}}(%rip), %r12
# DLS-DIS-NEXT:    nopl (%rax,%rax)
# DLS-DIS-NEXT:    movq {{.*}}(%rip), %r9
# DLS-DIS-NEXT:    movl 0x9c(%r9), %eax

# NODLS-SEC: .got PROGBITS {{[0-9a-f]+}} {{[0-9a-f]+}} 000000
# NODLS-SEC: Relocation section '.rela.dyn' at offset {{.*}} contains 0 entries:

# NODLS-DIS-LABEL: <fold_rip_all>:
# NODLS-DIS-NEXT:    0f 1f 80 00 00 00 00 nopl (%rax)
# NODLS-DIS-NEXT:    8b 05 {{.*}}         movl {{.*}}(%rip), %eax # {{.*}} <nd_var1>
# NODLS-DIS-NEXT:    c7 05 {{.*}} 2a 00 00 00 movl $0x2a, {{.*}}(%rip) # {{.*}} <nd_var1+0x4>
# NODLS-DIS-NEXT:    40 8b 0d {{.*}}      movl {{.*}}(%rip), %ecx # {{.*}} <nd_var1+0x8>
# NODLS-DIS-LABEL: <fallback_lea_sib>:
# NODLS-DIS-NEXT:    48 8d 05 {{.*}}      leaq {{.*}}(%rip), %rax # {{.*}} <nd_var2>
# NODLS-DIS-NEXT:    8b 80 04 00 00 00    movl 0x4(%rax), %eax
# NODLS-DIS-NEXT:    8b 94 88 08 00 00 00 movl 0x8(%rax,%rcx,4), %edx

# PREEMPT: R_X86_64_GLOB_DAT {{.*}} g_preempt + 0
# PREEMPT-DIS-LABEL: <use_preempt>:
# PREEMPT-DIS-NEXT:    movq {{.*}}(%rip), %rax
# PREEMPT-DIS-NEXT:    movl 0x10(%rax), %eax

# BAD: error: {{.*}}: R_X86_64_DLS_DISP32 target '.Ldls_got_load_bad' is not a valid 64-bit GOT load instruction

# STARTSTOP-SEC: .got PROGBITS {{[0-9a-f]+}} {{[0-9a-f]+}} 000008
# STARTSTOP-DIS-LABEL: <bounds_span>:
# STARTSTOP-DIS-NEXT:    movq {{.*}}(%rip), %rax
# STARTSTOP-DIS-NEXT:    nopl (%rax)
# STARTSTOP-DIS-NEXT:    movq {{.*}}(%rip), %rcx
# STARTSTOP-DIS-NEXT:    leaq 0x10(%rcx), %rcx
# STARTSTOP-DIS-NEXT:    subq %rax, %rcx

# PFX-NODLS-LABEL: <imm66_before_dep>:
# PFX-NODLS-NEXT:    leaq {{.*}}(%rip), %rax # {{.*}} <pfx_var>
# PFX-NODLS-NEXT:    movb $0x66, %cl
# PFX-NODLS-NEXT:    movl $0x2a, (%rax)
# PFX-NODLS-LABEL: <imm66_control>:
# PFX-NODLS-NEXT:    nopl (%rax)
# PFX-NODLS-NEXT:    movl $0x2a, {{.*}}(%rip) # {{.*}} <pfx_var>{{$}}
# PFX-NODLS-LABEL: <padded_got_load>:
# PFX-NODLS-NEXT:    leaq %cs:{{.*}}(%rip), %rax
# PFX-NODLS-NEXT:    movl (%rax), %eax

# PFX-DLS-LABEL: <imm48_before_leal>:
# PFX-DLS-NEXT:    movq {{.*}}(%rip), %rax
# PFX-DLS-NEXT:    movb $0x48, %cl
# PFX-DLS-NEXT:    leal (%rax), %eax

# ALIGN-LDS: .got PROGBITS {{[0-9a-f]+}} {{[0-9a-f]+}} 000010
# PLAIN-LDS: .got PROGBITS {{[0-9a-f]+}} {{[0-9a-f]+}} 000008

# HUGE-GAP-SEC: .got PROGBITS {{[0-9a-f]+}} {{[0-9a-f]+}} 000010
# HUGE-GAP-SEC: R_X86_64_RELATIVE 100000000
# HUGE-GAP-SEC-NEXT: R_X86_64_RELATIVE 100000010
# HUGE-GAP-DIS-LABEL: <fold_rip_all>:
# HUGE-GAP-DIS-NEXT:    movq {{.*}}(%rip), %r9
# HUGE-GAP-DIS-NEXT:    movl (%r9), %eax
# HUGE-GAP-DIS-NEXT:    movl $0x2a, 0x4(%r9)
# HUGE-GAP-DIS-NEXT:    movl 0x8(%r9), %ecx
# HUGE-GAP-DIS-LABEL: <fallback_lea_sib>:
# HUGE-GAP-DIS-NEXT:    movq {{.*}}(%rip), %rax
# HUGE-GAP-DIS-NEXT:    movl 0x4(%rax), %eax
# HUGE-GAP-DIS-NEXT:    movl 0x8(%rax,%rcx,4), %edx
# BAD-ADDEND: error: {{.*}}: R_X86_64_DLS_DISP32 addend out of range: 4294967296
# BAD-BASE: error: {{.*}}: R_X86_64_DLS_DISP32 base register does not match GOT load destination
# BAD-INDEX: error: {{.*}}: R_X86_64_DLS_DISP32 cannot use the GOT load destination as a SIB index register
# BAD-MOD: error: {{.*}}: R_X86_64_DLS_DISP32 requires a [base + disp32] memory operand
# BAD-SEC-SYM: error: {{.*}}: R_X86_64_DLS_DISP32 must reference a local marker symbol in the same section

# NODLS-EXTRA-SEC: .got PROGBITS {{[0-9a-f]+}} {{[0-9a-f]+}} 000000
# NODLS-EXTRA-SEC: Relocation section '.rela.dyn' at offset {{.*}} contains 0 entries:

# NODLS-EXTRA-DIS-LABEL: <nodls_r12_self_lea>:
# NODLS-EXTRA-DIS-NEXT:    4c 8d 25 {{.*}}      leaq {{.*}}(%rip), %r12 # {{.*}} <nx_var>
# NODLS-EXTRA-DIS-NEXT:    0f 1f 84 00 00 00 00 00 nopl (%rax,%rax)
# NODLS-EXTRA-DIS-LABEL: <nodls_66_rexw_imm>:
# NODLS-EXTRA-DIS-NEXT:    0f 1f 80 00 00 00 00 nopl (%rax)
# NODLS-EXTRA-DIS-NEXT:    66 48 c7 05 {{.*}} 44 33 22 11 movq $0x11223344, {{.*}}(%rip) # imm = 0x11223344
# NODLS-EXTRA-DIS-NEXT:    # {{.*}} <nx_var>{{$}}
# NODLS-EXTRA-DIS-NEXT:    66 48 81 05 {{.*}} 34 12 00 00 addq $0x1234, {{.*}}(%rip) # imm = 0x1234
# NODLS-EXTRA-DIS-NEXT:    # {{.*}} <nx_var+0x8>{{$}}
# NODLS-EXTRA-DIS-LABEL: <nodls_midchain_clobber>:
# NODLS-EXTRA-DIS-NEXT:    48 8d 05 {{.*}}      leaq {{.*}}(%rip), %rax # {{.*}} <nx_var>
# NODLS-EXTRA-DIS-NEXT:    8b 80 00 00 00 00    movl (%rax), %eax
# NODLS-EXTRA-DIS-NEXT:    8b 88 04 00 00 00    movl 0x4(%rax), %ecx

#--- tu1.s
.text
.globl read_tu1
read_tu1:
## Group for v0 (delta == 0): Case-2 leaq folds to 7-byte nop!
.Ldls_got_load0:
  movq v0@GOTPCREL(%rip), %rax
  leaq .Ldls_got_load0@DLS(%rax), %rax
  movl (%rax), %ecx

## Group for v19 (offset 19*4 = 0x4c):
.Ldls_got_load19:
  movq v19@GOTPCREL(%rip), %rdx
  addl .Ldls_got_load19@DLS(%rdx), %ecx

.irpc i, 123456789
.Ldls_got_load_a\i:
  movq v\i@GOTPCREL(%rip), %rsi
  addl .Ldls_got_load_a\i@DLS(%rsi), %ecx
.endr
.irp i, 10,11,12,13,14,15,16,17,18
.Ldls_got_load_a\i:
  movq v\i@GOTPCREL(%rip), %rsi
  addl .Ldls_got_load_a\i@DLS(%rsi), %ecx
.endr
  movl %ecx, %eax
  ret

.section .dlsdata,"awD",@progbits
.p2align 2
.irp i, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19
.globl v\i
.hidden v\i
.type v\i, @object
.size v\i, 4
v\i:
  .long \i + 1
.endr

#--- tu2.s
.text
.globl read_tu2
read_tu2:
## Test %r12 8-byte SIB leaq folding to 8-byte nop when delta == 0 (targeting v0 from TU1!)
.Ldls_got_load_r12:
  movq v0@GOTPCREL(%rip), %r12
  leaq .Ldls_got_load_r12@DLS(%r12), %r12

## Group for b19 in .dlsbss (20*4 bytes .dlsdata + 19*4 = 39*4 = 0x9c):
.Ldls_got_load_b19:
  movq b19@GOTPCREL(%rip), %r9
  movl .Ldls_got_load_b19@DLS(%r9), %eax

.irp i, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18
.Ldls_got_load_b\i:
  movq b\i@GOTPCREL(%rip), %r8
  addl .Ldls_got_load_b\i@DLS(%r8), %eax
.endr
  ret

.section .dlsbss,"awD",@nobits
.p2align 2
.irp i, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19
.globl b\i
.hidden b\i
.type b\i, @object
.size b\i, 4
b\i:
  .zero 4
.endr

#--- nodls.s
.text
.globl fold_rip_all
fold_rip_all:
.Ldls_got_load0:
  movq nd_var1@GOTPCREL(%rip), %r9
  movl .Ldls_got_load0@DLS(%r9), %eax
  movl $42, .Ldls_got_load0@DLS+4(%r9)
  movl .Ldls_got_load0@DLS+8(%r9), %ecx
  ret

.globl fallback_lea_sib
fallback_lea_sib:
.Ldls_got_load1:
  movq nd_var2@GOTPCREL(%rip), %rax
  movl .Ldls_got_load1@DLS+4(%rax), %eax
  movl .Ldls_got_load1@DLS+8(%rax,%rcx,4), %edx
  ret

.section .dlsdata,"awD",@progbits
.p2align 3
.hidden nd_var1
.globl nd_var1
nd_var1:
  .long 1, 2, 3, 4
.hidden nd_var2
.globl nd_var2
nd_var2:
  .space 64

#--- preempt.s
.text
.globl use_preempt
use_preempt:
.Ldls_got_load0:
  movq g_preempt@GOTPCREL(%rip), %rax
  movl .Ldls_got_load0@DLS+16(%rax), %eax
  ret

.section .dlsdata,"awD",@progbits
.globl g_preempt
.type g_preempt, @object
.size g_preempt, 32
g_preempt:
  .space 32

#--- bad.s
.text
.globl bad_fn
bad_fn:
.Ldls_got_load_bad:
  nop
  movl .Ldls_got_load_bad@DLS(%rax), %eax
  ret

#--- startstop.s
.text
.globl bounds_span
bounds_span:
.Ldls_got_load0:
  movq __start_my_dls@GOTPCREL(%rip), %rax
  leaq .Ldls_got_load0@DLS(%rax), %rax
.Ldls_got_load1:
  movq __stop_my_dls@GOTPCREL(%rip), %rcx
  leaq .Ldls_got_load1@DLS(%rcx), %rcx
  subq %rax, %rcx
  movq %rcx, %rax
  ret

.hidden __start_my_dls
.hidden __stop_my_dls

.section my_dls,"awD",@progbits
.p2align 3
.quad 11, 22

#--- prefix_hazard.s
.section .dlsdata,"awD",@progbits
.p2align 3
.globl pfx_var
.hidden pfx_var
pfx_var:
  .quad 0

.text
.globl imm66_before_dep
imm66_before_dep:
.Ldls_got_load0:
  movq pfx_var@GOTPCREL(%rip), %rax
  movb $0x66, %cl
  movl $42, .Ldls_got_load0@DLS(%rax)
  ret

.globl imm66_control
imm66_control:
.Ldls_got_load1:
  movq pfx_var@GOTPCREL(%rip), %rax
  movl $42, .Ldls_got_load1@DLS(%rax)
  ret

.globl imm48_before_leal
imm48_before_leal:
.Ldls_got_load2:
  movq pfx_var@GOTPCREL(%rip), %rax
  movb $0x48, %cl
  leal .Ldls_got_load2@DLS(%rax), %eax
  ret

.globl padded_got_load
padded_got_load:
.Ldls_got_load3:
  .byte 0x2e
  movq pfx_var@GOTPCREL(%rip), %rax
  movl .Ldls_got_load3@DLS(%rax), %eax
  ret

#--- script_align.s
.section .dlsdata,"awD",@progbits
.p2align 3
.globl sa_a
.hidden sa_a
sa_a:
  .quad 1
.section .dlsbss,"awD",@nobits
.p2align 3
.globl sa_b
.hidden sa_b
sa_b:
  .zero 8
.text
.globl sa_fn
sa_fn:
.Ldls_got_load0:
  movq sa_a@GOTPCREL(%rip), %rax
  movl .Ldls_got_load0@DLS(%rax), %ecx
.Ldls_got_load1:
  movq sa_b@GOTPCREL(%rip), %rdx
  movl .Ldls_got_load1@DLS(%rdx), %esi
  ret

#--- align.lds
SECTIONS {
  .text : { *(.text) }
  .dlsdata : { *(.dlsdata*) }
  .dlsbss : ALIGN(256) { *(.dlsbss*) }
}

#--- plain.lds
SECTIONS {
  .text : { *(.text) }
  .dlsdata : { *(.dlsdata*) }
  .dlsbss : { *(.dlsbss*) }
}

#--- huge_gap.lds
SECTIONS {
  .text 0x1000 : { *(.text) }
  .data 0x100000000 : { *(.dlsdata*) *(.data*) }
}

#--- bad_addend.s
.section .dlsdata,"awD",@progbits
.globl ba_var
.hidden ba_var
ba_var:
  .quad 0
.text
.globl ba_fn
ba_fn:
.Ldls_got_load0:
  movq ba_var@GOTPCREL(%rip), %rax
  .reloc .+2, R_X86_64_DLS_DISP32, .Ldls_got_load0+0x100000000
  movl 0x12345678(%rax), %eax
  ret

#--- bad_base.s
.section .dlsdata,"awD",@progbits
.globl bb_var
.hidden bb_var
bb_var:
  .quad 0
.text
.globl bad_base_fn
bad_base_fn:
.Ldls_got_load0:
  movq bb_var@GOTPCREL(%rip), %rax
  movl .Ldls_got_load0@DLS(%rbx), %ecx
  ret

#--- bad_index.s
.section .dlsdata,"awD",@progbits
.globl bi_var
.hidden bi_var
bi_var:
  .quad 0
.text
.globl bad_index_fn
bad_index_fn:
.Ldls_got_load0:
  movq bi_var@GOTPCREL(%rip), %rax
  movl .Ldls_got_load0@DLS(%rax,%rax,4), %ecx
  ret

#--- bad_riprel.s
.section .dlsdata,"awD",@progbits
.globl br_var
.hidden br_var
br_var:
  .quad 0
.text
.globl bad_riprel_fn
bad_riprel_fn:
.Ldls_got_load0:
  movq br_var@GOTPCREL(%rip), %rax
  .reloc .+2, R_X86_64_DLS_DISP32, .Ldls_got_load0
  movl 0(%rip), %ecx
  ret

#--- bad_baseless.s
.section .dlsdata,"awD",@progbits
.globl bl_var
.hidden bl_var
bl_var:
  .quad 0
.text
.globl bad_baseless_fn
bad_baseless_fn:
.Ldls_got_load0:
  movq bl_var@GOTPCREL(%rip), %rax
  .reloc .+3, R_X86_64_DLS_DISP32, .Ldls_got_load0
  movl 0(,%rcx,4), %edx
  ret

#--- bad_section_sym.s
.section .dlsdata,"awD",@progbits
.globl bs_var
.hidden bs_var
bs_var:
  .quad 0
.text
.globl bad_section_sym_fn
bad_section_sym_fn:
  movq bs_var@GOTPCREL(%rip), %rax
  .reloc .+2, R_X86_64_DLS_DISP32, .text
  movl 0x12345678(%rax), %ecx
  ret

#--- nodls_extra.s
.section .dlsdata,"awD",@progbits
.p2align 3
.globl nx_var
.hidden nx_var
nx_var:
  .quad 0, 0
.text
.globl nodls_r12_self_lea
nodls_r12_self_lea:
.Ldls_got_load_r12:
  movq nx_var@GOTPCREL(%rip), %r12
  leaq .Ldls_got_load_r12@DLS(%r12), %r12
  ret

.globl nodls_66_rexw_imm
nodls_66_rexw_imm:
.Ldls_got_load_66w:
  movq nx_var@GOTPCREL(%rip), %rax
  .byte 0x66
  movq $0x11223344, .Ldls_got_load_66w@DLS(%rax)
  .byte 0x66
  addq $0x1234, .Ldls_got_load_66w@DLS+8(%rax)
  ret

.globl nodls_midchain_clobber
nodls_midchain_clobber:
.Ldls_got_load_clob:
  movq nx_var@GOTPCREL(%rip), %rax
  movl .Ldls_got_load_clob@DLS(%rax), %eax
  movl .Ldls_got_load_clob@DLS+4(%rax), %ecx
  ret
