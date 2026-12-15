/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ISH_INTERNAL_H
#define ISH_INTERNAL_H

#include "ish.h"

ssize_t ish_read_file(const char *path, void *data, size_t length);
ssize_t ish_write_file(const char *path, const void *data, size_t length);

void ish_wait_userspace_ready(void);

/* Returns the PID of the session leader. */
int ish_start_session(const struct ish_request *request);
/* Both finish the request. */
void ish_terminal_request(const struct ish_request *request);
void ish_console_request(const struct ish_request *request);

void ish_location_update(const char *data, size_t length);
void ish_iosfs_pick_complete(void *cookie, s64 result, u32 mount_id);
int ish_iosfs_mount(const char *target, u32 mount_id, bool unsafe);

#endif
