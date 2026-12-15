// SPDX-License-Identifier: GPL-2.0-only
#include <linux/completion.h>
#include <linux/dcache.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/fs_context.h>
#include <linux/fs_parser.h>
#include <linux/highmem.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/mount.h>
#include <linux/namei.h>
#include <linux/pagemap.h>
#include <linux/pid.h>
#include <linux/sched/signal.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/statfs.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#include "internal.h"
#include "iosfs.h"

extern int path_mount(const char *dev_name, struct path *path,
		      const char *type_page, unsigned long flags, void *data_page);

#define IOSFS_MAGIC 0x694f5320
#define IOSFS_UNSAFE_MAGIC 0x694f5321
#define IOSFS_IO_CHUNK (64 << 10)
#define IOSFS_DIR_INITIAL_BUF (16 << 10)

struct iosfs_fs_context {
	u32 mount_id;
	bool has_mount_id;
	bool unsafe;
};

struct iosfs_sb_info {
	u32 mount_id;
	bool unsafe;
	struct pid *mounter_pid;
	struct delayed_work record_work;
	unsigned int record_attempts;
};

struct iosfs_file_info {
	u64 fh;
};

struct iosfs_dir_info {
	void *entries;
	size_t length;
};

struct iosfs_pick {
	struct list_head list;
	struct completion done;
	s64 result;
	u32 mount_id;
	bool finished;
};

static DEFINE_SPINLOCK(iosfs_pick_lock);
static LIST_HEAD(iosfs_picks);

static char *iosfs_alloc_path(const struct dentry *dentry, char **raw_out)
{
	char *buf = kmalloc(PATH_MAX, GFP_KERNEL);
	char *path;

	if (!buf)
		return ERR_PTR(-ENOMEM);
	path = dentry_path_raw(dentry, buf, PATH_MAX);
	if (IS_ERR(path)) {
		kfree(buf);
		return path;
	}
	if (*path == '/')
		path++;
	*raw_out = buf;
	return path;
}

static s64 iosfs_call(struct dentry *dentry, struct dentry *target, struct ish_iosfs_op *op)
{
	struct iosfs_sb_info *sbi = dentry->d_sb->s_fs_info;
	char *raw, *target_raw = NULL;
	s64 result;

	op->mount_id = sbi->mount_id;
	op->path = iosfs_alloc_path(dentry, &raw);
	if (IS_ERR(op->path))
		return PTR_ERR(op->path);
	if (target) {
		op->path2 = iosfs_alloc_path(target, &target_raw);
		if (IS_ERR(op->path2)) {
			kfree(raw);
			return PTR_ERR(op->path2);
		}
	}
	result = ish_host_ish_iosfs_call(op);
	kfree(target_raw);
	kfree(raw);
	return result;
}

static int iosfs_stat(struct dentry *dentry, struct ish_iosfs_stat *st)
{
	struct ish_iosfs_op op = {
		.opcode = ISH_IOSFS_OP_STAT,
		.st = st,
	};

	return iosfs_call(dentry, NULL, &op);
}

static u32 iosfs_translate_oflags(unsigned int flags)
{
	u32 out;

	switch (flags & O_ACCMODE) {
	case O_WRONLY:
		out = ISH_IOSFS_O_WRONLY;
		break;
	case O_RDWR:
		out = ISH_IOSFS_O_RDWR;
		break;
	default:
		out = ISH_IOSFS_O_RDONLY;
		break;
	}
	if (flags & O_TRUNC)
		out |= ISH_IOSFS_O_TRUNC;
	if (flags & O_APPEND)
		out |= ISH_IOSFS_O_APPEND;
	if (flags & O_DIRECTORY)
		out |= ISH_IOSFS_O_DIRECTORY;
	if (flags & O_NOFOLLOW)
		out |= ISH_IOSFS_O_NOFOLLOW;
	return out;
}

static void iosfs_apply_stat(struct inode *inode, const struct ish_iosfs_stat *st)
{
	inode->i_ino = st->ino ? st->ino : 1;
	inode->i_mode = st->mode;
	set_nlink(inode, st->nlink ? st->nlink : 1);
	i_uid_write(inode, st->uid);
	i_gid_write(inode, st->gid);
	i_size_write(inode, st->size);
	inode->i_blocks = st->blocks;
	inode->i_blkbits = st->blksize ? ilog2(st->blksize) : PAGE_SHIFT;
	inode_set_atime(inode, st->atime_sec, st->atime_nsec);
	inode_set_mtime(inode, st->mtime_sec, st->mtime_nsec);
	inode_set_ctime(inode, st->ctime_sec, st->ctime_nsec);
}

