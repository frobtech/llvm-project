/// ELF Dynamically Linked Storage defaults for Fuchsia. Code for shared
/// libraries (-fPIC) uses DLS by default, and a shared library link keeps it
/// with -z dls. Code for executables (-fPIE, the default) and executable
/// links use DLS only with an explicit -fdls. -fno-dls turns it all off. The
/// linker reduces DLS by default, so the driver never passes -z nodls.

/// Compilation.
// RUN: %clang -### --target=x86_64-unknown-fuchsia -fPIC -c %s 2>&1 | FileCheck %s --check-prefix=CC1-ON
// RUN: %clang -### --target=aarch64-unknown-fuchsia -fPIC -c %s 2>&1 | FileCheck %s --check-prefix=CC1-ON
// RUN: %clang -### --target=riscv64-unknown-fuchsia -fPIC -c %s 2>&1 | FileCheck %s --check-prefix=CC1-ON
// RUN: %clang -### --target=x86_64-unknown-fuchsia -fPIC -fdls -c %s 2>&1 | FileCheck %s --check-prefix=CC1-ON
// RUN: %clang -### --target=x86_64-unknown-fuchsia -fPIC -fno-dls -fdls -c %s 2>&1 | FileCheck %s --check-prefix=CC1-ON
// RUN: %clang -### --target=x86_64-unknown-fuchsia -fPIE -fdls -c %s 2>&1 | FileCheck %s --check-prefix=CC1-ON
// RUN: %clang -### --target=x86_64-unknown-fuchsia -fdls -c %s 2>&1 | FileCheck %s --check-prefix=CC1-ON
// RUN: %clang -### --target=x86_64-unknown-fuchsia -fPIC -fdls -c -x assembler-with-cpp %s 2>&1 | FileCheck %s --check-prefix=CC1-ON

// RUN: %clang -### --target=x86_64-unknown-fuchsia -c %s 2>&1 | FileCheck %s --check-prefix=CC1-OFF
// RUN: %clang -### --target=x86_64-unknown-fuchsia -fPIE -c %s 2>&1 | FileCheck %s --check-prefix=CC1-OFF
// RUN: %clang -### --target=x86_64-unknown-fuchsia -fPIC -fno-dls -c %s 2>&1 | FileCheck %s --check-prefix=CC1-OFF
// RUN: %clang -### --target=x86_64-unknown-fuchsia -fPIC -fdls -fno-dls -c %s 2>&1 | FileCheck %s --check-prefix=CC1-OFF
// RUN: %clang -### --target=x86_64-unknown-fuchsia -fPIE -fno-dls -c %s 2>&1 | FileCheck %s --check-prefix=CC1-OFF
// RUN: %clang -### --target=x86_64-unknown-fuchsia -fno-pic -fdls -c %s 2>&1 | FileCheck %s --check-prefix=CC1-OFF

// CC1-ON-NOT: {{error|warning}}:
// CC1-ON: "-cc1" {{.*}}"-fdls"
// CC1-OFF-NOT: {{error|warning}}:
// CC1-OFF-NOT: "-fdls"

/// Linking.
// RUN: %clang -### --target=x86_64-unknown-fuchsia -shared %s 2>&1 | FileCheck %s --check-prefix=LD-DLS
// RUN: %clang -### --target=aarch64-unknown-fuchsia -shared %s 2>&1 | FileCheck %s --check-prefix=LD-DLS
// RUN: %clang -### --target=x86_64-unknown-fuchsia -shared -fdls %s 2>&1 | FileCheck %s --check-prefix=LD-DLS
// RUN: %clang -### --target=x86_64-unknown-fuchsia -fdls %s 2>&1 | FileCheck %s --check-prefix=LD-DLS
// RUN: %clang -### --target=x86_64-unknown-fuchsia -fPIE -fdls %s 2>&1 | FileCheck %s --check-prefix=LD-DLS

