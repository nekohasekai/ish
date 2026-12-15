// SPDX-License-Identifier: GPL-2.0-only
#include <linux/blkdev.h>
#include <linux/fs.h>
#include <linux/fs_struct.h>
#include <linux/gfp.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/mod_devicetable.h>
#include <linux/mount.h>
#include <linux/mutex.h>
#include <linux/panic_notifier.h>
#include <linux/platform_device.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/syscalls.h>
#include <linux/utsname.h>
#include <linux/vmstat.h>
#include <linux/workqueue.h>
#include <uapi/linux/fs.h>

#include "internal.h"

extern int do_rmdir(int dfd, struct filename *name);
extern int do_unlinkat(int dfd, struct filename *name);

extern int ext4_trim_fs(struct super_block *sb, struct fstrim_range *range);

#define RECLAIM_BATCH_MAX 256
#define RECLAIM_NORMAL_RESERVE_BYTES (16ULL << 20)
#define RECLAIM_AGGRESSIVE_RESERVE_BYTES (4ULL << 20)

static DEFINE_MUTEX(reclaim_lock);

static int freeze_root(bool freeze)
{
	struct path root;
	int err;

	get_fs_root(current->fs, &root);
	if (freeze)
		err = freeze_super(root.mnt->mnt_sb, FREEZE_HOLDER_KERNEL);
	else
		err = thaw_super(root.mnt->mnt_sb, FREEZE_HOLDER_KERNEL);
	path_put(&root);
	return err;
}

static void set_hostname(const char *name, size_t length)
{
	struct new_utsname *uts = &init_uts_ns.name;

	length = min_t(size_t, length, __NEW_UTS_LEN);
	down_write(&uts_sem);
	memcpy(uts->nodename, name, length);
	memset(uts->nodename + length, 0, sizeof(uts->nodename) - length);
	uts_proc_notify(UTS_PROC_HOSTNAME);
	up_write(&uts_sem);
}

ssize_t ish_read_file(const char *path, void *data, size_t length)
{
	struct file *file = filp_open(path, O_RDONLY, 0);
	loff_t position = 0;
	ssize_t total = 0;

	if (IS_ERR(file))
		return PTR_ERR(file);
	while (total < length) {
		ssize_t n = kernel_read(file, data + total, length - total, &position);

		if (n <= 0) {
			total = total ?: n;
			break;
		}
		total += n;
	}
	fput(file);
	return total;
}

ssize_t ish_write_file(const char *path, const void *data, size_t length)
{
	struct file *file = filp_open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	loff_t position = 0;
	ssize_t count;

	if (IS_ERR(file))
		return PTR_ERR(file);
	count = kernel_write(file, data, length, &position);
	fput(file);
	return count;
}

static void reclaim_free_ram(bool aggressive)
{
	const gfp_t gfp = __GFP_NORETRY | __GFP_NOWARN | __GFP_NOMEMALLOC;
	unsigned long reserve =
		(aggressive ? RECLAIM_AGGRESSIVE_RESERVE_BYTES : RECLAIM_NORMAL_RESERVE_BYTES) >> PAGE_SHIFT;
	unsigned int min_order = aggressive ? 0 : 2;
	struct ish_ram_range *ranges;
	LIST_HEAD(pages);
	struct page *page, *tmp;
	unsigned int order;
	size_t count = 0;

	ranges = kmalloc_array(RECLAIM_BATCH_MAX, sizeof(*ranges), GFP_KERNEL);
	if (!ranges)
		return;

	for (order = MAX_PAGE_ORDER; ; order--) {
		unsigned long step = 1UL << order;

		while (global_zone_page_state(NR_FREE_PAGES) > reserve + step) {
			page = alloc_pages(gfp, order);
			if (!page)
				break;
			page->private = order;
			list_add(&page->lru, &pages);
			ranges[count].start = page_to_phys(page);
			ranges[count].end = ranges[count].start + (PAGE_SIZE << order);
			count++;
			if (count == RECLAIM_BATCH_MAX) {
				ish_host_ish_reclaim_ram(ranges, count);
				count = 0;
				cond_resched();
			}
		}
		if (order == min_order)
			break;
	}

	if (count > 0)
		ish_host_ish_reclaim_ram(ranges, count);

	list_for_each_entry_safe(page, tmp, &pages, lru) {
		order = (unsigned int)page->private;
		page->private = 0;
		list_del_init(&page->lru);
		__free_pages(page, order);
	}

	kfree(ranges);
}

static void trim_root_fs(void)
{
	struct fstrim_range range = {
		.len = U64_MAX,
	};
	struct super_block *sb;
	struct path root;

	get_fs_root(current->fs, &root);
	sb = root.mnt->mnt_sb;
	if (!strcmp(sb->s_type->name, "ext4") && !sb_rdonly(sb) && bdev_max_discard_sectors(sb->s_bdev) &&
	    !mnt_want_write(root.mnt)) {
		ext4_trim_fs(sb, &range);
		mnt_drop_write(root.mnt);
	}
	path_put(&root);
}

