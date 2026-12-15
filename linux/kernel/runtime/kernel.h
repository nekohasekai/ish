#ifndef LINUX_KERNEL_H
#define LINUX_KERNEL_H

#include "ish_kernel.h"

// The kernel linked into this program. Whoever links it defines runtime_console_write, which receives the kernel
// log, the runtime_ish_* of ../drivers/ish.h, and the host calls of the root format.
extern const ish_kernel linux_kernel;

void runtime_console_write(const char *data, uint64_t length);

#endif