static const struct inode_operations iosfs_dir_iops;
static const struct file_operations iosfs_dir_fops;
static const struct inode_operations iosfs_file_iops;
static const struct file_operations iosfs_file_fops;
static const struct address_space_operations iosfs_aops;
static const struct inode_operations iosfs_symlink_iops;

static struct inode *iosfs_make_inode(struct super_block *sb, const struct ish_iosfs_stat *st)
{
	struct inode *inode = new_inode(sb);

	if (!inode)
		return ERR_PTR(-ENOMEM);
	iosfs_apply_stat(inode, st);
	switch (st->mode & S_IFMT) {
	case S_IFDIR:
		inode->i_op = &iosfs_dir_iops;
		inode->i_fop = &iosfs_dir_fops;
		break;
	case S_IFREG:
		inode->i_op = &iosfs_file_iops;
		inode->i_fop = &iosfs_file_fops;
		inode->i_mapping->a_ops = &iosfs_aops;
		break;
	case S_IFLNK:
		inode->i_op = &iosfs_symlink_iops;
		break;
	default:
		init_special_inode(inode, st->mode, 0);
		break;
	}
	return inode;
}

static int iosfs_d_revalidate(struct dentry *dentry, unsigned int flags)
{
	struct inode *inode = d_inode(dentry);
	struct ish_iosfs_stat st;
	int err;

	if (flags & LOOKUP_RCU)
		return -ECHILD;
	if (IS_ROOT(dentry))
		return 1;

	err = iosfs_stat(dentry, &st);
	if (err == -ENOENT)
		return !inode;
	if (err < 0 || !inode || ((inode->i_mode ^ st.mode) & S_IFMT) || (st.ino && inode->i_ino != st.ino))
		return 0;
	if (S_ISREG(st.mode) && i_size_read(inode) != (loff_t)st.size)
		invalidate_inode_pages2(inode->i_mapping);
	iosfs_apply_stat(inode, &st);
	return 1;
}

static const struct dentry_operations iosfs_dentry_ops = {
	.d_revalidate = iosfs_d_revalidate,
};

static struct dentry *iosfs_lookup(struct inode *dir, struct dentry *dentry, unsigned int flags)
{
	struct ish_iosfs_stat st;
	int err = iosfs_stat(dentry, &st);

	if (err && err != -ENOENT)
		return ERR_PTR(err);
	return d_splice_alias(err ? NULL : iosfs_make_inode(dir->i_sb, &st), dentry);
}

static int iosfs_getattr(struct mnt_idmap *idmap, const struct path *path,
			 struct kstat *stat, u32 request_mask, unsigned int flags)
{
	struct inode *inode = d_inode(path->dentry);
	struct ish_iosfs_stat st;
	int err = iosfs_stat(path->dentry, &st);

	if (err < 0)
		return err;
	iosfs_apply_stat(inode, &st);
	generic_fillattr(idmap, request_mask, inode, stat);
	return 0;
}

static int iosfs_setattr(struct mnt_idmap *idmap, struct dentry *dentry, struct iattr *attr)
{
	struct inode *inode = d_inode(dentry);
	struct ish_iosfs_stat st;
	struct ish_iosfs_op op = {
		.opcode = ISH_IOSFS_OP_SETATTR,
		.st = &st,
	};
	int err;

	err = setattr_prepare(idmap, dentry, attr);
	if (err)
		return err;

	if (attr->ia_valid & ATTR_MODE) {
		op.flags |= ISH_IOSFS_SETATTR_MODE;
		op.mode = attr->ia_mode & 07777;
	}
	if (attr->ia_valid & ATTR_SIZE) {
		op.flags |= ISH_IOSFS_SETATTR_SIZE;
		op.size = attr->ia_size;
	}
	if (attr->ia_valid & ATTR_ATIME_SET) {
		op.flags |= ISH_IOSFS_SETATTR_ATIME;
		op.atime_sec = attr->ia_atime.tv_sec;
		op.atime_nsec = attr->ia_atime.tv_nsec;
	} else if (attr->ia_valid & ATTR_ATIME) {
		op.flags |= ISH_IOSFS_SETATTR_ATIME_NOW;
	}
	if (attr->ia_valid & ATTR_MTIME_SET) {
		op.flags |= ISH_IOSFS_SETATTR_MTIME;
		op.mtime_sec = attr->ia_mtime.tv_sec;
		op.mtime_nsec = attr->ia_mtime.tv_nsec;
	} else if (attr->ia_valid & ATTR_MTIME) {
		op.flags |= ISH_IOSFS_SETATTR_MTIME_NOW;
	}

	if (!op.flags) {
		setattr_copy(idmap, inode, attr);
		return 0;
	}

	err = iosfs_call(dentry, NULL, &op);
	if (err < 0)
		return err;
	if (attr->ia_valid & ATTR_SIZE)
		truncate_pagecache(inode, attr->ia_size);
	iosfs_apply_stat(inode, &st);
	return 0;
}

