#include "linux.h"

#include "emu/emu.h"
#include "host_net.h"
#include "kernel/drivers/iosfs.h"
#include "kernel/drivers/ish.h"
#include "kernel/runtime/kernel.h"
#include "linux_errno.h"
#include "machine/machine.h"
#include "root.h"

#include <assert.h>
#include <dispatch/dispatch.h>
#include <netdb.h>
#include <os/lock.h>
#include <resolv.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    TERMINAL_COUNT = 1024,
};

static struct linux_config config;
static struct ish_boot boot;
static struct machine *machine;

struct request {
    struct ish_request request;
    struct request *next;
    struct request **previous;
    dispatch_semaphore_t done;
    int64_t result;
};

static os_unfair_lock request_lock = OS_UNFAIR_LOCK_INIT;
static struct request *queue_head;
static struct request **queue_tail = &queue_head;
static struct request *taken;
static bool stopped;

static void complete(struct request *request, int64_t result) {
    if (request->done == NULL) {
        free(request);
        return;
    }
    request->result = result;
    dispatch_semaphore_signal(request->done);
}

static void submit(struct request *request) {
    request->request.cookie = request;
    request->next = NULL;
    os_unfair_lock_lock(&request_lock);
    bool failed = stopped;
    if (!failed) {
        *queue_tail = request;
        queue_tail = &request->next;
    }
    os_unfair_lock_unlock(&request_lock);
    if (failed) {
        complete(request, -LINUX_EIO);
        return;
    }
    machine_set_host_interrupt(machine, true);
}

static int64_t call(struct ish_request fields) {
    struct request request = {.request = fields, .done = dispatch_semaphore_create(0)};
    submit(&request);
    dispatch_semaphore_wait(request.done, DISPATCH_TIME_FOREVER);
    dispatch_release(request.done);
    return request.result;
}

static void post(struct ish_request fields, const void *data, size_t size) {
    struct request *request = malloc(sizeof(*request) + size);
    *request = (struct request){.request = fields};
    if (size > 0) {
        request->request.data = memcpy(request + 1, data, size);
        request->request.length = size;
    }
    submit(request);
}

void runtime_ish_acknowledge(void) {
    machine_set_host_interrupt(machine, false);
}

uint32_t runtime_ish_next(struct ish_request *out) {
    os_unfair_lock_lock(&request_lock);
    struct request *request = queue_head;
    if (request != NULL) {
        queue_head = request->next;
        if (queue_head == NULL) {
            queue_tail = &queue_head;
        }
        request->next = taken;
        request->previous = &taken;
        if (taken != NULL) {
            taken->previous = &request->next;
        }
        taken = request;
        *out = request->request;
    }
    os_unfair_lock_unlock(&request_lock);
    return request != NULL;
}

void runtime_ish_finish(void *cookie, int64_t result) {
    struct request *request = cookie;
    os_unfair_lock_lock(&request_lock);
    *request->previous = request->next;
    if (request->next != NULL) {
        request->next->previous = request->previous;
    }
    os_unfair_lock_unlock(&request_lock);
    complete(request, result);
}

static void fail_requests(void) {
    os_unfair_lock_lock(&request_lock);
    stopped = true;
    struct request *lists[] = {queue_head, taken};
    queue_head = taken = NULL;
    queue_tail = &queue_head;
    os_unfair_lock_unlock(&request_lock);
    for (size_t i = 0; i < sizeof(lists) / sizeof(lists[0]); i++) {
        for (struct request *request = lists[i], *next; request != NULL; request = next) {
            next = request->next;
            complete(request, -LINUX_EIO);
        }
    }
}

struct linux_terminal {
    uint32_t id;
    struct linux_terminal_callbacks callbacks;
    atomic_bool starved;
};

static os_unfair_lock terminal_lock = OS_UNFAIR_LOCK_INIT;
static _Atomic(struct linux_terminal *) terminals[TERMINAL_COUNT];
static struct linux_terminal consoles[ISH_CONSOLE_COUNT];

static_assert(LINUX_CONSOLE_COUNT == ISH_CONSOLE_COUNT, "the consoles of linux.h are those of the kernel");

uint64_t runtime_ish_terminal_room(uint32_t id) {
    struct linux_terminal *terminal = atomic_load(&terminals[id]);
    atomic_store(&terminal->starved, true);
    size_t room = terminal->callbacks.room(terminal->callbacks.opaque);
    if (room != 0) {
        atomic_store(&terminal->starved, false);
    }
    return room;
}

void runtime_ish_terminal_output(uint32_t id, const char *data, uint64_t length) {
    struct linux_terminal *terminal = atomic_load(&terminals[id]);
    terminal->callbacks.output(terminal->callbacks.opaque, data, length);
}

void runtime_ish_session_exit(uint32_t id) {
    struct linux_terminal *terminal = atomic_load(&terminals[id]);
    terminal->callbacks.exited(terminal->callbacks.opaque);
}

