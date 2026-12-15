#ifndef LINUX_KERNEL_RUNTIME_H
#define LINUX_KERNEL_RUNTIME_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Image

extern uint8_t image_text_start[] __asm("section$start$__TEXT$__kernel_text");
extern uint8_t image_text_end[] __asm("section$end$__TEXT$__kernel_text");

// Stack switching

typedef struct thread_context {
    void *host_stack;
    struct runtime_cpu *cpu;
} thread_context_t;

extern _Thread_local thread_context_t ish_thread;
extern const uint8_t ish_trampoline_start[];
extern const uint8_t ish_trampoline_end[];
extern const uint8_t ish_host_return_start[];
extern const uint8_t ish_host_return_end[];

enum {
    ATTEND_NONE = 0,
    ATTEND_STOP = 1,
    ATTEND_IRQ = 2,
};

// Returns through stack_leave. A null stack keeps the current one.
void stack_enter(void (*entry)(void *argument), void *argument, void *stack, void **host_stack);
_Noreturn void stack_leave(void *host_stack);

uint32_t runtime_attend(void);

#endif