static int iosfs_make(struct inode *dir, struct dentry *dentry, struct ish_iosfs_op *op)
{
	struct ish_iosfs_stat st;
	struct inode *inode;
	int err;

	op->st = &st;
	err = iosfs_call(dentry, NULL, op);
	if (err < 0)
		return err;
	inode = iosfs_make_inode(dir->i_sb, &st);
	if (IS_ERR(inode))
		return PTR_ERR(inode);
	d_instantiate(dentry, inode);
	return 0;
}

static int iosfs_create(struct mnt_idmap *idmap, struct inode *dir, struct dentry *dentry,
			umode_t mode, bool excl)
{
	struct ish_iosfs_op op = {
		.opcode = ISH_IOSFS_OP_CREATE,
		.mode = mode & 07777,
		.flags = excl ? ISH_IOSFS_O_EXCL : 0,
	};

	return iosfs_make(dir, dentry, &op);
}

static int iosfs_mkdir(struct mnt_idmap *idmap, struct inode *dir, struct dentry *dentry, umode_t mode)
{
	struct ish_iosfs_op op = {
		.opcode = ISH_IOSFS_OP_MKDIR,
		.mode = mode & 07777,
	};
	int err = iosfs_make(dir, dentry, &op);

	if (!err)
		inc_nlink(dir);
	return err;
}

static int iosfs_symlink(struct mnt_idmap *idmap, struct inode *dir, struct dentry *dentry,
			 const char *symname)
{
	struct ish_iosfs_op op = {
		.opcode = ISH_IOSFS_OP_SYMLINK,
		.path2 = symname,
	};

	return iosfs_make(dir, dentry, &op);
}

static int iosfs_unlink(struct inode *dir, struct dentry *dentry)
{
	struct ish_iosfs_op op = {
		.opcode = ISH_IOSFS_OP_UNLINK,
	};
	int err = iosfs_call(dentry, NULL, &op);

	if (!err)
		drop_nlink(d_inode(dentry));
	return err;
}

static int iosfs_rmdir(struct inode *dir, struct dentry *dentry)
{
	struct ish_iosfs_op op = {
		.opcode = ISH_IOSFS_OP_RMDIR,
	};
	int err = iosfs_call(dentry, NULL, &op);

	if (!err) {
		clear_nlink(d_inode(dentry));
		drop_nlink(dir);
	}
	return err;
}

static int iosfs_rename(struct mnt_idmap *idmap, struct inode *old_dir, struct dentry *old_dentry,
			struct inode *new_dir, struct dentry *new_dentry, unsigned int flags)
{
	struct ish_iosfs_op op = {
		.opcode = ISH_IOSFS_OP_RENAME,
		.flags = flags & RENAME_NOREPLACE ? ISH_IOSFS_RENAME_NOREPLACE : 0,
	};

	if (flags & ~RENAME_NOREPLACE)
		return -EINVAL;
	return iosfs_call(old_dentry, new_dentry, &op);
}

static int iosfs_link(struct dentry *old_dentry, struct inode *dir, struct dentry *dentry)
{
	struct inode *inode = d_inode(old_dentry);
	struct ish_iosfs_op op = {
		.opcode = ISH_IOSFS_OP_LINK,
	};
	int err = iosfs_call(old_dentry, dentry, &op);

	if (err < 0)
		return err;
	inc_nlink(inode);
	ihold(inode);
	d_instantiate(dentry, inode);
	return 0;
}

static const char *iosfs_get_link(struct dentry *dentry, struct inode *inode,
				  struct delayed_call *done)
{
	struct ish_iosfs_op op = {
		.opcode = ISH_IOSFS_OP_READLINK,
		.size = PATH_MAX - 1,
	};
	char *target;
	s64 length;

	if (!dentry)
		return ERR_PTR(-ECHILD);

	target = kmalloc(PATH_MAX, GFP_KERNEL);
	if (!target)
		return ERR_PTR(-ENOMEM);
	op.buf = target;
	length = iosfs_call(dentry, NULL, &op);
	if (length < 0) {
		kfree(target);
		return ERR_PTR(length);
	}
	target[length] = '\0';
	set_delayed_call(done, kfree_link, target);
	return target;
}

static const struct inode_operations iosfs_dir_iops = {
	.lookup = iosfs_lookup,
	.create = iosfs_create,
	.link = iosfs_link,
	.unlink = iosfs_unlink,
	.symlink = iosfs_symlink,
	.mkdir = iosfs_mkdir,
	.rmdir = iosfs_rmdir,
	.rename = iosfs_rename,
	.getattr = iosfs_getattr,
	.setattr = iosfs_setattr,
};

