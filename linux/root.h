#ifndef LINUX_ROOT_H
#define LINUX_ROOT_H

#include <stdbool.h>

// A root is a host directory holding one Linux root filesystem. Its layout belongs to the root format the build
// was configured with (meson -Droot=...), which implements everything declared here.

struct root_progress {
    void *cookie;
    // fraction is in [0, 1]. Setting *cancel aborts the operation.
    void (*callback)(void *cookie, double fraction, const char *message, bool *cancel);
};

// Both return false on failure, with *error set to a malloc'd message, or to NULL if the operation was cancelled.
// root_import creates the directory at root, which must not exist, and leaves nothing behind on failure.
bool root_import(const char *archive, const char *root, struct root_progress progress, char **error);
bool root_export(const char *root, const char *archive, struct root_progress progress, char **error);

// How the kernel mounts a root: the arguments of mount(2), minus the target.
struct root_mount {
    // A file the kernel sees as the block device /dev/vda, or -1. The machine takes ownership of the descriptor;
    // the device is read-only if the descriptor is.
    int disk;
    // The strings must stay valid until the process exits. options may be NULL.
    const char *source;
    const char *type;
    unsigned long flags;
    const char *options;
};

// Called once, before the kernel boots, with the root chosen by the user. Returns 0 or a negative errno.
// The kernel mounts the result, makes it its root directory, and the sessions start inside it.
int root_open(const char *root, struct root_mount *mount);

#endif
