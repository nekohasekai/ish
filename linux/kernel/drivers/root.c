// SPDX-License-Identifier: GPL-2.0-only
#include <linux/binfmts.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/elf.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/gfp.h>
#include <linux/init.h>
#include <linux/init_syscalls.h>
#include <linux/initrd.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/limits.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/namei.h>
#include <linux/pid_namespace.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <uapi/linux/mount.h>

#include "internal.h"

#define ELF_PHDR_MAX 64

static char ish_boot_init[PATH_MAX];

static int ish_page_compat_load_binary(struct linux_binprm *bprm)
{
	WRITE_ONCE(bprm->mm->context.force_page_compat, true);
	return -ENOEXEC;
}

static struct linux_binfmt ish_page_compat_binfmt = {
	.module = THIS_MODULE,
	.load_binary = ish_page_compat_load_binary,
};

struct so_entry {
	struct list_head list;
	char name[];
};

struct so_scan_ctx {
	struct dir_context ctx;
	struct list_head entries;
};

static bool so_scan_actor(struct dir_context *ctx, const char *name, int namelen,
			  loff_t offset, u64 ino, unsigned int d_type)
{
	struct so_scan_ctx *scan = container_of(ctx, struct so_scan_ctx, ctx);
	struct so_entry *entry;

	if ((d_type != DT_REG && d_type != DT_UNKNOWN) || !strnstr(name, ".so", namelen))
		return true;
	entry = kmalloc(sizeof(*entry) + namelen + 1, GFP_KERNEL);
	if (!entry)
		return false;
	memcpy(entry->name, name, namelen);
	entry->name[namelen] = '\0';
	list_add_tail(&entry->list, &scan->entries);
	return true;
}

static bool elf_file_needs_page_compat(struct file *file)
{
	struct elf64_hdr ehdr;
	struct elf64_phdr *phdrs;
	loff_t pos = 0;
	ssize_t n;
	size_t phdr_size;
	u64 mask = PAGE_SIZE - 1;
	u64 end = 0;
	unsigned int i;
	bool needed = false;

	n = kernel_read(file, &ehdr, sizeof(ehdr), &pos);
	if (n != sizeof(ehdr) || memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0 ||
	    ehdr.e_ident[EI_CLASS] != ELFCLASS64 || ehdr.e_machine != EM_AARCH64 ||
	    ehdr.e_phentsize != sizeof(struct elf64_phdr) ||
	    ehdr.e_phnum == 0 || ehdr.e_phnum > ELF_PHDR_MAX)
		return false;

	phdr_size = (size_t)ehdr.e_phnum * sizeof(*phdrs);
	phdrs = kmalloc(phdr_size, GFP_KERNEL);
	if (!phdrs)
		return false;

	pos = ehdr.e_phoff;
	if (kernel_read(file, phdrs, phdr_size, &pos) == (ssize_t)phdr_size) {
		for (i = 0; i < ehdr.e_phnum; i++) {
			const struct elf64_phdr *ph = &phdrs[i];

			if (ph->p_type != PT_LOAD)
				continue;
			if ((ph->p_align > 1 && ph->p_align < PAGE_SIZE) ||
			    ((ph->p_vaddr - ph->p_offset) & mask) ||
			    (ph->p_vaddr & ~mask) < end) {
				needed = true;
				break;
			}
			end = (ph->p_vaddr + ph->p_memsz + mask) & ~mask;
		}
	}

	kfree(phdrs);
	return needed;
}

static bool dir_needs_page_compat(struct file *dir)
{
	struct so_scan_ctx scan = {
		.ctx = { .actor = so_scan_actor },
		.entries = LIST_HEAD_INIT(scan.entries),
	};
	struct so_entry *entry, *tmp;
	bool found = false;

	iterate_dir(dir, &scan.ctx);
	list_for_each_entry_safe(entry, tmp, &scan.entries, list) {
		if (!found) {
			struct file *f = file_open_root(&dir->f_path, entry->name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK, 0);

			if (!IS_ERR(f)) {
				if (S_ISREG(file_inode(f)->i_mode))
					found = elf_file_needs_page_compat(f);
				fput(f);
			}
		}
		list_del(&entry->list);
		kfree(entry);
	}
	return found;
}

