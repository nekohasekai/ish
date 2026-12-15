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
#include <unistd.h>

typedef struct link_map {
    struct link {
        uint32_t ino;
        char *path;
    } *slots;
    size_t cap;
    size_t count;
} link_map_t;

static struct link *link_slot(struct link *slots, size_t cap, uint32_t ino) {
    size_t pos = (ino * 2654435761U) & (cap - 1);
    while (slots[pos].ino != 0 && slots[pos].ino != ino) {
        pos = (pos + 1) & (cap - 1);
    }
    return &slots[pos];
}

static struct link *link_find(link_map_t *m, uint32_t ino, bool *found) {
    if ((m->count + 1) * 2 > m->cap) {
        size_t cap = m->cap ? m->cap * 2 : 256;
        struct link *slots = calloc(cap, sizeof(*slots));
        for (size_t i = 0; i < m->cap; i++) {
            if (m->slots[i].ino != 0) {
                *link_slot(slots, cap, m->slots[i].ino) = m->slots[i];
            }
        }
        free(m->slots);
        m->slots = slots;
        m->cap = cap;
    }
    struct link *link = link_slot(m->slots, m->cap, ino);
    *found = link->ino != 0;
    if (!*found) {
        link->ino = ino;
        m->count++;
    }
    return link;
}

static void link_map_free(link_map_t *m) {
    for (size_t i = 0; i < m->cap; i++) {
        free(m->slots[i].path);
    }
    free(m->slots);
    *m = (link_map_t){0};
}

typedef struct export {
    struct archive *archive;
    ext4_fs_t *fs;
    link_map_t links;
    uint64_t total;
    uint64_t done;
    struct root_progress progress;
    const char *path;
    bool archive_failed;
} export_t;

static int report_progress(const export_t *ex) {
    if (!ex->progress.callback) {
        return 0;
    }
    bool cancel = false;
    ex->progress.callback(ex->progress.cookie, (double)ex->done / (double)ex->total, ex->path, &cancel);
    return cancel ? -ECANCELED : 0;
}

static int count_entry(void *ctx, const char *path, const ext4_entry_t *entry) {
    export_t *ex = ctx;
    ex->path = path;
    if (!S_ISSOCK(entry->mode)) {
        ex->total += 512;
    }
    if (S_ISREG(entry->mode)) {
        bool found = false;
        if (entry->nlink > 1) {
            link_find(&ex->links, entry->ino, &found);
        }
        if (!found) {
            ex->total += entry->size;
        }
    }
    return report_progress(ex);
}

static int write_chunk(void *ctx, const void *data, size_t length) {
    export_t *ex = ctx;
    if (archive_write_data(ex->archive, data, length) < 0) {
        ex->archive_failed = true;
        return -EIO;
    }
    ex->done += length;
    return report_progress(ex);
}

typedef struct data_ranges {
    struct archive_entry *entry;
    uint64_t bytes;
} data_ranges_t;

static void add_data_range(void *ctx, uint64_t offset, uint64_t length) {
    data_ranges_t *ranges = ctx;
    archive_entry_sparse_add_entry(ranges->entry, (la_int64_t)offset, (la_int64_t)length);
    ranges->bytes += length;
}

static int archive_acl_tag(uint16_t tag) {
    switch (tag) {
    case EXT4_ACL_USER_OBJ: return ARCHIVE_ENTRY_ACL_USER_OBJ;
    case EXT4_ACL_USER: return ARCHIVE_ENTRY_ACL_USER;
    case EXT4_ACL_GROUP_OBJ: return ARCHIVE_ENTRY_ACL_GROUP_OBJ;
    case EXT4_ACL_GROUP: return ARCHIVE_ENTRY_ACL_GROUP;
    case EXT4_ACL_MASK: return ARCHIVE_ENTRY_ACL_MASK;
    }
    return ARCHIVE_ENTRY_ACL_OTHER;
}

static void add_acl(struct archive_entry *entry, int type, const ext4_xattr_t *xattr) {
    const uint8_t *value = xattr->value;
    for (size_t off = 4; off < xattr->size;) {
        uint16_t tag = get_le16(value + off);
        uint16_t perm = get_le16(value + off + 2);
        int qual = -1;
        off += 4;
        if (tag == EXT4_ACL_USER || tag == EXT4_ACL_GROUP) {
            qual = (int)get_le32(value + off);
            off += 4;
        }
        archive_entry_acl_add_entry(entry, type, perm & 7, archive_acl_tag(tag), qual, NULL);
    }
}

