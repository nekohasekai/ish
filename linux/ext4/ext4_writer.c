#include "ext4.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum : uint32_t {
    BLOCK_SIZE = 4096,
    BLOCKS_PER_GROUP = BLOCK_SIZE * 8,
    GROUPS = 512,
    TOTAL_BLOCKS = GROUPS * BLOCKS_PER_GROUP,
    INODES_PER_GROUP = 8192,
    INODE_SIZE = 256,
    INODE_EXTRA_ISIZE = 32,
    INODE_TABLE_BLOCKS = INODES_PER_GROUP * INODE_SIZE / BLOCK_SIZE,
    DESC_SIZE = 64,
    GDT_BLOCKS = GROUPS * DESC_SIZE / BLOCK_SIZE,
    LOG_GROUPS_PER_FLEX = 4,
    GROUPS_PER_FLEX = 1U << LOG_GROUPS_PER_FLEX,
    FLEX_METADATA_BLOCKS = GROUPS_PER_FLEX * (2 + INODE_TABLE_BLOCKS),
    JOURNAL_START = 1 + GDT_BLOCKS + FLEX_METADATA_BLOCKS,
    JOURNAL_BLOCKS = 16384,

    JOURNAL_INO = 8,
    FIRST_INO = 11,
    EXT4_LINK_MAX = 65000,

    EXTENTS_IN_INODE = 4,
    EXTENTS_PER_BLOCK = (BLOCK_SIZE - 12) / 12,
    XATTR_IBODY_OFFSET = EXT4_GOOD_OLD_INODE_SIZE + INODE_EXTRA_ISIZE,
    XATTR_IBODY_SPACE = INODE_SIZE - XATTR_IBODY_OFFSET - 4,

    DEFM_XATTR_USER = 0x0004,
    DEFM_ACL = 0x0008,
    FLAGS_UNSIGNED_HASH = 0x0002,
    HASH_HALF_MD4 = 1,
    HTREE_EOF_32BIT = 0x7FFFFFFF,
    DX_ROOT_INFO = 24,
    DX_ROOT_INFO_LENGTH = 8,
    DX_ROOT_ENTRIES = DX_ROOT_INFO + DX_ROOT_INFO_LENGTH,
    DX_NODE_ENTRIES = 8,
    DX_ROOT_LIMIT = (BLOCK_SIZE - DX_ROOT_ENTRIES) / 8,
    DX_NODE_LIMIT = (BLOCK_SIZE - DX_NODE_ENTRIES) / 8,
    JNL_BACKUP_BLOCKS = 1,

    STAGE_SIZE = 1U << 20,
    HOLE_MIN_BLOCKS = 16,
};

enum : uint8_t {
    FT_REG = 1,
    FT_DIR = 2,
    FT_CHR = 3,
    FT_BLK = 4,
    FT_FIFO = 5,
    FT_SOCK = 6,
    FT_SYMLINK = 7,
};

typedef struct block_range {
    uint64_t start;
    uint64_t end;
} block_range_t;

struct ext4_writer {
    int fd;
    int64_t now;
    uint8_t uuid[16];
    uint8_t hash_seed[16];

    block_range_t reserved[GROUPS + GROUPS / GROUPS_PER_FLEX + 1];
    size_t reserved_count;
    size_t reserved_next;
    uint64_t cursor;

    vfs_node_t *file;
    uint64_t file_pos;
    uint64_t stage_block;
    size_t stage_len;
    uint8_t stage[STAGE_SIZE];

    vfs_node_t **nodes;
    size_t node_count;
    struct {
        uint32_t free_blocks;
        uint32_t free_inodes;
        uint32_t dirs;
    } groups[GROUPS];
};

static inline size_t align4(size_t v) {
    return (v + 3U) & ~(size_t)3U;
}

static int write_blocks(const ext4_writer_t *w, uint64_t block, const void *data, size_t len) {
    const uint8_t *p = data;
    off_t off = (off_t)(block * BLOCK_SIZE);
    while (len > 0) {
        ssize_t n = pwrite(w->fd, p, len, off);
        if (n < 0) {
            return -errno;
        }
        p += n;
        len -= (size_t)n;
        off += n;
    }
    return 0;
}

static bool is_power_of(uint32_t n, uint32_t base) {
    while (n % base == 0) {
        n /= base;
    }
    return n == 1;
}

static bool group_has_super(uint32_t group) {
    return group <= 1 || (group % 2 == 1 && (is_power_of(group, 3) || is_power_of(group, 5) || is_power_of(group, 7)));
}

static uint64_t flex_metadata(uint32_t group) {
    uint32_t first = group - group % GROUPS_PER_FLEX;
    return (uint64_t)first * BLOCKS_PER_GROUP + (group_has_super(first) ? 1 + GDT_BLOCKS : 0);
}

static uint64_t block_bitmap(uint32_t group) {
    return flex_metadata(group) + group % GROUPS_PER_FLEX;
}

static uint64_t inode_bitmap(uint32_t group) {
    return flex_metadata(group) + GROUPS_PER_FLEX + group % GROUPS_PER_FLEX;
}

static uint64_t inode_table(uint32_t group) {
    return flex_metadata(group) + 2 * GROUPS_PER_FLEX + (uint64_t)(group % GROUPS_PER_FLEX) * INODE_TABLE_BLOCKS;
}

static void reserve(ext4_writer_t *w, uint64_t start, uint64_t length) {
    w->reserved[w->reserved_count++] = (block_range_t){.start = start, .end = start + length};
}