static const struct inode_operations iosfs_file_iops = {
	.getattr = iosfs_getattr,
	.setattr = iosfs_setattr,
};

static const struct inode_operations iosfs_symlink_iops = {
	.get_link = iosfs_get_link,
	.getattr = iosfs_getattr,
};

static int iosfs_dir_open(struct inode *inode, struct file *file)
{
	file->private_data = kzalloc(sizeof(struct iosfs_dir_info), GFP_KERNEL);
	return file->private_data ? 0 : -ENOMEM;
}

static int iosfs_dir_release(struct inode *inode, struct file *file)
{
	struct iosfs_dir_info *di = file->private_data;

	kvfree(di->entries);
	kfree(di);
	return 0;
}

static int iosfs_load_dir(struct file *file, struct iosfs_dir_info *di)
{
	struct ish_iosfs_op op = {
		.opcode = ISH_IOSFS_OP_READDIR,
		.size = IOSFS_DIR_INITIAL_BUF,
	};

	for (;;) {
		size_t capacity = op.size;
		void *entries = kvmalloc(capacity, GFP_KERNEL);
		s64 length;

		if (!entries)
			return -ENOMEM;
		op.buf = entries;
		length = iosfs_call(file->f_path.dentry, NULL, &op);
		if (length >= 0) {
			kvfree(di->entries);
			di->entries = entries;
			di->length = length;
			return 0;
		}
		kvfree(entries);
		if (length != -ERANGE || op.size <= capacity)
			return length;
	}
}

static int iosfs_iterate_shared(struct file *file, struct dir_context *ctx)
{
	struct iosfs_dir_info *di = file->private_data;
	size_t offset = 0;
	loff_t index = 0;
	int err;

	if (!dir_emit_dots(file, ctx))
		return 0;
	if (!di->entries || ctx->pos == 2) {
		err = iosfs_load_dir(file, di);
		if (err < 0)
			return err;
	}

	while (offset + sizeof(struct ish_iosfs_dirent) <= di->length) {
		const struct ish_iosfs_dirent *entry = di->entries + offset;
		const char *name = (const char *)(entry + 1);

		if (offset + sizeof(*entry) + entry->name_len > di->length)
			break;
		if (index >= ctx->pos - 2) {
			if (!dir_emit(ctx, name, entry->name_len, entry->ino, entry->type))
				return 0;
			ctx->pos++;
		}
		index++;
		offset += ALIGN(sizeof(*entry) + entry->name_len, 8);
	}
	return 0;
}

static const struct file_operations iosfs_dir_fops = {
	.owner = THIS_MODULE,
	.open = iosfs_dir_open,
	.release = iosfs_dir_release,
	.iterate_shared = iosfs_iterate_shared,
	.llseek = generic_file_llseek,
};

static int iosfs_file_open(struct inode *inode, struct file *file)
{
	struct iosfs_file_info *fi;
	struct ish_iosfs_stat st;
	struct ish_iosfs_op op = {
		.opcode = ISH_IOSFS_OP_OPEN,
		.flags = iosfs_translate_oflags(file->f_flags),
		.st = &st,
	};
	s64 fh;

	fi = kzalloc(sizeof(*fi), GFP_KERNEL);
	if (!fi)
		return -ENOMEM;
	fh = iosfs_call(file->f_path.dentry, NULL, &op);
	if (fh < 0) {
		kfree(fi);
		return fh;
	}

	fi->fh = fh;
	file->private_data = fi;
	invalidate_inode_pages2(inode->i_mapping);
	iosfs_apply_stat(inode, &st);
	return 0;
}

static int iosfs_file_release(struct inode *inode, struct file *file)
{
	struct iosfs_sb_info *sbi = inode->i_sb->s_fs_info;
	struct iosfs_file_info *fi = file->private_data;
	struct ish_iosfs_op op = {
		.opcode = ISH_IOSFS_OP_CLOSE,
		.mount_id = sbi->mount_id,
		.fh = fi->fh,
	};

	ish_host_ish_iosfs_call(&op);
	kfree(fi);
	return 0;
}

static s64 iosfs_host_read(struct iosfs_sb_info *sbi, u64 fh, void *buf, size_t size, loff_t offset)
{
	struct ish_iosfs_op op = {
		.opcode = ISH_IOSFS_OP_READ,
		.mount_id = sbi->mount_id,
		.fh = fh,
		.buf = buf,
		.size = size,
		.offset = offset,
	};

	return ish_host_ish_iosfs_call(&op);
}

