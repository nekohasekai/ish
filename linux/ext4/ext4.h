#ifndef LINUX_EXT4_EXT4_H
#define LINUX_EXT4_EXT4_H

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define ROOT_DISK_NAME "root.ext4"

enum : uint32_t {
    EXT4_SUPER_MAGIC = 0xEF53,
    EXT4_ROOT_INO = 2,
    EXT4_GOOD_OLD_INODE_SIZE = 128,

    EXT4_FEATURE_COMPAT_HAS_JOURNAL = 0x0004,
    EXT4_FEATURE_COMPAT_EXT_ATTR = 0x0008,
    EXT4_FEATURE_COMPAT_DIR_INDEX = 0x0020,
    EXT4_FEATURE_RO_COMPAT_SPARSE_SUPER = 0x0001,
    EXT4_FEATURE_RO_COMPAT_LARGE_FILE = 0x0002,
    EXT4_FEATURE_RO_COMPAT_HUGE_FILE = 0x0008,
    EXT4_FEATURE_RO_COMPAT_DIR_NLINK = 0x0020,
    EXT4_FEATURE_RO_COMPAT_EXTRA_ISIZE = 0x0040,
    EXT4_FEATURE_INCOMPAT_FILETYPE = 0x0002,
    EXT4_FEATURE_INCOMPAT_RECOVER = 0x0004,
    EXT4_FEATURE_INCOMPAT_EXTENTS = 0x0040,
    EXT4_FEATURE_INCOMPAT_64BIT = 0x0080,
    EXT4_FEATURE_INCOMPAT_FLEX_BG = 0x0200,

    EXT4_INDEX_FL = 0x00001000,
    EXT4_EXTENTS_FL = 0x00080000,
    EXT4_EXTENT_MAGIC = 0xF30A,
    EXT4_EXTENT_INIT_MAX_LEN = 32768,
    EXT4_FAST_SYMLINK_MAX = 60,

    EXT4_XATTR_MAGIC = 0xEA020000,
    EXT4_XATTR_BLOCK_HEADER_SIZE = 32,
    EXT4_XATTR_ENTRY_SIZE = 16,
    EXT4_XATTR_INDEX_USER = 1,
    EXT4_XATTR_INDEX_POSIX_ACL_ACCESS = 2,
    EXT4_XATTR_INDEX_POSIX_ACL_DEFAULT = 3,
    EXT4_XATTR_INDEX_TRUSTED = 4,
    EXT4_XATTR_INDEX_SECURITY = 6,

    EXT4_ACL_VERSION = 1,
    EXT4_ACL_USER_OBJ = 0x01,
    EXT4_ACL_USER = 0x02,
    EXT4_ACL_GROUP_OBJ = 0x04,
    EXT4_ACL_GROUP = 0x08,
    EXT4_ACL_MASK = 0x10,
    EXT4_ACL_OTHER = 0x20,

    JBD2_MAGIC = 0xC03B3998,
    JBD2_DESCRIPTOR_BLOCK = 1,
    JBD2_COMMIT_BLOCK = 2,
    JBD2_SUPERBLOCK_V2 = 4,
    JBD2_REVOKE_BLOCK = 5,
};

static inline uint16_t get_le16(const uint8_t *p) {
    return (uint16_t)(p[0] | p[1] << 8);
}

static inline uint32_t get_le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline uint16_t get_be16(const uint8_t *p) {
    return (uint16_t)(p[0] << 8 | p[1]);
}

static inline uint32_t get_be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | (uint32_t)p[3];
}

static inline uint64_t get_be64(const uint8_t *p) {
    return (uint64_t)get_be32(p) << 32 | get_be32(p + 4);
}

static inline void put_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static inline void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static inline void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

__attribute__((format(printf, 2, 3))) static inline void set_error(char **error, const char *format, ...) {
    va_list args;
    va_start(args, format);
    vasprintf(error, format, args);
    va_end(args);
}

typedef struct vfs_xattr {
    struct vfs_xattr *next;
    uint8_t index;
    uint8_t name_len;
    uint16_t value_len;
    uint8_t payload[];
} vfs_xattr_t;

typedef struct vfs_extent {
    uint64_t logical;
    uint64_t physical;
    uint32_t length;
} vfs_extent_t;

typedef struct vfs_node vfs_node_t;

typedef struct vfs_dirent {
    char *name;
    uint8_t name_len;
    vfs_node_t *node;
} vfs_dirent_t;

struct vfs_node {
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    int64_t mtime;
    uint32_t mtime_nsec;
    uint32_t rdev_major;
    uint32_t rdev_minor;
    uint64_t size;
    char *symlink;
    vfs_xattr_t *xattrs;
    vfs_dirent_t *children;
    size_t child_count;
    size_t child_cap;
    uint32_t *hash_slots;
    size_t hash_cap;
    vfs_node_t *next;

    uint32_t ino;
    uint32_t nlink;
    vfs_node_t *parent;
    vfs_extent_t *extents;
    size_t extent_count;
    size_t extent_cap;
};

typedef struct ext4_writer ext4_writer_t;

int ext4_writer_create(int fd, ext4_writer_t **writer);
int ext4_writer_write(ext4_writer_t *w, vfs_node_t *file, uint64_t offset, const void *data, size_t length);
int ext4_writer_end_file(ext4_writer_t *w);
int ext4_writer_finish(ext4_writer_t *w, vfs_node_t *root);
void ext4_writer_free(ext4_writer_t *w);

typedef struct ext4_fs ext4_fs_t;

typedef struct ext4_xattr {
    const char *name;
    const void *value;
    size_t size;
} ext4_xattr_t;

typedef struct ext4_entry {
    uint32_t ino;
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    uint32_t nlink;
    uint64_t size;
    int64_t mtime;
    uint32_t mtime_nsec;
    uint32_t rdev_major;
    uint32_t rdev_minor;
    const char *symlink;
    const ext4_xattr_t *xattrs;
    size_t xattr_count;
} ext4_entry_t;

typedef int (*ext4_walk_cb)(void *ctx, const char *path, const ext4_entry_t *entry);
typedef int (*ext4_data_cb)(void *ctx, const void *data, size_t length);
typedef void (*ext4_extent_cb)(void *ctx, uint64_t offset, uint64_t length);

int ext4_fs_open(int fd, ext4_fs_t **fs);
void ext4_fs_close(ext4_fs_t *fs);
int ext4_fs_walk(ext4_fs_t *fs, ext4_walk_cb cb, void *ctx);
int ext4_fs_stream(ext4_fs_t *fs, const ext4_entry_t *entry, ext4_data_cb cb, void *ctx);
int ext4_fs_map(ext4_fs_t *fs, const ext4_entry_t *entry, ext4_extent_cb cb, void *ctx);

#endif