int ext4_writer_create(int fd, ext4_writer_t **writer) {
    if (ftruncate(fd, (off_t)TOTAL_BLOCKS * BLOCK_SIZE) != 0) {
        return -errno;
    }
    ext4_writer_t *w = calloc(1, sizeof(*w));
    w->fd = fd;
    w->now = time(NULL);
    arc4random_buf(w->uuid, sizeof(w->uuid));
    w->uuid[6] = (uint8_t)((w->uuid[6] & 0x0F) | 0x40);
    w->uuid[8] = (uint8_t)((w->uuid[8] & 0x3F) | 0x80);
    arc4random_buf(w->hash_seed, sizeof(w->hash_seed));
    for (uint32_t g = 0; g < GROUPS; g++) {
        if (group_has_super(g)) {
            reserve(w, (uint64_t)g * BLOCKS_PER_GROUP, 1 + GDT_BLOCKS);
        }
        if (g % GROUPS_PER_FLEX == 0) {
            reserve(w, flex_metadata(g), FLEX_METADATA_BLOCKS);
        }
        if (g == 0) {
            reserve(w, JOURNAL_START, JOURNAL_BLOCKS);
        }
    }
    *writer = w;
    return 0;
}

void ext4_writer_free(ext4_writer_t *w) {
    if (!w) {
        return;
    }
    free(w->nodes);
    free(w);
}

static int alloc_blocks(ext4_writer_t *w, uint64_t want, uint64_t *block, uint32_t *count) {
    while (w->reserved_next < w->reserved_count && w->reserved[w->reserved_next].start <= w->cursor) {
        if (w->cursor < w->reserved[w->reserved_next].end) {
            w->cursor = w->reserved[w->reserved_next].end;
        }
        w->reserved_next++;
    }
    if (w->cursor >= TOTAL_BLOCKS) {
        return -ENOSPC;
    }
    uint64_t limit = w->reserved_next < w->reserved_count ? w->reserved[w->reserved_next].start : TOTAL_BLOCKS;
    uint64_t n = limit - w->cursor;
    if (n > want) {
        n = want;
    }
    if (n > EXT4_EXTENT_INIT_MAX_LEN) {
        n = EXT4_EXTENT_INIT_MAX_LEN;
    }
    *block = w->cursor;
    *count = (uint32_t)n;
    w->cursor += n;
    return 0;
}

static void node_add_extent(vfs_node_t *node, uint64_t logical, uint64_t physical, uint32_t length) {
    if (node->extent_count > 0) {
        vfs_extent_t *last = &node->extents[node->extent_count - 1];
        if (last->logical + last->length == logical && last->physical + last->length == physical &&
            (uint64_t)last->length + length <= EXT4_EXTENT_INIT_MAX_LEN) {
            last->length += length;
            return;
        }
    }
    if (node->extent_count == node->extent_cap) {
        node->extent_cap = node->extent_cap ? node->extent_cap * 2 : 2;
        node->extents = realloc(node->extents, node->extent_cap * sizeof(*node->extents));
    }
    node->extents[node->extent_count++] = (vfs_extent_t){.logical = logical, .physical = physical, .length = length};
}

static int write_extent_data(ext4_writer_t *w, vfs_node_t *node, uint64_t logical, const uint8_t *data,
                             uint64_t blocks) {
    while (blocks > 0) {
        uint64_t physical;
        uint32_t count;
        int rc = alloc_blocks(w, blocks, &physical, &count);
        if (rc == 0) {
            rc = write_blocks(w, physical, data, (size_t)count * BLOCK_SIZE);
        }
        if (rc < 0) {
            return rc;
        }
        node_add_extent(node, logical, physical, count);
        logical += count;
        data += (size_t)count * BLOCK_SIZE;
        blocks -= count;
    }
    return 0;
}

static int flush_stage(ext4_writer_t *w, bool final) {
    size_t blocks = w->stage_len / BLOCK_SIZE;
    size_t tail = w->stage_len % BLOCK_SIZE;
    if (final && tail > 0) {
        memset(w->stage + w->stage_len, 0, BLOCK_SIZE - tail);
        blocks++;
        tail = 0;
    }
    int rc = write_extent_data(w, w->file, w->stage_block, w->stage, blocks);
    memmove(w->stage, w->stage + blocks * BLOCK_SIZE, tail);
    w->stage_block += blocks;
    w->stage_len = tail;
    return rc;
}

static int stage_append(ext4_writer_t *w, const uint8_t *data, uint64_t length) {
    while (length > 0) {
        size_t n = STAGE_SIZE - w->stage_len < length ? STAGE_SIZE - w->stage_len : (size_t)length;
        if (data) {
            memcpy(w->stage + w->stage_len, data, n);
            data += n;
        } else {
            memset(w->stage + w->stage_len, 0, n);
        }
        w->stage_len += n;
        w->file_pos += n;
        length -= n;
        if (w->stage_len == STAGE_SIZE) {
            int rc = flush_stage(w, false);
            if (rc < 0) {
                return rc;
            }
        }
    }
    return 0;
}

static int stage_hole(ext4_writer_t *w, uint64_t offset) {
    uint64_t in_block = w->file_pos % BLOCK_SIZE;
    if (in_block > 0) {
        uint64_t fill = BLOCK_SIZE - in_block < offset - w->file_pos ? BLOCK_SIZE - in_block : offset - w->file_pos;
        int rc = stage_append(w, NULL, fill);
        if (rc < 0) {
            return rc;
        }
    }
    uint64_t skip_blocks = (offset - w->file_pos) / BLOCK_SIZE;
    if (skip_blocks >= HOLE_MIN_BLOCKS) {
        int rc = flush_stage(w, false);
        if (rc < 0) {
            return rc;
        }
        w->file_pos += skip_blocks * BLOCK_SIZE;
        w->stage_block = w->file_pos / BLOCK_SIZE;
    }
    return stage_append(w, NULL, offset - w->file_pos);
}