static ssize_t iosfs_file_read(struct file *file, char __user *buffer, size_t count, loff_t *ppos)
{
	struct iosfs_sb_info *sbi = file_inode(file)->i_sb->s_fs_info;
	struct iosfs_file_info *fi = file->private_data;
	ssize_t total = 0, err = 0;
	char *bounce;

	if (!count)
		return 0;

	bounce = kvmalloc(min_t(size_t, count, IOSFS_IO_CHUNK), GFP_KERNEL);
	if (!bounce)
		return -ENOMEM;

	while (total < count) {
		size_t chunk = min_t(size_t, count - total, IOSFS_IO_CHUNK);
		s64 n = iosfs_host_read(sbi, fi->fh, bounce, chunk, *ppos);

		if (n < 0) {
			err = n;
			break;
		}
		if (!n)
			break;
		if (copy_to_user(buffer + total, bounce, n)) {
			err = -EFAULT;
			break;
		}
		*ppos += n;
		total += n;
		if (n < chunk || signal_pending(current))
			break;
	}

	kvfree(bounce);
	return total ?: err;
}

static ssize_t iosfs_file_write(struct file *file, const char __user *buffer, size_t count, loff_t *ppos)
{
	struct inode *inode = file_inode(file);
	struct iosfs_sb_info *sbi = inode->i_sb->s_fs_info;
	struct iosfs_file_info *fi = file->private_data;
	ssize_t total = 0, err = 0;
	char *bounce;

	if (!count)
		return 0;

	bounce = kvmalloc(min_t(size_t, count, IOSFS_IO_CHUNK), GFP_KERNEL);
	if (!bounce)
		return -ENOMEM;

	inode_lock(inode);
	if (file->f_flags & O_APPEND) {
		struct ish_iosfs_stat st;

		if (!iosfs_stat(file->f_path.dentry, &st))
			i_size_write(inode, st.size);
		*ppos = i_size_read(inode);
	}

	while (total < count) {
		size_t chunk = min_t(size_t, count - total, IOSFS_IO_CHUNK);
		struct ish_iosfs_op op = {
			.opcode = ISH_IOSFS_OP_WRITE,
			.mount_id = sbi->mount_id,
			.fh = fi->fh,
			.buf = bounce,
			.size = chunk,
			.offset = *ppos,
		};
		s64 n;

		if (copy_from_user(bounce, buffer + total, chunk)) {
			err = -EFAULT;
			break;
		}
		n = ish_host_ish_iosfs_call(&op);
		if (n < 0) {
			err = n;
			break;
		}
		*ppos += n;
		total += n;
		if (*ppos > i_size_read(inode))
			i_size_write(inode, *ppos);
		if (n < chunk || signal_pending(current))
			break;
	}

	if (total)
		invalidate_inode_pages2(inode->i_mapping);
	inode_unlock(inode);
	kvfree(bounce);
	return total ?: err;
}

static int iosfs_file_fsync(struct file *file, loff_t start, loff_t end, int datasync)
{
	struct iosfs_sb_info *sbi = file_inode(file)->i_sb->s_fs_info;
	struct iosfs_file_info *fi = file->private_data;
	struct ish_iosfs_op op = {
		.opcode = ISH_IOSFS_OP_FSYNC,
		.mount_id = sbi->mount_id,
		.fh = fi->fh,
		.flags = datasync ? 1 : 0,
	};

	return ish_host_ish_iosfs_call(&op);
}

static int iosfs_read_folio(struct file *file, struct folio *folio)
{
	struct inode *inode = folio->mapping->host;
	struct iosfs_sb_info *sbi = inode->i_sb->s_fs_info;
	struct iosfs_file_info *fi = file->private_data;
	size_t size = folio_size(folio);
	void *addr = kmap_local_folio(folio, 0);
	s64 n = iosfs_host_read(sbi, fi->fh, addr, size, folio_pos(folio));

	if (n >= 0 && n < size)
		memset(addr + n, 0, size - n);
	kunmap_local(addr);
	if (n >= 0)
		folio_mark_uptodate(folio);
	folio_unlock(folio);
	return n < 0 ? n : 0;
}

static const struct address_space_operations iosfs_aops = {
	.read_folio = iosfs_read_folio,
};

static const struct file_operations iosfs_file_fops = {
	.owner = THIS_MODULE,
	.open = iosfs_file_open,
	.release = iosfs_file_release,
	.read = iosfs_file_read,
	.write = iosfs_file_write,
	.llseek = generic_file_llseek,
	.fsync = iosfs_file_fsync,
	.mmap = generic_file_readonly_mmap,
};

