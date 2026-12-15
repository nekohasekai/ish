// SPDX-License-Identifier: GPL-2.0-only
#include <linux/backing-dev.h>
#include <linux/cleanup.h>
#include <linux/cred.h>
#include <linux/fs.h>
#include <linux/fs_context.h>
#include <linux/init.h>
#include <linux/kdev_t.h>
#include <linux/module.h>
#include <linux/namei.h>
#include <linux/pagemap.h>
#include <linux/slab.h>
#include <linux/statfs.h>
#include <linux/writeback.h>

#include "fakefs.h"

#define FAKEFS_MAGIC 0x66616b65
#define FAKEFS_READAHEAD 16

struct fakefs_super {
	spinlock_t lock;
	s64 version;
	unsigned long generation;
	unsigned long polled;
};

struct fakefs_inode {
	struct inode vfs_inode;
	struct mutex open_lock;
	unsigned int open_count;
	int fd;
	u64 changes;
	u64 refreshed;
	unsigned long refreshed_at;
};

static struct kmem_cache *fakefs_inode_cache;

static const struct inode_operations fakefs_file_inode_operations;
static const struct inode_operations fakefs_dir_inode_operations;
static const struct inode_operations fakefs_symlink_inode_operations;
static const struct file_operations fakefs_file_operations;
static const struct file_operations fakefs_dir_operations;
static const struct address_space_operations fakefs_address_space_operations;

static int fakefs_open(struct inode *inode, struct file *file);

static struct fakefs_inode *FAKEFS_I(struct inode *inode)
{
	return container_of(inode, struct fakefs_inode, vfs_inode);
}

DEFINE_FREE(fakefs_name, char *, if (_T) __putname(_T))

static char *fakefs_path(struct dentry *dentry, char **name)
{
	char *path;

	*name = __getname();
	if (!*name)
		return ERR_PTR(-ENOMEM);
	path = dentry_path_raw(dentry, *name, PATH_MAX);
	if (!IS_ERR(path) && !path[1])
		path++;
	return path;
}

static unsigned long fakefs_generation(struct super_block *sb)
{
	struct fakefs_super *fs = sb->s_fs_info;
	s64 version;

	if (time_before(jiffies, READ_ONCE(fs->polled) + HZ))
		return READ_ONCE(fs->generation);
	version = ish_host_fakefs_version();
	spin_lock(&fs->lock);
	if (version != fs->version) {
		fs->version = version;
		fs->generation++;
	}
	fs->polled = jiffies;
	spin_unlock(&fs->lock);
	return READ_ONCE(fs->generation);
}

static void fakefs_changed(struct inode *inode)
{
	spin_lock(&inode->i_lock);
	FAKEFS_I(inode)->changes++;
	spin_unlock(&inode->i_lock);
}

static bool fakefs_apply(struct inode *inode, const struct fakefs_file *file, u64 changes)
{
	struct fakefs_inode *info = FAKEFS_I(inode);
	struct timespec64 mtime;
	bool foreign = false;

	spin_lock(&inode->i_lock);
	if (info->changes == changes) {
		mtime = inode_get_mtime(inode);
		foreign = info->refreshed == changes &&
			  (file->size != i_size_read(inode) || file->mtime != mtime.tv_sec ||
			   file->mtime_nsec != mtime.tv_nsec);
		inode_set_atime(inode, file->atime, file->atime_nsec);
		inode_set_mtime(inode, file->mtime, file->mtime_nsec);
		inode_set_ctime(inode, file->ctime, file->ctime_nsec);
		set_nlink(inode, file->nlink);
		inode->i_blocks = file->blocks;
		i_size_write(inode, file->size);
		info->refreshed = changes;
		info->refreshed_at = jiffies;
	}
	spin_unlock(&inode->i_lock);
	return foreign;
}

static int fakefs_refresh(struct dentry *dentry)
{
	struct inode *inode = d_inode(dentry);
	struct fakefs_inode *info = FAKEFS_I(inode);
	struct fakefs_file file;
	char *name __free(fakefs_name) = NULL;
	char *path = fakefs_path(dentry, &name);
	u64 changes;
	int error;
	int fd;

	if (IS_ERR(path))
		return PTR_ERR(path);
	mutex_lock(&info->open_lock);
	fd = info->fd;
	if (fd < 0 && !inode->i_nlink) {
		mutex_unlock(&info->open_lock);
		return 0;
	}
	changes = READ_ONCE(info->changes);
	error = ish_host_fakefs_stat(fd, path, &file);
	mutex_unlock(&info->open_lock);
	if (error)
		return error;
	if (fakefs_apply(inode, &file, changes))
		invalidate_inode_pages2(inode->i_mapping);
	return 0;
}

