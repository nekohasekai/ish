// SPDX-License-Identifier: GPL-2.0-only
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/miscdevice.h>
#include <linux/slab.h>

#include "ish.h"

/*
 * /dev/clipboard. An open file is a copy of the pasteboard text taken when it was opened, which replaces the
 * pasteboard text on fsync and when it is closed after being written.
 */
#define PASTEBOARD_MAX (8 << 20)

struct pasteboard_file {
	char *data;
	size_t capacity;
	size_t length;
	bool written;
};

static int pasteboard_reserve(struct pasteboard_file *pasteboard, size_t length)
{
	size_t capacity;
	char *data;

	if (length <= pasteboard->capacity)
		return 0;
	if (length > PASTEBOARD_MAX)
		return -ENOSPC;
	capacity = roundup_pow_of_two(max_t(size_t, length, 1024));
	data = kvrealloc(pasteboard->data, capacity, GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	pasteboard->data = data;
	pasteboard->capacity = capacity;
	return 0;
}

static int pasteboard_open(struct inode *inode, struct file *file)
{
	struct pasteboard_file *pasteboard = kzalloc(sizeof(*pasteboard), GFP_KERNEL);
	int err;

	if (!pasteboard)
		return -ENOMEM;
	if (!(file->f_flags & O_TRUNC)) {
		size_t length = ish_host_ish_pasteboard_read(NULL, 0);

		err = pasteboard_reserve(pasteboard, length);
		if (err) {
			kfree(pasteboard);
			return err;
		}
		pasteboard->length = min_t(size_t, length,
					   ish_host_ish_pasteboard_read(pasteboard->data, length));
	}
	file->private_data = pasteboard;
	return 0;
}

static loff_t pasteboard_llseek(struct file *file, loff_t offset, int whence)
{
	struct pasteboard_file *pasteboard = file->private_data;

	return generic_file_llseek_size(file, offset, whence, PASTEBOARD_MAX, pasteboard->length);
}

static ssize_t pasteboard_read(struct file *file, char __user *buffer, size_t count, loff_t *position)
{
	struct pasteboard_file *pasteboard = file->private_data;

	return simple_read_from_buffer(buffer, count, position, pasteboard->data, pasteboard->length);
}

static ssize_t pasteboard_write(struct file *file, const char __user *buffer, size_t count, loff_t *position)
{
	struct pasteboard_file *pasteboard = file->private_data;
	ssize_t written;
	int err;

	if (file->f_flags & O_APPEND)
		*position = pasteboard->length;
	err = pasteboard_reserve(pasteboard, *position + count);
	if (err)
		return err;
	if (*position > pasteboard->length)
		memset(pasteboard->data + pasteboard->length, 0, *position - pasteboard->length);
	written = simple_write_to_buffer(pasteboard->data, pasteboard->capacity, position, buffer, count);
	if (written < 0)
		return written;
	pasteboard->length = max_t(size_t, pasteboard->length, *position);
	pasteboard->written = true;
	return written;
}

static int pasteboard_fsync(struct file *file, loff_t start, loff_t end, int datasync)
{
	struct pasteboard_file *pasteboard = file->private_data;

	ish_host_ish_pasteboard_write(pasteboard->data, pasteboard->length);
	pasteboard->written = false;
	return 0;
}

static int pasteboard_release(struct inode *inode, struct file *file)
{
	struct pasteboard_file *pasteboard = file->private_data;

	if (pasteboard->written || (file->f_flags & O_TRUNC))
		ish_host_ish_pasteboard_write(pasteboard->data, pasteboard->length);
	kvfree(pasteboard->data);
	kfree(pasteboard);
	return 0;
}

static const struct file_operations pasteboard_fops = {
	.owner = THIS_MODULE,
	.open = pasteboard_open,
	.read = pasteboard_read,
	.write = pasteboard_write,
	.llseek = pasteboard_llseek,
	.fsync = pasteboard_fsync,
	.release = pasteboard_release,
};

static struct miscdevice pasteboard_device = {
	.name = "clipboard",
	.minor = MISC_DYNAMIC_MINOR,
	.fops = &pasteboard_fops,
	.mode = 0666,
};
builtin_misc_device(pasteboard_device);
