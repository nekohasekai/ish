#include "ext4.h"
#include "root.h"

#include <archive.h>
#include <archive_entry.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum : uint32_t {
    MAX_NAME_LEN = 255,
    MAX_XATTR_VALUE = 4096,
};

typedef struct import {
    struct archive *archive;
    uint64_t archive_size;
    struct root_progress progress;
    ext4_writer_t *writer;
    vfs_node_t *root;
    vfs_node_t *nodes;
    char **error;
} import_t;

static vfs_node_t *node_new(import_t *im, uint32_t mode) {
    vfs_node_t *node = calloc(1, sizeof(*node));
    node->mode = mode;
    node->mtime = time(NULL);
    node->next = im->nodes;
    im->nodes = node;
    return node;
}

static void free_xattrs(vfs_node_t *node) {
    while (node->xattrs) {
        vfs_xattr_t *next = node->xattrs->next;
        free(node->xattrs);
        node->xattrs = next;
    }
}

static void free_nodes(vfs_node_t *node) {
    while (node) {
        vfs_node_t *next = node->next;
        for (size_t i = 0; i < node->child_count; i++) {
            free(node->children[i].name);
        }
        free(node->children);
        free(node->hash_slots);
        free(node->symlink);
        free(node->extents);
        free_xattrs(node);
        free(node);
        node = next;
    }
}

static uint32_t *dir_slot(const vfs_node_t *dir, const char *name, size_t len) {
    uint32_t hash = 2166136261U;
    for (size_t i = 0; i < len; i++) {
        hash = (hash ^ (uint8_t)name[i]) * 16777619U;
    }
    size_t mask = dir->hash_cap - 1;
    for (size_t pos = hash & mask;; pos = (pos + 1) & mask) {
        uint32_t index = dir->hash_slots[pos];
        if (index == 0) {
            return &dir->hash_slots[pos];
        }
        const vfs_dirent_t *de = &dir->children[index - 1];
        if (de->name_len == len && memcmp(de->name, name, len) == 0) {
            return &dir->hash_slots[pos];
        }
    }
}

static vfs_node_t *dir_find(const vfs_node_t *dir, const char *name, size_t len) {
    if (dir->hash_cap == 0) {
        return NULL;
    }
    uint32_t index = *dir_slot(dir, name, len);
    return index ? dir->children[index - 1].node : NULL;
}

static void dir_set(vfs_node_t *dir, const char *name, size_t len, vfs_node_t *node) {
    if ((dir->child_count + 1) * 2 > dir->hash_cap) {
        free(dir->hash_slots);
        dir->hash_cap = dir->hash_cap ? dir->hash_cap * 2 : 16;
        dir->hash_slots = calloc(dir->hash_cap, sizeof(*dir->hash_slots));
        for (size_t i = 0; i < dir->child_count; i++) {
            *dir_slot(dir, dir->children[i].name, dir->children[i].name_len) = (uint32_t)(i + 1);
        }
    }
    uint32_t *slot = dir_slot(dir, name, len);
    if (*slot) {
        dir->children[*slot - 1].node = node;
        return;
    }
    if (dir->child_count == dir->child_cap) {
        dir->child_cap = dir->child_cap ? dir->child_cap * 2 : 8;
        dir->children = realloc(dir->children, dir->child_cap * sizeof(*dir->children));
    }
    dir->children[dir->child_count++] = (vfs_dirent_t){.name = strndup(name, len), .name_len = (uint8_t)len, .node = node};
    *slot = (uint32_t)dir->child_count;
}

static bool resolve(import_t *im, const char *path, vfs_node_t **parent, const char **name, size_t *len) {
    vfs_node_t *dir = im->root;
    *parent = NULL;
    for (const char *p = path;;) {
        p += strspn(p, "/");
        if (*p == '\0') {
            return true;
        }
        const char *component = p;
        size_t n = strcspn(p, "/");
        p += n;
        if (n == 1 && component[0] == '.') {
            continue;
        }
        if (n > MAX_NAME_LEN || (n == 2 && component[0] == '.' && component[1] == '.')) {
            return false;
        }
        if (*parent) {
            vfs_node_t *child = dir_find(dir, *name, *len);
            if (!child) {
                child = node_new(im, S_IFDIR | 0755);
                dir_set(dir, *name, *len, child);
            }
            if (!S_ISDIR(child->mode)) {
                return false;
            }
            dir = child;
        }
        *parent = dir;
        *name = component;
        *len = n;
    }
}

static void add_xattr(vfs_node_t *node, uint8_t index, const char *name, size_t name_len, const void *value,
                      size_t size) {
    vfs_xattr_t *x = malloc(sizeof(*x) + name_len + size);
    *x = (vfs_xattr_t){.next = node->xattrs, .index = index, .name_len = (uint8_t)name_len, .value_len = (uint16_t)size};
    memcpy(x->payload, name, name_len);
    memcpy(x->payload + name_len, value, size);
    node->xattrs = x;
}

