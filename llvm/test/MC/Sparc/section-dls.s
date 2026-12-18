## The Solaris-style section flag for SHF_DLS is #dls. It is accepted on input.

# RUN: llvm-mc -triple=sparc %s | FileCheck %s --check-prefix=ASM
# RUN: llvm-mc -filetype=obj -triple=sparc %s | obj2yaml - | FileCheck %s --check-prefix=YAML

# ASM: .section .dlsdata.sun,"awD",@progbits

# YAML:      - Name:            .dlsdata.sun
# YAML-NEXT:   Type:            SHT_PROGBITS
# YAML-NEXT:   Flags:           [ SHF_WRITE, SHF_ALLOC, SHF_DLS ]

.section .dlsdata.sun,#alloc,#write,#dls
.long 3
