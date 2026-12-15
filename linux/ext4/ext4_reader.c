#include "ext4.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum : uint32_t {
    STREAM_CHUNK = 1U << 20,

    JBD2_FEATURE_INCOMPAT_64BIT = 0x02,
    JBD2_FLAG_ESCAPE = 0x01,
    JBD2_FLAG_SAME_UUID = 0x02,
    JBD2_FLAG_LAST_TAG = 0x08,
    JBD2_HEADER_SIZE = 12,
    JBD2_REVOKE_HEADER_SIZE = 16,
    JBD2_UUID_SIZE = 16,
};

typedef struct journal_record {
    uint64_t fs_block;
    uint64_t log_block;
    uint32_t sequence;
    uint32_t order;
    bool escaped;
} journal_record_t;

struct ext4_fs {
    int fd;
    uint32_t block_size;
    uint32_t inodes_per_group;
    uint32_t inode_size;
    uint32_t desc_size;
    uint32_t journal_ino;
    bool needs_recovery;
    uint8_t *gdt;
    uint8_t *inode;
    uint8_t *stream_buf;
    journal_record_t *replay;
    size_t replay_count;
};

static size_t lower_bound(const journal_record_t *records, size_t count, uint64_t fs_block) {
    size_t lo = 0;
    size_t hi = count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (records[mid].fs_block < fs_block) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

static int ext4_pread(const ext4_fs_t *fs, void *buf, size_t len, uint64_t off) {
    uint8_t *p = buf;
    while (len > 0) {
        uint64_t block = off / fs->block_size;
        uint32_t in_block = (uint32_t)(off % fs->block_size);
        size_t index = lower_bound(fs->replay, fs->replay_count, block);
        const journal_record_t *replay = index < fs->replay_count ? &fs->replay[index] : NULL;
        bool replayed = replay && replay->fs_block == block;
        size_t chunk = len;
        uint64_t src = off;
        if (replayed) {
            chunk = fs->block_size - in_block < len ? fs->block_size - in_block : len;
            src = replay->log_block * fs->block_size + in_block;
        } else if (replay && replay->fs_block * fs->block_size - off < len) {
            chunk = (size_t)(replay->fs_block * fs->block_size - off);
        }
        if (pread(fs->fd, p, chunk, (off_t)src) < 0) {
            return -errno;
        }
        if (replayed && replay->escaped && in_block < 4) {
            uint8_t magic[4];
            put_be32(magic, JBD2_MAGIC);
            memcpy(p, magic + in_block, 4 - in_block < chunk ? 4 - in_block : chunk);
        }
        p += chunk;
        off += chunk;
        len -= chunk;
    }
    return 0;
}

static int ext4_load(ext4_fs_t *fs) {
    uint8_t sb[1024];
    int rc = ext4_pread(fs, sb, sizeof(sb), 1024);
    if (rc < 0) {
        return rc;
    }
    fs->block_size = 1024U << get_le32(sb + 0x18);
    fs->inodes_per_group = get_le32(sb + 0x28);
    fs->inode_size = get_le16(sb + 0x58);
    fs->desc_size = get_le16(sb + 0xFE);
    fs->journal_ino = get_le32(sb + 0xE0);
    fs->needs_recovery = get_le32(sb + 0x60) & EXT4_FEATURE_INCOMPAT_RECOVER;
    uint64_t blocks = get_le32(sb + 0x04) | (uint64_t)get_le32(sb + 0x150) << 32;
    uint32_t blocks_per_group = get_le32(sb + 0x20);
    size_t gdt_size = (size_t)((blocks + blocks_per_group - 1) / blocks_per_group) * fs->desc_size;
    free(fs->gdt);
    fs->gdt = malloc(gdt_size);
    return ext4_pread(fs, fs->gdt, gdt_size, fs->block_size);
}

static int ext4_read_inode(const ext4_fs_t *fs, uint32_t ino, uint8_t *buf) {
    const uint8_t *desc = fs->gdt + (size_t)((ino - 1) / fs->inodes_per_group) * fs->desc_size;
    uint64_t table = get_le32(desc + 0x08) | (uint64_t)get_le32(desc + 0x28) << 32;
    uint64_t index = (ino - 1) % fs->inodes_per_group;
    return ext4_pread(fs, buf, fs->inode_size, table * fs->block_size + index * fs->inode_size);
}

static uint64_t inode_file_size(const uint8_t *inode) {
    return get_le32(inode + 0x04) | (uint64_t)get_le32(inode + 0x6C) << 32;
}

typedef int (*extent_fn)(void *ctx, uint64_t logical, uint64_t physical, uint32_t length, bool unwritten);

static int walk_extents(const ext4_fs_t *fs, const uint8_t *node, extent_fn fn, void *ctx) {
    uint16_t entries = get_le16(node + 2);
    uint16_t depth = get_le16(node + 6);
    const uint8_t *entry = node + 12;
    int rc = 0;
    if (depth == 0) {
        for (uint16_t i = 0; i < entries && rc == 0; i++, entry += 12) {
            uint16_t length = get_le16(entry + 4);
            bool unwritten = length > EXT4_EXTENT_INIT_MAX_LEN;
            rc = fn(ctx, get_le32(entry), get_le32(entry + 8) | (uint64_t)get_le16(entry + 6) << 32,
                    unwritten ? length - EXT4_EXTENT_INIT_MAX_LEN : length, unwritten);
        }
        return rc;
    }
    uint8_t *child = malloc(fs->block_size);
    for (uint16_t i = 0; i < entries && rc == 0; i++, entry += 12) {
        uint64_t block = get_le32(entry + 4) | (uint64_t)get_le16(entry + 8) << 32;
        rc = ext4_pread(fs, child, fs->block_size, block * fs->block_size);
        if (rc == 0) {
            rc = walk_extents(fs, child, fn, ctx);
        }
    }
    free(child);
    return rc;
}

typedef struct journal {
    const ext4_fs_t *fs;
    uint64_t *log_map;
    uint32_t first;
    uint32_t last;
    bool wide;
    journal_record_t *blocks;
    size_t block_count;
    size_t block_cap;
    journal_record_t *revokes;
    size_t revoke_count;
    size_t revoke_cap;
} journal_t;

static int map_journal_extent(void *ctx, uint64_t logical, uint64_t physical, uint32_t length,
                              [[maybe_unused]] bool unwritten) {
    journal_t *j = ctx;
    for (uint32_t i = 0; i < length; i++) {
        j->log_map[logical + i] = physical + i;
    }
    return 0;
}

static int journal_read(const journal_t *j, uint32_t log_block, uint8_t *buf) {
    return ext4_pread(j->fs, buf, j->fs->block_size, j->log_map[log_block] * j->fs->block_size);
}

static uint32_t journal_next(const journal_t *j, uint32_t log_block) {
    return log_block + 1 < j->last ? log_block + 1 : j->first;
}

static void journal_push(journal_record_t **records, size_t *count, size_t *cap, journal_record_t record) {
    if (*count == *cap) {
        *cap = *cap ? *cap * 2 : 256;
        *records = realloc(*records, *cap * sizeof(**records));
    }
    record.order = (uint32_t)*count;
    (*records)[(*count)++] = record;
}

static int journal_scan(journal_t *j, uint32_t sequence, uint32_t block) {
    uint32_t block_size = j->fs->block_size;
    size_t tag_size = j->wide ? 12 : 8;
    size_t revoke_size = j->wide ? 8 : 4;
    uint8_t *buf = malloc(block_size);
    size_t committed_blocks = 0;
    size_t committed_revokes = 0;
    int rc;
    while ((rc = journal_read(j, block, buf)) == 0 && get_be32(buf) == JBD2_MAGIC && get_be32(buf + 8) == sequence) {
        block = journal_next(j, block);
        switch (get_be32(buf + 4)) {
        case JBD2_DESCRIPTOR_BLOCK:
            for (size_t off = JBD2_HEADER_SIZE; off + tag_size <= block_size;) {
                const uint8_t *tag = buf + off;
                uint16_t flags = get_be16(tag + 6);
                journal_push(&j->blocks, &j->block_count, &j->block_cap, (journal_record_t){
                    .fs_block = get_be32(tag) | (j->wide ? (uint64_t)get_be32(tag + 8) << 32 : 0),
                    .log_block = j->log_map[block],
                    .sequence = sequence,
                    .escaped = flags & JBD2_FLAG_ESCAPE,
                });
                block = journal_next(j, block);
                if (flags & JBD2_FLAG_LAST_TAG) {
                    break;
                }
                off += tag_size + (flags & JBD2_FLAG_SAME_UUID ? 0 : JBD2_UUID_SIZE);
            }
            break;
        case JBD2_COMMIT_BLOCK:
            committed_blocks = j->block_count;
            committed_revokes = j->revoke_count;
            sequence++;
            break;
        case JBD2_REVOKE_BLOCK: {
            uint32_t used = get_be32(buf + JBD2_HEADER_SIZE);
            for (size_t off = JBD2_REVOKE_HEADER_SIZE; off + revoke_size <= used; off += revoke_size) {
                journal_push(&j->revokes, &j->revoke_count, &j->revoke_cap, (journal_record_t){
                    .fs_block = j->wide ? get_be64(buf + off) : get_be32(buf + off),
                    .sequence = sequence,
                });
            }
            break;
        }
        }
    }
    free(buf);
    j->block_count = committed_blocks;
    j->revoke_count = committed_revokes;
    return rc;
}

static int compare_records(const void *a, const void *b) {
    const journal_record_t *x = a;
    const journal_record_t *y = b;
    if (x->fs_block != y->fs_block) {
        return x->fs_block < y->fs_block ? -1 : 1;
    }
    return x->order < y->order ? -1 : x->order > y->order;
}

static bool journal_revoked(const journal_t *j, const journal_record_t *block) {
    for (size_t i = lower_bound(j->revokes, j->revoke_count, block->fs_block);
         i < j->revoke_count && j->revokes[i].fs_block == block->fs_block; i++) {
        if ((int32_t)(j->revokes[i].sequence - block->sequence) >= 0) {
            return true;
        }
    }
    return false;
}

static void journal_build_replay(ext4_fs_t *fs, journal_t *j) {
    qsort(j->revokes, j->revoke_count, sizeof(*j->revokes), compare_records);
    size_t live = 0;
    for (size_t i = 0; i < j->block_count; i++) {
        if (!journal_revoked(j, &j->blocks[i])) {
            j->blocks[live++] = j->blocks[i];
        }
    }
    qsort(j->blocks, live, sizeof(*j->blocks), compare_records);
    size_t count = 0;
    for (size_t i = 0; i < live; i++) {
        if (i + 1 == live || j->blocks[i + 1].fs_block != j->blocks[i].fs_block) {
            j->blocks[count++] = j->blocks[i];
        }
    }
    fs->replay = j->blocks;
    fs->replay_count = count;
    j->blocks = NULL;
}

static int journal_replay(ext4_fs_t *fs) {
    int rc = ext4_read_inode(fs, fs->journal_ino, fs->inode);
    if (rc < 0) {
        return rc;
    }
    journal_t j = {
        .fs = fs,
        .log_map = malloc(inode_file_size(fs->inode) / fs->block_size * sizeof(*j.log_map)),
    };
    uint8_t *sb = malloc(fs->block_size);
    rc = walk_extents(fs, fs->inode + 0x28, map_journal_extent, &j);
    if (rc == 0) {
        rc = journal_read(&j, 0, sb);
    }
    if (rc == 0 && get_be32(sb + 0x1C) != 0) {
        j.last = get_be32(sb + 0x10);
        j.first = get_be32(sb + 0x14);
        j.wide = get_be32(sb + 0x28) & JBD2_FEATURE_INCOMPAT_64BIT;
        rc = journal_scan(&j, get_be32(sb + 0x18), get_be32(sb + 0x1C));
        if (rc == 0) {
            journal_build_replay(fs, &j);
        }
    }
    free(sb);
    free(j.log_map);
    free(j.blocks);
    free(j.revokes);
    return rc;
}

int ext4_fs_open(int fd, ext4_fs_t **fs_out) {
    ext4_fs_t *fs = calloc(1, sizeof(*fs));
    fs->fd = fd;
    fs->stream_buf = malloc(STREAM_CHUNK);
    int rc = ext4_load(fs);
    if (rc == 0) {
        fs->inode = malloc(fs->inode_size);
        if (fs->needs_recovery) {
            rc = journal_replay(fs);
            if (rc == 0) {
                rc = ext4_load(fs);
            }
        }
    }
    if (rc < 0) {
        ext4_fs_close(fs);
        return rc;
    }
    *fs_out = fs;
    return 0;
}

void ext4_fs_close(ext4_fs_t *fs) {
    if (!fs) {
        return;
    }
    free(fs->gdt);
    free(fs->inode);
    free(fs->stream_buf);
    free(fs->replay);
    free(fs);
}

typedef struct stream {
    const ext4_fs_t *fs;
    uint64_t pos;
    uint64_t end;
    ext4_data_cb cb;
    void *ctx;
} stream_t;

static int stream_zeros(stream_t *s, uint64_t end) {
    memset(s->fs->stream_buf, 0, end - s->pos < STREAM_CHUNK ? (size_t)(end - s->pos) : STREAM_CHUNK);
    int rc = 0;
    while (rc == 0 && s->pos < end) {
        size_t n = end - s->pos < STREAM_CHUNK ? (size_t)(end - s->pos) : STREAM_CHUNK;
        rc = s->cb(s->ctx, s->fs->stream_buf, n);
        s->pos += n;
    }
    return rc;
}

static int stream_extent(void *ctx, uint64_t logical, uint64_t physical, uint32_t length, bool unwritten) {
    stream_t *s = ctx;
    const ext4_fs_t *fs = s->fs;
    uint64_t start = logical * fs->block_size;
    if (start >= s->end) {
        return 1;
    }
    uint64_t end = start + (uint64_t)length * fs->block_size;
    if (end > s->end) {
        end = s->end;
    }
    int rc = stream_zeros(s, unwritten ? end : start);
    while (rc == 0 && s->pos < end) {
        size_t n = end - s->pos < STREAM_CHUNK ? (size_t)(end - s->pos) : STREAM_CHUNK;
        rc = ext4_pread(fs, fs->stream_buf, n, physical * fs->block_size + (s->pos - start));
        if (rc == 0) {
            rc = s->cb(s->ctx, fs->stream_buf, n);
        }
        s->pos += n;
    }
    return rc;
}

static int stream_inode(const ext4_fs_t *fs, const uint8_t *inode, ext4_data_cb cb, void *ctx) {
    stream_t s = {.fs = fs, .end = inode_file_size(inode), .cb = cb, .ctx = ctx};
    int rc = walk_extents(fs, inode + 0x28, stream_extent, &s);
    return rc < 0 ? rc : stream_zeros(&s, s.end);
}

int ext4_fs_stream(ext4_fs_t *fs, const ext4_entry_t *entry, ext4_data_cb cb, void *ctx) {
    int rc = ext4_read_inode(fs, entry->ino, fs->inode);
    return rc < 0 ? rc : stream_inode(fs, fs->inode, cb, ctx);
}

typedef struct data_map {
    uint32_t block_size;
    uint64_t size;
    ext4_extent_cb cb;
    void *ctx;
} data_map_t;

static int map_extent(void *ctx, uint64_t logical, [[maybe_unused]] uint64_t physical, uint32_t length,
                      bool unwritten) {
    data_map_t *m = ctx;
    uint64_t start = logical * m->block_size;
    if (start >= m->size) {
        return 1;
    }
    uint64_t end = start + (uint64_t)length * m->block_size;
    if (!unwritten) {
        m->cb(m->ctx, start, (end < m->size ? end : m->size) - start);
    }
    return 0;
}

int ext4_fs_map(ext4_fs_t *fs, const ext4_entry_t *entry, ext4_extent_cb cb, void *ctx) {
    int rc = ext4_read_inode(fs, entry->ino, fs->inode);
    if (rc < 0) {
        return rc;
    }
    data_map_t m = {.block_size = fs->block_size, .size = entry->size, .cb = cb, .ctx = ctx};
    rc = walk_extents(fs, fs->inode + 0x28, map_extent, &m);
    return rc < 0 ? rc : 0;
}

typedef struct xattr_list {
    ext4_xattr_t *items;
    size_t count;
    size_t cap;
} xattr_list_t;

static const char *xattr_prefix(uint8_t index) {
    switch (index) {
    case EXT4_XATTR_INDEX_USER: return "user.";
    case EXT4_XATTR_INDEX_POSIX_ACL_ACCESS: return "system.posix_acl_access";
    case EXT4_XATTR_INDEX_POSIX_ACL_DEFAULT: return "system.posix_acl_default";
    case EXT4_XATTR_INDEX_TRUSTED: return "trusted.";
    case EXT4_XATTR_INDEX_SECURITY: return "security.";
    }
    return NULL;
}

static void parse_xattrs(const uint8_t *values, const uint8_t *entry, xattr_list_t *l) {
    for (; get_le32(entry) != 0; entry += (EXT4_XATTR_ENTRY_SIZE + entry[0] + 3) & ~3U) {
        const char *prefix = xattr_prefix(entry[1]);
        if (!prefix) {
            continue;
        }
        size_t prefix_len = strlen(prefix);
        uint8_t name_len = entry[0];
        uint32_t size = get_le32(entry + 8);
        char *blob = malloc(prefix_len + name_len + 1 + size);
        memcpy(blob, prefix, prefix_len);
        memcpy(blob + prefix_len, entry + EXT4_XATTR_ENTRY_SIZE, name_len);
        blob[prefix_len + name_len] = '\0';
        memcpy(blob + prefix_len + name_len + 1, values + get_le16(entry + 2), size);
        if (l->count == l->cap) {
            l->cap = l->cap ? l->cap * 2 : 4;
            l->items = realloc(l->items, l->cap * sizeof(*l->items));
        }
        l->items[l->count++] = (ext4_xattr_t){.name = blob, .value = blob + prefix_len + name_len + 1, .size = size};
    }
}

static int read_xattrs(const ext4_fs_t *fs, const uint8_t *inode, xattr_list_t *l) {
    const uint8_t *ibody = inode + EXT4_GOOD_OLD_INODE_SIZE + get_le16(inode + 0x80);
    if (get_le32(ibody) == EXT4_XATTR_MAGIC) {
        parse_xattrs(ibody + 4, ibody + 4, l);
    }
    uint64_t block = get_le32(inode + 0x68) | (uint64_t)get_le16(inode + 0x76) << 32;
    if (block == 0) {
        return 0;
    }
    uint8_t *buf = malloc(fs->block_size);
    int rc = ext4_pread(fs, buf, fs->block_size, block * fs->block_size);
    if (rc == 0) {
        parse_xattrs(buf, buf + EXT4_XATTR_BLOCK_HEADER_SIZE, l);
    }
    free(buf);
    return rc;
}

typedef struct buffer {
    uint8_t *data;
    size_t len;
} buffer_t;

static int buffer_append(void *ctx, const void *data, size_t len) {
    buffer_t *b = ctx;
    memcpy(b->data + b->len, data, len);
    b->len += len;
    return 0;
}

static int read_symlink(const ext4_fs_t *fs, const uint8_t *inode, char **target) {
    uint64_t size = inode_file_size(inode);
    buffer_t b = {.data = malloc(size + 1)};
    int rc = 0;
    if (get_le32(inode + 0x20) & EXT4_EXTENTS_FL) {
        rc = stream_inode(fs, inode, buffer_append, &b);
    } else {
        memcpy(b.data, inode + 0x28, size);
    }
    b.data[size] = '\0';
    *target = (char *)b.data;
    return rc;
}

static void decode_rdev(const uint8_t *iblock, ext4_entry_t *entry) {
    uint32_t old_dev = get_le32(iblock);
    uint32_t new_dev = get_le32(iblock + 4);
    if (old_dev != 0) {
        entry->rdev_major = (old_dev >> 8) & 0xFFU;
        entry->rdev_minor = old_dev & 0xFFU;
    } else {
        entry->rdev_major = (new_dev >> 8) & 0xFFFU;
        entry->rdev_minor = (new_dev & 0xFFU) | ((new_dev >> 12) & 0xFFF00U);
    }
}

typedef struct dir_listing {
    const char *parent;
    struct dir_item {
        uint32_t ino;
        char *path;
    } *items;
    size_t count;
    size_t cap;
} dir_listing_t;

static int list_dir_chunk(void *ctx, const void *data, size_t len) {
    dir_listing_t *d = ctx;
    for (const uint8_t *p = data, *end = p + len; p < end; p += get_le16(p + 4)) {
        uint32_t ino = get_le32(p);
        uint8_t name_len = p[6];
        const char *name = (const char *)p + 8;
        if (ino == 0 || (name[0] == '.' && (name_len == 1 || (name_len == 2 && name[1] == '.')))) {
            continue;
        }
        if (d->count == d->cap) {
            d->cap = d->cap ? d->cap * 2 : 32;
            d->items = realloc(d->items, d->cap * sizeof(*d->items));
        }
        struct dir_item *item = &d->items[d->count++];
        item->ino = ino;
        asprintf(&item->path, "%s%s%.*s", d->parent, d->parent[0] ? "/" : "", (int)name_len, name);
    }
    return 0;
}

static int visit(ext4_fs_t *fs, uint32_t ino, const char *path, ext4_walk_cb cb, void *ctx);

static int visit_children(ext4_fs_t *fs, uint32_t ino, const char *path, ext4_walk_cb cb, void *ctx) {
    dir_listing_t listing = {.parent = strcmp(path, ".") == 0 ? "" : path};
    int rc = ext4_read_inode(fs, ino, fs->inode);
    if (rc == 0) {
        rc = stream_inode(fs, fs->inode, list_dir_chunk, &listing);
    }
    for (size_t i = 0; i < listing.count && rc == 0; i++) {
        rc = visit(fs, listing.items[i].ino, listing.items[i].path, cb, ctx);
    }
    for (size_t i = 0; i < listing.count; i++) {
        free(listing.items[i].path);
    }
    free(listing.items);
    return rc;
}

static int visit(ext4_fs_t *fs, uint32_t ino, const char *path, ext4_walk_cb cb, void *ctx) {
    int rc = ext4_read_inode(fs, ino, fs->inode);
    if (rc < 0) {
        return rc;
    }
    const uint8_t *inode = fs->inode;
    uint32_t mtime_extra = get_le32(inode + 0x88);
    ext4_entry_t entry = {
        .ino = ino,
        .mode = get_le16(inode + 0x00),
        .uid = get_le16(inode + 0x02) | (uint32_t)get_le16(inode + 0x78) << 16,
        .gid = get_le16(inode + 0x18) | (uint32_t)get_le16(inode + 0x7A) << 16,
        .nlink = get_le16(inode + 0x1A),
        .size = inode_file_size(inode),
        .mtime = (int32_t)get_le32(inode + 0x10) + ((int64_t)(mtime_extra & 3) << 32),
        .mtime_nsec = mtime_extra >> 2,
    };
    if (S_ISCHR(entry.mode) || S_ISBLK(entry.mode)) {
        decode_rdev(inode + 0x28, &entry);
    }
    xattr_list_t xattrs = {0};
    char *symlink = NULL;
    rc = read_xattrs(fs, inode, &xattrs);
    if (rc == 0 && S_ISLNK(entry.mode)) {
        rc = read_symlink(fs, inode, &symlink);
    }
    if (rc == 0) {
        entry.symlink = symlink;
        entry.xattrs = xattrs.items;
        entry.xattr_count = xattrs.count;
        rc = cb(ctx, path, &entry);
    }
    free(symlink);
    for (size_t i = 0; i < xattrs.count; i++) {
        free((void *)xattrs.items[i].name);
    }
    free(xattrs.items);
    if (rc == 0 && S_ISDIR(entry.mode)) {
        rc = visit_children(fs, ino, path, cb, ctx);
    }
    return rc;
}

int ext4_fs_walk(ext4_fs_t *fs, ext4_walk_cb cb, void *ctx) {
    return visit(fs, EXT4_ROOT_INO, ".", cb, ctx);
}
