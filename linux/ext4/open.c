#include "ext4.h"
#include "root.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>

enum : unsigned long {
    LINUX_MS_NOATIME = 1UL << 10,
    LINUX_MS_LAZYTIME = 1UL << 25,
};

int root_open(const char *root, struct root_mount *mount) {
    char disk_path[PATH_MAX];
    snprintf(disk_path, sizeof(disk_path), "%s/" ROOT_DISK_NAME, root);
    int disk = open(disk_path, O_RDWR | O_CLOEXEC);
    if (disk < 0) {
        return -errno;
    }
    *mount = (struct root_mount){
        .disk = disk,
        .source = "/dev/vda",
        .type = "ext4",
        .flags = LINUX_MS_NOATIME | LINUX_MS_LAZYTIME,
        .options = "commit=30,discard",
    };
    return 0;
}
