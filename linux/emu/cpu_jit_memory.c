#include "cpu_internal.h"

#include <TargetConditionals.h>
#include <dlfcn.h>
#include <errno.h>
#include <libkern/OSCacheControl.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <pthread.h>
#include <ptrauth.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#if TARGET_OS_OSX
#define JIT_DUAL_MAPPING 0
#else
#define JIT_DUAL_MAPPING 1
#endif

#if JIT_DUAL_MAPPING && !TARGET_OS_SIMULATOR
#define JIT_DEBUGGER_HANDSHAKE 1
#include <sys/sysctl.h>
#else
#define JIT_DEBUGGER_HANDSHAKE 0
#endif

enum : uint32_t {
    JIT_REGION_MIN = 16U << 20,
    JIT_PAGE_SIZE = 16U << 10,
    JIT_PROBE_STEP = 1U << 20,
    JIT_PROBE_VALUE = 0x5A17U,
    JIT_BRK_F00D = 0xD43E01A0U,
};

_Atomic uint32_t cpu_jit_generation = 1;
extern const uint32_t cpu_fast_base_offset;

static struct {
    pthread_mutex_t prepare_lock;
    _Atomic bool prepared;
    _Atomic bool owned;
    uintptr_t reserved;
    uint32_t size;
    uint8_t *rx;
    uint8_t *rw;
} jit_region = {
    .prepare_lock = PTHREAD_MUTEX_INITIALIZER,
};

uintptr_t cpu_fast_base(void) {
    return (uintptr_t)cpu_fast_run + cpu_fast_base_offset;
}

static bool jit_in_window(uintptr_t rx, uint32_t size) {
    uintptr_t base = cpu_fast_base();
    return rx > base && rx + size - base < (1ULL << 32);
}

size_t cpu_jit_footprint(void) {
    uint32_t region = cpu_host_profile()->jit_region_max;
    return region +
           (size_t)(region / JIT_BLOCK_BYTES) * (sizeof(cpu_jit_block_t) + sizeof(cpu_jit_patch_t)) +
           (size_t)(region / JIT_BUCKET_BYTES) * 2U * sizeof(uint32_t);
}

__attribute__((format(printf, 2, 3))) static void jit_set_error(char **error, const char *format, ...) {
    va_list args;
    va_start(args, format);
    (void)vasprintf(error, format, args);
    va_end(args);
}

static uintptr_t jit_image_end(void) {
    Dl_info info;
    dladdr((const void *)cpu_fast_run, &info);
    const struct mach_header_64 *header = info.dli_fbase;
    const uint8_t *cursor = (const uint8_t *)(header + 1);
    uint64_t text_vmaddr = 0, end_vmaddr = 0;
    for (uint32_t i = 0; i < header->ncmds; ++i) {
        const struct load_command *command = (const struct load_command *)cursor;
        if (command->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *segment = (const struct segment_command_64 *)command;
            if (strcmp(segment->segname, SEG_TEXT) == 0) {
                text_vmaddr = segment->vmaddr;
            }
            if (segment->initprot != 0 && segment->vmaddr + segment->vmsize > end_vmaddr) {
                end_vmaddr = segment->vmaddr + segment->vmsize;
            }
        }
        cursor += command->cmdsize;
    }
    return (uintptr_t)header + (uintptr_t)(end_vmaddr - text_vmaddr);
}

#if JIT_DUAL_MAPPING
static uintptr_t jit_reserve_va_locked(void) {
    if (jit_region.reserved != 0) {
        return jit_region.reserved;
    }
    uintptr_t start = (jit_image_end() + JIT_PROBE_STEP - 1) & ~(uintptr_t)(JIT_PROBE_STEP - 1);
    for (uint32_t size = cpu_host_profile()->jit_region_max; size >= JIT_REGION_MIN; size /= 2) {
        for (uintptr_t probe = start; jit_in_window(probe, size); probe += JIT_PROBE_STEP) {
            vm_address_t address = probe;
            if (vm_allocate(mach_task_self(), &address, size, VM_FLAGS_FIXED) != KERN_SUCCESS) {
                continue;
            }
            (void)vm_protect(mach_task_self(), address, size, FALSE, VM_PROT_NONE);
            jit_region.reserved = address;
            jit_region.size = size;
            return address;
        }
    }
    return 0;
}

void cpu_jit_reserve(void) {
    pthread_mutex_lock(&jit_region.prepare_lock);
    if (!atomic_load_explicit(&jit_region.prepared, memory_order_relaxed)) {
        (void)jit_reserve_va_locked();
    }
    pthread_mutex_unlock(&jit_region.prepare_lock);
}
#else
void cpu_jit_reserve(void) {
}

