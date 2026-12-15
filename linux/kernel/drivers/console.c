// SPDX-License-Identifier: GPL-2.0-only
#include <linux/console.h>
#include <linux/init.h>
#include <linux/tty.h>
#include <linux/tty_driver.h>
#include <linux/tty_flip.h>
#include <linux/tty_port.h>

#include "internal.h"

/*
 * /dev/tty1 to /dev/tty6, where the inittab of a distribution runs its gettys, and /dev/console on tty1.
 * They are the terminals 1 to 6 of the host.
 */
struct ish_tty {
	struct tty_port port;
	struct winsize size;
};

static struct tty_driver *ish_tty_driver;
static struct ish_tty ish_ttys[ISH_CONSOLE_COUNT];
static const struct tty_port_operations ish_tty_port_ops;

static int ish_tty_install(struct tty_driver *driver, struct tty_struct *tty)
{
	tty->winsize = ish_ttys[tty->index].size;
	return tty_standard_install(driver, tty);
}

static int ish_tty_open(struct tty_struct *tty, struct file *file)
{
	return tty_port_open(tty->port, tty, file);
}

static void ish_tty_close(struct tty_struct *tty, struct file *file)
{
	tty_port_close(tty->port, tty, file);
}

static void ish_tty_hangup(struct tty_struct *tty)
{
	tty_port_hangup(tty->port);
}

static unsigned int ish_tty_write_room(struct tty_struct *tty)
{
	return min_t(u64, ish_host_ish_terminal_room(tty->index + 1), INT_MAX);
}

static ssize_t ish_tty_write(struct tty_struct *tty, const u8 *data, size_t count)
{
	count = min_t(size_t, count, ish_tty_write_room(tty));
	if (count)
		ish_host_ish_terminal_output(tty->index + 1, data, count);
	return count;
}

static const struct tty_operations ish_tty_ops = {
	.install = ish_tty_install,
	.open = ish_tty_open,
	.close = ish_tty_close,
	.hangup = ish_tty_hangup,
	.write = ish_tty_write,
	.write_room = ish_tty_write_room,
};

void ish_console_request(const struct ish_request *request)
{
	struct ish_tty *console = &ish_ttys[request->terminal - 1];
	struct tty_struct *tty = tty_port_tty_get(&console->port);

	switch (request->type) {
	case ISH_TERMINAL_INPUT:
		if (tty) {
			tty_insert_flip_string(&console->port, request->data, request->length);
			tty_flip_buffer_push(&console->port);
		}
		break;
	case ISH_TERMINAL_READY:
		if (tty)
			tty_wakeup(tty);
		break;
	case ISH_TERMINAL_RESIZE:
		console->size = (struct winsize){ .ws_row = request->rows, .ws_col = request->columns };
		if (tty)
			tty_do_resize(tty, &console->size);
		break;
	}
	tty_kref_put(tty);
	ish_host_ish_finish(request->cookie, 0);
}

/* The kernel log already reaches the host through the console of the architecture. */
static void ish_console_write(struct console *console, const char *data, unsigned int count)
{
}

static struct tty_driver *ish_console_device(struct console *console, int *index)
{
	*index = 0;
	return ish_tty_driver;
}

static struct console ish_console = {
	.name = "tty",
	.write = ish_console_write,
	.device = ish_console_device,
	.index = -1,
};

static int __init ish_console_init(void)
{
	int i;

	ish_tty_driver = tty_alloc_driver(ISH_CONSOLE_COUNT, TTY_DRIVER_REAL_RAW | TTY_DRIVER_RESET_TERMIOS);
	if (IS_ERR(ish_tty_driver))
		return PTR_ERR(ish_tty_driver);
	ish_tty_driver->driver_name = "ish";
	ish_tty_driver->name = "tty";
	ish_tty_driver->name_base = 1;
	ish_tty_driver->major = TTY_MAJOR;
	ish_tty_driver->minor_start = 1;
	ish_tty_driver->type = TTY_DRIVER_TYPE_CONSOLE;
	ish_tty_driver->init_termios = tty_std_termios;
	tty_set_operations(ish_tty_driver, &ish_tty_ops);
	for (i = 0; i < ISH_CONSOLE_COUNT; i++) {
		tty_port_init(&ish_ttys[i].port);
		ish_ttys[i].port.ops = &ish_tty_port_ops;
		tty_port_link_device(&ish_ttys[i].port, ish_tty_driver, i);
	}
	if (tty_register_driver(ish_tty_driver))
		panic("Cannot register the terminals of ish");
	register_console(&ish_console);
	return 0;
}
device_initcall(ish_console_init);