int ext4_writer_write(ext4_writer_t *w, vfs_node_t *file, uint64_t offset, const void *data, size_t length) {
    if (w->file != file) {
        w->file = file;
        w->file_pos = 0;
        w->stage_block = 0;
        w->stage_len = 0;
    }
    int rc = offset > w->file_pos ? stage_hole(w, offset) : 0;
    return rc < 0 ? rc : stage_append(w, data, length);
}

int ext4_writer_end_file(ext4_writer_t *w) {
    if (!w->file) {
        return 0;
    }
    int rc = flush_stage(w, true);
    w->file = NULL;
    return rc;
}

static uint8_t file_type(uint32_t mode) {
    switch (mode & S_IFMT) {
    case S_IFREG: return FT_REG;
    case S_IFDIR: return FT_DIR;
    case S_IFCHR: return FT_CHR;
    case S_IFBLK: return FT_BLK;
    case S_IFIFO: return FT_FIFO;
    case S_IFSOCK: return FT_SOCK;
    case S_IFLNK: return FT_SYMLINK;
    }
    return 0;
}

static uint32_t last_ino(const ext4_writer_t *w) {
    return FIRST_INO + (uint32_t)w->node_count - 2;
}

static int number_inodes(ext4_writer_t *w, vfs_node_t *root) {
    size_t cap = 1024;
    w->nodes = malloc(cap * sizeof(*w->nodes));
    root->ino = EXT4_ROOT_INO;
    root->parent = root;
    w->nodes[w->node_count++] = root;
    for (size_t i = 0; i < w->node_count; i++) {
        vfs_node_t *dir = w->nodes[i];
        if (!S_ISDIR(dir->mode)) {
            continue;
        }
        dir->nlink = 2;
        for (size_t c = 0; c < dir->child_count; c++) {
            vfs_node_t *child = dir->children[c].node;
            if (S_ISDIR(child->mode)) {
                dir->nlink++;
            } else {
                child->nlink++;
            }
            if (child->ino != 0) {
                continue;
            }
            if (last_ino(w) == GROUPS * INODES_PER_GROUP) {
                return -ENOSPC;
            }
            if (w->node_count == cap) {
                cap *= 2;
                w->nodes = realloc(w->nodes, cap * sizeof(*w->nodes));
            }
            w->nodes[w->node_count++] = child;
            child->ino = last_ino(w);
            child->parent = dir;
        }
    }
    return 0;
}

typedef struct extent_index {
    uint32_t logical;
    uint64_t block;
} extent_index_t;

static void put_extent_node(uint8_t *p, const vfs_extent_t *extents, const extent_index_t *indexes, size_t count,
                            uint16_t max, uint16_t depth) {
    put_le16(p + 0, EXT4_EXTENT_MAGIC);
    put_le16(p + 2, (uint16_t)count);
    put_le16(p + 4, max);
    put_le16(p + 6, depth);
    for (size_t i = 0; i < count; i++) {
        uint8_t *e = p + 12 + i * 12;
        if (depth == 0) {
            put_le32(e + 0, (uint32_t)extents[i].logical);
            put_le16(e + 4, (uint16_t)extents[i].length);
            put_le16(e + 6, (uint16_t)(extents[i].physical >> 32));
            put_le32(e + 8, (uint32_t)extents[i].physical);
        } else {
            put_le32(e + 0, indexes[i].logical);
            put_le32(e + 4, (uint32_t)indexes[i].block);
            put_le16(e + 8, (uint16_t)(indexes[i].block >> 32));
        }
    }
}

static int build_extent_tree(ext4_writer_t *w, const vfs_node_t *node, uint8_t *iblock, uint64_t *tree_blocks) {
    size_t count = node->extent_count;
    extent_index_t *level = malloc(count * sizeof(*level));
    uint8_t block[BLOCK_SIZE];
    uint16_t depth = 0;
    int rc = 0;
    while (rc == 0 && count > EXTENTS_IN_INODE) {
        size_t parents = (count + EXTENTS_PER_BLOCK - 1) / EXTENTS_PER_BLOCK;
        for (size_t p = 0; p < parents && rc == 0; p++) {
            size_t first = p * EXTENTS_PER_BLOCK;
            size_t n = count - first < EXTENTS_PER_BLOCK ? count - first : EXTENTS_PER_BLOCK;
            memset(block, 0, BLOCK_SIZE);
            put_extent_node(block, node->extents + first, level + first, n, EXTENTS_PER_BLOCK, depth);
            uint64_t physical;
            uint32_t allocated;
            rc = alloc_blocks(w, 1, &physical, &allocated);
            if (rc == 0) {
                rc = write_blocks(w, physical, block, BLOCK_SIZE);
            }
            uint32_t logical = depth == 0 ? (uint32_t)node->extents[first].logical : level[first].logical;
            level[p] = (extent_index_t){.logical = logical, .block = physical};
            (*tree_blocks)++;
        }
        count = parents;
        depth++;
    }
    if (rc == 0) {
        put_extent_node(iblock, node->extents, level, count, EXTENTS_IN_INODE, depth);
    }
    free(level);
    return rc;
}

typedef struct dir_builder {
    uint8_t *data;
    size_t cap;
    size_t len;
    size_t block_start;
    size_t last_entry;
} dir_builder_t;

static void dir_close_block(dir_builder_t *d) {
    if (d->len > d->block_start) {
        put_le16(d->data + d->last_entry + 4, (uint16_t)(d->block_start + BLOCK_SIZE - d->last_entry));
        d->block_start += BLOCK_SIZE;
        d->len = d->block_start;
    }
}

static void dir_reserve_block(dir_builder_t *d) {
    if (d->block_start + BLOCK_SIZE <= d->cap) {
        return;
    }
    size_t cap = d->cap ? d->cap * 2 : BLOCK_SIZE;
    d->data = realloc(d->data, cap);
    memset(d->data + d->cap, 0, cap - d->cap);
    d->cap = cap;
}