static uintptr_t jit_reserve(char **error) {
    uintptr_t start = (jit_image_end() + JIT_PROBE_STEP - 1) & ~(uintptr_t)(JIT_PROBE_STEP - 1);
    int last_errno = 0;
    for (uint32_t size = cpu_host_profile()->jit_region_max; size >= JIT_REGION_MIN && last_errno == 0; size /= 2) {
        for (uintptr_t hint = start; jit_in_window(hint, size); hint += JIT_PROBE_STEP) {
            void *address = mmap((void *)hint, size, PROT_READ | PROT_WRITE | PROT_EXEC,
                                 MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
            if (address == MAP_FAILED) {
                last_errno = errno;
                break;
            }
            if (jit_in_window((uintptr_t)address, size)) {
                jit_region.size = size;
                return (uintptr_t)address;
            }
            munmap(address, size);
        }
    }
    if (last_errno != 0) {
        jit_set_error(error, "mmap(MAP_JIT) failed: %s", strerror(last_errno));
    } else {
        jit_set_error(error, "no 16 MiB virtual address range within 4 GiB of interpreter base");
    }
    return 0;
}
#endif

#if JIT_DEBUGGER_HANDSHAKE
enum : uint32_t {
    JIT_CS_OPS_STATUS = 0,
    JIT_CS_DEBUGGED = 0x10000000U,
};

static bool jit_process_traced(void) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
    struct kinfo_proc info = {0};
    size_t info_size = sizeof(info);
    return sysctl(mib, 4, &info, &info_size, nullptr, 0) == 0 && (info.kp_proc.p_flag & P_TRACED) != 0;
}

static bool jit_process_cs_debugged(void) {
    typedef int (*csops_fn)(pid_t, uint32_t, void *, size_t);
    csops_fn csops_ptr = (csops_fn)dlsym(RTLD_DEFAULT, "csops");
    if (csops_ptr == nullptr) {
        return false;
    }
    uint32_t flags = 0;
    return csops_ptr(getpid(), JIT_CS_OPS_STATUS, &flags, sizeof(flags)) == 0 && (flags & JIT_CS_DEBUGGED) != 0;
}

#ifndef DEBUG
static bool jit_is_xcode_debugger(void) {
    if (getenv("OS_ACTIVITY_DT_MODE") != nullptr ||
        getenv("__XCODE_BUILT_PRODUCTS_DIR_PATHS") != nullptr ||
        getenv("XCODE_RUNNING_FOR_PREVIEWS") != nullptr ||
        getenv("IDE_DISABLED_OS_ACTIVITY_DT_MODE") != nullptr) {
        return true;
    }
    const char *insert = getenv("DYLD_INSERT_LIBRARIES");
    return insert != nullptr &&
           (strstr(insert, "libViewDebuggerSupport") != nullptr ||
            strstr(insert, "libMainThreadChecker") != nullptr ||
            strstr(insert, "libBacktraceRecording") != nullptr ||
            strstr(insert, "libLogRedirect") != nullptr);
}
#endif

__attribute__((naked, noinline)) static void *jit_debugger_prepare(void *address, size_t length) {
    __asm__("mov x16, #1\n"
            "brk #0xf00d\n"
            "ret\n");
}

__attribute__((naked, noinline)) static void jit_debugger_detach(void) {
    __asm__("mov x16, #0\n"
            "brk #0xf00d\n"
            "ret\n");
}

static void jit_trap_handler(int signal, siginfo_t *info, void *context) {
    (void)info;
    arm_thread_state64_t *state = &((ucontext_t *)context)->uc_mcontext->__ss;
    uintptr_t pc = (uintptr_t)arm_thread_state64_get_pc(*state);
    if (*(const uint32_t *)pc != JIT_BRK_F00D) {
        struct sigaction action = {.sa_handler = SIG_DFL};
        sigaction(signal, &action, nullptr);
        return;
    }
    state->__x[0] = 0;
    arm_thread_state64_set_pc_fptr(*state, (void *)(pc + 4));
}
#endif

#if JIT_DUAL_MAPPING
static sigjmp_buf jit_probe_jump;

static void jit_probe_handler(int signal) {
    siglongjmp(jit_probe_jump, signal);
}