static int fakefs_getattr(struct mnt_idmap *idmap, const struct path *path, struct kstat *stat, u32 request_mask,
			  unsigned int flags)
{
	struct inode *inode = d_inode(path->dentry);
	struct fakefs_inode *info = FAKEFS_I(inode);

	if (READ_ONCE(info->refreshed) != READ_ONCE(info->changes) ||
	    time_after(jiffies, READ_ONCE(info->refreshed_at) + HZ))
		fakefs_refresh(path->dentry);
	generic_fillattr(idmap, request_mask, inode, stat);
	return 0;
}

static int fakefs_setattr(struct mnt_idmap *idmap, struct dentry *dentry, struct iattr *attr)
{
	struct inode *inode = d_inode(dentry);
	struct fakefs_inode *info = FAKEFS_I(inode);
	unsigned int valid = attr->ia_valid;
	int error;

	error = setattr_prepare(idmap, dentry, attr);
	if (error)
		return error;
	if (valid & (ATTR_SIZE | ATTR_ATIME | ATTR_MTIME)) {
		struct fakefs_file times = {
			.atime = attr->ia_atime.tv_sec,
			.atime_nsec = attr->ia_atime.tv_nsec,
			.mtime = attr->ia_mtime.tv_sec,
			.mtime_nsec = attr->ia_mtime.tv_nsec,
		};
		char *name __free(fakefs_name) = NULL;
		char *path = fakefs_path(dentry, &name);
		int fd;

		if (IS_ERR(path))
			return PTR_ERR(path);
		mutex_lock(&info->open_lock);
		fd = info->fd;
		if (valid & ATTR_SIZE) {
			truncate_setsize(inode, attr->ia_size);
			error = ish_host_fakefs_truncate(fd, path, attr->ia_size);
		} else {
			error = ish_host_fakefs_utimens(fd, path, &times,
							     (valid & ATTR_ATIME ? FAKEFS_ATIME : 0) |
							     (valid & ATTR_MTIME ? FAKEFS_MTIME : 0));
		}
		mutex_unlock(&info->open_lock);
		fakefs_changed(inode);
		if (error)
			return error;
	}
	setattr_copy(idmap, inode, attr);
	if (valid & (ATTR_MODE | ATTR_UID | ATTR_GID)) {
		struct fakefs_node node = {
			.inode = inode->i_ino,
			.mode = inode->i_mode,
			.uid = i_uid_read(inode),
			.gid = i_gid_read(inode),
			.rdev = new_encode_dev(inode->i_rdev),
		};

		error = ish_host_fakefs_setattr(&node);
	}
	return error;
}

static int fakefs_test(struct inode *inode, void *data)
{
	const struct fakefs_node *node = data;

	return inode->i_ino == node->inode && !((inode->i_mode ^ node->mode) & S_IFMT) && inode->i_nlink;
}

static int fakefs_set(struct inode *inode, void *data)
{
	const struct fakefs_node *node = data;

	inode->i_ino = node->inode;
	inode->i_mode = node->mode;
	return 0;
}

static struct inode *fakefs_iget(struct super_block *sb, struct fakefs_node *node, const struct fakefs_file *file)
{
	struct inode *inode = iget5_locked(sb, node->inode, fakefs_test, fakefs_set, node);

	if (!inode)
		return ERR_PTR(-ENOMEM);
	if (!(inode->i_state & I_NEW))
		return inode;
	i_uid_write(inode, node->uid);
	i_gid_write(inode, node->gid);
	inode->i_flags |= S_NOCMTIME;
	fakefs_apply(inode, file, 0);
	switch (inode->i_mode & S_IFMT) {
	case S_IFREG:
		inode->i_op = &fakefs_file_inode_operations;
		inode->i_fop = &fakefs_file_operations;
		inode->i_mapping->a_ops = &fakefs_address_space_operations;
		break;
	case S_IFDIR:
		inode->i_op = &fakefs_dir_inode_operations;
		inode->i_fop = &fakefs_dir_operations;
		break;
	case S_IFLNK:
		inode->i_op = &fakefs_symlink_inode_operations;
		break;
	default:
		inode->i_op = &fakefs_file_inode_operations;
		init_special_inode(inode, inode->i_mode, new_decode_dev(node->rdev));
	}
	unlock_new_inode(inode);
	return inode;
}