static void put_dirent(uint8_t *p, uint32_t ino, size_t rec_len, const char *name, size_t name_len, uint8_t type) {
    put_le32(p, ino);
    put_le16(p + 4, (uint16_t)rec_len);
    p[6] = (uint8_t)name_len;
    p[7] = type;
    memcpy(p + 8, name, name_len);
}

static void dir_add(dir_builder_t *d, uint32_t ino, const char *name, size_t name_len, uint8_t type) {
    size_t rec_len = align4(8 + name_len);
    if (d->len + rec_len > d->block_start + BLOCK_SIZE) {
        dir_close_block(d);
    }
    dir_reserve_block(d);
    put_dirent(d->data + d->len, ino, rec_len, name, name_len, type);
    d->last_entry = d->len;
    d->len += rec_len;
}

static void dir_add_empty_block(dir_builder_t *d) {
    dir_reserve_block(d);
    put_le16(d->data + d->block_start + 4, BLOCK_SIZE);
    d->block_start += BLOCK_SIZE;
    d->len = d->block_start;
}

static void half_md4_transform(uint32_t buf[4], const uint32_t in[8]) {
    static const uint8_t order[3][8] = {
        {0, 1, 2, 3, 4, 5, 6, 7},
        {1, 3, 5, 7, 0, 2, 4, 6},
        {3, 7, 2, 6, 1, 5, 0, 4},
    };
    static const uint8_t shift[3][4] = {{3, 7, 11, 19}, {3, 5, 9, 13}, {3, 9, 11, 15}};
    static const uint32_t key[3] = {0, 0x5A827999, 0x6ED9EBA1};
    uint32_t v[4] = {buf[0], buf[1], buf[2], buf[3]};
    for (int round = 0; round < 3; round++) {
        for (int step = 0; step < 8; step++) {
            int t = (4 - step % 4) & 3;
            uint32_t x = v[(t + 1) & 3];
            uint32_t y = v[(t + 2) & 3];
            uint32_t z = v[(t + 3) & 3];
            uint32_t f = round == 0 ? z ^ (x & (y ^ z)) : round == 1 ? (x & y) + ((x ^ y) & z) : x ^ y ^ z;
            uint32_t sum = v[t] + f + in[order[round][step]] + key[round];
            unsigned s = shift[round][step % 4];
            v[t] = (sum << s) | (sum >> (32 - s));
        }
    }
    for (int i = 0; i < 4; i++) {
        buf[i] += v[i];
    }
}

static void str2hashbuf(const uint8_t *msg, size_t len, uint32_t buf[8]) {
    uint32_t pad = (uint32_t)len | ((uint32_t)len << 8);
    pad |= pad << 16;
    uint32_t val = pad;
    size_t out = 0;
    for (size_t i = 0; i < len && i < 32; i++) {
        val = msg[i] + (val << 8);
        if (i % 4 == 3) {
            buf[out++] = val;
            val = pad;
        }
    }
    if (out < 8) {
        buf[out++] = val;
    }
    while (out < 8) {
        buf[out++] = pad;
    }
}

static uint32_t dx_hash(const uint8_t seed[16], const char *name, size_t len) {
    uint32_t buf[4] = {get_le32(seed), get_le32(seed + 4), get_le32(seed + 8), get_le32(seed + 12)};
    uint32_t in[8];
    for (size_t off = 0; off < len; off += 32) {
        str2hashbuf((const uint8_t *)name + off, len - off, in);
        half_md4_transform(buf, in);
    }
    uint32_t hash = buf[1] & ~1U;
    return hash == HTREE_EOF_32BIT << 1 ? (HTREE_EOF_32BIT - 1) << 1 : hash;
}

typedef struct dir_item {
    uint32_t hash;
    uint32_t ino;
    const char *name;
    uint8_t name_len;
    uint8_t type;
} dir_item_t;

static int compare_dir_items(const void *a, const void *b) {
    const dir_item_t *x = a;
    const dir_item_t *y = b;
    return x->hash < y->hash ? -1 : x->hash > y->hash;
}

static void put_dx_entries(uint8_t *p, uint16_t limit, const uint32_t *hashes, size_t count, uint32_t first_block) {
    for (size_t i = 0; i < count; i++) {
        put_le32(p + i * 8, hashes[i]);
        put_le32(p + i * 8 + 4, first_block + (uint32_t)i);
    }
    put_le16(p + 0, limit);
    put_le16(p + 2, (uint16_t)count);
}

static int build_indexed_directory(const ext4_writer_t *w, dir_item_t *items, size_t count, dir_builder_t *d) {
    dir_item_t *entries = items + 2;
    size_t entry_count = count - 2;
    uint32_t *leaf_hash = malloc(entry_count * sizeof(*leaf_hash));
    for (size_t i = 0; i < entry_count; i++) {
        entries[i].hash = dx_hash(w->hash_seed, entries[i].name, entries[i].name_len);
    }
    qsort(entries, entry_count, sizeof(*entries), compare_dir_items);
    dir_add_empty_block(d);
    size_t leaves = 0;
    for (size_t i = 0; i < entry_count; i++) {
        dir_add(d, entries[i].ino, entries[i].name, entries[i].name_len, entries[i].type);
        if (d->last_entry == d->block_start) {
            bool continued = i > 0 && entries[i - 1].hash == entries[i].hash;
            leaf_hash[leaves++] = entries[i].hash | continued;
        }
    }
    dir_close_block(d);
    size_t nodes = leaves > DX_ROOT_LIMIT ? (leaves + DX_NODE_LIMIT - 1) / DX_NODE_LIMIT : 0;
    if (nodes > DX_ROOT_LIMIT) {
        free(leaf_hash);
        return -EFBIG;
    }
    uint32_t node_hash[DX_ROOT_LIMIT];
    for (size_t k = 0; k < nodes; k++) {
        size_t first = k * leaves / nodes;
        size_t end = (k + 1) * leaves / nodes;
        node_hash[k] = leaf_hash[first];
        dir_add_empty_block(d);
        put_dx_entries(d->data + d->block_start - BLOCK_SIZE + DX_NODE_ENTRIES, DX_NODE_LIMIT, leaf_hash + first,
                       end - first, (uint32_t)(1 + first));
    }
    uint8_t *root = d->data;
    put_dirent(root, items[0].ino, 12, ".", 1, FT_DIR);
    put_dirent(root + 12, items[1].ino, BLOCK_SIZE - 12, "..", 2, FT_DIR);
    root[DX_ROOT_INFO + 4] = HASH_HALF_MD4;
    root[DX_ROOT_INFO + 5] = DX_ROOT_INFO_LENGTH;
    root[DX_ROOT_INFO + 6] = nodes > 0 ? 1 : 0;
    if (nodes > 0) {
        put_dx_entries(root + DX_ROOT_ENTRIES, DX_ROOT_LIMIT, node_hash, nodes, (uint32_t)(1 + leaves));
    } else {
        put_dx_entries(root + DX_ROOT_ENTRIES, DX_ROOT_LIMIT, leaf_hash, leaves, 1);
    }
    free(leaf_hash);
    return 0;
}

