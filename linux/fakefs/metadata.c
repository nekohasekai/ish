#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "debug.h"
#include "metadata.h"

// The File Provider extension gives its files the inode after the largest one, so the files created here count down
// from INODE_CEILING: the two never meet, even while the files created here are not in the database yet.
// Inodes stay below 2^53 for programs that keep them in a double.
#define INODE_CEILING (UINT64_C(1) << 52)
#define INODE_FLOOR (UINT64_C(1) << 51)

#define FLUSH_DELAY_MICROSECONDS 10000
#define BUSY_TIMEOUT_MILLISECONDS 30000

enum {
    RECORD_CREATE,
    RECORD_LINK,
    RECORD_UNLINK,
    RECORD_RENAME,
    RECORD_SETATTR,
};

struct record {
    uint32_t type;
    uint32_t size;
    uint64_t inode;
    struct ish_stat stat;
    char paths[];
};

struct buffer {
    char *data;
    size_t size;
    size_t capacity;
};

static struct fakefs_db database;
static pthread_mutex_t database_lock = PTHREAD_MUTEX_INITIALIZER;
static sqlite3_stmt *create_statement;
static sqlite3_stmt *unlink_statement;
static sqlite3_stmt *version_statement;
static sqlite3_stmt *populated_statement;
static struct buffer flushing;

static pthread_mutex_t queue_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t queue_filled = PTHREAD_COND_INITIALIZER;
static struct buffer queue;
static uint64_t next_inode;
static uint64_t marks[1024];

static uint64_t path_mark(const char *path) {
    uint64_t hash = UINT64_C(0xcbf29ce484222325);
    for (; *path != '\0'; path++)
        hash = (hash ^ (uint8_t) *path) * UINT64_C(0x100000001b3);
    return hash;
}

static uint64_t inode_mark(uint64_t inode) {
    return inode * UINT64_C(0x9e3779b97f4a7c15);
}

static void mark(uint64_t mark) {
    marks[mark >> 54] |= UINT64_C(1) << (mark >> 48 & 63);
}

static bool marked(uint64_t mark) {
    pthread_mutex_lock(&queue_lock);
    bool marked = marks[mark >> 54] & UINT64_C(1) << (mark >> 48 & 63);
    pthread_mutex_unlock(&queue_lock);
    return marked;
}

static void enqueue(uint32_t type, uint64_t inode, const struct ish_stat *stat, const char *path, const char *to) {
    size_t path_size = strlen(path) + 1;
    size_t to_size = to != NULL ? strlen(to) + 1 : 0;
    size_t size = (sizeof(struct record) + path_size + to_size + 7) & ~(size_t) 7;
    if (queue.size + size > queue.capacity) {
        queue.capacity = (queue.size + size) * 2;
        queue.data = realloc(queue.data, queue.capacity);
    }
    struct record *record = (struct record *) (queue.data + queue.size);
    record->type = type;
    record->size = size;
    record->inode = inode;
    if (stat != NULL)
        record->stat = *stat;
    memcpy(record->paths, path, path_size);
    if (to != NULL)
        memcpy(record->paths + path_size, to, to_size);
    if (queue.size == 0)
        pthread_cond_signal(&queue_filled);
    queue.size += size;
}

static void bind_path(sqlite3_stmt *statement, int index, const char *path) {
    sqlite3_bind_blob(statement, index, path, strlen(path), SQLITE_STATIC);
}

static void forget(uint64_t inode) {
    sqlite3_bind_int64(database.stmt.try_cleanup_inode, 1, inode);
    db_exec_reset(&database, database.stmt.try_cleanup_inode);
}

static void apply(struct record *record) {
    const char *path = record->paths;
    switch (record->type) {
        case RECORD_CREATE:
            sqlite3_bind_int64(create_statement, 1, record->inode);
            sqlite3_bind_blob(create_statement, 2, &record->stat, sizeof(record->stat), SQLITE_STATIC);
            db_exec_reset(&database, create_statement);
            fallthrough;
        case RECORD_LINK:
            bind_path(database.stmt.path_link, 1, path);
            sqlite3_bind_int64(database.stmt.path_link, 2, record->inode);
            db_exec_reset(&database, database.stmt.path_link);
            break;
        case RECORD_UNLINK:
            bind_path(unlink_statement, 1, path);
            sqlite3_bind_int64(unlink_statement, 2, record->inode);
            db_exec_reset(&database, unlink_statement);
            forget(record->inode);
            break;
        case RECORD_RENAME:
            path_rename(&database, path, path + strlen(path) + 1);
            if (record->inode != 0)
                forget(record->inode);
            break;
        case RECORD_SETATTR:
            inode_write_stat(&database, record->inode, &record->stat);
            break;
    }
}

static void flush(void) {
    pthread_mutex_lock(&queue_lock);
    struct buffer records = queue;
    queue = flushing;
    queue.size = 0;
    flushing = records;
    memset(marks, 0, sizeof(marks));
    pthread_mutex_unlock(&queue_lock);
    if (records.size == 0)
        return;

    db_exec_reset(&database, database.stmt.begin_immediate);
    for (size_t offset = 0; offset < records.size;) {
        struct record *record = (struct record *) (records.data + offset);
        apply(record);
        offset += record->size;
    }
    db_exec_reset(&database, database.stmt.commit);
}

