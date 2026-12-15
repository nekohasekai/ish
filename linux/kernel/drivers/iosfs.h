/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ISH_IOSFS_H
#define ISH_IOSFS_H

/*
 * The contract between the iosfs driver of the kernel and the app, which holds the folders the user picked.
 *
 * The kernel calls ish_iosfs_call, one of ISH_HOST_CALLS, under the rules of ish.h. Every operation returns zero or
 * more, or a negative Linux errno.
 */

#include "ish.h"

enum ish_iosfs_opcode {
	ISH_IOSFS_OP_PICK = 1,
	ISH_IOSFS_OP_PICK_CANCEL,
	ISH_IOSFS_OP_RECORD_MOUNT,
	ISH_IOSFS_OP_UMOUNT,
	ISH_IOSFS_OP_STATFS,
	ISH_IOSFS_OP_STAT,
	ISH_IOSFS_OP_OPEN,
	ISH_IOSFS_OP_CLOSE,
	ISH_IOSFS_OP_READ,
	ISH_IOSFS_OP_WRITE,
	ISH_IOSFS_OP_FSYNC,
	ISH_IOSFS_OP_READDIR,
	ISH_IOSFS_OP_CREATE,
	ISH_IOSFS_OP_MKDIR,
	ISH_IOSFS_OP_UNLINK,
	ISH_IOSFS_OP_RMDIR,
	ISH_IOSFS_OP_RENAME,
	ISH_IOSFS_OP_SYMLINK,
	ISH_IOSFS_OP_READLINK,
	ISH_IOSFS_OP_LINK,
	ISH_IOSFS_OP_SETATTR,
};

enum {
	ISH_IOSFS_O_RDONLY = 0U,
	ISH_IOSFS_O_WRONLY = 1U,
	ISH_IOSFS_O_RDWR = 2U,
	ISH_IOSFS_O_ACCMODE = 3U,
	ISH_IOSFS_O_CREAT = 1U << 4,
	ISH_IOSFS_O_EXCL = 1U << 5,
	ISH_IOSFS_O_TRUNC = 1U << 6,
	ISH_IOSFS_O_APPEND = 1U << 7,
	ISH_IOSFS_O_DIRECTORY = 1U << 8,
	ISH_IOSFS_O_NOFOLLOW = 1U << 9,

	ISH_IOSFS_SETATTR_MODE = 1U << 0,
	ISH_IOSFS_SETATTR_SIZE = 1U << 1,
	ISH_IOSFS_SETATTR_ATIME = 1U << 2,
	ISH_IOSFS_SETATTR_MTIME = 1U << 3,
	ISH_IOSFS_SETATTR_ATIME_NOW = 1U << 4,
	ISH_IOSFS_SETATTR_MTIME_NOW = 1U << 5,

	ISH_IOSFS_RENAME_NOREPLACE = 1U << 0,
};

struct ish_iosfs_stat {
	uint64_t ino;
	uint64_t size;
	uint64_t blocks;
	uint32_t blksize;
	uint32_t mode;
	uint32_t nlink;
	uint32_t uid;
	uint32_t gid;
	int64_t atime_sec;
	uint32_t atime_nsec;
	int64_t mtime_sec;
	uint32_t mtime_nsec;
	int64_t ctime_sec;
	uint32_t ctime_nsec;
};

struct ish_iosfs_statfs {
	uint64_t bsize;
	uint64_t blocks;
	uint64_t bfree;
	uint64_t bavail;
	uint64_t files;
	uint64_t ffree;
	uint32_t namelen;
};

/*
 * ISH_IOSFS_OP_READDIR fills buf with records, each a struct ish_iosfs_dirent followed by name_len bytes of name
 * and padded to 8 bytes. If size is too small, it sets size to the size needed and fails with ERANGE.
 */
struct ish_iosfs_dirent {
	uint64_t ino;
	uint8_t type;
	uint8_t reserved;
	uint16_t name_len;
};

struct ish_iosfs_op {
	uint32_t opcode;
	uint32_t mount_id;
	uint64_t fh;
	const char *path;
	const char *path2;
	void *buf;
	uint64_t size;
	int64_t offset;
	uint32_t flags;
	uint32_t mode;
	int64_t atime_sec;
	uint32_t atime_nsec;
	int64_t mtime_sec;
	uint32_t mtime_nsec;
	void *cookie;
	struct ish_iosfs_stat *st;
	struct ish_iosfs_statfs *stfs;
};

int64_t ISH_HOST_CALL(iosfs_call)(struct ish_iosfs_op *op);

#endif
