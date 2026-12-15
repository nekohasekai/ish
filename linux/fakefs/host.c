#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <removefile.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/uio.h>
#include <unistd.h>
#include "../kernel/drivers/fakefs.h"
#include "../linux_errno.h"
#include "fs/fix_path.h"
#include "metadata.h"
#include "root.h"

static int root;

static void describe(const struct stat *host, struct fakefs_file *file) {
    file->size = host->st_size;
    file->blocks = host->st_blocks;
    file->atime = host->st_atimespec.tv_sec;
    file->mtime = host->st_mtimespec.tv_sec;
    file->ctime = host->st_ctimespec.tv_sec;
    file->atime_nsec = host->st_atimespec.tv_nsec;
    file->mtime_nsec = host->st_mtimespec.tv_nsec;
    file->ctime_nsec = host->st_ctimespec.tv_nsec;
    file->nlink = host->st_nlink;
}

int64_t runtime_fakefs_lookup(const char *path, struct fakefs_node *node, struct fakefs_file *file) {
    struct stat host;
    if (fstatat(root, fix_path(path), &host, AT_SYMLINK_NOFOLLOW) < 0)
        return -linux_errno(errno);
    struct ish_stat stat;
    if (!metadata_lookup(path, &stat, &node->inode))
        return -LINUX_ENOENT;
    node->mode = stat.mode;
    node->uid = stat.uid;
    node->gid = stat.gid;
    node->rdev = stat.rdev;
    describe(&host, file);
    return 0;
}

