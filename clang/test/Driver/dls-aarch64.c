// RUN: %clang -### --target=aarch64-unknown-linux-gnu -fPIC -fdls -c %s 2>&1 | FileCheck %s --check-prefix=ON
// RUN: %clang -### --target=aarch64-unknown-linux-gnu -fPIC -fsanitize=hwaddress -fdls -c %s 2>&1 | FileCheck %s --check-prefix=ON
// RUN: %clang -### --target=aarch64-unknown-linux-gnu -fPIC -fdls -fno-dls -c %s 2>&1 | FileCheck %s --check-prefix=OFF
// RUN: %clang -### --target=aarch64-unknown-linux-gnu -fPIE -fdls -c %s 2>&1 | FileCheck %s --check-prefix=OFF
// RUN: %clang -### --target=aarch64-linux-android -shared -fdls %s 2>&1 | FileCheck %s --check-prefix=LD-DLS
// RUN: %clang --target=aarch64-unknown-linux-gnu -fPIC -fdls -E -dM -x assembler-with-cpp /dev/null | FileCheck %s --check-prefix=MACRO

// ON-NOT: {{error|warning}}:
// ON: "-cc1" {{.*}}"-fdls"
// OFF-NOT: {{error|warning}}:
// OFF-NOT: "-fdls"
// LD-DLS-NOT: {{error|warning}}:
// LD-DLS: "-shared" "-z" "dls"
// MACRO: #define __DLS__ 1
