// RUN: %clang_cc1 -triple x86_64-unknown-linux-gnu -std=c++20 -fsyntax-only -verify %s

#if __has_cpp_attribute(gnu::no_dls)
#error "Unexpected __has_cpp_attribute(gnu::no_dls)"
#endif
#if !__has_cpp_attribute(clang::no_dls)
#error "Expected __has_cpp_attribute(clang::no_dls)"
#endif

int compute();

struct Holder {
  [[clang::no_dls]] static int member;
};
int Holder::member = 7;

[[clang::no_dls]] inline int inline_global = 3;

struct WithMutable {
  mutable int x;
};
[[clang::no_dls]] const WithMutable g_mutable = {1};
[[clang::no_dls]] constexpr WithMutable g_ce_mutable = {2};

struct DynInit {
  int x;
  DynInit();
};
[[clang::no_dls]] const DynInit g_dyn;
[[clang::no_dls]] const auto g_auto_dyn = DynInit();

struct NonTrivDtor {
  int x;
  ~NonTrivDtor();
};
[[clang::no_dls]] const NonTrivDtor g_dtor = {4};

struct Pod {
  int x;
};
[[clang::no_dls]] extern const Pod g_ext_pod;
[[clang::no_dls]] const Pod g_dyn_pod = {compute()};
[[clang::no_dls]] const int g_dyn_int = compute();

extern const int g_redecl_dyn [[clang::no_dls]];
const int g_redecl_dyn = compute();

// An attribute on an earlier declaration, such as one in a header, promises
// other translation units that the variable is not in DLS. It is not
// diagnosed when the definition turns out to be read-only constant data.
extern const int g_redecl_const [[clang::no_dls]];
const int g_redecl_const = 99;

thread_local int g_tls [[clang::no_dls]]; // expected-warning {{'clang::no_dls' attribute only applies to non-TLS global variables}}
constexpr int g_ce [[clang::no_dls]] = 42; // expected-warning {{'clang::no_dls' attribute ignored}}
const Pod g_const_pod [[clang::no_dls]] = {5}; // expected-warning {{'clang::no_dls' attribute ignored}}

template <typename T>
[[clang::no_dls]] T vt = T{}; // expected-warning {{'clang::no_dls' attribute ignored}}

template int vt<int>;
template const int vt<const int>; // expected-note {{in instantiation of variable template specialization 'vt<const int>' requested here}}

// The out-of-line definition of a static data member inherits the attribute
// from the declaration in the class, so it is not diagnosed either.
template <typename T>
struct TplHolder {
  [[clang::no_dls]] static T val;
};

template <typename T>
T TplHolder<T>::val = T{};

template struct TplHolder<int>;
template struct TplHolder<const int>;
