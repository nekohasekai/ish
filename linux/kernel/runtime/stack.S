#include "../drivers/inet.h"
#include "../drivers/ish.h"

#define SYM(name) _##name

.macro PRIVATE name
    .globl \name
    .private_extern \name
.endmacro

.macro load_thread
    adrp x0, _ish_thread@TLVPPAGE
    ldr x0, [x0, _ish_thread@TLVPPAGEOFF]
    ldr x8, [x0]
    blr x8
.endm

.text

// stack_enter(entry, argument, stack, host_stack)
PRIVATE SYM(stack_enter)
.p2align 2
SYM(stack_enter):
    stp x29, x30, [sp, #-160]!
    mov x29, sp
    stp x19, x20, [sp, #16]
    stp x21, x22, [sp, #32]
    stp x23, x24, [sp, #48]
    stp x25, x26, [sp, #64]
    stp x27, x28, [sp, #80]
    stp d8, d9, [sp, #96]
    stp d10, d11, [sp, #112]
    stp d12, d13, [sp, #128]
    stp d14, d15, [sp, #144]
    mov x9, sp
    str x9, [x3]
    mov x19, x0
    mov x20, x1
    mov x21, x2
    b stack_switch

// stack_leave(host_stack)
PRIVATE SYM(stack_leave)
.p2align 2
SYM(stack_leave):
    mov sp, x0
    ldp x19, x20, [sp, #16]
    ldp x21, x22, [sp, #32]
    ldp x23, x24, [sp, #48]
    ldp x25, x26, [sp, #64]
    ldp x27, x28, [sp, #80]
    ldp d8, d9, [sp, #96]
    ldp d10, d11, [sp, #112]
    ldp d12, d13, [sp, #128]
    ldp d14, d15, [sp, #144]
    ldp x29, x30, [sp], #160
    ret

PRIVATE SYM(ish_trampoline_start)
.p2align 2
SYM(ish_trampoline_start):
stack_switch:
    load_thread
    ldr x22, [x0, #8]
1:  ldr w9, [x22]
    cbz w9, 2f
    bl SYM(runtime_attend)
    cmp w0, #1
    b.eq leave
    b 1b
2:  mov x0, x20
    cbz x21, 3f
    mov sp, x21
3:  mov x29, xzr
    mov x30, xzr
    blr x19
    brk #1

PRIVATE SYM(ish_host_call)
SYM(ish_host_call):
    stp x29, x30, [sp, #-32]!
    mov x29, sp
    stp x0, x16, [sp, #16]
    load_thread
    ldp x9, x10, [x0]
    ldp x0, x16, [x29, #16]
    str x10, [x29, #24]
    mov sp, x9
    blr x16
    mov sp, x29
    PRIVATE SYM(ish_host_return_start)
SYM(ish_host_return_start):
1:  ldr x9, [sp, #24]
    ldr w9, [x9]
    cbnz w9, 2f
    ldp x29, x30, [sp], #32
    ret
    PRIVATE SYM(ish_host_return_end)
SYM(ish_host_return_end):
2:  str x0, [sp, #16]
    load_thread
    ldr x9, [x0]
    mov sp, x9
    bl SYM(runtime_attend)
    mov sp, x29
    cmp w0, #1
    b.eq leave
    b.lo 3f
    bl SYM(ish_kernel_irq_replay)
3:  ldr x0, [sp, #16]
    b 1b

leave:
    load_thread
    ldr x0, [x0]
    b SYM(stack_leave)

.macro host_function name
    PRIVATE SYM(ish_host_\name)
    .p2align 2
SYM(ish_host_\name):
    adrp x16, _runtime_\name@PAGE
    add x16, x16, _runtime_\name@PAGEOFF
    b SYM(ish_host_call)
.endm

#define X(name) host_function name %%
X(console_write) X(counter) X(realtime_ns) X(random) X(map) X(unmap)
X(cpu_start) X(cpu_kick) X(cpu_wait) X(cpu_exit) X(timer_set) X(halt) X(restart)
X(mmio_read) X(mmio_write) X(irq_poll) X(irq_unmask) X(irq_eoi) X(irq_set_target)
X(set_ttbr0) X(tlb_flush_all) X(tlb_flush_asid) X(tlb_flush_range) X(icache_flush)
X(el0_run) X(el0_load) X(el0_save) X(id_register)
ISH_HOST_CALLS(X)
NET_HOST_CALLS(X)
#undef X

PRIVATE SYM(ish_trampoline_end)
SYM(ish_trampoline_end):
    nop