typedef struct acl_entry {
    uint16_t tag;
    uint16_t perm;
    uint32_t id;
} acl_entry_t;

static int compare_acl_entries(const void *a, const void *b) {
    const acl_entry_t *x = a;
    const acl_entry_t *y = b;
    if (x->tag != y->tag) {
        return x->tag < y->tag ? -1 : 1;
    }
    return x->id < y->id ? -1 : x->id > y->id;
}

static uint16_t ext4_acl_tag(int tag) {
    switch (tag) {
    case ARCHIVE_ENTRY_ACL_USER_OBJ: return EXT4_ACL_USER_OBJ;
    case ARCHIVE_ENTRY_ACL_USER: return EXT4_ACL_USER;
    case ARCHIVE_ENTRY_ACL_GROUP_OBJ: return EXT4_ACL_GROUP_OBJ;
    case ARCHIVE_ENTRY_ACL_GROUP: return EXT4_ACL_GROUP;
    case ARCHIVE_ENTRY_ACL_MASK: return EXT4_ACL_MASK;
    }
    return EXT4_ACL_OTHER;
}

static void capture_acl(struct archive_entry *entry, vfs_node_t *node, int type, uint8_t index) {
    int count = archive_entry_acl_reset(entry, type);
    if (count == 0) {
        return;
    }
    acl_entry_t *entries = malloc((size_t)count * sizeof(*entries));
    int n = 0;
    int entry_type;
    int permset;
    int tag;
    int qual;
    const char *name;
    while (n < count && archive_entry_acl_next(entry, type, &entry_type, &permset, &tag, &qual, &name) == ARCHIVE_OK) {
        entries[n++] = (acl_entry_t){.tag = ext4_acl_tag(tag), .perm = (uint16_t)(permset & 7), .id = (uint32_t)qual};
    }
    qsort(entries, (size_t)n, sizeof(*entries), compare_acl_entries);
    uint8_t *value = malloc(4 + (size_t)n * 8);
    put_le32(value, EXT4_ACL_VERSION);
    size_t len = 4;
    for (int i = 0; i < n; i++) {
        put_le16(value + len, entries[i].tag);
        put_le16(value + len + 2, entries[i].perm);
        len += 4;
        if (entries[i].tag == EXT4_ACL_USER || entries[i].tag == EXT4_ACL_GROUP) {
            put_le32(value + len, entries[i].id);
            len += 4;
        }
        if (entries[i].tag == EXT4_ACL_MASK && index == EXT4_XATTR_INDEX_POSIX_ACL_ACCESS) {
            node->mode = (node->mode & ~070U) | (uint32_t)entries[i].perm << 3;
        }
    }
    add_xattr(node, index, "", 0, value, len);
    free(value);
    free(entries);
}

static void capture_xattrs(struct archive_entry *entry, vfs_node_t *node) {
    static const struct {
        const char *prefix;
        uint8_t index;
    } namespaces[] = {
        {"user.", EXT4_XATTR_INDEX_USER},
        {"trusted.", EXT4_XATTR_INDEX_TRUSTED},
        {"security.", EXT4_XATTR_INDEX_SECURITY},
    };
    free_xattrs(node);
    const char *name;
    const void *value;
    size_t size;
    archive_entry_xattr_reset(entry);
    while (archive_entry_xattr_next(entry, &name, &value, &size) == ARCHIVE_OK) {
        for (size_t i = 0; i < sizeof(namespaces) / sizeof(*namespaces); i++) {
            size_t prefix_len = strlen(namespaces[i].prefix);
            if (strncmp(name, namespaces[i].prefix, prefix_len) != 0) {
                continue;
            }
            size_t name_len = strlen(name) - prefix_len;
            if (name_len <= MAX_NAME_LEN && size <= MAX_XATTR_VALUE) {
                add_xattr(node, namespaces[i].index, name + prefix_len, name_len, value, size);
            }
        }
    }
    capture_acl(entry, node, ARCHIVE_ENTRY_ACL_TYPE_ACCESS, EXT4_XATTR_INDEX_POSIX_ACL_ACCESS);
    capture_acl(entry, node, ARCHIVE_ENTRY_ACL_TYPE_DEFAULT, EXT4_XATTR_INDEX_POSIX_ACL_DEFAULT);
}

static int archive_failure(const import_t *im) {
    set_error(im->error, "%s", archive_error_string(im->archive));
    return -EIO;
}

static int report_progress(const import_t *im, const char *path) {
    if (!im->progress.callback) {
        return 0;
    }
    bool cancel = false;
    double fraction = (double)archive_filter_bytes(im->archive, -1) / (double)im->archive_size;
    im->progress.callback(im->progress.cookie, fraction, path, &cancel);
    return cancel ? -ECANCELED : 0;
}