static void write_sysctl(const char *path, const char *value)
{
	struct file *file = filp_open(path, O_WRONLY, 0);
	loff_t position = 0;

	if (IS_ERR(file))
		return;
	kernel_write(file, value, strlen(value), &position);
	fput(file);
}

static void reclaim_memory(bool aggressive)
{
	mutex_lock(&reclaim_lock);
	if (aggressive)
		ksys_sync();
	trim_root_fs();
	write_sysctl("/proc/sys/vm/drop_caches", "4\n");
	write_sysctl("/proc/sys/vm/drop_caches", "3\n");
	write_sysctl("/proc/sys/vm/compact_memory", "1\n");
	drain_all_pages(NULL);
	reclaim_free_ram(aggressive);
	mutex_unlock(&reclaim_lock);
}

struct slow_request {
	struct work_struct work;
	struct ish_request request;
};

static void slow_request_work(struct work_struct *work)
{
	struct slow_request *slow = container_of(work, struct slow_request, work);
	const struct ish_request *request = &slow->request;
	s64 result = 0;

	switch (request->type) {
	case ISH_START_SESSION:
		result = ish_start_session(request);
		break;
	case ISH_SYNC:
		ksys_sync();
		break;
	case ISH_FREEZE:
		result = freeze_root(true);
		break;
	case ISH_THAW:
		result = freeze_root(false);
		break;
	case ISH_RECLAIM:
		reclaim_memory(request->flags != 0);
		break;
	case ISH_IOSFS_MOUNT:
		result = ish_iosfs_mount(request->path, request->mount_id, request->flags != 0);
		break;
	case ISH_READ_FILE:
		result = ish_read_file(request->path, request->out_data, request->length);
		break;
	case ISH_WRITE_FILE:
		result = ish_write_file(request->path, request->data, request->length);
		break;
	case ISH_UNLINK:
		result = do_unlinkat(AT_FDCWD, getname_kernel(request->path));
		break;
	case ISH_RMDIR:
		result = do_rmdir(AT_FDCWD, getname_kernel(request->path));
		break;
	case ISH_SET_RESOLV_CONF:
		result = ish_write_file("/etc/resolv.conf", request->data, request->length);
		break;
	}
	ish_host_ish_finish(request->cookie, result);
	kfree(slow);
}

static irqreturn_t host_interrupt(int irq, void *data)
{
	ish_host_ish_acknowledge();
	return IRQ_WAKE_THREAD;
}

static irqreturn_t host_requests(int irq, void *data)
{
	struct ish_request request;
	struct slow_request *slow;

	while (ish_host_ish_next(&request)) {
		switch (request.type) {
		case ISH_TERMINAL_INPUT:
		case ISH_TERMINAL_READY:
		case ISH_TERMINAL_RESIZE:
		case ISH_TERMINAL_CLOSE:
			ish_terminal_request(&request);
			break;
		case ISH_SET_HOSTNAME:
			set_hostname(request.data, request.length);
			ish_host_ish_finish(request.cookie, 0);
			break;
		case ISH_LOCATION_UPDATE:
			ish_location_update(request.data, request.length);
			ish_host_ish_finish(request.cookie, 0);
			break;
		case ISH_IOSFS_PICK_COMPLETE:
			ish_iosfs_pick_complete(request.arg_cookie, request.arg_result, request.mount_id);
			ish_host_ish_finish(request.cookie, 0);
			break;
		default:
			slow = kmalloc(sizeof(*slow), GFP_KERNEL | __GFP_NOFAIL);
			slow->request = request;
			INIT_WORK(&slow->work, slow_request_work);
			queue_work(system_unbound_wq, &slow->work);
			break;
		}
	}
	return IRQ_HANDLED;
}

static int host_probe(struct platform_device *device)
{
	int irq = platform_get_irq(device, 0);

	if (irq < 0)
		return irq;
	return devm_request_threaded_irq(&device->dev, irq, host_interrupt, host_requests, 0, "ish", NULL);
}

static const struct of_device_id host_match[] = {
	{ .compatible = "ish,host" },
	{}
};

static struct platform_driver host_driver = {
	.probe = host_probe,
	.driver = {
		.name = "ish-host",
		.of_match_table = host_match,
	},
};

static int __init host_init(void)
{
	struct ish_boot boot;

	ish_host_ish_boot(&boot);
	set_hostname(boot.hostname, strlen(boot.hostname));
	return platform_driver_register(&host_driver);
}
late_initcall_sync(host_init);

static int host_panic(struct notifier_block *block, unsigned long action, void *message)
{
	ish_host_ish_panic(message);
	return NOTIFY_DONE;
}

static struct notifier_block host_panic_block = {
	.notifier_call = host_panic,
	.priority = INT_MAX,
};

static int __init host_panic_init(void)
{
	atomic_notifier_chain_register(&panic_notifier_list, &host_panic_block);
	return 0;
}
core_initcall(host_panic_init);