static void *flusher(void *UNUSED(argument)) {
    pthread_mutex_lock(&queue_lock);
    for (;;) {
        while (queue.size == 0)
            pthread_cond_wait(&queue_filled, &queue_lock);
        pthread_mutex_unlock(&queue_lock);
        usleep(FLUSH_DELAY_MICROSECONDS);
        metadata_flush();
        pthread_mutex_lock(&queue_lock);
    }
}

void metadata_flush(void) {
    pthread_mutex_lock(&database_lock);
    flush();
    pthread_mutex_unlock(&database_lock);
}

bool metadata_lookup(const char *path, struct ish_stat *stat, uint64_t *inode) {
    pthread_mutex_lock(&database_lock);
    if (marked(path_mark(path)))
        flush();
    bool found = path_read_stat(&database, path, stat, inode);
    if (found && marked(inode_mark(*inode))) {
        flush();
        found = path_read_stat(&database, path, stat, inode);
    }
    pthread_mutex_unlock(&database_lock);
    return found;
}

uint64_t metadata_create(const char *path, const struct ish_stat *stat) {
    pthread_mutex_lock(&queue_lock);
    uint64_t inode = next_inode--;
    enqueue(RECORD_CREATE, inode, stat, path, NULL);
    mark(path_mark(path));
    pthread_mutex_unlock(&queue_lock);
    return inode;
}

void metadata_link(const char *path, uint64_t inode) {
    pthread_mutex_lock(&queue_lock);
    enqueue(RECORD_LINK, inode, NULL, path, NULL);
    mark(path_mark(path));
    pthread_mutex_unlock(&queue_lock);
}

void metadata_unlink(const char *path, uint64_t inode) {
    pthread_mutex_lock(&queue_lock);
    enqueue(RECORD_UNLINK, inode, NULL, path, NULL);
    pthread_mutex_unlock(&queue_lock);
}

void metadata_rename(const char *from, const char *to, uint64_t victim) {
    pthread_mutex_lock(&queue_lock);
    enqueue(RECORD_RENAME, victim, NULL, from, to);
    mark(path_mark(to));
    pthread_mutex_unlock(&queue_lock);
}

void metadata_setattr(uint64_t inode, const struct ish_stat *stat) {
    pthread_mutex_lock(&queue_lock);
    enqueue(RECORD_SETATTR, inode, stat, "", NULL);
    mark(inode_mark(inode));
    pthread_mutex_unlock(&queue_lock);
}

bool metadata_populated(const char *directory) {
    size_t length = strlen(directory);
    char bound[length + 1];
    memcpy(bound, directory, length);
    pthread_mutex_lock(&database_lock);
    flush();
    bound[length] = '/';
    sqlite3_bind_blob(populated_statement, 1, bound, length + 1, SQLITE_TRANSIENT);
    bound[length] = '/' + 1;
    sqlite3_bind_blob(populated_statement, 2, bound, length + 1, SQLITE_TRANSIENT);
    bool populated = db_exec(&database, populated_statement);
    db_reset(&database, populated_statement);
    pthread_mutex_unlock(&database_lock);
    return populated;
}

int64_t metadata_version(void) {
    pthread_mutex_lock(&database_lock);
    db_exec(&database, version_statement);
    int64_t version = sqlite3_column_int64(version_statement, 0);
    db_reset(&database, version_statement);
    pthread_mutex_unlock(&database_lock);
    return version;
}

static sqlite3_stmt *prepare(const char *sql) {
    sqlite3_stmt *statement;
    if (sqlite3_prepare_v2(database.db, sql, -1, &statement, NULL) != SQLITE_OK)
        die("fakefs: %s: %s", sql, sqlite3_errmsg(database.db));
    return statement;
}

int metadata_open(const char *path, int root) {
    int error = fake_db_init(&database, path, root);
    if (error < 0)
        return error;
    sqlite3_busy_timeout(database.db, BUSY_TIMEOUT_MILLISECONDS);
    sqlite3_exec(database.db, "pragma synchronous=normal", NULL, NULL, NULL);
    create_statement = prepare("insert into stats (inode, stat) values (?, ?)");
    unlink_statement = prepare("delete from paths where path = ? and inode = ?");
    version_statement = prepare("pragma data_version");
    populated_statement = prepare("select 1 from paths where path >= ? and path < ? limit 1");

    sqlite3_stmt *lowest = prepare("select min(inode) from stats where inode > ?");
    sqlite3_bind_int64(lowest, 1, INODE_FLOOR);
    db_exec(&database, lowest);
    next_inode = (sqlite3_column_type(lowest, 0) == SQLITE_NULL ? INODE_CEILING : (uint64_t) sqlite3_column_int64(lowest, 0)) - 1;
    sqlite3_finalize(lowest);

    pthread_t thread;
    return -pthread_create(&thread, NULL, flusher, NULL);
}
