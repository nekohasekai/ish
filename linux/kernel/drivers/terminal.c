// SPDX-License-Identifier: GPL-2.0-only
#include <linux/fdtable.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/fs_struct.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/namei.h>
#include <linux/pid.h>
#include <linux/poll.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/syscalls.h>
#include <linux/tty.h>
#include <linux/umh.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <linux/xarray.h>

#include "internal.h"

#define OUTPUT_SIZE (16 << 10)

struct terminal;

struct terminal_wait {
	struct wait_queue_entry entry;
	struct wait_queue_head *head;
	struct terminal *terminal;
};

struct terminal_input {
	struct list_head list;
	void *cookie;
	const char *data;
	u64 length;
};

struct terminal {
	u32 id;
	struct file *master;
	struct pid *leader;
	struct terminal_wait waits[2];
	unsigned int wait_count;
	poll_table poll;
	struct work_struct work;
	struct mutex lock;
	struct list_head input;
	struct wait_queue_entry exit_wait;
	struct work_struct exit_work;
	bool exited;
	char output[OUTPUT_SIZE];
};

static DEFINE_XARRAY(terminals);

static struct tty_struct *terminal_tty(struct terminal *terminal)
{
	struct tty_file_private *private = terminal->master->private_data;

	return private->tty;
}

static bool terminal_write(struct terminal *terminal, const char **data, u64 *length, int *error)
{
	ssize_t written = kernel_write(terminal->master, *data, *length, NULL);

	*error = 0;
	if (written == -EAGAIN)
		return false;
	if (written < 0) {
		*error = written;
		return true;
	}
	*data += written;
	*length -= written;
	return *length == 0;
}

static void terminal_write_input(struct terminal *terminal)
{
	struct terminal_input *input;
	int error;

	while ((input = list_first_entry_or_null(&terminal->input, struct terminal_input, list))) {
		if (!terminal_write(terminal, &input->data, &input->length, &error))
			return;
		list_del(&input->list);
		ish_host_ish_finish(input->cookie, error);
		kfree(input);
	}
}

static void terminal_read_output(struct terminal *terminal)
{
	for (;;) {
		u64 room = ish_host_ish_terminal_room(terminal->id);
		ssize_t count;

		if (!room)
			return;
		count = kernel_read(terminal->master, terminal->output, min_t(u64, room, OUTPUT_SIZE), NULL);
		if (count <= 0)
			return;
		ish_host_ish_terminal_output(terminal->id, terminal->output, count);
	}
}

static void terminal_work(struct work_struct *work)
{
	struct terminal *terminal = container_of(work, struct terminal, work);

	mutex_lock(&terminal->lock);
	terminal_write_input(terminal);
	terminal_read_output(terminal);
	mutex_unlock(&terminal->lock);
}

static int terminal_wake(struct wait_queue_entry *entry, unsigned int mode, int flags, void *key)
{
	struct terminal_wait *wait = container_of(entry, struct terminal_wait, entry);

	schedule_work(&wait->terminal->work);
	return 0;
}

static void terminal_poll_queue(struct file *file, wait_queue_head_t *head, poll_table *poll)
{
	struct terminal *terminal = container_of(poll, struct terminal, poll);
	struct terminal_wait *wait = &terminal->waits[terminal->wait_count++];

	wait->terminal = terminal;
	wait->head = head;
	init_waitqueue_func_entry(&wait->entry, terminal_wake);
	add_wait_queue(head, &wait->entry);
}

static int terminal_exit_wake(struct wait_queue_entry *entry, unsigned int mode, int flags, void *key)
{
	struct terminal *terminal = container_of(entry, struct terminal, exit_wait);

	schedule_work(&terminal->exit_work);
	return 0;
}

static void terminal_exit_work(struct work_struct *work)
{
	struct terminal *terminal = container_of(work, struct terminal, exit_work);
	struct task_struct *task;
	bool exited;

	if (terminal->exited)
		return;
	rcu_read_lock();
	task = pid_task(terminal->leader, PIDTYPE_PID);
	exited = !task || (task->exit_state && thread_group_empty(task));
	rcu_read_unlock();
	if (!exited)
		return;
	terminal->exited = true;
	ish_host_ish_session_exit(terminal->id);
}

static void terminal_resize(struct terminal *terminal, u32 columns, u32 rows)
{
	struct tty_struct *tty = terminal_tty(terminal);
	struct winsize size = { .ws_row = rows, .ws_col = columns };

	tty->ops->resize(tty, &size);
}

static void terminal_free(struct terminal *terminal)
{
	fput(terminal->master);
	put_pid(terminal->leader);
	kfree(terminal);
}

static void terminal_close(struct terminal *terminal)
{
	struct terminal_input *input, *next;
	unsigned int i;

	xa_erase(&terminals, terminal->id);
	for (i = 0; i < terminal->wait_count; i++)
		remove_wait_queue(terminal->waits[i].head, &terminal->waits[i].entry);
	remove_wait_queue(&terminal->leader->wait_pidfd, &terminal->exit_wait);
	cancel_work_sync(&terminal->work);
	cancel_work_sync(&terminal->exit_work);
	list_for_each_entry_safe(input, next, &terminal->input, list) {
		ish_host_ish_finish(input->cookie, -EIO);
		kfree(input);
	}
	terminal_free(terminal);
}

