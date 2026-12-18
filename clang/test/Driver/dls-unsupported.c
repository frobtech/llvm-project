// RUN: not %clang -### --target=x86_64-apple-darwin -fPIC -fdls -c %s 2>&1 | FileCheck %s --check-prefix=ERR-DARWIN
// RUN: not %clang -### --target=x86_64-pc-windows-msvc -fdls -c %s 2>&1 | FileCheck %s --check-prefix=ERR-WIN
// RUN: not %clang -### --target=mips64-unknown-linux-gnu -fPIC -fdls -c %s 2>&1 | FileCheck %s --check-prefix=ERR-MIPS
// RUN: %clang -### --target=x86_64-apple-darwin -fPIC -fdls -fno-dls -c %s 2>&1 | FileCheck %s --check-prefix=OFF

// ERR-DARWIN: error: unsupported option '-fdls' for target 'x86_64-apple-macosx{{.*}}'
// ERR-WIN: error: unsupported option '-fdls' for target 'x86_64-pc-windows-msvc{{.*}}'
// ERR-MIPS: error: unsupported option '-fdls' for target 'mips64-unknown-linux-gnu'

// OFF-NOT: error:
// OFF-NOT: warning:
// OFF-NOT: "-fdls"