int linux_session_start(const char *const *argv, const char *const *envp, const char *cwd, uint32_t columns,
                        uint32_t rows, const struct linux_terminal_callbacks *callbacks, struct linux_terminal **out) {
    struct linux_terminal *terminal = malloc(sizeof(*terminal));
    *terminal = (struct linux_terminal){.callbacks = *callbacks};
    os_unfair_lock_lock(&terminal_lock);
    uint32_t id = ISH_CONSOLE_COUNT + 1;
    while (id < TERMINAL_COUNT && atomic_load(&terminals[id]) != NULL) {
        id++;
    }
    if (id < TERMINAL_COUNT) {
        terminal->id = id;
        atomic_store(&terminals[id], terminal);
    }
    os_unfair_lock_unlock(&terminal_lock);
    if (id == TERMINAL_COUNT) {
        free(terminal);
        return -LINUX_EAGAIN;
    }

    int pid = (int)call((struct ish_request){
        .type = ISH_START_SESSION,
        .terminal = id,
        .argv = argv,
        .envp = envp,
        .cwd = cwd,
        .columns = columns,
        .rows = rows,
    });
    if (pid < 0) {
        atomic_store(&terminals[id], NULL);
        free(terminal);
        return pid;
    }
    *out = terminal;
    return pid;
}

void linux_terminal_input(struct linux_terminal *terminal, const void *data, size_t size) {
    post((struct ish_request){.type = ISH_TERMINAL_INPUT, .terminal = terminal->id}, data, size);
}

void linux_terminal_ready(struct linux_terminal *terminal) {
    if (atomic_exchange(&terminal->starved, false)) {
        post((struct ish_request){.type = ISH_TERMINAL_READY, .terminal = terminal->id}, NULL, 0);
    }
}

void linux_terminal_resize(struct linux_terminal *terminal, uint32_t columns, uint32_t rows) {
    post((struct ish_request){.type = ISH_TERMINAL_RESIZE, .terminal = terminal->id, .columns = columns, .rows = rows},
         NULL, 0);
}

void linux_terminal_close(struct linux_terminal *terminal) {
    call((struct ish_request){.type = ISH_TERMINAL_CLOSE, .terminal = terminal->id});
    atomic_store(&terminals[terminal->id], NULL);
    free(terminal);
}

bool linux_jit_prepare(char **error) {
    return emu_jit_prepare(error);
}

bool linux_jit_prepared(void) {
    return emu_jit_prepared();
}

void linux_sync(void) {
    call((struct ish_request){.type = ISH_SYNC});
    machine_flush_disks(machine);
}

int linux_freeze_root(void) {
    int result = (int)call((struct ish_request){.type = ISH_FREEZE});
    if (result == 0) {
        machine_flush_disks(machine);
    }
    return result;
}

void linux_thaw_root(void) {
    call((struct ish_request){.type = ISH_THAW});
}

void linux_set_hostname(const char *hostname) {
    post((struct ish_request){.type = ISH_SET_HOSTNAME}, hostname, strlen(hostname));
}

void linux_reclaim(bool aggressive) {
    machine_reclaim(machine, aggressive);
    call((struct ish_request){.type = ISH_RECLAIM, .flags = aggressive});
}

void linux_suspend(void) {
    machine_suspend(machine);
}

void linux_resume(void) {
    host_net_resume();
    machine_resume(machine);
}

static char *host_resolv_conf(void) {
    char *contents;
    size_t size;
    FILE *stream = open_memstream(&contents, &size);
    int nameservers = 0;
    struct __res_state state = {0};
    if (res_ninit(&state) == 0) {
        bool search = false;
        for (int i = 0; i < MAXDNSRCH && state.dnsrch[i] != NULL; i++) {
            if (state.dnsrch[i][0] != '\0') {
                fprintf(stream, search ? " %s" : "search %s", state.dnsrch[i]);
                search = true;
            }
        }
        if (search) {
            fputc('\n', stream);
        }

        union res_sockaddr_union servers[MAXNS];
        char hosts[MAXNS][NI_MAXHOST];
        int count = res_getservers(&state, servers, MAXNS);
        for (int i = 0; i < count; i++) {
            const struct sockaddr *server = (const struct sockaddr *)&servers[i];
            char *host = hosts[nameservers];
            if (getnameinfo(server, server->sa_len, host, NI_MAXHOST, NULL, 0, NI_NUMERICHOST) != 0) {
                continue;
            }
            bool seen = false;
            for (int j = 0; j < nameservers && !seen; j++) {
                seen = strcmp(hosts[j], host) == 0;
            }
            if (!seen) {
                fprintf(stream, "nameserver %s\n", host);
                nameservers++;
            }
        }
        res_ndestroy(&state);
    }
    if (nameservers == 0) {
        fputs("nameserver 1.1.1.1\n", stream);
    }
    fclose(stream);
    return contents;
}