static void terminal_input(struct terminal *terminal, const struct ish_request *request)
{
	const char *data = request->data;
	u64 length = request->length;
	struct terminal_input *input;
	int error = 0;

	mutex_lock(&terminal->lock);
	if (list_empty(&terminal->input) && terminal_write(terminal, &data, &length, &error)) {
		mutex_unlock(&terminal->lock);
		ish_host_ish_finish(request->cookie, error);
		return;
	}
	input = kmalloc(sizeof(*input), GFP_KERNEL | __GFP_NOFAIL);
	input->cookie = request->cookie;
	input->data = data;
	input->length = length;
	list_add_tail(&input->list, &terminal->input);
	mutex_unlock(&terminal->lock);
}

void ish_terminal_request(const struct ish_request *request)
{
	struct terminal *terminal;

	if (request->terminal - 1 < ISH_CONSOLE_COUNT) {
		ish_console_request(request);
		return;
	}
	terminal = xa_load(&terminals, request->terminal);
	if (!terminal) {
		ish_host_ish_finish(request->cookie, -ENODEV);
		return;
	}
	switch (request->type) {
	case ISH_TERMINAL_INPUT:
		terminal_input(terminal, request);
		return;
	case ISH_TERMINAL_READY:
		mutex_lock(&terminal->lock);
		terminal_read_output(terminal);
		mutex_unlock(&terminal->lock);
		break;
	case ISH_TERMINAL_RESIZE:
		terminal_resize(terminal, request->columns, request->rows);
		break;
	case ISH_TERMINAL_CLOSE:
		terminal_close(terminal);
		break;
	}
	ish_host_ish_finish(request->cookie, 0);
}

struct session {
	struct file *slave;
	struct pid *leader;
	const char *cwd;
};

static int session_init(struct subprocess_info *info, struct cred *cred)
{
	struct session *session = info->data;
	int err, fd;

	err = ksys_setsid();
	if (err < 0)
		return err;
	err = vfs_ioctl(session->slave, TIOCSCTTY, 0);
	if (err < 0)
		return err;
	for (fd = 0; fd <= 2; fd++) {
		err = replace_fd(fd, session->slave, 0);
		if (err < 0)
			return err;
	}
	if (session->cwd) {
		struct path path;

		if (kern_path(session->cwd, LOOKUP_FOLLOW | LOOKUP_DIRECTORY, &path) == 0) {
			set_fs_pwd(current->fs, &path);
			path_put(&path);
		}
	}
	session->leader = get_pid(task_pid(current));
	return 0;
}

static int session_exec(struct terminal *terminal, const struct ish_request *request)
{
	struct session session = {
		.cwd = request->cwd,
	};
	struct subprocess_info *info;
	int fd, err;

	clear_bit(TTY_PTY_LOCK, &terminal_tty(terminal)->flags);
	terminal_resize(terminal, request->columns, request->rows);
	fd = vfs_ioctl(terminal->master, TIOCGPTPEER, O_RDWR | O_NOCTTY | O_CLOEXEC);
	if (fd < 0)
		return fd;
	session.slave = fget(fd);
	close_fd(fd);

	info = call_usermodehelper_setup(request->argv[0], (char **)request->argv, (char **)request->envp,
					 GFP_KERNEL, session_init, NULL, &session);
	err = info ? call_usermodehelper_exec(info, UMH_WAIT_EXEC) : -ENOMEM;
	fput(session.slave);
	terminal->leader = session.leader;
	return err;
}

int ish_start_session(const struct ish_request *request)
{
	struct terminal *terminal;
	int err;

	ish_wait_userspace_ready();

	terminal = kzalloc(sizeof(*terminal), GFP_KERNEL);
	if (!terminal)
		return -ENOMEM;
	terminal->id = request->terminal;
	mutex_init(&terminal->lock);
	INIT_LIST_HEAD(&terminal->input);
	INIT_WORK(&terminal->work, terminal_work);
	INIT_WORK(&terminal->exit_work, terminal_exit_work);
	terminal->master = filp_open("/dev/pts/ptmx", O_RDWR | O_NOCTTY | O_NONBLOCK, 0);
	if (IS_ERR(terminal->master)) {
		err = PTR_ERR(terminal->master);
		kfree(terminal);
		return err;
	}
	err = session_exec(terminal, request) ?: xa_insert(&terminals, terminal->id, terminal, GFP_KERNEL);
	if (err) {
		terminal_free(terminal);
		return err;
	}

	init_poll_funcptr(&terminal->poll, terminal_poll_queue);
	vfs_poll(terminal->master, &terminal->poll);
	init_waitqueue_func_entry(&terminal->exit_wait, terminal_exit_wake);
	add_wait_queue(&terminal->leader->wait_pidfd, &terminal->exit_wait);
	schedule_work(&terminal->work);
	schedule_work(&terminal->exit_work);
	return pid_nr(terminal->leader);
}
