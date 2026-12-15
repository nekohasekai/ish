#ifndef LINUX_HOST_NET_H
#define LINUX_HOST_NET_H

#include <stdbool.h>

struct machine;

int host_net_init(struct machine *machine, bool block_device_pairing);
void host_net_refresh_ifaddrs(void);
void host_net_resume(void);

#endif
