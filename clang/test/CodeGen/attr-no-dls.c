// RUN: %clang_cc1 -triple x86_64-unknown-linux-gnu -emit-llvm %s -o - | FileCheck %s

int g_default = 1;
__attribute__((no_dls)) int g_optout = 2;
extern __attribute__((no_dls)) int g_ext_optout;
extern __attribute__((no_dls)) const int g_ext_const_optout;

extern int g_late_redecl;
int use_first(void) { return g_late_redecl; }
extern __attribute__((no_dls)) int g_late_redecl;

int read_vars(void) {
  static __attribute__((no_dls)) int s_optout = 3;
  return g_default + g_optout + g_ext_optout + g_ext_const_optout +
         g_late_redecl + s_optout++;
}

// CHECK-DAG: @g_default = {{.*}}global i32 1, align 4{{$}}
// CHECK-DAG: @g_optout = {{.*}}global i32 2, align 4 #[[ATTR:[0-9]+]]
// CHECK-DAG: @read_vars.s_optout = internal global i32 3, align 4 #[[ATTR]]
// CHECK-DAG: @g_ext_optout = external {{.*}}global i32, align 4 #[[ATTR]]
// CHECK-DAG: @g_ext_const_optout = external {{.*}}constant i32, align 4 #[[ATTR]]
// CHECK-DAG: @g_late_redecl = external {{.*}}global i32, align 4 #[[ATTR]]
// CHECK: attributes #[[ATTR]] = { "no-dls" }