static bool root_needs_page_compat(void)
{
	static const char *const dirs[] = {
		"/lib",
		"/lib64",
		"/usr/lib",
		"/usr/lib64",
		"/lib/aarch64-linux-gnu",
		"/usr/lib/aarch64-linux-gnu",
	};
	struct {
		struct super_block *sb;
		unsigned long ino;
	} seen[ARRAY_SIZE(dirs)];
	size_t seen_count = 0;
	size_t i, j;

	for (i = 0; i < ARRAY_SIZE(dirs); i++) {
		struct file *dir = filp_open(dirs[i], O_RDONLY | O_DIRECTORY, 0);
		struct inode *inode;
		bool needed = false;

		if (IS_ERR(dir))
			continue;
		inode = file_inode(dir);
		for (j = 0; j < seen_count; j++) {
			if (seen[j].sb == inode->i_sb && seen[j].ino == inode->i_ino)
				break;
		}
		if (j == seen_count) {
			seen[seen_count].sb = inode->i_sb;
			seen[seen_count].ino = inode->i_ino;
			seen_count++;
			needed = dir_needs_page_compat(dir);
		}
		fput(dir);
		if (needed)
			return true;
	}
	return false;
}

static bool path_exists(const char *pathname)
{
	struct path path;

	if (kern_path(pathname, 0, &path) != 0)
		return false;
	path_put(&path);
	return true;
}

static bool openrc_softlevel_non_transitional(void)
{
	static const char *const transitional[] = {
		"", "sysinit", "boot", "single", "shutdown", "reboot",
	};
	char buf[64];
	ssize_t n;
	size_t i;

	n = ish_read_file("/run/openrc/softlevel", buf, sizeof(buf) - 1);
	if (n < 0)
		return false;
	buf[n] = '\0';
	buf[strcspn(buf, "\r\n")] = '\0';

	for (i = 0; i < ARRAY_SIZE(transitional); i++) {
		if (strcmp(buf, transitional[i]) == 0)
			return false;
	}
	return true;
}

static bool init_has_child_named(const char *const *names, size_t count)
{
	struct task_struct *init_p;
	struct task_struct *child;
	bool found = false;

	rcu_read_lock();
	init_p = init_pid_ns.child_reaper;
	list_for_each_entry_rcu(child, &init_p->children, sibling) {
		size_t i;

		if (child->exit_state)
			continue;
		for (i = 0; i < count; i++) {
			if (strcmp(child->comm, names[i]) == 0) {
				found = true;
				break;
			}
		}
		if (found)
			break;
	}
	rcu_read_unlock();
	return found;
}

static bool init_process_started(void)
{
	struct task_struct *init_p;
	bool started;

	if (system_state != SYSTEM_RUNNING)
		return false;

	rcu_read_lock();
	init_p = init_pid_ns.child_reaper;
	started = init_p->mm || init_p->exit_state;
	rcu_read_unlock();
	return started;
}