static int build_directory(const ext4_writer_t *w, const vfs_node_t *dir, dir_builder_t *d, uint32_t *flags) {
    size_t count = dir->child_count + 2;
    dir_item_t *items = malloc(count * sizeof(*items));
    items[0] = (dir_item_t){.ino = dir->ino, .name = ".", .name_len = 1, .type = FT_DIR};
    items[1] = (dir_item_t){.ino = dir->parent->ino, .name = "..", .name_len = 2, .type = FT_DIR};
    size_t bytes = 12 + 12;
    for (size_t i = 0; i < dir->child_count; i++) {
        const vfs_dirent_t *de = &dir->children[i];
        items[i + 2] = (dir_item_t){
            .ino = de->node->ino,
            .name = de->name,
            .name_len = de->name_len,
            .type = file_type(de->node->mode),
        };
        bytes += align4(8 + de->name_len);
    }
    int rc = 0;
    if (bytes > BLOCK_SIZE) {
        rc = build_indexed_directory(w, items, count, d);
        *flags |= EXT4_INDEX_FL;
    } else {
        for (size_t i = 0; i < count; i++) {
            dir_add(d, items[i].ino, items[i].name, items[i].name_len, items[i].type);
        }
        dir_close_block(d);
    }
    free(items);
    return rc;
}

static uint32_t xattr_entry_hash(const uint8_t *name, size_t name_len, const uint8_t *value, size_t value_len) {
    uint32_t hash = 0;
    for (size_t i = 0; i < name_len; i++) {
        hash = (hash << 5) ^ (hash >> 27) ^ name[i];
    }
    for (size_t off = 0; off < value_len; off += 4) {
        uint8_t word[4] = {0};
        memcpy(word, value + off, value_len - off < 4 ? value_len - off : 4);
        hash = (hash << 16) ^ (hash >> 16) ^ get_le32(word);
    }
    return hash;
}

static int compare_xattrs(const void *a, const void *b) {
    const vfs_xattr_t *x = *(const vfs_xattr_t *const *)a;
    const vfs_xattr_t *y = *(const vfs_xattr_t *const *)b;
    if (x->index != y->index) {
        return x->index < y->index ? -1 : 1;
    }
    if (x->name_len != y->name_len) {
        return x->name_len < y->name_len ? -1 : 1;
    }
    return memcmp(x->payload, y->payload, x->name_len);
}

static size_t xattr_footprint(const vfs_xattr_t *const *xattrs, size_t count) {
    size_t total = 4;
    for (size_t i = 0; i < count; i++) {
        total += align4(EXT4_XATTR_ENTRY_SIZE + xattrs[i]->name_len) + align4(xattrs[i]->value_len);
    }
    return total;
}

static uint32_t xattr_emit(uint8_t *base, size_t entries_off, size_t end, const vfs_xattr_t *const *xattrs,
                           size_t count) {
    size_t entry = entries_off;
    size_t value_end = end;
    uint32_t block_hash = 0;
    bool block_hash_valid = true;
    for (size_t i = 0; i < count; i++) {
        const vfs_xattr_t *x = xattrs[i];
        const uint8_t *value = x->payload + x->name_len;
        uint16_t value_offs = 0;
        if (x->value_len > 0) {
            value_end -= align4(x->value_len);
            memcpy(base + value_end, value, x->value_len);
            value_offs = (uint16_t)value_end;
        }
        uint32_t hash = xattr_entry_hash(x->payload, x->name_len, value, x->value_len);
        uint8_t *p = base + entry;
        p[0] = x->name_len;
        p[1] = x->index;
        put_le16(p + 2, value_offs);
        put_le32(p + 8, x->value_len);
        put_le32(p + 12, hash);
        memcpy(p + EXT4_XATTR_ENTRY_SIZE, x->payload, x->name_len);
        entry += align4(EXT4_XATTR_ENTRY_SIZE + x->name_len);
        if (hash == 0) {
            block_hash_valid = false;
        }
        block_hash = (block_hash << 16) ^ (block_hash >> 16) ^ hash;
    }
    return block_hash_valid ? block_hash : 0;
}