static int fakefs_d_revalidate(struct dentry *dentry, unsigned int flags)
{
	struct fakefs_super *fs = dentry->d_sb->s_fs_info;
	struct fakefs_node node;
	struct fakefs_file file;
	struct inode *inode;
	char *name __free(fakefs_name) = NULL;
	unsigned long generation;
	char *path;
	int error;

	if (time_before(jiffies, READ_ONCE(fs->polled) + HZ) &&
	    READ_ONCE(dentry->d_time) == READ_ONCE(fs->generation))
		return 1;
	if (flags & LOOKUP_RCU)
		return -ECHILD;
	generation = fakefs_generation(dentry->d_sb);
	if (dentry->d_time == generation)
		return 1;
	path = fakefs_path(dentry, &name);
	if (IS_ERR(path))
		return PTR_ERR(path);
	error = ish_host_fakefs_lookup(path, &node, &file);
	inode = d_inode(dentry);
	if (inode ? error || !fakefs_test(inode, &node) : error != -ENOENT)
		return 0;
	dentry->d_time = generation;
	return 1;
}

static const struct dentry_operations fakefs_dentry_operations = {
	.d_revalidate = fakefs_d_revalidate,
};

static struct dentry *fakefs_lookup(struct inode *dir, struct dentry *dentry, unsigned int flags)
{
	struct fakefs_node node;
	struct fakefs_file file;
	struct inode *inode = NULL;
	char *name __free(fakefs_name) = NULL;
	char *path = fakefs_path(dentry, &name);
	int error;

	if (IS_ERR(path))
		return ERR_CAST(path);
	dentry->d_time = fakefs_generation(dir->i_sb);
	error = ish_host_fakefs_lookup(path, &node, &file);
	if (!error)
		inode = fakefs_iget(dir->i_sb, &node, &file);
	else if (error != -ENOENT)
		inode = ERR_PTR(error);
	return d_splice_alias(inode, dentry);
}

static int fakefs_make(struct inode *dir, struct dentry *dentry, umode_t mode, dev_t rdev, const char *target,
		       bool open)
{
	struct fakefs_node node = {
		.mode = mode,
		.uid = from_kuid(&init_user_ns, current_fsuid()),
		.gid = from_kgid(&init_user_ns, current_fsgid()),
		.rdev = new_encode_dev(rdev),
	};
	struct fakefs_file file;
	struct inode *inode;
	char *name __free(fakefs_name) = NULL;
	char *path = fakefs_path(dentry, &name);
	s64 fd;

	if (IS_ERR(path))
		return PTR_ERR(path);
	if (dir->i_mode & S_ISGID) {
		node.gid = i_gid_read(dir);
		if (S_ISDIR(mode))
			node.mode |= S_ISGID;
	}
	dentry->d_time = fakefs_generation(dir->i_sb);
	fd = ish_host_fakefs_create(path, &node, target, &file, open);
	if (fd < 0)
		return fd;
	fakefs_changed(dir);
	inode = fakefs_iget(dir->i_sb, &node, &file);
	if (IS_ERR(inode)) {
		if (open)
			ish_host_fakefs_close(fd);
		return PTR_ERR(inode);
	}
	if (open)
		FAKEFS_I(inode)->fd = fd;
	d_instantiate(dentry, inode);
	return 0;
}

static int fakefs_atomic_open(struct inode *dir, struct dentry *dentry, struct file *file, unsigned int flags,
			      umode_t mode)
{
	struct dentry *found = NULL;
	struct fakefs_inode *info;
	int error;

	if (d_in_lookup(dentry)) {
		found = fakefs_lookup(dir, dentry, 0);
		if (IS_ERR(found))
			return PTR_ERR(found);
		if (found)
			dentry = found;
	}
	if (!(flags & O_CREAT) || d_really_is_positive(dentry))
		return finish_no_open(file, found);
	error = fakefs_make(dir, dentry, mode, 0, NULL, true);
	if (error)
		return error;
	file->f_mode |= FMODE_CREATED;
	error = finish_open(file, dentry, fakefs_open);
	info = FAKEFS_I(d_inode(dentry));
	mutex_lock(&info->open_lock);
	if (!info->open_count && info->fd >= 0) {
		ish_host_fakefs_close(info->fd);
		info->fd = -1;
	}
	mutex_unlock(&info->open_lock);
	return error;
}