static int export_entry(void *ctx, const char *path, const ext4_entry_t *e) {
    export_t *ex = ctx;
    ex->path = path;
    if (S_ISSOCK(e->mode)) {
        return 0;
    }
    struct archive_entry *entry = archive_entry_new();
    archive_entry_set_pathname(entry, path);
    archive_entry_set_mode(entry, (mode_t)e->mode);
    archive_entry_set_uid(entry, e->uid);
    archive_entry_set_gid(entry, e->gid);
    archive_entry_set_mtime(entry, (time_t)e->mtime, (long)e->mtime_nsec);
    for (size_t i = 0; i < e->xattr_count; i++) {
        const ext4_xattr_t *xattr = &e->xattrs[i];
        if (strcmp(xattr->name, "system.posix_acl_access") == 0) {
            add_acl(entry, ARCHIVE_ENTRY_ACL_TYPE_ACCESS, xattr);
        } else if (strcmp(xattr->name, "system.posix_acl_default") == 0) {
            add_acl(entry, ARCHIVE_ENTRY_ACL_TYPE_DEFAULT, xattr);
        } else {
            archive_entry_xattr_add_entry(entry, xattr->name, xattr->value, xattr->size);
        }
    }

    const char *hardlink = NULL;
    if (!S_ISDIR(e->mode) && e->nlink > 1) {
        bool found;
        struct link *link = link_find(&ex->links, e->ino, &found);
        if (found) {
            hardlink = link->path;
        } else {
            link->path = strdup(path);
        }
    }
    int rc = 0;
    if (hardlink) {
        archive_entry_set_hardlink(entry, hardlink);
    } else if (S_ISREG(e->mode)) {
        archive_entry_set_size(entry, (la_int64_t)e->size);
        data_ranges_t ranges = {.entry = entry};
        rc = ext4_fs_map(ex->fs, e, add_data_range, &ranges);
        if (ranges.bytes == e->size) {
            archive_entry_sparse_clear(entry);
        } else if (ranges.bytes == 0) {
            archive_entry_sparse_add_entry(entry, (la_int64_t)e->size, 0);
        }
    } else if (S_ISLNK(e->mode)) {
        archive_entry_set_symlink(entry, e->symlink);
    } else if (S_ISCHR(e->mode) || S_ISBLK(e->mode)) {
        archive_entry_set_rdevmajor(entry, (dev_t)e->rdev_major);
        archive_entry_set_rdevminor(entry, (dev_t)e->rdev_minor);
    }
    if (rc == 0 && archive_write_header(ex->archive, entry) < ARCHIVE_WARN) {
        ex->archive_failed = true;
        rc = -EIO;
    }
    archive_entry_free(entry);
    if (rc == 0 && !hardlink && S_ISREG(e->mode)) {
        rc = ext4_fs_stream(ex->fs, e, write_chunk, ex);
    }
    if (rc == 0) {
        ex->done += 512;
        rc = report_progress(ex);
    }
    return rc;
}

bool root_export(const char *root, const char *archive, struct root_progress progress, char **error) {
    *error = NULL;
    char disk_path[PATH_MAX];
    snprintf(disk_path, sizeof(disk_path), "%s/" ROOT_DISK_NAME, root);
    int disk = open(disk_path, O_RDONLY | O_CLOEXEC);
    export_t ex = {.progress = progress, .path = ""};
    int rc = disk < 0 ? -errno : ext4_fs_open(disk, &ex.fs);
    if (rc == 0 && progress.callback) {
        rc = ext4_fs_walk(ex.fs, count_entry, &ex);
        link_map_free(&ex.links);
    }
    if (rc == 0) {
        ex.archive = archive_write_new();
        archive_write_add_filter_gzip(ex.archive);
        archive_write_set_format_pax_restricted(ex.archive);
        archive_write_set_format_option(ex.archive, "pax", "hdrcharset", "BINARY");
        if (archive_write_open_filename(ex.archive, archive) != ARCHIVE_OK) {
            ex.archive_failed = true;
            rc = -EIO;
        }
    }
    if (rc == 0) {
        rc = ext4_fs_walk(ex.fs, export_entry, &ex);
        if (rc < 0) {
            archive_write_fail(ex.archive);
        } else if (archive_write_close(ex.archive) != ARCHIVE_OK) {
            ex.archive_failed = true;
            rc = -EIO;
        }
        if (rc < 0) {
            unlink(archive);
        }
    }
    if (rc < 0 && rc != -ECANCELED) {
        set_error(error, "failed to export root: %s",
                  ex.archive_failed ? archive_error_string(ex.archive) : strerror(-rc));
    }
    archive_write_free(ex.archive);
    link_map_free(&ex.links);
    ext4_fs_close(ex.fs);
    if (disk >= 0) {
        close(disk);
    }
    return rc == 0;
}