static int place_xattrs(ext4_writer_t *w, const vfs_node_t *node, uint8_t *raw, uint64_t *xattr_block) {
    size_t count = 0;
    for (const vfs_xattr_t *x = node->xattrs; x; x = x->next) {
        count++;
    }
    if (count == 0) {
        return 0;
    }
    const vfs_xattr_t **list = malloc(count * sizeof(*list));
    size_t i = 0;
    for (const vfs_xattr_t *x = node->xattrs; x; x = x->next) {
        list[i++] = x;
    }
    qsort(list, count, sizeof(*list), compare_xattrs);
    int rc = 0;
    if (xattr_footprint(list, count) <= XATTR_IBODY_SPACE) {
        put_le32(raw + XATTR_IBODY_OFFSET, EXT4_XATTR_MAGIC);
        xattr_emit(raw + XATTR_IBODY_OFFSET + 4, 0, XATTR_IBODY_SPACE, list, count);
    } else {
        while (EXT4_XATTR_BLOCK_HEADER_SIZE + xattr_footprint(list, count) > BLOCK_SIZE) {
            size_t largest = 0;
            for (size_t k = 1; k < count; k++) {
                if (list[k]->value_len > list[largest]->value_len) {
                    largest = k;
                }
            }
            memmove(list + largest, list + largest + 1, (count - largest - 1) * sizeof(*list));
            count--;
        }
        uint8_t block[BLOCK_SIZE] = {0};
        uint32_t allocated;
        rc = alloc_blocks(w, 1, xattr_block, &allocated);
        if (rc == 0) {
            put_le32(block + 0, EXT4_XATTR_MAGIC);
            put_le32(block + 4, 1);
            put_le32(block + 8, 1);
            put_le32(block + 12, xattr_emit(block, EXT4_XATTR_BLOCK_HEADER_SIZE, BLOCK_SIZE, list, count));
            rc = write_blocks(w, *xattr_block, block, BLOCK_SIZE);
        }
    }
    free(list);
    return rc;
}

static void put_time(uint8_t *raw, size_t base, size_t extra, int64_t sec, uint32_t nsec) {
    put_le32(raw + base, (uint32_t)sec);
    uint32_t epoch = (uint32_t)(((uint64_t)(sec - (int64_t)(int32_t)(uint32_t)sec)) >> 32) & 3U;
    put_le32(raw + extra, epoch | (nsec << 2));
}

typedef struct inode_shape {
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    uint32_t links;
    uint32_t flags;
    uint64_t size;
    uint64_t blocks;
    int64_t mtime;
    uint32_t mtime_nsec;
    uint64_t xattr_block;
} inode_shape_t;

static void fill_inode(const ext4_writer_t *w, uint8_t *raw, const inode_shape_t *s) {
    uint64_t sectors = s->blocks * (BLOCK_SIZE / 512);
    put_le16(raw + 0x00, (uint16_t)s->mode);
    put_le16(raw + 0x02, (uint16_t)s->uid);
    put_le32(raw + 0x04, (uint32_t)s->size);
    put_le16(raw + 0x18, (uint16_t)s->gid);
    put_le16(raw + 0x1A, (uint16_t)s->links);
    put_le32(raw + 0x1C, (uint32_t)sectors);
    put_le32(raw + 0x20, s->flags);
    put_le32(raw + 0x64, arc4random());
    put_le32(raw + 0x68, (uint32_t)s->xattr_block);
    put_le32(raw + 0x6C, (uint32_t)(s->size >> 32));
    put_le16(raw + 0x74, (uint16_t)(sectors >> 32));
    put_le16(raw + 0x76, (uint16_t)(s->xattr_block >> 32));
    put_le16(raw + 0x78, (uint16_t)(s->uid >> 16));
    put_le16(raw + 0x7A, (uint16_t)(s->gid >> 16));
    put_le16(raw + 0x80, INODE_EXTRA_ISIZE);
    put_time(raw, 0x08, 0x8C, s->mtime, s->mtime_nsec);
    put_time(raw, 0x0C, 0x84, w->now, 0);
    put_time(raw, 0x10, 0x88, s->mtime, s->mtime_nsec);
    put_time(raw, 0x90, 0x94, w->now, 0);
}

static int write_extent_file(ext4_writer_t *w, const vfs_node_t *node, uint8_t *raw, inode_shape_t *shape) {
    uint64_t tree_blocks = 0;
    int rc = build_extent_tree(w, node, raw + 0x28, &tree_blocks);
    for (size_t i = 0; i < node->extent_count; i++) {
        shape->blocks += node->extents[i].length;
    }
    shape->flags |= EXT4_EXTENTS_FL;
    shape->blocks += tree_blocks;
    return rc;
}

static int build_node_inode(ext4_writer_t *w, vfs_node_t *node, uint8_t *raw) {
    inode_shape_t shape = {
        .mode = node->mode,
        .uid = node->uid,
        .gid = node->gid,
        .links = node->nlink,
        .mtime = node->mtime,
        .mtime_nsec = node->mtime_nsec,
    };
    int rc = 0;
    switch (node->mode & S_IFMT) {
    case S_IFDIR: {
        dir_builder_t d = {0};
        rc = build_directory(w, node, &d, &shape.flags);
        size_t blocks = d.block_start / BLOCK_SIZE;
        if (rc == 0) {
            rc = write_extent_data(w, node, 0, d.data, blocks);
        }
        free(d.data);
        shape.size = (uint64_t)blocks * BLOCK_SIZE;
        if (shape.links >= EXT4_LINK_MAX) {
            shape.links = 1;
        }
        w->groups[(node->ino - 1) / INODES_PER_GROUP].dirs++;
        if (rc == 0) {
            rc = write_extent_file(w, node, raw, &shape);
        }
        break;
    }
    case S_IFREG:
        shape.size = node->size;
        rc = write_extent_file(w, node, raw, &shape);
        break;
    case S_IFLNK: {
        size_t len = strlen(node->symlink);
        if (len >= BLOCK_SIZE) {
            return -ENAMETOOLONG;
        }
        shape.size = len;
        if (len < EXT4_FAST_SYMLINK_MAX) {
            memcpy(raw + 0x28, node->symlink, len);
            break;
        }
        uint8_t block[BLOCK_SIZE] = {0};
        memcpy(block, node->symlink, len);
        rc = write_extent_data(w, node, 0, block, 1);
        if (rc == 0) {
            rc = write_extent_file(w, node, raw, &shape);
        }
        break;
    }
    case S_IFCHR:
    case S_IFBLK: {
        uint32_t major = node->rdev_major;
        uint32_t minor = node->rdev_minor;
        if (major < 256 && minor < 256) {
            put_le32(raw + 0x28, (major << 8) | minor);
        } else {
            put_le32(raw + 0x2C, (minor & 0xFFU) | ((major & 0xFFFU) << 8) | ((minor & ~0xFFU) << 12));
        }
        break;
    }
    }
    if (rc == 0) {
        rc = place_xattrs(w, node, raw, &shape.xattr_block);
    }
    if (rc < 0) {
        return rc;
    }
    if (shape.xattr_block != 0) {
        shape.blocks++;
    }
    fill_inode(w, raw, &shape);
    return 0;
}