static int fakefs_create(struct mnt_idmap *idmap, struct inode *dir, struct dentry *dentry, umode_t mode,
			 bool exclusive)
{
	return fakefs_make(dir, dentry, mode, 0, NULL, false);
}

static int fakefs_mknod(struct mnt_idmap *idmap, struct inode *dir, struct dentry *dentry, umode_t mode,
			dev_t rdev)
{
	return fakefs_make(dir, dentry, mode, rdev, NULL, false);
}

static int fakefs_mkdir(struct mnt_idmap *idmap, struct inode *dir, struct dentry *dentry, umode_t mode)
{
	return fakefs_make(dir, dentry, S_IFDIR | mode, 0, NULL, false);
}

static int fakefs_symlink(struct mnt_idmap *idmap, struct inode *dir, struct dentry *dentry, const char *target)
{
	return fakefs_make(dir, dentry, S_IFLNK | 0777, 0, target, false);
}

static int fakefs_link(struct dentry *from, struct inode *dir, struct dentry *to)
{
	struct inode *inode = d_inode(from);
	char *from_name __free(fakefs_name) = NULL;
	char *to_name __free(fakefs_name) = NULL;
	char *from_path = fakefs_path(from, &from_name);
	char *to_path = fakefs_path(to, &to_name);
	int error;

	if (IS_ERR(from_path))
		return PTR_ERR(from_path);
	if (IS_ERR(to_path))
		return PTR_ERR(to_path);
	to->d_time = fakefs_generation(dir->i_sb);
	error = ish_host_fakefs_link(from_path, to_path, inode->i_ino);
	if (error)
		return error;
	fakefs_changed(dir);
	fakefs_changed(inode);
	inc_nlink(inode);
	ihold(inode);
	d_instantiate(to, inode);
	return 0;
}

static void fakefs_drop(struct inode *inode)
{
	if (S_ISDIR(inode->i_mode))
		clear_nlink(inode);
	else
		drop_nlink(inode);
	fakefs_changed(inode);
}

static int fakefs_unlink(struct inode *dir, struct dentry *dentry)
{
	struct inode *inode = d_inode(dentry);
	char *name __free(fakefs_name) = NULL;
	char *path = fakefs_path(dentry, &name);
	int error;

	if (IS_ERR(path))
		return PTR_ERR(path);
	error = ish_host_fakefs_unlink(path, inode->i_ino, S_ISDIR(inode->i_mode));
	if (error)
		return error;
	fakefs_changed(dir);
	fakefs_drop(inode);
	return 0;
}

static int fakefs_rename(struct mnt_idmap *idmap, struct inode *from_dir, struct dentry *from,
			 struct inode *to_dir, struct dentry *to, unsigned int flags)
{
	struct inode *inode = d_inode(from);
	struct inode *victim = d_inode(to);
	char *from_name __free(fakefs_name) = NULL;
	char *to_name __free(fakefs_name) = NULL;
	char *from_path = fakefs_path(from, &from_name);
	char *to_path = fakefs_path(to, &to_name);
	int error;

	if (flags & ~RENAME_NOREPLACE)
		return -EINVAL;
	if (IS_ERR(from_path))
		return PTR_ERR(from_path);
	if (IS_ERR(to_path))
		return PTR_ERR(to_path);
	error = ish_host_fakefs_rename(from_path, to_path, victim ? victim->i_ino : 0,
					    S_ISDIR(inode->i_mode));
	if (error)
		return error;
	fakefs_changed(from_dir);
	fakefs_changed(to_dir);
	fakefs_changed(inode);
	if (victim)
		fakefs_drop(victim);
	return 0;
}

