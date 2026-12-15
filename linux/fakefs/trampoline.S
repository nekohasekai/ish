#include "../kernel/drivers/fakefs.h"

.text

.macro host_function name
    .globl _ish_host_fakefs_\name
    .private_extern _ish_host_fakefs_\name
    .p2align 2
_ish_host_fakefs_\name:
    adrp x16, _runtime_fakefs_\name@PAGE
    add x16, x16, _runtime_fakefs_\name@PAGEOFF
    b _ish_host_call
.endm

#define X(name) host_function name %%
FAKEFS_HOST_CALLS(X)
#undef X
