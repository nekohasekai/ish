/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ISH_H
#define ISH_H

/*
 * The contract between the kernel drivers of ish and the host.
 *
 * The kernel calls the host through the functions below, under the rules <asm/host.h> gives for its host calls.
 * The kernel and the host share an address space, so both sides follow each other's pointers.
 *
 * The host calls the kernel by queueing a request and raising the interrupt of the "ish,host" device. The kernel
 * handles requests in process context, terminal requests in the order they were queued.
 */

#define ISH_HOST_CALLS(X)                                                      \
	X(ish_boot) X(ish_panic)                                                   \
	X(ish_acknowledge) X(ish_next) X(ish_finish)                               \
	X(ish_terminal_room) X(ish_terminal_output) X(ish_session_exit)            \
	X(ish_pasteboard_read) X(ish_pasteboard_write)                             \
	X(ish_location_start) X(ish_location_stop)                                 \
	X(ish_iosfs_call)                                                          \
	X(ish_reclaim_ram)

#ifndef __ASSEMBLER__

#ifdef __KERNEL__
#include <linux/types.h>
#define ISH_HOST_CALL(name) ish_host_ish_##name
#else
#include <stdint.h>
#define ISH_HOST_CALL(name) runtime_ish_##name
#endif

struct ish_boot {
	/* The arguments of mount(2) for the root, options may be NULL. */
	const char *root_source;
	const char *root_type;
	uint64_t root_flags;
	const char *root_options;
	const char *hostname;
	/* The contents of /etc/resolv.conf. */
	const char *resolv_conf;
	/* The program the command line names in rdinit=. */
	const char *init;
};

void ISH_HOST_CALL(boot)(struct ish_boot *boot);
void ISH_HOST_CALL(panic)(const char *message);

/*
 * Terminals are named by number. 1 to ISH_CONSOLE_COUNT are /dev/tty1 and so on, of which the first is also
 * /dev/console. They always exist. The host creates the others with ISH_START_SESSION.
 */
#define ISH_CONSOLE_COUNT 6

enum {
	/* Runs argv with envp as the leader of a new session on a new pseudoterminal. Finishes with the PID. */
	ISH_START_SESSION = 1,
	/* Finishes once the terminal took all of data. A console that nothing has open drops it. */
	ISH_TERMINAL_INPUT,
	/* ish_terminal_room became nonzero after having been zero. */
	ISH_TERMINAL_READY,
	ISH_TERMINAL_RESIZE,
	/* Hangs up and forgets a terminal of a session. The kernel makes no calls about it after finishing. */
	ISH_TERMINAL_CLOSE,
	ISH_SYNC,
	/* Freeze and thaw the root file system. */
	ISH_FREEZE,
	ISH_THAW,
	/* Sets the hostname to data. */
	ISH_SET_HOSTNAME,
	/* Gives the host what RAM the kernel can spare, with flags set also what is expensive to get back. */
	ISH_RECLAIM,
	/* Delivers a location string to /dev/location readers. */
	ISH_LOCATION_UPDATE,
	/* Finishes the ISH_IOSFS_OP_PICK of arg_cookie with arg_result and mount_id. */
	ISH_IOSFS_PICK_COMPLETE,
	/* Mounts the iosfs folder mount_id at path, unsafe with flags set. */
	ISH_IOSFS_MOUNT,
	/* Reads up to length bytes of path into out_data, finishing with the number read. */
	ISH_READ_FILE,
	/* Replaces the contents of path with data. */
	ISH_WRITE_FILE,
	ISH_UNLINK,
	ISH_RMDIR,
	/* Replaces /etc/resolv.conf with data. */
	ISH_SET_RESOLV_CONF,
};

struct ish_request {
	uint32_t type;
	/* In ISH_START_SESSION, a number no terminal has. */
	uint32_t terminal;
	void *cookie;
	const char *const *argv;
	const char *const *envp;
	const char *cwd;
	const char *path;
	const char *data;
	void *out_data;
	uint64_t length;
	uint32_t columns;
	uint32_t rows;
	uint32_t flags;
	uint32_t mount_id;
	void *arg_cookie;
	int64_t arg_result;
};

struct ish_ram_range {
	uint64_t start;
	uint64_t end;
};

/* Lowers the interrupt. Requests queued from now on raise it again. */
void ISH_HOST_CALL(acknowledge)(void);
/* Takes the next request, returning 0 if there is none. What it points to stays valid until it is finished. */
uint32_t ISH_HOST_CALL(next)(struct ish_request *request);
/* Every request finishes once, with a negative errno on failure. */
void ISH_HOST_CALL(finish)(void *cookie, int64_t result);

/* The kernel sends a terminal at most the room last reported for it. */
uint64_t ISH_HOST_CALL(terminal_room)(uint32_t terminal);
void ISH_HOST_CALL(terminal_output)(uint32_t terminal, const char *data, uint64_t length);
/* The process started by ISH_START_SESSION exited. */
void ISH_HOST_CALL(session_exit)(uint32_t terminal);

/*
 * /dev/clipboard. Reading copies up to length bytes of the pasteboard text and returns its full size;
 * writing replaces the pasteboard text.
 */
uint64_t ISH_HOST_CALL(pasteboard_read)(char *data, uint64_t length);
void ISH_HOST_CALL(pasteboard_write)(const char *data, uint64_t length);

/* /dev/location gained its first reader, or lost its last one. */
void ISH_HOST_CALL(location_start)(void);
void ISH_HOST_CALL(location_stop)(void);

/* Discards host backing pages for guest physical [start, end) ranges. */
void ISH_HOST_CALL(reclaim_ram)(const struct ish_ram_range *ranges, uint64_t count);

#endif

#endif