static const char *fakefs_get_link(struct dentry *dentry, struct inode *inode, struct delayed_call *done)
{
	char *name __free(fakefs_name) = NULL;
	char *buffer __free(fakefs_name) = NULL;
	char *path;
	char *target;
	s64 length;

	if (!dentry)
		return ERR_PTR(-ECHILD);
	path = fakefs_path(dentry, &name);
	if (IS_ERR(path))
		return path;
	buffer = __getname();
	if (!buffer)
		return ERR_PTR(-ENOMEM);
	length = ish_host_fakefs_readlink(path, buffer, PATH_MAX);
	if (length < 0)
		return ERR_PTR(length);
	target = kmemdup_nul(buffer, length, GFP_KERNEL);
	if (!target)
		return ERR_PTR(-ENOMEM);
	if (cmpxchg(&inode->i_link, NULL, target))
		kfree(target);
	return inode->i_link;
}

static const struct inode_operations fakefs_file_inode_operations = {
	.setattr = fakefs_setattr,
	.getattr = fakefs_getattr,
};

static const struct inode_operations fakefs_dir_inode_operations = {
	.lookup = fakefs_lookup,
	.atomic_open = fakefs_atomic_open,
	.create = fakefs_create,
	.mknod = fakefs_mknod,
	.mkdir = fakefs_mkdir,
	.symlink = fakefs_symlink,
	.link = fakefs_link,
	.unlink = fakefs_unlink,
	.rmdir = fakefs_unlink,
	.rename = fakefs_rename,
	.setattr = fakefs_setattr,
	.getattr = fakefs_getattr,
};

static const struct inode_operations fakefs_symlink_inode_operations = {
	.get_link = fakefs_get_link,
	.setattr = fakefs_setattr,
	.getattr = fakefs_getattr,
};

static int fakefs_open(struct inode *inode, struct file *file)
{
	struct fakefs_inode *info = FAKEFS_I(inode);
	struct fakefs_file attributes;
	bool foreign = false;

	mutex_lock(&info->open_lock);
	if (info->fd < 0) {
		char *name __free(fakefs_name) = NULL;
		char *path = fakefs_path(file->f_path.dentry, &name);
		u64 changes = READ_ONCE(info->changes);
		s64 fd = IS_ERR(path) ? PTR_ERR(path) : ish_host_fakefs_open(path, &attributes);

		if (fd < 0) {
			mutex_unlock(&info->open_lock);
			return fd;
		}
		info->fd = fd;
		foreign = fakefs_apply(inode, &attributes, changes);
	}
	info->open_count++;
	mutex_unlock(&info->open_lock);
	if (foreign)
		invalidate_inode_pages2(inode->i_mapping);
	return 0;
}

static int fakefs_release(struct inode *inode, struct file *file)
{
	struct fakefs_inode *info = FAKEFS_I(inode);

	mutex_lock(&info->open_lock);
	if (!--info->open_count) {
		filemap_write_and_wait(inode->i_mapping);
		ish_host_fakefs_close(info->fd);
		info->fd = -1;
	}
	mutex_unlock(&info->open_lock);
	return 0;
}

static int fakefs_fsync(struct file *file, loff_t start, loff_t end, int datasync)
{
	int error = file_write_and_wait_range(file, start, end);

	if (error)
		return error;
	return ish_host_fakefs_sync(FAKEFS_I(file_inode(file))->fd);
}

static const struct file_operations fakefs_file_operations = {
	.llseek = generic_file_llseek,
	.read_iter = generic_file_read_iter,
	.write_iter = generic_file_write_iter,
	.mmap = generic_file_mmap,
	.open = fakefs_open,
	.release = fakefs_release,
	.fsync = fakefs_fsync,
	.splice_read = filemap_splice_read,
	.splice_write = iter_file_splice_write,
};

static int fakefs_iterate(struct file *file, struct dir_context *ctx)
{
	struct fakefs_entry entry;
	char *name __free(fakefs_name) = NULL;
	char *path;
	s64 result;

	if (!dir_emit_dots(file, ctx))
		return 0;
	path = fakefs_path(file->f_path.dentry, &name);
	if (IS_ERR(path))
		return PTR_ERR(path);
	while ((result = ish_host_fakefs_readdir(&file->private_data, path, ctx->pos - 2, &entry)) > 0) {
		if (!dir_emit(ctx, entry.name, entry.length, entry.inode, entry.type))
			return 0;
		ctx->pos++;
	}
	return result;
}