static int write_file_data(import_t *im, struct archive_entry *entry, vfs_node_t *node, const char *path) {
    const void *data;
    size_t size;
    la_int64_t offset;
    int r;
    while ((r = archive_read_data_block(im->archive, &data, &size, &offset)) == ARCHIVE_OK || r == ARCHIVE_WARN) {
        int rc = ext4_writer_write(im->writer, node, (uint64_t)offset, data, size);
        if (rc == 0) {
            rc = report_progress(im, path);
        }
        if (rc < 0) {
            return rc;
        }
    }
    if (r != ARCHIVE_EOF) {
        return archive_failure(im);
    }
    node->size = (uint64_t)archive_entry_size(entry);
    return ext4_writer_end_file(im->writer);
}

static int import_entry(import_t *im, struct archive_entry *entry, const char *path) {
    const char *hardlink = archive_entry_hardlink(entry);
    uint32_t mode = (uint32_t)archive_entry_mode(entry);
    vfs_node_t *parent;
    const char *name;
    size_t len;
    if (!resolve(im, path, &parent, &name, &len) || (!parent && (hardlink || !S_ISDIR(mode)))) {
        set_error(im->error, "invalid path in archive: %s", path);
        return -EINVAL;
    }
    if (hardlink) {
        vfs_node_t *target_parent;
        const char *target_name;
        size_t target_len;
        vfs_node_t *target = NULL;
        if (resolve(im, hardlink, &target_parent, &target_name, &target_len) && target_parent) {
            target = dir_find(target_parent, target_name, target_len);
        }
        if (!target || S_ISDIR(target->mode)) {
            set_error(im->error, "invalid hard link in archive: %s", path);
            return -EINVAL;
        }
        dir_set(parent, name, len, target);
        return 0;
    }

    vfs_node_t *node = im->root;
    if (parent) {
        node = dir_find(parent, name, len);
        if (!node || !S_ISDIR(node->mode) || !S_ISDIR(mode)) {
            node = node_new(im, mode);
            dir_set(parent, name, len, node);
        }
    }
    node->mode = mode;
    node->uid = (uint32_t)archive_entry_uid(entry);
    node->gid = (uint32_t)archive_entry_gid(entry);
    node->mtime = archive_entry_mtime(entry);
    node->mtime_nsec = (uint32_t)archive_entry_mtime_nsec(entry);
    capture_xattrs(entry, node);
    switch (mode & S_IFMT) {
    case S_IFREG:
        return write_file_data(im, entry, node, path);
    case S_IFLNK: {
        const char *target = archive_entry_symlink(entry);
        if (!target || !*target) {
            set_error(im->error, "invalid symlink in archive: %s", path);
            return -EINVAL;
        }
        node->symlink = strdup(target);
        break;
    }
    case S_IFCHR:
    case S_IFBLK:
        node->rdev_major = (uint32_t)archive_entry_rdevmajor(entry);
        node->rdev_minor = (uint32_t)archive_entry_rdevminor(entry);
        break;
    }
    return 0;
}

static int import_entries(import_t *im) {
    struct archive_entry *entry;
    int r;
    while ((r = archive_read_next_header(im->archive, &entry)) == ARCHIVE_OK || r == ARCHIVE_WARN) {
        const char *path = archive_entry_pathname(entry);
        int rc = report_progress(im, path);
        if (rc == 0) {
            rc = import_entry(im, entry, path);
        }
        if (rc < 0) {
            return rc;
        }
    }
    return r == ARCHIVE_EOF ? 0 : archive_failure(im);
}

bool root_import(const char *archive, const char *root, struct root_progress progress, char **error) {
    *error = NULL;
    struct stat archive_stat;
    if (stat(archive, &archive_stat) != 0) {
        set_error(error, "failed to open archive: %s", strerror(errno));
        return false;
    }
    if (mkdir(root, 0777) != 0) {
        set_error(error, "failed to create root: %s", strerror(errno));
        return false;
    }
    char disk_path[PATH_MAX];
    snprintf(disk_path, sizeof(disk_path), "%s/" ROOT_DISK_NAME, root);
    import_t im = {.archive_size = (uint64_t)archive_stat.st_size, .progress = progress, .error = error};
    int disk = open(disk_path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    int rc = disk < 0 ? -errno : ext4_writer_create(disk, &im.writer);
    if (rc == 0) {
        im.root = node_new(&im, S_IFDIR | 0755);
        im.archive = archive_read_new();
        archive_read_support_filter_gzip(im.archive);
        archive_read_support_format_tar(im.archive);
        rc = archive_read_open_filename(im.archive, archive, 65536) == ARCHIVE_OK ? import_entries(&im)
                                                                                  : archive_failure(&im);
    }
    if (rc == 0) {
        rc = ext4_writer_finish(im.writer, im.root);
    }
    if (rc == 0 && fsync(disk) != 0) {
        rc = -errno;
    }
    if (rc < 0 && rc != -ECANCELED && !*error) {
        set_error(error, "failed to write root disk: %s", strerror(-rc));
    }
    archive_read_free(im.archive);
    ext4_writer_free(im.writer);
    free_nodes(im.nodes);
    if (disk >= 0) {
        close(disk);
    }
    if (rc < 0) {
        unlink(disk_path);
        rmdir(root);
    }
    return rc == 0;
}