static bool jit_probe_page(uint8_t *rx, uint8_t *rw, const char *label, char **error) {
    uint32_t stub[2] = {0x52800000U | (JIT_PROBE_VALUE << 5), 0xD65F03C0U};
    memcpy(rw, stub, sizeof(stub));
    sys_icache_invalidate(rx, sizeof(stub));
    int trapped = sigsetjmp(jit_probe_jump, 1);
    if (trapped != 0) {
        jit_set_error(error, "JIT probe on %s page (%p) trapped with signal %d (%s)", label, (void *)rx, trapped,
                      strsignal(trapped));
        return false;
    }
    uint32_t (*probe)(void) = ptrauth_sign_unauthenticated((uint32_t (*)(void))rx, ptrauth_key_function_pointer, 0);
    uint32_t result = probe();
    if (result != JIT_PROBE_VALUE) {
        jit_set_error(error, "JIT probe on %s page (%p) returned 0x%x", label, (void *)rx, result);
        return false;
    }
    return true;
}

static bool jit_probe(uint8_t *rx, uint8_t *rw, char **error) {
    static const int signals[] = {SIGBUS, SIGSEGV, SIGILL, SIGTRAP};
    struct sigaction saved[sizeof(signals) / sizeof(signals[0])];
    struct sigaction action = {.sa_handler = jit_probe_handler, .sa_flags = SA_NODEFER};
    for (size_t i = 0; i < sizeof(signals) / sizeof(signals[0]); ++i) {
        sigaction(signals[i], &action, &saved[i]);
    }
    uint32_t last = jit_region.size - JIT_PAGE_SIZE;
    bool ok = jit_probe_page(rx, rw, "first", error) && jit_probe_page(rx + last, rw + last, "last", error);
    for (size_t i = 0; i < sizeof(signals) / sizeof(signals[0]); ++i) {
        sigaction(signals[i], &saved[i], nullptr);
    }
    return ok;
}

static bool jit_prepare_region(char **error) {
    uintptr_t rx = jit_reserve_va_locked();
    uint32_t size = jit_region.size;
    vm_address_t rw = 0;
    if (rx == 0) {
        jit_set_error(error, "no 16 MiB virtual address range within 4 GiB of interpreter base");
        return false;
    }
#if JIT_DEBUGGER_HANDSHAKE
    bool traced = jit_process_traced();
#ifdef DEBUG
    bool handshake = false;
#else
    bool handshake = traced && !jit_is_xcode_debugger();
#endif
    if (__builtin_available(iOS 26.0, *)) {
        if (!traced) {
            jit_set_error(error, "debugger is not attached (P_TRACED is clear)");
            return false;
        }
        if (!handshake) {
            jit_set_error(error, "debugger handshake skipped (attached debugger is not a JIT debugger)");
            return false;
        }
    } else if (!traced && !jit_process_cs_debugged()) {
        jit_set_error(error, "process is not CS_DEBUGGED");
        return false;
    }
#endif
    bool ok = true;
    if (__builtin_available(iOS 26.0, *)) {
        // From iOS 26 the debugger can only prepare an original RX mapping that has no RW alias yet.
        if (mprotect((void *)rx, size, PROT_READ | PROT_EXEC) != 0) {
            jit_set_error(error, "mprotect(PROT_READ | PROT_EXEC) at %p failed: %s", (void *)rx, strerror(errno));
            ok = false;
        }
    } else {
        // Before iOS 26 the RW side must be the original mapping and the RX side its remap: executing an original RX
        // mapping that has an RW remap gets the process killed.
        kern_return_t kr = vm_allocate(mach_task_self(), &rw, size, VM_FLAGS_ANYWHERE);
        if (kr != KERN_SUCCESS) {
            jit_set_error(error, "vm_allocate failed: %s (0x%x)", mach_error_string(kr), kr);
            ok = false;
        } else {
            vm_address_t target = rx;
            vm_prot_t current, maximum;
            kr = vm_remap(mach_task_self(), &target, size, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
                          rw, FALSE, &current, &maximum, VM_INHERIT_NONE);
            if (kr != KERN_SUCCESS) {
                jit_set_error(error, "vm_remap failed: %s (0x%x)", mach_error_string(kr), kr);
                ok = false;
            } else if (mprotect((void *)rx, size, PROT_READ | PROT_EXEC) != 0) {
                jit_set_error(error, "mprotect(PROT_READ | PROT_EXEC) at %p failed: %s", (void *)rx,
                              strerror(errno));
                ok = false;
            }
        }
    }
#if JIT_DEBUGGER_HANDSHAKE
    if (handshake) {
        struct sigaction saved, action = {.sa_sigaction = jit_trap_handler, .sa_flags = SA_SIGINFO};
        sigaction(SIGTRAP, &action, &saved);
        if (ok && jit_debugger_prepare((void *)rx, size) != (void *)rx) {
            if (__builtin_available(iOS 26.0, *)) {
                jit_set_error(error, "debugger refused to prepare %u MiB region at %p", size >> 20, (void *)rx);
                ok = false;
            }
        }
        jit_debugger_detach();
        sigaction(SIGTRAP, &saved, nullptr);
    }
#endif
    if (__builtin_available(iOS 26.0, *)) {
        if (ok) {
            vm_prot_t current, maximum;
            kern_return_t kr = vm_remap(mach_task_self(), &rw, size, 0, VM_FLAGS_ANYWHERE, mach_task_self(), rx,
                                        FALSE, &current, &maximum, VM_INHERIT_NONE);
            if (kr != KERN_SUCCESS) {
                jit_set_error(error, "vm_remap failed: %s (0x%x)", mach_error_string(kr), kr);
                ok = false;
            } else if (mprotect((void *)rw, size, PROT_READ | PROT_WRITE) != 0) {
                jit_set_error(error, "mprotect(PROT_READ | PROT_WRITE) at %p failed: %s", (void *)rw,
                              strerror(errno));
                ok = false;
            } else {
                (void)mlock((void *)rw, size);
            }
        }
    }
    if (ok) {
        ok = jit_probe((uint8_t *)rx, (uint8_t *)rw, error);
    }
    if (!ok) {
        if (rw != 0) {
            (void)munlock((void *)rw, size);
            vm_deallocate(mach_task_self(), rw, size);
        }
        if (mmap((void *)rx, size, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0) == MAP_FAILED) {
            vm_deallocate(mach_task_self(), rx, size);
            vm_address_t retry = rx;
            if (vm_allocate(mach_task_self(), &retry, size, VM_FLAGS_FIXED) == KERN_SUCCESS) {
                (void)vm_protect(mach_task_self(), retry, size, FALSE, VM_PROT_NONE);
                jit_region.reserved = retry;
            } else {
                jit_region.reserved = 0;
            }
        }
        return false;
    }
    jit_region.reserved = 0;
    jit_region.rx = (uint8_t *)rx;
    jit_region.rw = (uint8_t *)rw;
    return true;
}
#else
static bool jit_prepare_region(char **error) {
    uintptr_t rx = jit_reserve(error);
    if (rx == 0) {
        return false;
    }
    jit_region.rx = (uint8_t *)rx;
    jit_region.rw = (uint8_t *)rx;
    return true;
}
#endif

