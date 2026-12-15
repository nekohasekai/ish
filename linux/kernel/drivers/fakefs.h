/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef FAKEFS_H
#define FAKEFS_H

/*
 * The contract between the fakefs driver of the kernel and the host, which holds the root.
 *
 * The kernel calls the host through the functions below, under the rules <asm/host.h> gives for its host calls.
 * The kernel and the host share an address space, so the host follows the pointers of the kernel.
 *
 * A path names a file from the root: the empty string is the root itself, anything else starts with a slash.
 * Every function returns zero or what its comment says, or a negative Linux errno.
 */

#define FAKEFS_HOST_CALLS(X) \
	X(lookup) X(create) X(link) X(unlink) X(rename) X(setattr) \
	X(open) X(close) X(stat) X(truncate) X(utimens) \
	X(read) X(write) X(sync) X(readlink) \
	X(readdir) X(closedir) X(statfs) X(version)

#ifndef __ASSEMBLER__

#ifdef __KERNEL__
#include <linux/types.h>
#define FAKEFS_HOST_CALL(name) ish_host_fakefs_##name
#else
#include <stdint.h>
#define FAKEFS_HOST_CALL(name) runtime_fakefs_##name
#endif

/* What the root records about a file. inode identifies the file for as long as it has a name. */
struct fakefs_node {
	uint64_t inode;
	uint32_t mode;
	uint32_t uid;
	uint32_t gid;
	/* In the encoding of stat(2). */
	uint32_t rdev;
};

/* What the host file behind a file provides. */
struct fakefs_file {
	uint64_t size;
	uint64_t blocks;
	int64_t atime;
	int64_t mtime;
	int64_t ctime;
	uint32_t atime_nsec;
	uint32_t mtime_nsec;
	uint32_t ctime_nsec;
	uint32_t nlink;
};

struct fakefs_buffer {
	void *data;
	uint64_t size;
};

struct fakefs_entry {
	uint64_t inode;
	/* DT_* of the kernel. */
	uint32_t type;
	uint32_t length;
	char name[256];
};

struct fakefs_space {
	uint64_t block_size;
	uint64_t blocks;
	uint64_t blocks_free;
	uint64_t blocks_available;
	uint64_t files;
	uint64_t files_free;
};

#define FAKEFS_ATIME (1U << 0)
#define FAKEFS_MTIME (1U << 1)

int64_t FAKEFS_HOST_CALL(lookup)(const char *path, struct fakefs_node *node, struct fakefs_file *file);
/*
 * Creates the file node describes, except for its inode, which the host chooses. target is the target of a
 * symbolic link and NULL for anything else. With open set, which takes a regular file, returns a descriptor of
 * the file as open does.
 */
int64_t FAKEFS_HOST_CALL(create)(const char *path, struct fakefs_node *node, const char *target,
				 struct fakefs_file *file, uint32_t open);
int64_t FAKEFS_HOST_CALL(link)(const char *from, const char *to, uint64_t inode);
int64_t FAKEFS_HOST_CALL(unlink)(const char *path, uint64_t inode, uint32_t directory);
/* victim is the inode of the file the rename replaces, or zero. */
int64_t FAKEFS_HOST_CALL(rename)(const char *from, const char *to, uint64_t victim, uint32_t directory);
int64_t FAKEFS_HOST_CALL(setattr)(const struct fakefs_node *node);

/* Only regular files are opened. Returns a descriptor, which outlives the name of the file. */
int64_t FAKEFS_HOST_CALL(open)(const char *path, struct fakefs_file *file);
int64_t FAKEFS_HOST_CALL(close)(int32_t fd);
/* The functions taking a descriptor and a path use the path if the descriptor is negative. */
int64_t FAKEFS_HOST_CALL(stat)(int32_t fd, const char *path, struct fakefs_file *file);
int64_t FAKEFS_HOST_CALL(truncate)(int32_t fd, const char *path, uint64_t size);
/* Sets the times of file that valid selects with FAKEFS_ATIME and FAKEFS_MTIME. */
int64_t FAKEFS_HOST_CALL(utimens)(int32_t fd, const char *path, const struct fakefs_file *file, uint32_t valid);

/* Returns the number of bytes read into the buffers, which is short only at the end of the file. */
int64_t FAKEFS_HOST_CALL(read)(int32_t fd, const struct fakefs_buffer *buffers, uint32_t count, uint64_t offset);
/* Returns the number of bytes written. */
int64_t FAKEFS_HOST_CALL(write)(int32_t fd, const void *data, uint64_t size, uint64_t offset);
/* Makes the names and attributes of all files durable, and the contents of the file unless fd is negative. */
int64_t FAKEFS_HOST_CALL(sync)(int32_t fd);
/* Returns the length of the target, which it does not terminate. */
int64_t FAKEFS_HOST_CALL(readlink)(const char *path, char *target, uint64_t size);

/*
 * Returns 1 with the entry at index, or 0 past the last one. *directory starts as NULL and holds the state of
 * the host from then on; index 0 reads the directory again.
 */
int64_t FAKEFS_HOST_CALL(readdir)(void **directory, const char *path, uint64_t index, struct fakefs_entry *entry);
int64_t FAKEFS_HOST_CALL(closedir)(void *directory);

int64_t FAKEFS_HOST_CALL(statfs)(struct fakefs_space *space);
/* Returns a number that changes whenever something other than the kernel has changed names or attributes. */
int64_t FAKEFS_HOST_CALL(version)(void);

#endif /* __ASSEMBLER__ */

#endif