static void put_journal_extent(uint8_t *iblock) {
    vfs_extent_t extent = {.logical = 0, .physical = JOURNAL_START, .length = JOURNAL_BLOCKS};
    put_extent_node(iblock, &extent, NULL, 1, EXTENTS_IN_INODE, 0);
}

static void build_journal_inode(const ext4_writer_t *w, uint8_t *raw) {
    put_journal_extent(raw + 0x28);
    inode_shape_t shape = {
        .mode = S_IFREG | 0600,
        .links = 1,
        .flags = EXT4_EXTENTS_FL,
        .size = (uint64_t)JOURNAL_BLOCKS * BLOCK_SIZE,
        .blocks = JOURNAL_BLOCKS,
        .mtime = w->now,
    };
    fill_inode(w, raw, &shape);
}

static int write_inode_tables(ext4_writer_t *w) {
    uint32_t last = last_ino(w);
    uint8_t *table = malloc((size_t)INODES_PER_GROUP * INODE_SIZE);
    int rc = 0;
    for (uint32_t g = 0; g * INODES_PER_GROUP < last && rc == 0; g++) {
        uint32_t first = g * INODES_PER_GROUP + 1;
        uint32_t count = last - first + 1 < INODES_PER_GROUP ? last - first + 1 : INODES_PER_GROUP;
        size_t bytes = ((size_t)count * INODE_SIZE + BLOCK_SIZE - 1) / BLOCK_SIZE * BLOCK_SIZE;
        memset(table, 0, bytes);
        for (uint32_t i = 0; i < count && rc == 0; i++) {
            uint32_t ino = first + i;
            uint8_t *raw = table + (size_t)i * INODE_SIZE;
            if (ino == EXT4_ROOT_INO) {
                rc = build_node_inode(w, w->nodes[0], raw);
            } else if (ino == JOURNAL_INO) {
                build_journal_inode(w, raw);
            } else if (ino >= FIRST_INO) {
                rc = build_node_inode(w, w->nodes[ino - FIRST_INO + 1], raw);
            }
        }
        if (rc == 0) {
            rc = write_blocks(w, inode_table(g), table, bytes);
        }
    }
    free(table);
    return rc;
}

static void set_bits(uint8_t *bitmap, uint64_t from, uint64_t to) {
    for (uint64_t bit = from; bit < to; bit++) {
        bitmap[bit / 8] |= (uint8_t)(1U << (bit % 8));
    }
}

static void mark_blocks(uint8_t *bitmap, uint32_t group, uint64_t start, uint64_t end) {
    uint64_t first = (uint64_t)group * BLOCKS_PER_GROUP;
    uint64_t from = start > first ? start - first : 0;
    uint64_t to = end > first ? end - first : 0;
    set_bits(bitmap, from, to < BLOCKS_PER_GROUP ? to : BLOCKS_PER_GROUP);
}

static int write_bitmaps(ext4_writer_t *w) {
    uint32_t last = last_ino(w);
    uint8_t bitmap[BLOCK_SIZE];
    int rc = 0;
    for (uint32_t g = 0; g < GROUPS && rc == 0; g++) {
        memset(bitmap, 0, BLOCK_SIZE);
        mark_blocks(bitmap, g, 0, w->cursor);
        for (size_t i = 0; i < w->reserved_count; i++) {
            mark_blocks(bitmap, g, w->reserved[i].start, w->reserved[i].end);
        }
        uint32_t used = 0;
        for (size_t i = 0; i < BLOCK_SIZE; i++) {
            used += (uint32_t)__builtin_popcount(bitmap[i]);
        }
        w->groups[g].free_blocks = BLOCKS_PER_GROUP - used;
        rc = write_blocks(w, block_bitmap(g), bitmap, BLOCK_SIZE);
        if (rc < 0) {
            break;
        }

        memset(bitmap, 0, BLOCK_SIZE);
        uint32_t first = g * INODES_PER_GROUP + 1;
        uint32_t inodes = 0;
        if (last >= first) {
            inodes = last - first + 1 < INODES_PER_GROUP ? last - first + 1 : INODES_PER_GROUP;
        }
        set_bits(bitmap, 0, inodes);
        set_bits(bitmap, INODES_PER_GROUP, (uint64_t)BLOCK_SIZE * 8);
        w->groups[g].free_inodes = INODES_PER_GROUP - inodes;
        rc = write_blocks(w, inode_bitmap(g), bitmap, BLOCK_SIZE);
    }
    return rc;
}