// RUN: %clang -### --target=x86_64-unknown-fuchsia %s 2>&1 | FileCheck %s --check-prefix=LD-NODLS
// RUN: %clang -### --target=x86_64-unknown-fuchsia -fPIE %s 2>&1 | FileCheck %s --check-prefix=LD-NODLS
// RUN: %clang -### --target=x86_64-unknown-fuchsia -fno-dls %s 2>&1 | FileCheck %s --check-prefix=LD-NODLS
// RUN: %clang -### --target=x86_64-unknown-fuchsia -shared -fno-dls %s 2>&1 | FileCheck %s --check-prefix=LD-NODLS
// RUN: %clang -### --target=x86_64-unknown-fuchsia -shared -fdls -fno-dls %s 2>&1 | FileCheck %s --check-prefix=LD-NODLS
// RUN: %clang -### --target=x86_64-unknown-fuchsia -static %s 2>&1 | FileCheck %s --check-prefix=LD-NODLS
// RUN: %clang -### --target=x86_64-unknown-fuchsia -static -fdls %s 2>&1 | FileCheck %s --check-prefix=LD-NODLS
// RUN: %clang -### --target=x86_64-unknown-fuchsia -static-pie %s 2>&1 | FileCheck %s --check-prefix=LD-NODLS
// RUN: %clang -### --target=x86_64-unknown-fuchsia -static-pie -fdls %s 2>&1 | FileCheck %s --check-prefix=LD-NODLS
// RUN: %clang -### --target=x86_64-unknown-fuchsia -r %s 2>&1 | FileCheck %s --check-prefix=LD-NODLS
// RUN: %clang -### --target=x86_64-unknown-fuchsia -r -fdls %s 2>&1 | FileCheck %s --check-prefix=LD-NODLS

// LD-DLS-NOT: {{error|warning}}:
// LD-DLS: "{{[^"]*}}ld.lld{{[^"]*}}"
// LD-DLS-NOT: "nodls"
// LD-DLS-SAME: "-z" "dls"
// LD-DLS-NOT: "nodls"

// LD-NODLS-NOT: {{error|warning}}:
// LD-NODLS: "{{[^"]*}}ld.lld{{[^"]*}}"
// LD-NODLS-NOT: "dls"
// LD-NODLS-NOT: "nodls"

/// An explicit linker option comes after the driver's and so overrides it.
// RUN: %clang -### --target=x86_64-unknown-fuchsia -shared -Wl,-z,nodls %s 2>&1 | FileCheck %s --check-prefix=LD-USER
// LD-USER: "-z" "dls" {{.*}}"-z" "nodls"

/// The predefined macro for hand-written assembly.
// RUN: %clang --target=x86_64-unknown-fuchsia -fPIC -E -dM -x c /dev/null | FileCheck %s --check-prefix=MACRO
// RUN: %clang --target=x86_64-unknown-fuchsia -fPIE -fdls -E -dM -x c /dev/null | FileCheck %s --check-prefix=MACRO
// RUN: %clang --target=x86_64-unknown-fuchsia -fPIC -E -dM -x assembler-with-cpp /dev/null | FileCheck %s --check-prefix=MACRO
// RUN: %clang --target=x86_64-unknown-linux-gnu -fPIC -fdls -E -dM -x c /dev/null | FileCheck %s --check-prefix=MACRO
// RUN: %clang --target=x86_64-unknown-fuchsia -fPIE -E -dM -x c /dev/null | FileCheck %s --check-prefix=NOMACRO
// RUN: %clang --target=x86_64-unknown-fuchsia -fPIC -fno-dls -E -dM -x c /dev/null | FileCheck %s --check-prefix=NOMACRO
// RUN: %clang --target=x86_64-unknown-linux-gnu -fPIC -E -dM -x c /dev/null | FileCheck %s --check-prefix=NOMACRO
// RUN: %clang --target=x86_64-unknown-linux-gnu -fPIE -fdls -E -dM -x c /dev/null | FileCheck %s --check-prefix=NOMACRO
// MACRO: #define __DLS__ 1
// NOMACRO-NOT: __DLS__
