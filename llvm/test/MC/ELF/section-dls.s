# RUN: llvm-mc -triple=x86_64 %s | FileCheck %s --check-prefix=ASM
# RUN: llvm-mc -filetype=obj -triple=x86_64 %s | obj2yaml - | FileCheck %s --check-prefix=YAML

# ASM: .section .dlsdata.explicit,"awD",@progbits
# ASM: .section .dlsbss.explicit,"awD",@nobits
# ASM: .section .dlsdata,"awD",@progbits
# ASM: .section .dlsbss,"awD",@nobits
# ASM: .section .dlsdata.nodls,"aw",@progbits

# YAML:      - Name:            .dlsdata.explicit
# YAML-NEXT:   Type:            SHT_PROGBITS
# YAML-NEXT:   Flags:           [ SHF_WRITE, SHF_ALLOC, SHF_DLS ]
# YAML:      - Name:            .dlsbss.explicit
# YAML-NEXT:   Type:            SHT_NOBITS
# YAML-NEXT:   Flags:           [ SHF_WRITE, SHF_ALLOC, SHF_DLS ]
# YAML:      - Name:            .dlsdata
# YAML-NEXT:   Type:            SHT_PROGBITS
# YAML-NEXT:   Flags:           [ SHF_WRITE, SHF_ALLOC, SHF_DLS ]
# YAML:      - Name:            .dlsbss
# YAML-NEXT:   Type:            SHT_NOBITS
# YAML-NEXT:   Flags:           [ SHF_WRITE, SHF_ALLOC, SHF_DLS ]
## Explicit flags without D give a section with a DLS name no SHF_DLS.
# YAML:      - Name:            .dlsdata.nodls
# YAML-NEXT:   Type:            SHT_PROGBITS
# YAML-NEXT:   Flags:           [ SHF_WRITE, SHF_ALLOC ]

.section .dlsdata.explicit,"awD",@progbits
.long 1

.section .dlsbss.explicit,"awD",@nobits
.space 4

.section .dlsdata
.long 2

.section .dlsbss
.space 8

.section .dlsdata.nodls,"aw",@progbits
.long 5
