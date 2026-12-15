#ifndef LINUX_MACHINE_H
#define LINUX_MACHINE_H

#include "../kernel/runtime/ish_kernel.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct emu_range;
struct machine;

struct machine_config {
    const ish_kernel *kernel;
    uint32_t cpu_count;
    uint64_t ram_size;
    const char *command_line;
    // A file the kernel sees as /dev/vda, or -1. The machine takes ownership of the descriptor; the device is
    // read-only if the descriptor is.
    int disk;
    // Called once, on an arbitrary thread, after the kernel powered off or asked to reboot.
    void (*stopped)(bool reboot);
};

uint32_t machine_default_cpu_count(void);
uint64_t machine_default_ram_size(void);

// Returns NULL with errno set on failure. A machine runs until the kernel powers off and is never destroyed.
struct machine *machine_create(const struct machine_config *config);
// Returns 0 or a negative errno.
int machine_start(struct machine *machine);

// The device tree has a node compatible with "ish,host" whose single interrupt is this level-triggered line.
void machine_set_host_interrupt(struct machine *machine, bool level);
// The device tree has a node compatible with "ish,host-net" whose single interrupt is this level-triggered line.
void machine_set_host_net_interrupt(struct machine *machine, bool level);

void machine_flush_disks(struct machine *machine);

// May be called on any thread under memory pressure.
void machine_reclaim(struct machine *machine, bool aggressive);
// Discards host backing pages for guest physical [start, end) ranges.
void machine_discard_ram(struct machine *machine, const struct emu_range *ranges, size_t count);

void machine_suspend(struct machine *machine);
void machine_resume(struct machine *machine);

#endif