static void build_superblock(const ext4_writer_t *w, uint8_t *sb, uint32_t group, uint32_t free_blocks,
                             uint32_t free_inodes) {
    put_le32(sb + 0x00, GROUPS * INODES_PER_GROUP);
    put_le32(sb + 0x04, TOTAL_BLOCKS);
    put_le32(sb + 0x0C, free_blocks);
    put_le32(sb + 0x10, free_inodes);
    put_le32(sb + 0x18, 2);
    put_le32(sb + 0x1C, 2);
    put_le32(sb + 0x20, BLOCKS_PER_GROUP);
    put_le32(sb + 0x24, BLOCKS_PER_GROUP);
    put_le32(sb + 0x28, INODES_PER_GROUP);
    put_le32(sb + 0x30, (uint32_t)w->now);
    put_le16(sb + 0x36, 0xFFFF);
    put_le16(sb + 0x38, EXT4_SUPER_MAGIC);
    put_le16(sb + 0x3A, 1);
    put_le16(sb + 0x3C, 1);
    put_le32(sb + 0x40, (uint32_t)w->now);
    put_le32(sb + 0x4C, 1);
    put_le32(sb + 0x54, FIRST_INO);
    put_le16(sb + 0x58, INODE_SIZE);
    put_le16(sb + 0x5A, (uint16_t)group);
    put_le32(sb + 0x5C, EXT4_FEATURE_COMPAT_HAS_JOURNAL | EXT4_FEATURE_COMPAT_EXT_ATTR |
                            EXT4_FEATURE_COMPAT_DIR_INDEX);
    put_le32(sb + 0x60, EXT4_FEATURE_INCOMPAT_FILETYPE | EXT4_FEATURE_INCOMPAT_EXTENTS | EXT4_FEATURE_INCOMPAT_64BIT |
                            EXT4_FEATURE_INCOMPAT_FLEX_BG);
    put_le32(sb + 0x64, EXT4_FEATURE_RO_COMPAT_SPARSE_SUPER | EXT4_FEATURE_RO_COMPAT_LARGE_FILE |
                            EXT4_FEATURE_RO_COMPAT_HUGE_FILE | EXT4_FEATURE_RO_COMPAT_DIR_NLINK |
                            EXT4_FEATURE_RO_COMPAT_EXTRA_ISIZE);
    memcpy(sb + 0x68, w->uuid, 16);
    put_le32(sb + 0xE0, JOURNAL_INO);
    memcpy(sb + 0xEC, w->hash_seed, 16);
    sb[0xFC] = HASH_HALF_MD4;
    sb[0xFD] = JNL_BACKUP_BLOCKS;
    put_le16(sb + 0xFE, DESC_SIZE);
    put_le32(sb + 0x100, DEFM_XATTR_USER | DEFM_ACL);
    put_le32(sb + 0x108, (uint32_t)w->now);
    put_journal_extent(sb + 0x10C);
    put_le32(sb + 0x10C + 64, JOURNAL_BLOCKS * BLOCK_SIZE);
    put_le16(sb + 0x15C, INODE_EXTRA_ISIZE);
    put_le16(sb + 0x15E, INODE_EXTRA_ISIZE);
    put_le32(sb + 0x160, FLAGS_UNSIGNED_HASH);
    sb[0x174] = LOG_GROUPS_PER_FLEX;
}

static int write_descriptors_and_supers(const ext4_writer_t *w) {
    uint8_t *gdt = calloc(GDT_BLOCKS, BLOCK_SIZE);
    uint32_t free_blocks = 0;
    uint32_t free_inodes = 0;
    for (uint32_t g = 0; g < GROUPS; g++) {
        uint8_t *d = gdt + (size_t)g * DESC_SIZE;
        put_le32(d + 0x00, (uint32_t)block_bitmap(g));
        put_le32(d + 0x04, (uint32_t)inode_bitmap(g));
        put_le32(d + 0x08, (uint32_t)inode_table(g));
        put_le16(d + 0x0C, (uint16_t)w->groups[g].free_blocks);
        put_le16(d + 0x0E, (uint16_t)w->groups[g].free_inodes);
        put_le16(d + 0x10, (uint16_t)w->groups[g].dirs);
        free_blocks += w->groups[g].free_blocks;
        free_inodes += w->groups[g].free_inodes;
    }
    uint8_t super_block[BLOCK_SIZE];
    int rc = 0;
    for (uint32_t g = 0; g < GROUPS && rc == 0; g++) {
        if (!group_has_super(g)) {
            continue;
        }
        memset(super_block, 0, BLOCK_SIZE);
        build_superblock(w, super_block + (g == 0 ? 1024 : 0), g, free_blocks, free_inodes);
        rc = write_blocks(w, (uint64_t)g * BLOCKS_PER_GROUP, super_block, BLOCK_SIZE);
        if (rc == 0) {
            rc = write_blocks(w, (uint64_t)g * BLOCKS_PER_GROUP + 1, gdt, (size_t)GDT_BLOCKS * BLOCK_SIZE);
        }
    }
    free(gdt);
    return rc;
}

static int write_journal_superblock(const ext4_writer_t *w) {
    uint8_t block[BLOCK_SIZE] = {0};
    put_be32(block + 0x00, JBD2_MAGIC);
    put_be32(block + 0x04, JBD2_SUPERBLOCK_V2);
    put_be32(block + 0x0C, BLOCK_SIZE);
    put_be32(block + 0x10, JOURNAL_BLOCKS);
    put_be32(block + 0x14, 1);
    put_be32(block + 0x18, 1);
    memcpy(block + 0x30, w->uuid, 16);
    put_be32(block + 0x40, 1);
    return write_blocks(w, JOURNAL_START, block, BLOCK_SIZE);
}

int ext4_writer_finish(ext4_writer_t *w, vfs_node_t *root) {
    int rc = number_inodes(w, root);
    if (rc == 0) {
        rc = write_inode_tables(w);
    }
    if (rc == 0) {
        rc = write_bitmaps(w);
    }
    if (rc == 0) {
        rc = write_journal_superblock(w);
    }
    if (rc == 0) {
        rc = write_descriptors_and_supers(w);
    }
    return rc;
}