void ish_wait_userspace_ready(void)
{
	static DEFINE_MUTEX(lock);
	static bool ready;
	const char *base;
	unsigned long deadline;

	mutex_lock(&lock);
	if (ready) {
		mutex_unlock(&lock);
		return;
	}

	deadline = jiffies + 5 * HZ;
	while (!init_process_started() && time_before(jiffies, deadline))
		msleep(20);

	base = kbasename(ish_boot_init);
	if (strcmp(base, "openrc-init") == 0 ||
	    ((strcmp(base, "init") == 0 || strcmp(base, "linuxrc") == 0) &&
	     path_exists("/etc/runlevels/sysinit"))) {
		unsigned long softlevel_at = 0;
		unsigned int hits = 0;

		deadline = jiffies + 10 * HZ;
		while (time_before(jiffies, deadline)) {
			if (openrc_softlevel_non_transitional()) {
				if (!softlevel_at)
					softlevel_at = jiffies;
				if (!path_exists("/run/openrc/rc.starting") &&
				    !path_exists("/run/openrc/rc.stopping")) {
					if (++hits >= 2)
						break;
				} else {
					hits = 0;
					if (time_after(jiffies, softlevel_at + 2 * HZ))
						break;
				}
			} else {
				hits = 0;
			}
			msleep(20);
		}
	} else if (strcmp(base, "runit") == 0 || strcmp(base, "runit-init") == 0) {
		static const char *const runit_names[] = { "runsvdir" };

		deadline = jiffies + 10 * HZ;
		while (time_before(jiffies, deadline)) {
			if (init_has_child_named(runit_names, ARRAY_SIZE(runit_names)))
				break;
			msleep(20);
		}
	} else if ((strcmp(base, "init") == 0 || strcmp(base, "linuxrc") == 0) &&
		   path_exists("/etc/inittab")) {
		static const char *const early_names[] = {
			"rc", "rcS", "sh", "ash", "dash", "bash", "openrc",
		};
		unsigned long grace = jiffies + msecs_to_jiffies(150);

		deadline = jiffies + 5 * HZ;
		while (time_before(jiffies, deadline)) {
			if (!init_has_child_named(early_names, ARRAY_SIZE(early_names)) &&
			    time_after(jiffies, grace))
				break;
			msleep(20);
		}
	}

	ready = true;
	mutex_unlock(&lock);
}

static int __init ish_root_init(void)
{
	struct ish_boot boot;
	char *options = NULL;
	int err;

	ish_host_ish_boot(&boot);
	strscpy(ish_boot_init, boot.init, sizeof(ish_boot_init));

	wait_for_initramfs();
	wait_for_device_probe();
	err = init_mount("devtmpfs", "/dev", "devtmpfs", MS_SILENT, NULL);
	if (err)
		panic("Cannot mount devtmpfs: %pe", ERR_PTR(err));

	if (boot.root_options) {
		options = (char *)get_zeroed_page(GFP_KERNEL);
		strscpy(options, boot.root_options, PAGE_SIZE);
	}
	err = init_mount(boot.root_source, "/root", boot.root_type, boot.root_flags, options);
	if (err)
		panic("Cannot mount %s as %s: %pe", boot.root_source, boot.root_type, ERR_PTR(err));
	free_page((unsigned long)options);

	init_umount("/dev", 0);
	init_chdir("/root");
	init_mount("devtmpfs", "dev", "devtmpfs", MS_SILENT, NULL);
	init_mount("proc", "proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL);
	init_mount("sysfs", "sys", "sysfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL);
	init_mkdir("dev/pts", 0755);
	init_mount("devpts", "dev/pts", "devpts", MS_NOSUID | MS_NOEXEC, "gid=5,mode=620,ptmxmode=666");
	init_mkdir("dev/shm", 01777);
	init_mount("shm", "dev/shm", "tmpfs", MS_NOSUID | MS_NODEV, "mode=1777");
	init_mount(".", "/", NULL, MS_MOVE, NULL);
	init_chroot(".");

	if (root_needs_page_compat()) {
		insert_binfmt(&ish_page_compat_binfmt);
		pr_info("ish: enabled 4K page compatibility mode for root filesystem\n");
	}

	ish_write_file("/etc/resolv.conf", boot.resolv_conf, strlen(boot.resolv_conf));
	err = init_eaccess(boot.init);
	if (err)
		panic("Cannot execute %s: %pe", boot.init, ERR_PTR(err));
	return 0;
}
late_initcall(ish_root_init);