static int iosfs_statfs(struct dentry *dentry, struct kstatfs *buf)
{
	struct iosfs_sb_info *sbi = dentry->d_sb->s_fs_info;
	struct ish_iosfs_statfs stfs = {};
	struct ish_iosfs_op op = {
		.opcode = ISH_IOSFS_OP_STATFS,
		.mount_id = sbi->mount_id,
		.stfs = &stfs,
	};
	int err = ish_host_ish_iosfs_call(&op);

	if (err < 0)
		return err;
	buf->f_type = dentry->d_sb->s_magic;
	buf->f_bsize = stfs.bsize ? stfs.bsize : PAGE_SIZE;
	buf->f_blocks = stfs.blocks;
	buf->f_bfree = stfs.bfree;
	buf->f_bavail = stfs.bavail;
	buf->f_files = stfs.files;
	buf->f_ffree = stfs.ffree;
	buf->f_namelen = stfs.namelen ? stfs.namelen : NAME_MAX;
	return 0;
}

static int iosfs_show_options(struct seq_file *m, struct dentry *root)
{
	struct iosfs_sb_info *sbi = root->d_sb->s_fs_info;

	seq_printf(m, ",id=%u", sbi->mount_id);
	if (sbi->unsafe)
		seq_puts(m, ",unsafe");
	return 0;
}

static const struct super_operations iosfs_super_ops = {
	.statfs = iosfs_statfs,
	.drop_inode = generic_delete_inode,
	.show_options = iosfs_show_options,
};

static void unescape_mount_path(char *dst, const char *src, size_t max_len)
{
	size_t di = 0;

	while (*src && di + 1 < max_len) {
		if (src[0] == '\\' && src[1] >= '0' && src[1] <= '3' &&
		    src[2] >= '0' && src[2] <= '7' && src[3] >= '0' && src[3] <= '7') {
			dst[di++] = (char)(((src[1] - '0') << 6) | ((src[2] - '0') << 3) | (src[3] - '0'));
			src += 4;
		} else {
			dst[di++] = *src++;
		}
	}
	dst[di] = '\0';
}

static bool option_has_id(const char *opts, const char *needle)
{
	size_t nlen = strlen(needle);
	const char *p = opts;

	while ((p = strstr(p, needle)) != NULL) {
		bool start_ok = (p == opts || p[-1] == ',');
		bool end_ok = (p[nlen] == '\0' || p[nlen] == ',');

		if (start_ok && end_ok)
			return true;
		p += nlen;
	}
	return false;
}

static bool find_mountpoint_in_proc(const char *proc_path, u32 mount_id, char *out, size_t out_size)
{
	struct file *file;
	char *buf;
	loff_t pos = 0;
	ssize_t len;
	char needle[32];
	char *cursor, *line;
	bool found = false;

	file = filp_open(proc_path, O_RDONLY, 0);
	if (IS_ERR(file))
		return false;

	buf = kvmalloc(64 << 10, GFP_KERNEL);
	if (!buf) {
		fput(file);
		return false;
	}

	len = kernel_read(file, buf, (64 << 10) - 1, &pos);
	fput(file);
	if (len <= 0) {
		kvfree(buf);
		return false;
	}
	buf[len] = '\0';

	snprintf(needle, sizeof(needle), "id=%u", mount_id);
	cursor = buf;
	while ((line = strsep(&cursor, "\n")) != NULL) {
		char *source = strsep(&line, " ");
		char *target = strsep(&line, " ");
		char *fstype = strsep(&line, " ");
		char *opts = strsep(&line, " ");

		if (!source || !target || !fstype || !opts)
			continue;
		if (strcmp(fstype, "ios") != 0 && strcmp(fstype, "ios-unsafe") != 0)
			continue;
		if (!option_has_id(opts, needle))
			continue;
		unescape_mount_path(out, target, out_size);
		found = true;
		break;
	}

	kvfree(buf);
	return found;
}

static void iosfs_record_mount_work(struct work_struct *work)
{
	struct iosfs_sb_info *sbi = container_of(to_delayed_work(work), struct iosfs_sb_info, record_work);
	char proc_path[64];
	char *target;
	bool found = false;
	pid_t pid = pid_nr(sbi->mounter_pid);

	target = kmalloc(PATH_MAX, GFP_KERNEL);
	if (!target)
		return;

	if (pid > 0) {
		snprintf(proc_path, sizeof(proc_path), "/proc/%d/mounts", pid);
		found = find_mountpoint_in_proc(proc_path, sbi->mount_id, target, PATH_MAX);
	}
	if (!found)
		found = find_mountpoint_in_proc("/proc/1/mounts", sbi->mount_id, target, PATH_MAX);

	if (found) {
		struct ish_iosfs_op op = {
			.opcode = ISH_IOSFS_OP_RECORD_MOUNT,
			.mount_id = sbi->mount_id,
			.path = target,
			.flags = sbi->unsafe ? 1 : 0,
		};

		ish_host_ish_iosfs_call(&op);
	} else if (++sbi->record_attempts < 20) {
		schedule_delayed_work(&sbi->record_work, msecs_to_jiffies(50));
	}
	kfree(target);
}

