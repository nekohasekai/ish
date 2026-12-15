/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ISH_INET_H
#define ISH_INET_H

/*
 * The contract between the inet driver of the kernel and the host: the sockets of PF_INET and PF_INET6 are sockets
 * of the host.
 *
 * The kernel calls the host through the functions below, under the rules <asm/host.h> gives for its host calls.
 * The kernel and the host share an address space, so the host follows the pointers of the kernel.
 * Socket addresses are in the layout of Linux.
 */

#define NET_HOST_CALLS(X) \
	X(net_socket) X(net_close) X(net_bind) X(net_connect) X(net_listen) X(net_accept) \
	X(net_getname) X(net_shutdown) X(net_send) X(net_recv) \
	X(net_setsockopt) X(net_getsockopt) X(net_ioctl) \
	X(net_poll) X(net_poll_events) X(net_get_ifaddrs)

#ifndef __ASSEMBLER__

#ifdef __KERNEL__
#include <linux/types.h>
#define NET_HOST_CALL(name) ish_host_net_##name
#else
#include <stdint.h>
#define NET_HOST_CALL(name) runtime_net_##name
#endif

enum {
	HOST_NET_AF_UNSPEC = 0,
	HOST_NET_AF_INET = 2,
	HOST_NET_AF_INET6 = 10,

	HOST_NET_SOCK_STREAM = 1,
	HOST_NET_SOCK_DGRAM = 2,
	HOST_NET_SOCK_RAW = 3,

	HOST_NET_POLL_IN = 1U << 0,
	HOST_NET_POLL_OUT = 1U << 1,
	HOST_NET_POLL_PRI = 1U << 2,
	HOST_NET_POLL_ERR = 1U << 3,
	HOST_NET_POLL_HUP = 1U << 4,
	HOST_NET_POLL_RDHUP = 1U << 5,

	HOST_NET_EVENT_READ = 1U << 0,
	HOST_NET_EVENT_WRITE = 1U << 1,
	HOST_NET_EVENT_ERR = 1U << 2,
	HOST_NET_EVENT_HUP = 1U << 3,
	HOST_NET_EVENT_RDHUP = 1U << 4,
	HOST_NET_EVENT_RESTART = 1U << 5,
	HOST_NET_EVENT_IFADDRS = 1U << 6,

	HOST_NET_IOCTL_INQ = 1,
	HOST_NET_IOCTL_OUTQ = 2,

	HOST_NET_CMSG_IP_PKTINFO = 1U << 0,
	HOST_NET_CMSG_IP_TTL = 1U << 1,
	HOST_NET_CMSG_IP_TOS = 1U << 2,
	HOST_NET_CMSG_IPV6_PKTINFO = 1U << 3,
	HOST_NET_CMSG_IPV6_HOPLIMIT = 1U << 4,
	HOST_NET_CMSG_IPV6_TCLASS = 1U << 5,
	HOST_NET_CMSG_TIMESTAMP = 1U << 6,

	HOST_NET_MAX_IFADDRS = 128,
	HOST_NET_MAX_IOV = 64,
};

struct host_net_sock_info {
	uint32_t sndbuf;
	uint32_t rcvbuf;
};

struct host_net_iov {
	void *base;
	uint64_t len;
};

struct host_net_cmsg {
	uint32_t mask;
	int32_t ip_ttl;
	int32_t ip_tos;
	int32_t ipv6_hoplimit;
	int32_t ipv6_tclass;
	uint32_t ip_pktinfo_ifindex;
	uint8_t ip_pktinfo_spec_dst[4];
	uint8_t ip_pktinfo_addr[4];
	uint32_t ipv6_pktinfo_ifindex;
	uint8_t ipv6_pktinfo_addr[16];
	int64_t ts_sec;
	int64_t ts_usec;
};

struct host_net_send_req {
	const struct host_net_iov *iov;
	uint32_t iov_count;
	uint32_t flags;
	const void *addr;
	uint32_t addrlen;
	uint32_t arm_on_eagain;
	const struct host_net_cmsg *cmsg;
};

struct host_net_recv_req {
	const struct host_net_iov *iov;
	uint32_t iov_count;
	uint32_t flags;
	void *addr;
	uint32_t addrlen;
	uint32_t arm_on_eagain;
	uint32_t out_flags;
	struct host_net_cmsg *cmsg;
};

struct host_net_event {
	uint64_t cookie;
	uint32_t events;
	int32_t err;
};

struct host_net_ifaddr {
	uint8_t family;
	uint8_t prefixlen;
	uint8_t scope;
	uint8_t reserved;
	uint8_t addr[16];
};

int64_t NET_HOST_CALL(socket)(uint32_t family, uint32_t type, uint32_t protocol, uint64_t cookie,
			      struct host_net_sock_info *info);
int32_t NET_HOST_CALL(close)(int64_t handle);
int32_t NET_HOST_CALL(bind)(int64_t handle, const void *addr, uint32_t addrlen);
int32_t NET_HOST_CALL(connect)(int64_t handle, const void *addr, uint32_t addrlen);
int32_t NET_HOST_CALL(listen)(int64_t handle, int32_t backlog);
int64_t NET_HOST_CALL(accept)(int64_t handle, uint64_t new_cookie, uint32_t arm_on_eagain,
			      struct host_net_sock_info *info);
int32_t NET_HOST_CALL(getname)(int64_t handle, uint32_t peer, void *addr, uint32_t addrlen);
int32_t NET_HOST_CALL(shutdown)(int64_t handle, int32_t how);
int64_t NET_HOST_CALL(send)(int64_t handle, const struct host_net_send_req *req);
int64_t NET_HOST_CALL(recv)(int64_t handle, struct host_net_recv_req *req);
int32_t NET_HOST_CALL(setsockopt)(int64_t handle, int32_t level, int32_t optname, const void *optval,
				  uint32_t optlen);
int32_t NET_HOST_CALL(getsockopt)(int64_t handle, int32_t level, int32_t optname, void *optval, uint32_t *optlen);
int32_t NET_HOST_CALL(ioctl)(int64_t handle, uint32_t cmd, int32_t *value);
uint32_t NET_HOST_CALL(poll)(int64_t handle, uint32_t want_events, uint32_t watch, int32_t *so_err_out);
uint32_t NET_HOST_CALL(poll_events)(struct host_net_event *events, uint32_t max_events);
int32_t NET_HOST_CALL(get_ifaddrs)(struct host_net_ifaddr *addrs, uint32_t max_addrs);

#endif /* __ASSEMBLER__ */

#endif