int64_t runtime_fakefs_create(const char *path, struct fakefs_node *node, const char *target, struct fakefs_file *file, uint32_t open) {
    const char *host_path = fix_path(path);
    struct stat host;
    int fd = 0;
    if (S_ISDIR(node->mode)) {
        if (mkdirat(root, host_path, 0777) < 0 && errno != EEXIST)
            return -linux_errno(errno);
        if (fstatat(root, host_path, &host, AT_SYMLINK_NOFOLLOW) < 0)
            return -linux_errno(errno);
    } else {
        fd = openat(root, host_path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
        if (fd < 0)
            return -linux_errno(errno);
        int64_t error = 0;
        if ((target != NULL && write(fd, target, strlen(target)) < 0) || fstat(fd, &host) < 0)
            error = -linux_errno(errno);
        if (error < 0 || !open) {
            close(fd);
            fd = 0;
        }
        if (error < 0) {
            unlinkat(root, host_path, 0);
            return error;
        }
    }
    struct ish_stat stat = {.mode = node->mode, .uid = node->uid, .gid = node->gid, .rdev = node->rdev};
    node->inode = metadata_create(path, &stat);
    describe(&host, file);
    return fd;
}

int64_t runtime_fakefs_link(const char *from, const char *to, uint64_t inode) {
    if (linkat(root, fix_path(from), root, fix_path(to), 0) < 0)
        return -linux_errno(errno);
    metadata_link(to, inode);
    return 0;
}

int64_t runtime_fakefs_unlink(const char *path, uint64_t inode, uint32_t directory) {
    if (unlinkat(root, fix_path(path), directory ? AT_REMOVEDIR : 0) < 0) {
        if (!directory || errno != ENOTEMPTY)
            return -linux_errno(errno);
        if (metadata_populated(path))
            return -LINUX_ENOTEMPTY;
        if (removefileat(root, fix_path(path), NULL, REMOVEFILE_RECURSIVE) < 0)
            return -linux_errno(errno);
    }
    metadata_unlink(path, inode);
    return 0;
}

int64_t runtime_fakefs_rename(const char *from, const char *to, uint64_t victim, uint32_t directory) {
    if (renameat(root, fix_path(from), root, fix_path(to)) < 0)
        return -linux_errno(errno);
    metadata_rename(from, to, victim);
    if (directory)
        metadata_flush();
    return 0;
}

int64_t runtime_fakefs_setattr(const struct fakefs_node *node) {
    struct ish_stat stat = {.mode = node->mode, .uid = node->uid, .gid = node->gid, .rdev = node->rdev};
    metadata_setattr(node->inode, &stat);
    return 0;
}

int64_t runtime_fakefs_open(const char *path, struct fakefs_file *file) {
    int fd = openat(root, fix_path(path), O_RDWR | O_CLOEXEC);
    if (fd < 0 && errno == EACCES)
        fd = openat(root, fix_path(path), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -linux_errno(errno);
    struct stat host;
    fstat(fd, &host);
    describe(&host, file);
    return fd;
}

int64_t runtime_fakefs_close(int32_t fd) {
    close(fd);
    return 0;
}

int64_t runtime_fakefs_stat(int32_t fd, const char *path, struct fakefs_file *file) {
    struct stat host;
    if ((fd >= 0 ? fstat(fd, &host) : fstatat(root, fix_path(path), &host, AT_SYMLINK_NOFOLLOW)) < 0)
        return -linux_errno(errno);
    describe(&host, file);
    return 0;
}

int64_t runtime_fakefs_truncate(int32_t fd, const char *path, uint64_t size) {
    if (fd >= 0)
        return ftruncate(fd, size) < 0 ? -linux_errno(errno) : 0;
    fd = openat(root, fix_path(path), O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return -linux_errno(errno);
    int64_t error = ftruncate(fd, size) < 0 ? -linux_errno(errno) : 0;
    close(fd);
    return error;
}

int64_t runtime_fakefs_utimens(int32_t fd, const char *path, const struct fakefs_file *file, uint32_t valid) {
    struct timespec times[2] = {
        {.tv_sec = file->atime, .tv_nsec = valid & FAKEFS_ATIME ? file->atime_nsec : UTIME_OMIT},
        {.tv_sec = file->mtime, .tv_nsec = valid & FAKEFS_MTIME ? file->mtime_nsec : UTIME_OMIT},
    };
    if ((fd >= 0 ? futimens(fd, times) : utimensat(root, fix_path(path), times, AT_SYMLINK_NOFOLLOW)) < 0)
        return -linux_errno(errno);
    return 0;
}

int64_t runtime_fakefs_read(int32_t fd, const struct fakefs_buffer *buffers, uint32_t count, uint64_t offset) {
    struct iovec vectors[count];
    for (uint32_t i = 0; i < count; i++)
        vectors[i] = (struct iovec) {.iov_base = buffers[i].data, .iov_len = buffers[i].size};
    ssize_t length = preadv(fd, vectors, count, offset);
    return length < 0 ? -linux_errno(errno) : length;
}

int64_t runtime_fakefs_write(int32_t fd, const void *data, uint64_t size, uint64_t offset) {
    ssize_t length = pwrite(fd, data, size, offset);
    return length < 0 ? -linux_errno(errno) : length;
}

int64_t runtime_fakefs_sync(int32_t fd) {
    metadata_flush();
    if (fd >= 0 && fsync(fd) < 0)
        return -linux_errno(errno);
    return 0;
}

int64_t runtime_fakefs_readlink(const char *path, char *target, uint64_t size) {
    ssize_t length;
    int fd = openat(root, fix_path(path), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd >= 0) {
        length = read(fd, target, size);
        int64_t error = length < 0 ? -linux_errno(errno) : 0;
        close(fd);
        if (error < 0)
            return error;
    } else {
        // Roots made by old versions of iSH hold symbolic links as such.
        length = errno == ELOOP ? readlinkat(root, fix_path(path), target, size) : -1;
        if (length < 0)
            return -linux_errno(errno);
    }
    return length;
}

struct directory {
    uint64_t count;
    struct fakefs_entry *entries;
};

int64_t runtime_fakefs_closedir(void *state) {
    struct directory *directory = state;
    if (directory != NULL) {
        free(directory->entries);
        free(directory);
    }
    return 0;
}

static int64_t directory_read(const char *path, struct directory *directory) {
    int fd = openat(root, fix_path(path), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return -linux_errno(errno);
    DIR *dir = fdopendir(fd);
    uint64_t capacity = 0;
    struct dirent *dirent;
    char child[PATH_MAX + NAME_MAX + 2];
    while ((dirent = readdir(dir)) != NULL) {
        if (strcmp(dirent->d_name, ".") == 0 || strcmp(dirent->d_name, "..") == 0)
            continue;
        snprintf(child, sizeof(child), "%s/%s", path, dirent->d_name);
        struct ish_stat stat;
        uint64_t inode;
        if (!metadata_lookup(child, &stat, &inode))
            continue;
        if (directory->count == capacity) {
            capacity = capacity != 0 ? capacity * 2 : 16;
            directory->entries = realloc(directory->entries, capacity * sizeof(struct fakefs_entry));
        }
        struct fakefs_entry *entry = &directory->entries[directory->count++];
        entry->inode = inode;
        entry->type = (stat.mode & S_IFMT) >> 12;
        entry->length = strlen(dirent->d_name);
        memcpy(entry->name, dirent->d_name, entry->length);
    }
    closedir(dir);
    return 0;
}

int64_t runtime_fakefs_readdir(void **state, const char *path, uint64_t index, struct fakefs_entry *entry) {
    struct directory *directory = *state;
    if (index == 0 || directory == NULL) {
        runtime_fakefs_closedir(directory);
        directory = *state = calloc(1, sizeof(struct directory));
        int64_t error = directory_read(path, directory);
        if (error < 0)
            return error;
    }
    if (index >= directory->count)
        return 0;
    *entry = directory->entries[index];
    return 1;
}

int64_t runtime_fakefs_statfs(struct fakefs_space *space) {
    struct statvfs host;
    if (fstatvfs(root, &host) < 0)
        return -linux_errno(errno);
    space->block_size = host.f_frsize;
    space->blocks = host.f_blocks;
    space->blocks_free = host.f_bfree;
    space->blocks_available = host.f_bavail;
    space->files = host.f_files;
    space->files_free = host.f_ffree;
    return 0;
}

int64_t runtime_fakefs_version(void) {
    return metadata_version();
}

int root_open(const char *path, struct root_mount *mount) {
    char data[PATH_MAX];
    char database[PATH_MAX];
    snprintf(data, sizeof(data), "%s/data", path);
    snprintf(database, sizeof(database), "%s/meta.db", path);
    root = open(data, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root < 0)
        return -errno;
    int error = metadata_open(database, root);
    if (error < 0)
        return error;

    struct rlimit limit;
    getrlimit(RLIMIT_NOFILE, &limit);
    limit.rlim_cur = limit.rlim_max < OPEN_MAX ? limit.rlim_max : OPEN_MAX;
    setrlimit(RLIMIT_NOFILE, &limit);

    *mount = (struct root_mount) {.disk = -1, .source = "fakefs", .type = "fakefs"};
    return 0;
}