static int fakefs_release_dir(struct inode *inode, struct file *file)
{
	ish_host_fakefs_closedir(file->private_data);
	return 0;
}

static const struct file_operations fakefs_dir_operations = {
	.llseek = generic_file_llseek,
	.read = generic_read_dir,
	.iterate_shared = fakefs_iterate,
	.release = fakefs_release_dir,
	.fsync = fakefs_fsync,
};

static void fakefs_read(struct inode *inode, struct folio **folios, unsigned int count)
{
	struct fakefs_buffer buffers[FAKEFS_READAHEAD];
	unsigned int i;
	s64 length;

	for (i = 0; i < count; i++) {
		buffers[i].data = folio_address(folios[i]);
		buffers[i].size = folio_size(folios[i]);
	}
	length = ish_host_fakefs_read(FAKEFS_I(inode)->fd, buffers, count, folio_pos(folios[0]));
	for (i = 0; i < count; i++) {
		size_t size = folio_size(folios[i]);
		size_t filled = clamp_t(s64, length, 0, size);

		folio_zero_segment(folios[i], filled, size);
		folio_end_read(folios[i], length >= 0);
		if (length > 0)
			length -= filled;
	}
}

static int fakefs_read_folio(struct file *file, struct folio *folio)
{
	fakefs_read(folio->mapping->host, &folio, 1);
	return 0;
}

static void fakefs_readahead(struct readahead_control *control)
{
	struct folio *folios[FAKEFS_READAHEAD];
	unsigned int count;

	do {
		for (count = 0; count < FAKEFS_READAHEAD; count++) {
			folios[count] = readahead_folio(control);
			if (!folios[count])
				break;
		}
		if (count)
			fakefs_read(control->mapping->host, folios, count);
	} while (count == FAKEFS_READAHEAD);
}

static int fakefs_writepages(struct address_space *mapping, struct writeback_control *wbc)
{
	struct inode *inode = mapping->host;
	struct folio *folio = NULL;
	int error;

	while ((folio = writeback_iter(mapping, wbc, folio, &error))) {
		loff_t start = folio_pos(folio);
		loff_t end = min_t(loff_t, start + folio_size(folio), i_size_read(inode));
		s64 written = 0;

		folio_start_writeback(folio);
		folio_unlock(folio);
		if (end > start)
			written = ish_host_fakefs_write(FAKEFS_I(inode)->fd, folio_address(folio), end - start,
							     start);
		error = min_t(s64, written, 0);
		if (error)
			mapping_set_error(mapping, error);
		folio_end_writeback(folio);
	}
	fakefs_changed(inode);
	return error;
}

static int fakefs_write_begin(struct file *file, struct address_space *mapping, loff_t pos, unsigned int len,
			      struct folio **foliop, void **fsdata)
{
	struct folio *folio = __filemap_get_folio(mapping, pos >> PAGE_SHIFT, FGP_WRITEBEGIN,
						  mapping_gfp_mask(mapping));

	if (IS_ERR(folio))
		return PTR_ERR(folio);
	if (!folio_test_uptodate(folio) && folio_pos(folio) >= i_size_read(mapping->host)) {
		folio_zero_range(folio, 0, folio_size(folio));
		folio_mark_uptodate(folio);
	}
	*foliop = folio;
	return 0;
}

static int fakefs_write_end(struct file *file, struct address_space *mapping, loff_t pos, unsigned int len,
			    unsigned int copied, struct folio *folio, void *fsdata)
{
	struct inode *inode = mapping->host;
	struct fakefs_inode *info = FAKEFS_I(inode);
	s64 written = ish_host_fakefs_write(info->fd, folio_address(folio) + offset_in_folio(folio, pos),
						 copied, pos);

	if (written > 0) {
		if (written == folio_size(folio))
			folio_mark_uptodate(folio);
		spin_lock(&inode->i_lock);
		info->changes++;
		if (pos + written > i_size_read(inode))
			i_size_write(inode, pos + written);
		spin_unlock(&inode->i_lock);
	}
	folio_unlock(folio);
	folio_put(folio);
	return written;
}

static const struct address_space_operations fakefs_address_space_operations = {
	.read_folio = fakefs_read_folio,
	.readahead = fakefs_readahead,
	.writepages = fakefs_writepages,
	.dirty_folio = filemap_dirty_folio,
	.write_begin = fakefs_write_begin,
	.write_end = fakefs_write_end,
};

