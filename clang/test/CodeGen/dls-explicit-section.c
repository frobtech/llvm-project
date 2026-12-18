// REQUIRES: aarch64-registered-target
// RUN: %clang_cc1 -triple aarch64-linux-gnu -pic-level 2 -fdls -emit-llvm %s -o - | FileCheck %s --check-prefix=IR
// RUN: %clang_cc1 -triple aarch64-linux-gnu -pic-level 2 -fdls -S %s -o - | FileCheck %s --check-prefix=ASM
// RUN: %clang_cc1 -triple aarch64-linux-gnu -pic-level 2 -S %s -o - | FileCheck %s --check-prefix=NOFLAG

// Writable globals in custom sections are DLS under -fdls unless opted out
// with no_dls or placed in a reserved (dot-prefixed) section.

#define HIDDEN __attribute__((visibility("hidden")))
HIDDEN int __attribute__((section("my_mut"))) my_mut_var = 42;
HIDDEN int __attribute__((section("opt_out"), no_dls)) my_no_dls = 43;
HIDDEN int __attribute__((section(".data.sys"))) sys_var = 44;

#pragma clang section data = "my_data" bss = "my_bss"
HIDDEN int pragma_data_var = 45;
HIDDEN int pragma_bss_var;
#pragma clang section data = "" bss = ""

int get_all(void) {
  return my_mut_var + my_no_dls + sys_var + pragma_data_var + pragma_bss_var;
}

// IR-DAG: @my_mut_var = hidden global i32 42, section "my_mut", align 4{{$}}
// IR-DAG: @my_no_dls = hidden global i32 43, section "opt_out", align 4 #[[NODLS:[0-9]+]]
// IR-DAG: @sys_var = hidden global i32 44, section ".data.sys", align 4{{$}}
// IR-DAG: @pragma_data_var = hidden global i32 45, align 4 #[[PRAGMA:[0-9]+]]
// IR-DAG: @pragma_bss_var = hidden global i32 0, align 4 #[[PRAGMA]]
// IR-DAG: attributes #[[NODLS]] = { "no-dls" }
// IR-DAG: attributes #[[PRAGMA]] = { "bss-section"="my_bss" "data-section"="my_data" }
// IR-DAG: !{i32 1, !"dls", i32 1}

// ASM-LABEL: get_all:
// ASM-DAG: adrp {{x[0-9]+}}, :got:my_mut_var
// ASM-DAG: adrp {{x[0-9]+}}, my_no_dls
// ASM-DAG: adrp {{x[0-9]+}}, sys_var
// ASM-DAG: adrp {{x[0-9]+}}, :got:pragma_data_var
// ASM-DAG: adrp {{x[0-9]+}}, :got:pragma_bss_var
// ASM-DAG: .section my_mut,"awD",@progbits
// ASM-DAG: .section opt_out,"aw",@progbits
// ASM-DAG: .section .data.sys,"aw",@progbits
// ASM-DAG: .section my_data,"awD",@progbits
// ASM-DAG: .section my_bss,"awD",@nobits

// NOFLAG-NOT: :got:
// NOFLAG-NOT: "awD"