static void iosfs_host_umount(u32 mount_id, bool remove_bookmark)
{
	struct ish_iosfs_op op = {
		.opcode = ISH_IOSFS_OP_UMOUNT,
		.mount_id = mount_id,
		.flags = remove_bookmark ? 1 : 0,
	};

	ish_host_ish_iosfs_call(&op);
}

void ish_iosfs_pick_complete(void *cookie, s64 result, u32 mount_id)
{
	struct iosfs_pick *pick, *found = NULL;
	unsigned long irqflags;

	spin_lock_irqsave(&iosfs_pick_lock, irqflags);
	list_for_each_entry(pick, &iosfs_picks, list) {
		if (pick == cookie) {
			list_del(&pick->list);
			pick->result = result;
			pick->mount_id = mount_id;
			pick->finished = true;
			found = pick;
			break;
		}
	}
	spin_unlock_irqrestore(&iosfs_pick_lock, irqflags);

	if (found)
		complete(&found->done);
	else if (result == 0 && mount_id != 0)
		iosfs_host_umount(mount_id, false);
}

static int iosfs_pick_folder(bool unsafe, u32 *mount_id_out)
{
	struct iosfs_pick *pick;
	struct ish_iosfs_op op = {
		.opcode = ISH_IOSFS_OP_PICK,
		.flags = unsafe ? 1 : 0,
	};
	unsigned long irqflags;
	s64 err;
	int wait_err;

	pick = kzalloc(sizeof(*pick), GFP_KERNEL);
	if (!pick)
		return -ENOMEM;
	init_completion(&pick->done);

	spin_lock_irqsave(&iosfs_pick_lock, irqflags);
	list_add(&pick->list, &iosfs_picks);
	spin_unlock_irqrestore(&iosfs_pick_lock, irqflags);

	op.cookie = pick;
	err = ish_host_ish_iosfs_call(&op);
	if (err < 0) {
		spin_lock_irqsave(&iosfs_pick_lock, irqflags);
		if (!pick->finished)
			list_del(&pick->list);
		spin_unlock_irqrestore(&iosfs_pick_lock, irqflags);
		kfree(pick);
		return err;
	}

	wait_err = wait_for_completion_interruptible(&pick->done);

	spin_lock_irqsave(&iosfs_pick_lock, irqflags);
	if (!pick->finished) {
		list_del(&pick->list);
		spin_unlock_irqrestore(&iosfs_pick_lock, irqflags);
		op = (struct ish_iosfs_op){
			.opcode = ISH_IOSFS_OP_PICK_CANCEL,
			.cookie = pick,
		};
		ish_host_ish_iosfs_call(&op);
		kfree(pick);
		return wait_err ? wait_err : -EINTR;
	}
	err = pick->result;
	*mount_id_out = pick->mount_id;
	spin_unlock_irqrestore(&iosfs_pick_lock, irqflags);
	kfree(pick);

	if (wait_err) {
		if (err == 0 && *mount_id_out != 0)
			iosfs_host_umount(*mount_id_out, false);
		return wait_err;
	}
	return err < 0 ? err : 0;
}

enum {
	Opt_id,
	Opt_unsafe,
};

static const struct fs_parameter_spec iosfs_param_specs[] = {
	fsparam_u32("id", Opt_id),
	fsparam_flag("unsafe", Opt_unsafe),
	{}
};

static int iosfs_parse_param(struct fs_context *fc, struct fs_parameter *param)
{
	struct iosfs_fs_context *ctx = fc->fs_private;
	struct fs_parse_result result;
	int opt;

	opt = fs_parse(fc, iosfs_param_specs, param, &result);
	if (opt < 0)
		return opt;

	switch (opt) {
	case Opt_id:
		ctx->mount_id = result.uint_32;
		ctx->has_mount_id = true;
		break;
	case Opt_unsafe:
		ctx->unsafe = true;
		break;
	}
	return 0;
}

