// SPDX-License-Identifier: GPL-2.0-only
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/miscdevice.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include "internal.h"

#define LOCATION_MAX 128

struct location_file {
	struct mutex lock;
	u64 seq;
	char buf[LOCATION_MAX];
	size_t len;
	size_t pos;
};

static DEFINE_MUTEX(location_lock);
static DECLARE_WAIT_QUEUE_HEAD(location_wq);
static unsigned int location_open_count;
static u64 location_seq;
static char location_latest[LOCATION_MAX];
static size_t location_latest_len;

static bool location_has_update(u64 seq)
{
	return smp_load_acquire(&location_seq) != seq;
}

void ish_location_update(const char *data, size_t length)
{
	mutex_lock(&location_lock);
	location_latest_len = min_t(size_t, length, sizeof(location_latest));
	memcpy(location_latest, data, location_latest_len);
	smp_store_release(&location_seq, location_seq + 1);
	mutex_unlock(&location_lock);

	wake_up_interruptible_all(&location_wq);
}

static int location_open(struct inode *inode, struct file *file)
{
	struct location_file *lf = kzalloc(sizeof(*lf), GFP_KERNEL);

	if (!lf)
		return -ENOMEM;

	mutex_init(&lf->lock);

	mutex_lock(&location_lock);
	lf->seq = location_seq;
	if (++location_open_count == 1)
		ish_host_ish_location_start();
	mutex_unlock(&location_lock);

	file->private_data = lf;
	return stream_open(inode, file);
}

static int location_release(struct inode *inode, struct file *file)
{
	struct location_file *lf = file->private_data;

	mutex_lock(&location_lock);
	if (--location_open_count == 0)
		ish_host_ish_location_stop();
	mutex_unlock(&location_lock);

	kfree(lf);
	return 0;
}

static ssize_t location_read(struct file *file, char __user *buffer, size_t count, loff_t *ppos)
{
	struct location_file *lf = file->private_data;
	size_t to_copy;
	int err;

	if (!count)
		return 0;

	err = mutex_lock_interruptible(&lf->lock);
	if (err)
		return err;

	while (lf->pos == lf->len) {
		u64 seq = lf->seq;

		mutex_lock(&location_lock);
		if (location_seq != seq) {
			memcpy(lf->buf, location_latest, location_latest_len);
			lf->len = location_latest_len;
			lf->pos = 0;
			WRITE_ONCE(lf->seq, location_seq);
			mutex_unlock(&location_lock);
			break;
		}
		mutex_unlock(&location_lock);

		if (file->f_flags & O_NONBLOCK) {
			mutex_unlock(&lf->lock);
			return -EAGAIN;
		}

		mutex_unlock(&lf->lock);
		err = wait_event_interruptible(location_wq, location_has_update(seq));
		if (err)
			return err;
		err = mutex_lock_interruptible(&lf->lock);
		if (err)
			return err;
	}

	to_copy = min(count, lf->len - lf->pos);
	if (copy_to_user(buffer, lf->buf + lf->pos, to_copy)) {
		mutex_unlock(&lf->lock);
		return -EFAULT;
	}
	lf->pos += to_copy;
	mutex_unlock(&lf->lock);
	return to_copy;
}

static __poll_t location_poll(struct file *file, struct poll_table_struct *wait)
{
	struct location_file *lf = file->private_data;

	poll_wait(file, &location_wq, wait);
	if (READ_ONCE(lf->pos) < READ_ONCE(lf->len) || location_has_update(READ_ONCE(lf->seq)))
		return EPOLLIN | EPOLLRDNORM;
	return 0;
}

static const struct file_operations location_fops = {
	.owner = THIS_MODULE,
	.open = location_open,
	.read = location_read,
	.poll = location_poll,
	.release = location_release,
};

static struct miscdevice location_device = {
	.name = "location",
	.minor = MISC_DYNAMIC_MINOR,
	.fops = &location_fops,
	.mode = 0666,
};
builtin_misc_device(location_device);