void linux_refresh_network(void) {
    char *resolv_conf = host_resolv_conf();
    post((struct ish_request){.type = ISH_SET_RESOLV_CONF}, resolv_conf, strlen(resolv_conf));
    free(resolv_conf);
    host_net_refresh_ifaddrs();
}

void linux_location_update(const char *data, size_t length) {
    post((struct ish_request){.type = ISH_LOCATION_UPDATE}, data, length);
}

void linux_iosfs_pick_complete(void *cookie, int64_t result, uint32_t mount_id) {
    post((struct ish_request){
             .type = ISH_IOSFS_PICK_COMPLETE,
             .arg_cookie = cookie,
             .arg_result = result,
             .mount_id = mount_id,
         },
         NULL, 0);
}

int linux_iosfs_mount(const char *target, uint32_t mount_id, bool unsafe) {
    return (int)call((struct ish_request){
        .type = ISH_IOSFS_MOUNT,
        .path = target,
        .mount_id = mount_id,
        .flags = unsafe,
    });
}

ssize_t linux_read_file(const char *path, char *data, size_t size) {
    return (ssize_t)call((struct ish_request){.type = ISH_READ_FILE, .path = path, .out_data = data, .length = size});
}

ssize_t linux_write_file(const char *path, const char *data, size_t size) {
    return (ssize_t)call((struct ish_request){.type = ISH_WRITE_FILE, .path = path, .data = data, .length = size});
}

int linux_unlink(const char *path) {
    return (int)call((struct ish_request){.type = ISH_UNLINK, .path = path});
}

int linux_remove_directory(const char *path) {
    return (int)call((struct ish_request){.type = ISH_RMDIR, .path = path});
}

void runtime_console_write(const char *data, uint64_t length) {
    config.log(data, length);
}

void runtime_ish_boot(struct ish_boot *out) {
    *out = boot;
}

void runtime_ish_panic(const char *message) {
    config.panic(message);
}

uint64_t runtime_ish_pasteboard_read(char *data, uint64_t length) {
    return config.pasteboard_read(data, length);
}

void runtime_ish_pasteboard_write(const char *data, uint64_t length) {
    config.pasteboard_write(data, length);
}

void runtime_ish_location_start(void) {
    config.location_start();
}

void runtime_ish_location_stop(void) {
    config.location_stop();
}

int64_t runtime_ish_iosfs_call(struct ish_iosfs_op *op) {
    return config.iosfs_call(op);
}

static_assert(sizeof(struct ish_ram_range) == sizeof(struct emu_range) &&
                  offsetof(struct ish_ram_range, start) == offsetof(struct emu_range, start) &&
                  offsetof(struct ish_ram_range, end) == offsetof(struct emu_range, end),
              "ish_ram_range must match emu_range");

void runtime_ish_reclaim_ram(const struct ish_ram_range *ranges, uint64_t count) {
    machine_discard_ram(machine, (const struct emu_range *)ranges, (size_t)count);
}

static void machine_stopped(bool reboot) {
    fail_requests();
    config.stopped(reboot);
}

static char *command_line(const char *const *init) {
    char *line;
    size_t size;
    FILE *stream = open_memstream(&line, &size);
    fprintf(stream, "rdinit=\"%s\" page_reporting.page_reporting_order=2 --", init[0]);
    for (size_t i = 1; init[i] != NULL; i++) {
        fprintf(stream, " \"%s\"", init[i]);
    }
    fclose(stream);
    return line;
}

int linux_boot(const struct linux_config *boot_config) {
    for (size_t i = 0; boot_config->init[i] != NULL; i++) {
        if (strchr(boot_config->init[i], '"') != NULL) {
            return -EINVAL;
        }
    }
    struct root_mount mount;
    int err = root_open(boot_config->root, &mount);
    if (err < 0) {
        return err;
    }
    config = *boot_config;
    for (uint32_t i = 0; i < ISH_CONSOLE_COUNT; i++) {
        consoles[i] = (struct linux_terminal){.id = i + 1, .callbacks = config.consoles[i]};
        atomic_store(&terminals[i + 1], &consoles[i]);
    }
    boot = (struct ish_boot){
        .root_source = mount.source,
        .root_type = mount.type,
        .root_flags = mount.flags,
        .root_options = mount.options,
        .hostname = strdup(config.hostname),
        .resolv_conf = host_resolv_conf(),
        .init = strdup(config.init[0]),
    };

    machine = machine_create(&(struct machine_config){
        .kernel = &linux_kernel,
        .cpu_count = machine_default_cpu_count(),
        .ram_size = machine_default_ram_size(),
        .command_line = command_line(config.init),
        .disk = mount.disk,
        .stopped = machine_stopped,
    });
    if (machine == NULL) {
        return -errno;
    }
    err = host_net_init(machine, config.block_device_pairing);
    if (err < 0) {
        return err;
    }
    return machine_start(machine);
}
