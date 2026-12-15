#ifndef LINUX_H
#define LINUX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

// Every function may be called on any thread once linux_boot succeeded, but not from a callback. Callbacks arrive on
// threads of the kernel, which wait for them to return.

struct ish_iosfs_op;

struct linux_terminal_callbacks {
    void *opaque;
    // How much output the terminal takes now. After returning 0, call linux_terminal_ready once it takes more.
    size_t (*room)(void *opaque);
    void (*output)(void *opaque, const char *data, size_t size);
    // The process of a session exited. Its terminal lasts until linux_terminal_close.
    void (*exited)(void *opaque);
};

enum {
    LINUX_CONSOLE_COUNT = 6,
};

struct linux_config {
    // The host directory of the root, in the format the build was configured with.
    const char *root;
    // The arguments of the first process, NULL-terminated. They cannot contain double quotes.
    const char *const *init;
    const char *hostname;
    // Keeps the system from connecting to the services of the host that pair with other devices.
    bool block_device_pairing;

    // /dev/tty1 to /dev/tty6. The first is also /dev/console.
    struct linux_terminal_callbacks consoles[LINUX_CONSOLE_COUNT];
    void (*log)(const char *data, size_t length);
    // Called before stopped when the kernel stops over a panic.
    void (*panic)(const char *message);
    // The kernel powered off, or asked to reboot. Nothing works from then on.
    void (*stopped)(bool reboot);
    // The text of /dev/clipboard. pasteboard_read copies up to size bytes and returns the size of the whole text.
    size_t (*pasteboard_read)(char *data, size_t size);
    void (*pasteboard_write)(const char *data, size_t size);
    // /dev/location gained its first reader, or lost its last one. linux_location_update gives the readers a line.
    void (*location_start)(void);
    void (*location_stop)(void);
    // The folders of kernel/drivers/iosfs.h.
    int64_t (*iosfs_call)(struct ish_iosfs_op *op);
};

// Returns 0 or a negative errno. A process can boot once.
int linux_boot(const struct linux_config *config);

// Both may be called before linux_boot. Returns false with *error set to a message to free on failure.
bool linux_jit_prepare(char **error);
bool linux_jit_prepared(void);

void linux_sync(void);
// Stops the root from changing on the host, after writing it out, until linux_thaw_root.
// Returns 0 or a negative errno.
int linux_freeze_root(void);
void linux_thaw_root(void);
void linux_set_hostname(const char *hostname);
// May be called under memory pressure. aggressive also gives up what is expensive to rebuild.
void linux_reclaim(bool aggressive);
// Pauses the kernel until linux_resume. Whatever waits for the kernel waits until then.
void linux_suspend(void);
void linux_resume(void);
// Takes on the DNS servers and the addresses of the host.
void linux_refresh_network(void);

void linux_location_update(const char *data, size_t length);
// Finishes the ISH_IOSFS_OP_PICK of cookie with result, and the mount_id the host gave the folder picked.
void linux_iosfs_pick_complete(void *cookie, int64_t result, uint32_t mount_id);
// Mounts the folder of mount_id at target. Returns 0 or a negative Linux errno.
int linux_iosfs_mount(const char *target, uint32_t mount_id, bool unsafe);

// Files by their path in the system. Each returns 0 or the number of bytes, or a negative Linux errno.
ssize_t linux_read_file(const char *path, char *data, size_t size);
// Replaces the contents of the file.
ssize_t linux_write_file(const char *path, const char *data, size_t size);
int linux_unlink(const char *path);
int linux_remove_directory(const char *path);

struct linux_terminal;

// Runs argv with the environment envp, both NULL-terminated, in cwd or the root directory if it is NULL, as the
// leader of a new session on a new pseudoterminal. Returns the PID with *terminal set, or a negative Linux errno.
int linux_session_start(const char *const *argv, const char *const *envp, const char *cwd, uint32_t columns,
                        uint32_t rows, const struct linux_terminal_callbacks *callbacks,
                        struct linux_terminal **terminal);
void linux_terminal_input(struct linux_terminal *terminal, const void *data, size_t size);
void linux_terminal_ready(struct linux_terminal *terminal);
void linux_terminal_resize(struct linux_terminal *terminal, uint32_t columns, uint32_t rows);
// Hangs up the terminal of a session. No callback of the terminal is running or arrives once it returns.
void linux_terminal_close(struct linux_terminal *terminal);

#endif