static int iosfs_fill_super(struct super_block *sb, struct fs_context *fc)
{
	struct iosfs_fs_context *ctx = fc->fs_private;
	bool picked = !ctx->has_mount_id;
	u32 mount_id = ctx->mount_id;
	struct iosfs_sb_info *sbi;
	struct ish_iosfs_stat st;
	struct ish_iosfs_op op = {
		.opcode = ISH_IOSFS_OP_STAT,
		.path = "",
		.st = &st,
	};
	struct inode *root;
	int err;

	if (picked) {
		err = iosfs_pick_folder(ctx->unsafe, &mount_id);
		if (err < 0)
			return err;
	}

	sbi = kzalloc(sizeof(*sbi), GFP_KERNEL);
	if (!sbi) {
		err = -ENOMEM;
		goto fail;
	}
	sbi->mount_id = mount_id;
	sbi->unsafe = ctx->unsafe;
	INIT_DELAYED_WORK(&sbi->record_work, iosfs_record_mount_work);

	sb->s_fs_info = sbi;
	sb->s_magic = ctx->unsafe ? IOSFS_UNSAFE_MAGIC : IOSFS_MAGIC;
	sb->s_blocksize = PAGE_SIZE;
	sb->s_blocksize_bits = PAGE_SHIFT;
	sb->s_maxbytes = MAX_LFS_FILESIZE;
	sb->s_time_gran = 1;
	sb->s_op = &iosfs_super_ops;
	sb->s_d_op = &iosfs_dentry_ops;

	op.mount_id = mount_id;
	err = ish_host_ish_iosfs_call(&op);
	if (err < 0)
		goto fail;
	st.mode = (st.mode & ~S_IFMT) | S_IFDIR;
	root = iosfs_make_inode(sb, &st);
	if (IS_ERR(root)) {
		err = PTR_ERR(root);
		goto fail;
	}
	sb->s_root = d_make_root(root);
	if (!sb->s_root) {
		err = -ENOMEM;
		goto fail;
	}

	if (picked) {
		sbi->mounter_pid = get_pid(task_pid(current));
		schedule_delayed_work(&sbi->record_work, msecs_to_jiffies(20));
	}
	return 0;

fail:
	sb->s_fs_info = NULL;
	kfree(sbi);
	if (picked)
		iosfs_host_umount(mount_id, false);
	return err;
}

static int iosfs_get_tree(struct fs_context *fc)
{
	return get_tree_nodev(fc, iosfs_fill_super);
}

static void iosfs_free_fc(struct fs_context *fc)
{
	kfree(fc->fs_private);
}

static const struct fs_context_operations iosfs_context_ops = {
	.parse_param = iosfs_parse_param,
	.get_tree = iosfs_get_tree,
	.free = iosfs_free_fc,
};

static struct file_system_type iosfs_unsafe_type;

static int iosfs_init_fs_context(struct fs_context *fc)
{
	struct iosfs_fs_context *ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);

	if (!ctx)
		return -ENOMEM;
	ctx->unsafe = fc->fs_type == &iosfs_unsafe_type;
	fc->fs_private = ctx;
	fc->ops = &iosfs_context_ops;
	return 0;
}

static void iosfs_kill_sb(struct super_block *sb)
{
	struct iosfs_sb_info *sbi = sb->s_fs_info;

	kill_anon_super(sb);
	if (sbi) {
		cancel_delayed_work_sync(&sbi->record_work);
		put_pid(sbi->mounter_pid);
		iosfs_host_umount(sbi->mount_id, system_state == SYSTEM_RUNNING);
		kfree(sbi);
	}
}

int ish_iosfs_mount(const char *target, u32 mount_id, bool unsafe)
{
	struct path path;
	char *options;
	int err;

	err = kern_path(target, LOOKUP_FOLLOW, &path);
	if (err < 0)
		return err;

	options = (char *)get_zeroed_page(GFP_KERNEL);
	if (!options) {
		path_put(&path);
		return -ENOMEM;
	}
	snprintf(options, PAGE_SIZE, "id=%u%s", mount_id, unsafe ? ",unsafe" : "");
	err = path_mount("ios", &path, unsafe ? "ios-unsafe" : "ios", 0, options);
	free_page((unsigned long)options);
	path_put(&path);
	return err;
}

static struct file_system_type iosfs_type = {
	.owner = THIS_MODULE,
	.name = "ios",
	.init_fs_context = iosfs_init_fs_context,
	.parameters = iosfs_param_specs,
	.kill_sb = iosfs_kill_sb,
};

static struct file_system_type iosfs_unsafe_type = {
	.owner = THIS_MODULE,
	.name = "ios-unsafe",
	.init_fs_context = iosfs_init_fs_context,
	.parameters = iosfs_param_specs,
	.kill_sb = iosfs_kill_sb,
};

static int __init iosfs_init(void)
{
	return register_filesystem(&iosfs_type) ?: register_filesystem(&iosfs_unsafe_type);
}
fs_initcall(iosfs_init);
