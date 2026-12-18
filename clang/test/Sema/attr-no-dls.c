// RUN: %clang_cc1 -triple x86_64-unknown-linux-gnu -std=c23 -fsyntax-only -verify %s

#if !__has_attribute(no_dls)
#error "Expected __has_attribute(no_dls)"
#endif
#if __has_c_attribute(gnu::no_dls)
#error "Unexpected __has_c_attribute(gnu::no_dls)"
#endif
#if !__has_c_attribute(clang::no_dls)
#error "Expected __has_c_attribute(clang::no_dls)"
#endif

__attribute__((no_dls)) int g1 = 1;
[[clang::no_dls]] static int g2;
[[clang::no_dls]] extern int g3;
[[clang::no_dls]] extern const int g_ext_const;

extern int g4 [[clang::no_dls]];
int g4 = 4;

const int k_val = 10;
const int *mut_ptr [[clang::no_dls]] = &k_val;

const int tentative_const [[clang::no_dls]];

void valid_fn_static(void) {
  static int s [[clang::no_dls]] = 5;
  (void)s;
}

__attribute__((no_dls(1))) int bad_args; // expected-error {{'no_dls' attribute takes no arguments}}

__attribute__((no_dls)) void bad_fn(void) {} // expected-warning {{'no_dls' attribute only applies to non-TLS global variables}}

void bad_locals(int param [[clang::no_dls]]) { // expected-warning {{'clang::no_dls' attribute only applies to non-TLS global variables}}
  int local [[clang::no_dls]] = 0; // expected-warning {{'clang::no_dls' attribute only applies to non-TLS global variables}}
  (void)param;
  (void)local;
}

struct __attribute__((no_dls)) BadStruct { // expected-warning {{'no_dls' attribute only applies to non-TLS global variables}}
  int field __attribute__((no_dls)); // expected-warning {{'no_dls' attribute only applies to non-TLS global variables}}
};

_Thread_local int bad_tls [[clang::no_dls]]; // expected-warning {{'clang::no_dls' attribute only applies to non-TLS global variables}}

const int bad_const [[clang::no_dls]] = 1; // expected-warning {{'clang::no_dls' attribute ignored}}
[[clang::no_dls]] constexpr int bad_constexpr = 2; // expected-warning {{'clang::no_dls' attribute ignored}}
[[clang::no_dls]] const int bad_const_arr[] = {1, 2}; // expected-warning {{'clang::no_dls' attribute ignored}}
int *const bad_const_ptr [[clang::no_dls]] = &g1; // expected-warning {{'clang::no_dls' attribute ignored}}
