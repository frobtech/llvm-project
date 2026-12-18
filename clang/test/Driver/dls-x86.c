// RUN: %clang -### --target=x86_64-unknown-linux-gnu -fPIC -fdls -c %s 2>&1 | FileCheck %s --check-prefix=ON
// RUN: %clang -### --target=i386-unknown-linux-gnu -fpic -fdls -c %s 2>&1 | FileCheck %s --check-prefix=ON
// RUN: %clang -### --target=x86_64-unknown-linux-gnu -fPIC -fno-dls -fdls -c %s 2>&1 | FileCheck %s --check-prefix=ON

// RUN: %clang -### --target=x86_64-unknown-linux-gnu -fPIC -fdls -fno-dls -c %s 2>&1 | FileCheck %s --check-prefix=OFF
// RUN: %clang -### --target=x86_64-unknown-linux-gnu -fPIC -c %s 2>&1 | FileCheck %s --check-prefix=OFF
// RUN: %clang -### --target=x86_64-unknown-linux-gnu -fPIE -fdls -c %s 2>&1 | FileCheck %s --check-prefix=OFF
// RUN: %clang -### --target=x86_64-unknown-linux-gnu -fdls -c %s 2>&1 | FileCheck %s --check-prefix=OFF
// RUN: %clang -### --target=x86_64-unknown-linux-gnu -fno-pic -fdls -c %s 2>&1 | FileCheck %s --check-prefix=OFF

/// A shared library link keeps DLS only with -fdls.
// RUN: %clang -### --target=x86_64-unknown-linux-gnu -shared -fdls %s 2>&1 | FileCheck %s --check-prefix=LD-DLS
// RUN: %clang -### --target=x86_64-unknown-linux-gnu -shared %s 2>&1 | FileCheck %s --check-prefix=LD-NODLS
// RUN: %clang -### --target=x86_64-unknown-linux-gnu -shared -fdls -fno-dls %s 2>&1 | FileCheck %s --check-prefix=LD-NODLS
// RUN: %clang -### --target=x86_64-unknown-linux-gnu -fdls %s 2>&1 | FileCheck %s --check-prefix=LD-NODLS
// RUN: %clang -### --target=x86_64-unknown-linux-gnu -pie -fdls %s 2>&1 | FileCheck %s --check-prefix=LD-NODLS
// RUN: %clang -### --target=x86_64-unknown-linux-gnu -static -fdls %s 2>&1 | FileCheck %s --check-prefix=LD-NODLS
// RUN: %clang -### --target=x86_64-unknown-linux-gnu -static-pie -fdls %s 2>&1 | FileCheck %s --check-prefix=LD-NODLS
// RUN: %clang -### --target=x86_64-unknown-linux-gnu -shared -static-pie -fdls %s 2>&1 | FileCheck %s --check-prefix=LD-NODLS
// RUN: %clang -### --target=x86_64-unknown-linux-gnu -r -fdls %s 2>&1 | FileCheck %s --check-prefix=LD-NODLS

/// Predefined __DLS__ macro.
// RUN: %clang --target=x86_64-unknown-linux-gnu -fPIC -fdls -E -dM -x c /dev/null | FileCheck %s --check-prefix=MACRO
// RUN: %clang --target=x86_64-unknown-linux-gnu -fPIC -fdls -E -dM -x assembler-with-cpp /dev/null | FileCheck %s --check-prefix=MACRO
// RUN: %clang --target=x86_64-unknown-linux-gnu -fPIC -E -dM -x c /dev/null | FileCheck %s --check-prefix=NOMACRO
// RUN: %clang --target=x86_64-unknown-linux-gnu -fPIE -fdls -E -dM -x c /dev/null | FileCheck %s --check-prefix=NOMACRO

// ON-NOT: {{error|warning}}:
// ON: "-cc1" {{.*}}"-fdls"
// OFF-NOT: {{error|warning}}:
// OFF-NOT: "-fdls"
// LD-DLS-NOT: {{error|warning}}:
// LD-DLS: "-shared" "-z" "dls"
// LD-NODLS-NOT: {{error|warning}}:
// LD-NODLS-NOT: "dls"
// LD-NODLS-NOT: "nodls"
// MACRO: #define __DLS__ 1
// NOMACRO-NOT: __DLS__