static struct inode *fakefs_alloc_inode(struct super_block *sb)
{
	struct fakefs_inode *info = alloc_inode_sb(sb, fakefs_inode_cache, GFP_KERNEL);

	if (!info)
		return NULL;
	info->open_count = 0;
	info->fd = -1;
	info->changes = 0;
	info->refreshed = 0;
	return &info->vfs_inode;
}

static void fakefs_free_inode(struct inode *inode)
{
	if (S_ISLNK(inode->i_mode))
		kfree(inode->i_link);
	kmem_cache_free(fakefs_inode_cache, FAKEFS_I(inode));
}

static int fakefs_statfs(struct dentry *dentry, struct kstatfs *stat)
{
	struct fakefs_space space;
	int error = ish_host_fakefs_statfs(&space);

	if (error)
		return error;
	stat->f_type = FAKEFS_MAGIC;
	stat->f_bsize = space.block_size;
	stat->f_blocks = space.blocks;
	stat->f_bfree = space.blocks_free;
	stat->f_bavail = space.blocks_available;
	stat->f_files = space.files;
	stat->f_ffree = space.files_free;
	stat->f_namelen = NAME_MAX;
	return 0;
}

static int fakefs_sync_fs(struct super_block *sb, int wait)
{
	return wait ? ish_host_fakefs_sync(-1) : 0;
}

static const struct super_operations fakefs_super_operations = {
	.alloc_inode = fakefs_alloc_inode,
	.free_inode = fakefs_free_inode,
	.statfs = fakefs_statfs,
	.sync_fs = fakefs_sync_fs,
};

static int fakefs_fill_super(struct super_block *sb, struct fs_context *fc)
{
	struct fakefs_super *fs = kzalloc(sizeof(*fs), GFP_KERNEL);
	struct fakefs_node node;
	struct fakefs_file file;
	struct inode *inode;
	int error;

	if (!fs)
		return -ENOMEM;
	spin_lock_init(&fs->lock);
	fs->version = ish_host_fakefs_version();
	fs->polled = jiffies;
	sb->s_fs_info = fs;
	sb->s_magic = FAKEFS_MAGIC;
	sb->s_op = &fakefs_super_operations;
	sb->s_d_op = &fakefs_dentry_operations;
	sb->s_maxbytes = MAX_LFS_FILESIZE;
	sb->s_blocksize = PAGE_SIZE;
	sb->s_blocksize_bits = PAGE_SHIFT;
	sb->s_time_gran = 1;
	sb->s_flags |= SB_NOATIME;
	error = super_setup_bdi(sb);
	if (error)
		return error;
	error = ish_host_fakefs_lookup("", &node, &file);
	if (error)
		return error;
	inode = fakefs_iget(sb, &node, &file);
	if (IS_ERR(inode))
		return PTR_ERR(inode);
	sb->s_root = d_make_root(inode);
	return sb->s_root ? 0 : -ENOMEM;
}

static int fakefs_get_tree(struct fs_context *fc)
{
	return get_tree_single(fc, fakefs_fill_super);
}

static const struct fs_context_operations fakefs_context_operations = {
	.get_tree = fakefs_get_tree,
};

static int fakefs_init_fs_context(struct fs_context *fc)
{
	fc->ops = &fakefs_context_operations;
	return 0;
}

static void fakefs_kill_sb(struct super_block *sb)
{
	kill_anon_super(sb);
	kfree(sb->s_fs_info);
}

static struct file_system_type fakefs_type = {
	.owner = THIS_MODULE,
	.name = "fakefs",
	.init_fs_context = fakefs_init_fs_context,
	.kill_sb = fakefs_kill_sb,
};

static void fakefs_init_once(void *object)
{
	struct fakefs_inode *info = object;

	mutex_init(&info->open_lock);
	inode_init_once(&info->vfs_inode);
}

static int __init fakefs_init(void)
{
	fakefs_inode_cache = kmem_cache_create("fakefs_inode", sizeof(struct fakefs_inode), 0,
					       SLAB_RECLAIM_ACCOUNT | SLAB_ACCOUNT, fakefs_init_once);
	if (!fakefs_inode_cache)
		return -ENOMEM;
	return register_filesystem(&fakefs_type);
}
fs_initcall(fakefs_init);