bool emu_jit_prepared(void) {
    return atomic_load_explicit(&jit_region.prepared, memory_order_acquire);
}

bool emu_jit_prepare(char **error) {
    pthread_mutex_lock(&jit_region.prepare_lock);
    bool prepared = atomic_load_explicit(&jit_region.prepared, memory_order_relaxed);
    if (!prepared && jit_prepare_region(error)) {
        prepared = true;
        atomic_store_explicit(&jit_region.prepared, true, memory_order_release);
        atomic_fetch_add_explicit(&cpu_jit_generation, 1, memory_order_release);
    }
    pthread_mutex_unlock(&jit_region.prepare_lock);
    return prepared;
}

bool cpu_jit_arena_acquire(cpu_jit_arena_t *out) {
    if (atomic_exchange_explicit(&jit_region.owned, true, memory_order_acquire)) {
        return false;
    }
    *out = (cpu_jit_arena_t){
        .rx = jit_region.rx,
        .rw = jit_region.rw,
        .size = jit_region.size,
        .base_offset = (uint32_t)((uintptr_t)jit_region.rx - cpu_fast_base()),
    };
    return true;
}

void cpu_jit_arena_release(void) {
    atomic_store_explicit(&jit_region.owned, false, memory_order_release);
    atomic_fetch_add_explicit(&cpu_jit_generation, 1, memory_order_release);
}

void cpu_jit_arena_write(const cpu_jit_arena_t *arena, uint32_t offset, const uint32_t *code, uint32_t words) {
#if JIT_DUAL_MAPPING
    memcpy(arena->rw + offset, code, (size_t)words * 4);
#else
    pthread_jit_write_protect_np(0);
    memcpy(arena->rw + offset, code, (size_t)words * 4);
    pthread_jit_write_protect_np(1);
#endif
    sys_icache_invalidate(arena->rx + offset, (size_t)words * 4);
}

void cpu_jit_arena_patch(const cpu_jit_arena_t *arena, uint32_t offset, uint32_t word) {
#if JIT_DUAL_MAPPING
    __atomic_store_n((uint32_t *)(arena->rw + offset), word, __ATOMIC_RELAXED);
#else
    pthread_jit_write_protect_np(0);
    __atomic_store_n((uint32_t *)(arena->rw + offset), word, __ATOMIC_RELAXED);
    pthread_jit_write_protect_np(1);
#endif
    sys_icache_invalidate(arena->rx + offset, 4);
}
