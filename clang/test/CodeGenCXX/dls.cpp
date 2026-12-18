// RUN: %clang_cc1 -triple x86_64-unknown-linux-gnu -std=c++20 -pic-level 2 -fdls -emit-llvm %s -o - | FileCheck %s

int compute();

struct WithMutable {
  mutable int x;
};

struct NonTrivDtor {
  int x;
  ~NonTrivDtor();
};

struct Holder {
  [[clang::no_dls]] static int member;
};
int Holder::member = 7;

[[clang::no_dls]] inline int inline_global = 3;
[[clang::no_dls]] extern const int dyn_const = compute();
[[clang::no_dls]] extern const auto dyn_auto = compute();
[[clang::no_dls]] extern const WithMutable mut_global = {1};
[[clang::no_dls]] extern const NonTrivDtor dtor_global = {2};
[[clang::no_dls]] extern const int ext_const_decl;

template <typename T>
[[clang::no_dls]] T vt = T{};

template int vt<int>;
template const int vt<const int>;

int read_all() {
  [[clang::no_dls]] static int s_dyn = compute();
  return Holder::member + inline_global + dyn_const + dyn_auto + mut_global.x +
         dtor_global.x + ext_const_decl + vt<int> + vt<const int> + s_dyn;
}

// CHECK-DAG: @_ZN6Holder6memberE = global i32 7, align 4 #[[ATTR:[0-9]+]]
// CHECK-DAG: @inline_global = linkonce_odr global i32 3, comdat, align 4 #[[ATTR]]
// CHECK-DAG: @dyn_const = global i32 0, align 4 #[[ATTR]]
// CHECK-DAG: @dyn_auto = global i32 0, align 4 #[[ATTR]]
// CHECK-DAG: @mut_global = global %struct.WithMutable { i32 1 }, align 4 #[[ATTR]]
// CHECK-DAG: @dtor_global = global %struct.NonTrivDtor { i32 2 }, align 4 #[[ATTR]]
// CHECK-DAG: @_Z2vtIiE = weak_odr global i32 0, comdat, align 4 #[[ATTR]]
// CHECK-DAG: @_Z2vtIKiE = weak_odr constant i32 0, comdat, align 4{{$}}
// CHECK-DAG: @_ZZ8read_allvE5s_dyn = internal global i32 0, align 4 #[[ATTR]]
// CHECK-DAG: @ext_const_decl = external constant i32, align 4 #[[ATTR]]
// CHECK: attributes #[[ATTR]] = { "no-dls" }
// CHECK: !{i32 1, !"dls", i32 1}
