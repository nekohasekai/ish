// SPDX-License-Identifier: GPL-2.0-only
#include <asm/ioctls.h>
#include <linux/etherdevice.h>
#include <linux/if_addr.h>
#include <linux/if_link.h>
#include <linux/in.h>
#include <linux/in6.h>
#include <linux/inetdevice.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/mod_devicetable.h>
#include <linux/net.h>
#include <linux/netdevice.h>
#include <linux/netlink.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/rtnetlink.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/socket.h>
#include <linux/sockios.h>
#include <linux/uaccess.h>
#include <linux/uio.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <linux/xarray.h>
#include <net/addrconf.h>
#include <net/if_inet6.h>
#include <net/netlink.h>
#include <net/sock.h>
#include <uapi/linux/sockios.h>

#include "inet.h"

#define HOST_NET_STACK_BUF_SIZE	1024
#define HOST_NET_STREAM_CHUNK	(256 << 10)
#define HOST_NET_DGRAM_MAX	65535
#define HOST_NET_EVENT_BATCH	64

struct host_inet_sock {
	struct sock sk;
	s64 handle;
	u32 id;
	atomic_t read_seq;
	atomic_t write_seq;
};

static inline struct host_inet_sock *host_inet_sk(struct sock *sk)
{
	return container_of(sk, struct host_inet_sock, sk);
}

static DEFINE_XARRAY_FLAGS(host_socks, XA_FLAGS_ALLOC1 | XA_FLAGS_LOCK_IRQ);

static struct net_device *host_netdev;
static struct host_net_ifaddr installed_addrs[HOST_NET_MAX_IFADDRS];
static int installed_addr_count;

static struct proto host_inet_prot = {
	.name = "ISH_INET",
	.owner = THIS_MODULE,
	.obj_size = sizeof(struct host_inet_sock),
};

static struct proto host_inet6_prot = {
	.name = "ISH_INET6",
	.owner = THIS_MODULE,
	.obj_size = sizeof(struct host_inet_sock),
};

static const struct proto_ops host_inet_stream_ops;
static const struct proto_ops host_inet_dgram_ops;
static const struct proto_ops host_inet6_stream_ops;
static const struct proto_ops host_inet6_dgram_ops;

static long host_inet_wait(struct host_inet_sock *hsk, atomic_t *counter, u32 seq, long timeo)
{
	long left = wait_event_interruptible_timeout(*sk_sleep(&hsk->sk), atomic_read(counter) != seq, timeo);

	return left < 0 ? sock_intr_errno(timeo) : left;
}

static void host_inet_free(struct socket *sock)
{
	struct sock *sk = sock->sk;

	sock_orphan(sk);
	sock->sk = NULL;
	sock_put(sk);
}

static struct host_inet_sock *host_inet_alloc(struct net *net, struct socket *sock, int family, struct proto *prot,
					      int protocol, int kern)
{
	struct sock *sk = sk_alloc(net, family, GFP_KERNEL, prot, kern);
	int err;

	if (!sk)
		return ERR_PTR(-ENOMEM);
	sock_init_data(sock, sk);
	sk->sk_protocol = protocol;
	set_bit(SOCK_CUSTOM_SOCKOPT, &sock->flags);
	sock->state = SS_UNCONNECTED;
	err = xa_alloc_irq(&host_socks, &host_inet_sk(sk)->id, host_inet_sk(sk), xa_limit_32b, GFP_KERNEL);
	if (err) {
		host_inet_free(sock);
		return ERR_PTR(err);
	}
	return host_inet_sk(sk);
}

static void host_inet_attach(struct host_inet_sock *hsk, s64 handle, const struct host_net_sock_info *info)
{
	hsk->handle = handle;
	if (info->sndbuf)
		WRITE_ONCE(hsk->sk.sk_sndbuf, info->sndbuf);
	if (info->rcvbuf)
		WRITE_ONCE(hsk->sk.sk_rcvbuf, info->rcvbuf);
}

static int host_inet_create_common(struct net *net, struct socket *sock, int family, int protocol, int kern)
{
	bool inet6 = family == PF_INET6;
	int icmp = inet6 ? IPPROTO_ICMPV6 : IPPROTO_ICMP;
	struct host_net_sock_info info = {};
	struct host_inet_sock *hsk;
	s64 handle;

	switch (sock->type) {
	case SOCK_STREAM:
		if (protocol && protocol != IPPROTO_TCP)
			return -EPROTONOSUPPORT;
		protocol = IPPROTO_TCP;
		sock->ops = inet6 ? &host_inet6_stream_ops : &host_inet_stream_ops;
		break;
	case SOCK_DGRAM:
		if (!protocol)
			protocol = IPPROTO_UDP;
		else if (protocol != IPPROTO_UDP && protocol != icmp)
			return -EPROTONOSUPPORT;
		sock->ops = inet6 ? &host_inet6_dgram_ops : &host_inet_dgram_ops;
		break;
	case SOCK_RAW:
		if (protocol != icmp && (inet6 || protocol != IPPROTO_RAW))
			return -EPERM;
		sock->ops = inet6 ? &host_inet6_dgram_ops : &host_inet_dgram_ops;
		break;
	default:
		return -ESOCKTNOSUPPORT;
	}

	hsk = host_inet_alloc(net, sock, family, inet6 ? &host_inet6_prot : &host_inet_prot, protocol, kern);
	if (IS_ERR(hsk))
		return PTR_ERR(hsk);
	handle = ish_host_net_socket(inet6 ? HOST_NET_AF_INET6 : HOST_NET_AF_INET, sock->type, protocol, hsk->id,
				     &info);
	if (handle < 0) {
		xa_erase_irq(&host_socks, hsk->id);
		host_inet_free(sock);
		return handle;
	}
	host_inet_attach(hsk, handle, &info);
	return 0;
}

static int host_inet_create(struct net *net, struct socket *sock, int protocol, int kern)
{
	return host_inet_create_common(net, sock, PF_INET, protocol, kern);
}

static int host_inet6_create(struct net *net, struct socket *sock, int protocol, int kern)
{
	return host_inet_create_common(net, sock, PF_INET6, protocol, kern);
}

static int host_inet_release(struct socket *sock)
{
	struct sock *sk = sock->sk;
	struct host_inet_sock *hsk;

	if (!sk)
		return 0;
	hsk = host_inet_sk(sk);
	ish_host_net_close(hsk->handle);
	xa_erase_irq(&host_socks, hsk->id);
	host_inet_free(sock);
	return 0;
}

static int host_inet_bind(struct socket *sock, struct sockaddr *uaddr, int addr_len)
{
	if (addr_len < sizeof(uaddr->sa_family))
		return -EINVAL;
	return ish_host_net_bind(host_inet_sk(sock->sk)->handle, uaddr, addr_len);
}

static int host_inet_connect_poll(struct socket *sock)
{
	struct sock *sk = sock->sk;
	s32 so_err = 0;
	u32 events = ish_host_net_poll(host_inet_sk(sk)->handle, HOST_NET_POLL_OUT, 0, &so_err);
	int err;

	if (so_err > 0)
		err = -so_err;
	else if (!(events & (HOST_NET_POLL_OUT | HOST_NET_POLL_ERR | HOST_NET_POLL_HUP)))
		return -EINPROGRESS;
	else
		err = sock_error(sk) ?: (events & HOST_NET_POLL_ERR ? -ECONNREFUSED : 0);
	sock->state = err ? SS_UNCONNECTED : SS_CONNECTED;
	return err;
}

static int host_inet_connect(struct socket *sock, struct sockaddr *uaddr, int addr_len, int flags)
{
	struct sock *sk = sock->sk;
	struct host_inet_sock *hsk = host_inet_sk(sk);
	long timeo;
	int err;

	if (addr_len < sizeof(uaddr->sa_family))
		return -EINVAL;

	if (sock->type != SOCK_STREAM) {
		err = ish_host_net_connect(hsk->handle, uaddr, addr_len);
		if (!err)
			sock->state = uaddr->sa_family == AF_UNSPEC ? SS_UNCONNECTED : SS_CONNECTED;
		return err;
	}

	if (sock->state == SS_CONNECTED)
		return -EISCONN;
	if (sock->state != SS_CONNECTING) {
		err = ish_host_net_connect(hsk->handle, uaddr, addr_len);
		if (err != -EINPROGRESS) {
			if (!err)
				sock->state = SS_CONNECTED;
			return err;
		}
		sock->state = SS_CONNECTING;
		if (flags & O_NONBLOCK)
			return -EINPROGRESS;
	} else if (flags & O_NONBLOCK) {
		err = host_inet_connect_poll(sock);
		return err == -EINPROGRESS ? -EALREADY : err;
	}

	timeo = sock_sndtimeo(sk, false);
	for (;;) {
		u32 seq = atomic_read(&hsk->write_seq);

		err = host_inet_connect_poll(sock);
		if (err != -EINPROGRESS)
			return err;
		timeo = host_inet_wait(hsk, &hsk->write_seq, seq, timeo);
		if (timeo <= 0)
			return timeo ?: -EINPROGRESS;
	}
}

static int host_inet_listen(struct socket *sock, int backlog)
{
	return ish_host_net_listen(host_inet_sk(sock->sk)->handle, backlog);
}

static int host_inet_accept(struct socket *sock, struct socket *newsock, struct proto_accept_arg *arg)
{
	struct sock *sk = sock->sk;
	struct host_inet_sock *hsk = host_inet_sk(sk);
	struct host_net_sock_info info = {};
	bool nonblock = arg->flags & O_NONBLOCK;
	long timeo = sock_rcvtimeo(sk, nonblock);
	struct host_inet_sock *new_hsk;
	int err;

	new_hsk = host_inet_alloc(sock_net(sk), newsock, sk->sk_family, sk->sk_prot, sk->sk_protocol, arg->kern);
	if (IS_ERR(new_hsk))
		return PTR_ERR(new_hsk);

	for (;;) {
		u32 seq = atomic_read(&hsk->read_seq);
		s64 handle = ish_host_net_accept(hsk->handle, new_hsk->id, !nonblock, &info);
		DEFINE_WAIT(wait);

		if (handle >= 0) {
			host_inet_attach(new_hsk, handle, &info);
			newsock->state = SS_CONNECTED;
			return 0;
		}
		if (handle != -EAGAIN || nonblock) {
			err = handle;
			break;
		}
		prepare_to_wait_exclusive(sk_sleep(sk), &wait, TASK_INTERRUPTIBLE);
		if (atomic_read(&hsk->read_seq) == seq)
			timeo = schedule_timeout(timeo);
		finish_wait(sk_sleep(sk), &wait);
		if (signal_pending(current)) {
			err = sock_intr_errno(timeo);
			break;
		}
		if (!timeo) {
			err = -EAGAIN;
			break;
		}
	}

	xa_erase_irq(&host_socks, new_hsk->id);
	host_inet_free(newsock);
	return err;
}

static int host_inet_getname(struct socket *sock, struct sockaddr *addr, int peer)
{
	return ish_host_net_getname(host_inet_sk(sock->sk)->handle, peer != 0, addr, sizeof(struct sockaddr_storage));
}

static int host_inet_shutdown(struct socket *sock, int how)
{
	struct sock *sk = sock->sk;
	struct host_inet_sock *hsk = host_inet_sk(sk);
	int err;

	if (how < SHUT_RD || how > SHUT_RDWR)
		return -EINVAL;
	err = ish_host_net_shutdown(hsk->handle, how);
	if (err)
		return err;
	if (how != SHUT_WR)
		sk->sk_shutdown |= RCV_SHUTDOWN;
	if (how != SHUT_RD)
		sk->sk_shutdown |= SEND_SHUTDOWN;
	atomic_inc(&hsk->read_seq);
	atomic_inc(&hsk->write_seq);
	sk->sk_state_change(sk);
	return 0;
}

static int parse_send_cmsg(struct msghdr *msg, struct host_net_cmsg *out)
{
	struct cmsghdr *cmsg;

	for_each_cmsghdr(cmsg, msg) {
		if (!CMSG_OK(msg, cmsg))
			return -EINVAL;
		if (cmsg->cmsg_level == SOL_IP) {
			if (cmsg->cmsg_type == IP_PKTINFO &&
			    cmsg->cmsg_len >= CMSG_LEN(sizeof(struct in_pktinfo))) {
				const struct in_pktinfo *pi = CMSG_DATA(cmsg);

				out->ip_pktinfo_ifindex = pi->ipi_ifindex;
				memcpy(out->ip_pktinfo_spec_dst, &pi->ipi_spec_dst, 4);
				memcpy(out->ip_pktinfo_addr, &pi->ipi_addr, 4);
				out->mask |= HOST_NET_CMSG_IP_PKTINFO;
			}
		} else if (cmsg->cmsg_level == SOL_IPV6) {
			if (cmsg->cmsg_type == IPV6_PKTINFO &&
			    cmsg->cmsg_len >= CMSG_LEN(sizeof(struct in6_pktinfo))) {
				const struct in6_pktinfo *pi6 = CMSG_DATA(cmsg);

				out->ipv6_pktinfo_ifindex = pi6->ipi6_ifindex;
				memcpy(out->ipv6_pktinfo_addr, &pi6->ipi6_addr, 16);
				out->mask |= HOST_NET_CMSG_IPV6_PKTINFO;
			} else if (cmsg->cmsg_type == IPV6_HOPLIMIT &&
				   cmsg->cmsg_len >= CMSG_LEN(sizeof(int))) {
				memcpy(&out->ipv6_hoplimit, CMSG_DATA(cmsg), sizeof(int));
				out->mask |= HOST_NET_CMSG_IPV6_HOPLIMIT;
			} else if (cmsg->cmsg_type == IPV6_TCLASS &&
				   cmsg->cmsg_len >= CMSG_LEN(sizeof(int))) {
				memcpy(&out->ipv6_tclass, CMSG_DATA(cmsg), sizeof(int));
				out->mask |= HOST_NET_CMSG_IPV6_TCLASS;
			}
		}
	}
	return 0;
}

static void emit_recv_cmsg(struct msghdr *msg, const struct host_net_cmsg *in)
{
	if (in->mask & HOST_NET_CMSG_TIMESTAMP) {
		struct __kernel_old_timeval tv = {
			.tv_sec = in->ts_sec,
			.tv_usec = in->ts_usec,
		};
		put_cmsg(msg, SOL_SOCKET, SO_TIMESTAMP_OLD, sizeof(tv), &tv);
	}
	if (in->mask & HOST_NET_CMSG_IP_TTL) {
		int ttl = in->ip_ttl;

		put_cmsg(msg, SOL_IP, IP_TTL, sizeof(ttl), &ttl);
	}
	if (in->mask & HOST_NET_CMSG_IP_TOS) {
		u8 tos = in->ip_tos;

		put_cmsg(msg, SOL_IP, IP_TOS, sizeof(tos), &tos);
	}
	if (in->mask & HOST_NET_CMSG_IP_PKTINFO) {
		struct in_pktinfo pi = {
			.ipi_ifindex = in->ip_pktinfo_ifindex,
		};

		memcpy(&pi.ipi_spec_dst, in->ip_pktinfo_spec_dst, 4);
		memcpy(&pi.ipi_addr, in->ip_pktinfo_addr, 4);
		put_cmsg(msg, SOL_IP, IP_PKTINFO, sizeof(pi), &pi);
	}
	if (in->mask & HOST_NET_CMSG_IPV6_PKTINFO) {
		struct in6_pktinfo pi6 = {
			.ipi6_ifindex = in->ipv6_pktinfo_ifindex,
		};

		memcpy(&pi6.ipi6_addr, in->ipv6_pktinfo_addr, 16);
		put_cmsg(msg, SOL_IPV6, IPV6_PKTINFO, sizeof(pi6), &pi6);
	}
	if (in->mask & HOST_NET_CMSG_IPV6_HOPLIMIT) {
		int hoplimit = in->ipv6_hoplimit;

		put_cmsg(msg, SOL_IPV6, IPV6_HOPLIMIT, sizeof(hoplimit), &hoplimit);
	}
	if (in->mask & HOST_NET_CMSG_IPV6_TCLASS) {
		int tclass = in->ipv6_tclass;

		put_cmsg(msg, SOL_IPV6, IPV6_TCLASS, sizeof(tclass), &tclass);
	}
}

static noinline int host_inet_send_direct(struct socket *sock, struct msghdr *msg,
					  const struct host_net_cmsg *cmsg, bool nonblock, long timeo)
{
	struct host_inet_sock *hsk = host_inet_sk(sock->sk);
	struct host_net_iov iovs[HOST_NET_MAX_IOV];
	int total = 0;

	while (iov_iter_count(&msg->msg_iter) > 0) {
		u32 iov_count = 0;
		size_t remaining = iov_iter_count(&msg->msg_iter);
		size_t skip = msg->msg_iter.iov_offset;
		unsigned long segments = msg->msg_iter.nr_segs;

		if (iov_iter_is_bvec(&msg->msg_iter)) {
			const struct bio_vec *bv = msg->msg_iter.bvec;

			for (; remaining && segments && iov_count < HOST_NET_MAX_IOV; bv++, segments--, skip = 0) {
				size_t length = min_t(size_t, bv->bv_len - skip, remaining);

				if (!length)
					continue;
				iovs[iov_count].base = page_address(bv->bv_page) + bv->bv_offset + skip;
				iovs[iov_count++].len = length;
				remaining -= length;
			}
		} else {
			const struct kvec *kv = msg->msg_iter.kvec;

			for (; remaining && segments && iov_count < HOST_NET_MAX_IOV; kv++, segments--, skip = 0) {
				size_t length = min_t(size_t, kv->iov_len - skip, remaining);

				if (!length)
					continue;
				iovs[iov_count].base = (u8 *)kv->iov_base + skip;
				iovs[iov_count++].len = length;
				remaining -= length;
			}
		}
		if (!iov_count)
			break;

		for (;;) {
			u32 seq = atomic_read(&hsk->write_seq);
			struct host_net_send_req req = {
				.iov = iovs,
				.iov_count = iov_count,
				.flags = msg->msg_flags,
				.addr = msg->msg_name,
				.addrlen = msg->msg_name ? msg->msg_namelen : 0,
				.arm_on_eagain = !nonblock,
				.cmsg = cmsg->mask ? cmsg : NULL,
			};
			s64 sent = ish_host_net_send(hsk->handle, &req);

			if (sent >= 0) {
				iov_iter_advance(&msg->msg_iter, sent);
				total += sent;
				if (sock->type != SOCK_STREAM)
					return total;
				break;
			}
			if (sent != -EAGAIN || nonblock)
				return total ?: sent;
			timeo = host_inet_wait(hsk, &hsk->write_seq, seq, timeo);
			if (timeo <= 0)
				return total ?: timeo ?: -EAGAIN;
		}
	}
	return total;
}

static int host_inet_sendmsg(struct socket *sock, struct msghdr *msg, size_t len)
{
	struct sock *sk = sock->sk;
	struct host_inet_sock *hsk = host_inet_sk(sk);
	bool nonblock = msg->msg_flags & MSG_DONTWAIT;
	long timeo = sock_sndtimeo(sk, nonblock);
	bool is_stream = sock->type == SOCK_STREAM;
	struct host_net_cmsg cmsg = {};
	u8 stack_buf[HOST_NET_STACK_BUF_SIZE];
	u8 *heap_buf = NULL;
	u8 *buf = stack_buf;
	size_t buf_cap = sizeof(stack_buf);
	int total = 0;
	int err;

	err = sock_error(sk);
	if (err)
		goto out;
	if (msg->msg_controllen) {
		err = parse_send_cmsg(msg, &cmsg);
		if (err)
			return err;
	}
	if (!len && is_stream)
		return 0;
	if (len && (iov_iter_is_bvec(&msg->msg_iter) || iov_iter_is_kvec(&msg->msg_iter))) {
		err = host_inet_send_direct(sock, msg, &cmsg, nonblock, timeo);
		goto out;
	}
	if (!is_stream && len > HOST_NET_DGRAM_MAX)
		return -EMSGSIZE;
	if (len > sizeof(stack_buf)) {
		buf_cap = is_stream ? min_t(size_t, len, HOST_NET_STREAM_CHUNK) : len;
		heap_buf = kmalloc(buf_cap, GFP_KERNEL);
		if (!heap_buf)
			return -ENOMEM;
		buf = heap_buf;
	}

	do {
		size_t chunk = min_t(size_t, iov_iter_count(&msg->msg_iter), buf_cap);
		size_t off = 0;

		if (copy_from_iter(buf, chunk, &msg->msg_iter) != chunk) {
			err = total ?: -EFAULT;
			goto out_free;
		}
		do {
			u32 seq = atomic_read(&hsk->write_seq);
			struct host_net_iov iov = {
				.base = buf + off,
				.len = chunk - off,
			};
			struct host_net_send_req req = {
				.iov = &iov,
				.iov_count = 1,
				.flags = msg->msg_flags,
				.addr = msg->msg_name,
				.addrlen = msg->msg_name ? msg->msg_namelen : 0,
				.arm_on_eagain = !nonblock,
				.cmsg = cmsg.mask ? &cmsg : NULL,
			};
			s64 sent = ish_host_net_send(hsk->handle, &req);

			if (sent >= 0) {
				off += sent;
				total += sent;
				if (!is_stream) {
					err = total;
					goto out_free;
				}
				continue;
			}
			if (sent == -EAGAIN && !nonblock) {
				timeo = host_inet_wait(hsk, &hsk->write_seq, seq, timeo);
				if (timeo > 0)
					continue;
				sent = timeo ?: -EAGAIN;
			}
			iov_iter_revert(&msg->msg_iter, chunk - off);
			err = total ?: sent;
			goto out_free;
		} while (off < chunk);
	} while (is_stream && iov_iter_count(&msg->msg_iter));
	err = total;

out_free:
	kfree(heap_buf);
out:
	if (err == -EPIPE && !(msg->msg_flags & MSG_NOSIGNAL))
		send_sig(SIGPIPE, current, 0);
	return err;
}

static int host_inet_recvmsg(struct socket *sock, struct msghdr *msg, size_t len, int flags)
{
	struct sock *sk = sock->sk;
	struct host_inet_sock *hsk = host_inet_sk(sk);
	bool nonblock = flags & MSG_DONTWAIT;
	long timeo = sock_rcvtimeo(sk, nonblock);
	bool is_stream = sock->type == SOCK_STREAM;
	bool waitall = is_stream && (flags & MSG_WAITALL) && !(flags & (MSG_PEEK | MSG_OOB));
	bool want_cmsg = msg->msg_controllen;
	u8 stack_buf[HOST_NET_STACK_BUF_SIZE];
	u8 *heap_buf = NULL;
	u8 *buf = stack_buf;
	size_t buf_cap = sizeof(stack_buf);
	int total = 0;
	int err;

	if (flags & MSG_ERRQUEUE)
		return -EAGAIN;
	if (!len && is_stream)
		return sock_error(sk);
	if (len > sizeof(stack_buf)) {
		buf_cap = min_t(size_t, len, is_stream ? HOST_NET_STREAM_CHUNK : HOST_NET_DGRAM_MAX);
		heap_buf = kmalloc(buf_cap, GFP_KERNEL);
		if (!heap_buf)
			return -ENOMEM;
		buf = heap_buf;
	}

	for (;;) {
		u32 seq = atomic_read(&hsk->read_seq);
		size_t want = min_t(size_t, len - total, buf_cap);
		struct host_net_iov iov = {
			.base = buf,
			.len = want,
		};
		struct host_net_cmsg cmsg = {};
		struct host_net_recv_req req = {
			.iov = &iov,
			.iov_count = 1,
			.flags = flags,
			.addr = msg->msg_name,
			.addrlen = msg->msg_name ? sizeof(struct sockaddr_storage) : 0,
			.arm_on_eagain = !nonblock,
			.cmsg = want_cmsg ? &cmsg : NULL,
		};
		s64 received = ish_host_net_recv(hsk->handle, &req);

		if (received >= 0) {
			size_t copied = min_t(size_t, received, want);

			if (copy_to_iter(buf, copied, &msg->msg_iter) != copied) {
				err = total ?: -EFAULT;
				break;
			}
			if (msg->msg_name)
				msg->msg_namelen = req.addrlen;
			msg->msg_flags |= req.out_flags;
			if (want_cmsg)
				emit_recv_cmsg(msg, &cmsg);
			if (!is_stream) {
				err = received;
				break;
			}
			total += copied;
			if (!received || !waitall || total >= len) {
				err = total;
				break;
			}
			continue;
		}
		if (received == -EAGAIN && !nonblock) {
			timeo = host_inet_wait(hsk, &hsk->read_seq, seq, timeo);
			if (timeo > 0)
				continue;
			received = timeo ?: -EAGAIN;
		} else if (received == -ENOTCONN && !total) {
			received = sock_error(sk) ?: received;
		}
		err = total ?: received;
		break;
	}

	kfree(heap_buf);
	return err;
}

static __poll_t host_inet_poll(struct file *file, struct socket *sock, poll_table *wait)
{
	struct sock *sk = sock->sk;
	__poll_t requested = poll_requested_events(wait);
	__poll_t mask = 0;
	u32 want = 0;
	s32 so_err = 0;
	u32 events;

	sock_poll_wait(file, sock, wait);

	if (requested & (EPOLLIN | EPOLLRDNORM | EPOLLRDHUP | EPOLLHUP | EPOLLERR))
		want |= HOST_NET_POLL_IN | HOST_NET_POLL_RDHUP;
	if (requested & (EPOLLOUT | EPOLLWRNORM | EPOLLWRBAND))
		want |= HOST_NET_POLL_OUT;
	if (requested & EPOLLPRI)
		want |= HOST_NET_POLL_PRI;
	if (!want)
		want = HOST_NET_POLL_IN | HOST_NET_POLL_OUT;

	events = ish_host_net_poll(host_inet_sk(sk)->handle, want, !poll_does_not_wait(wait), &so_err);
	if (so_err > 0)
		WRITE_ONCE(sk->sk_err, so_err);

	if (sock->state == SS_CONNECTING) {
		if (so_err > 0 || (events & HOST_NET_POLL_ERR))
			sock->state = SS_UNCONNECTED;
		else if (events & HOST_NET_POLL_OUT)
			sock->state = SS_CONNECTED;
	}

	if (events & HOST_NET_POLL_IN)
		mask |= EPOLLIN | EPOLLRDNORM;
	if (events & HOST_NET_POLL_OUT)
		mask |= EPOLLOUT | EPOLLWRNORM | EPOLLWRBAND;
	if (events & HOST_NET_POLL_PRI)
		mask |= EPOLLPRI;
	if (events & HOST_NET_POLL_ERR)
		mask |= EPOLLERR;
	if (events & HOST_NET_POLL_HUP)
		mask |= EPOLLHUP;
	if (events & HOST_NET_POLL_RDHUP)
		mask |= EPOLLRDHUP | EPOLLIN | EPOLLRDNORM;

	if (READ_ONCE(sk->sk_err))
		mask |= EPOLLERR;
	if (sk->sk_shutdown == SHUTDOWN_MASK)
		mask |= EPOLLHUP;
	if (sk->sk_shutdown & RCV_SHUTDOWN)
		mask |= EPOLLIN | EPOLLRDNORM | EPOLLRDHUP;

	return mask;
}

static int host_inet_setsockopt(struct socket *sock, int level, int optname, sockptr_t optval,
				unsigned int optlen)
{
	u8 kbuf[256];
	int err;

	if (level == SOL_SOCKET) {
		err = sock_setsockopt(sock, level, optname, optval, optlen);
		if (err || optlen > sizeof(kbuf))
			return err;
	} else if (optlen > sizeof(kbuf)) {
		return -EINVAL;
	}
	if (copy_from_sockptr(kbuf, optval, optlen))
		return -EFAULT;
	return ish_host_net_setsockopt(host_inet_sk(sock->sk)->handle, level, optname, kbuf, optlen);
}

static int host_inet_getsockopt(struct socket *sock, int level, int optname, char __user *optval,
				int __user *optlen)
{
	u8 kbuf[512];
	int ulen;
	u32 klen;
	int err;

	if (get_user(ulen, optlen))
		return -EFAULT;
	if (ulen < 0)
		return -EINVAL;

	klen = min_t(u32, ulen, sizeof(kbuf));
	err = ish_host_net_getsockopt(host_inet_sk(sock->sk)->handle, level, optname, kbuf, &klen);
	if (err)
		return err;
	if (put_user(klen, optlen) || copy_to_user(optval, kbuf, klen))
		return -EFAULT;
	return 0;
}

static int host_inet_ioctl(struct socket *sock, unsigned int cmd, unsigned long arg)
{
	struct sock *sk = sock->sk;
	void __user *argp = (void __user *)arg;
	struct ifreq ifr;
	s32 value;
	int err;

	switch (cmd) {
	case SIOCINQ:
	case SIOCOUTQ:
		err = ish_host_net_ioctl(host_inet_sk(sk)->handle,
					 cmd == SIOCINQ ? HOST_NET_IOCTL_INQ : HOST_NET_IOCTL_OUTQ, &value);
		return err ?: put_user(value, (int __user *)argp);
	case SIOCGIFADDR:
	case SIOCGIFBRDADDR:
	case SIOCGIFNETMASK:
	case SIOCGIFDSTADDR:
	case SIOCGIFPFLAGS:
		if (sk->sk_family != PF_INET)
			return -ENOIOCTLCMD;
		if (get_user_ifreq(&ifr, NULL, argp))
			return -EFAULT;
		err = devinet_ioctl(sock_net(sk), cmd, &ifr);
		if (!err && put_user_ifreq(&ifr, argp))
			return -EFAULT;
		return err;
	case SIOCSIFADDR:
	case SIOCSIFBRDADDR:
	case SIOCSIFNETMASK:
	case SIOCSIFDSTADDR:
	case SIOCSIFPFLAGS:
	case SIOCSIFFLAGS:
		if (sk->sk_family != PF_INET)
			return -ENOIOCTLCMD;
		if (get_user_ifreq(&ifr, NULL, argp))
			return -EFAULT;
		return devinet_ioctl(sock_net(sk), cmd, &ifr);
	default:
		return -ENOIOCTLCMD;
	}
}

static const struct proto_ops host_inet_stream_ops = {
	.family = PF_INET,
	.owner = THIS_MODULE,
	.release = host_inet_release,
	.bind = host_inet_bind,
	.connect = host_inet_connect,
	.socketpair = sock_no_socketpair,
	.accept = host_inet_accept,
	.getname = host_inet_getname,
	.poll = host_inet_poll,
	.ioctl = host_inet_ioctl,
	.listen = host_inet_listen,
	.shutdown = host_inet_shutdown,
	.setsockopt = host_inet_setsockopt,
	.getsockopt = host_inet_getsockopt,
	.sendmsg = host_inet_sendmsg,
	.recvmsg = host_inet_recvmsg,
	.mmap = sock_no_mmap,
};

static const struct proto_ops host_inet_dgram_ops = {
	.family = PF_INET,
	.owner = THIS_MODULE,
	.release = host_inet_release,
	.bind = host_inet_bind,
	.connect = host_inet_connect,
	.socketpair = sock_no_socketpair,
	.accept = sock_no_accept,
	.getname = host_inet_getname,
	.poll = host_inet_poll,
	.ioctl = host_inet_ioctl,
	.listen = sock_no_listen,
	.shutdown = host_inet_shutdown,
	.setsockopt = host_inet_setsockopt,
	.getsockopt = host_inet_getsockopt,
	.sendmsg = host_inet_sendmsg,
	.recvmsg = host_inet_recvmsg,
	.mmap = sock_no_mmap,
};

static const struct proto_ops host_inet6_stream_ops = {
	.family = PF_INET6,
	.owner = THIS_MODULE,
	.release = host_inet_release,
	.bind = host_inet_bind,
	.connect = host_inet_connect,
	.socketpair = sock_no_socketpair,
	.accept = host_inet_accept,
	.getname = host_inet_getname,
	.poll = host_inet_poll,
	.ioctl = host_inet_ioctl,
	.listen = host_inet_listen,
	.shutdown = host_inet_shutdown,
	.setsockopt = host_inet_setsockopt,
	.getsockopt = host_inet_getsockopt,
	.sendmsg = host_inet_sendmsg,
	.recvmsg = host_inet_recvmsg,
	.mmap = sock_no_mmap,
};

static const struct proto_ops host_inet6_dgram_ops = {
	.family = PF_INET6,
	.owner = THIS_MODULE,
	.release = host_inet_release,
	.bind = host_inet_bind,
	.connect = host_inet_connect,
	.socketpair = sock_no_socketpair,
	.accept = sock_no_accept,
	.getname = host_inet_getname,
	.poll = host_inet_poll,
	.ioctl = host_inet_ioctl,
	.listen = sock_no_listen,
	.shutdown = host_inet_shutdown,
	.setsockopt = host_inet_setsockopt,
	.getsockopt = host_inet_getsockopt,
	.sendmsg = host_inet_sendmsg,
	.recvmsg = host_inet_recvmsg,
	.mmap = sock_no_mmap,
};

static const struct net_proto_family host_inet_family_ops = {
	.family = PF_INET,
	.create = host_inet_create,
	.owner = THIS_MODULE,
};

static const struct net_proto_family host_inet6_family_ops = {
	.family = PF_INET6,
	.create = host_inet6_create,
	.owner = THIS_MODULE,
};

static netdev_tx_t host_netdev_xmit(struct sk_buff *skb, struct net_device *dev)
{
	dev_kfree_skb(skb);
	return NETDEV_TX_OK;
}

static const struct net_device_ops host_netdev_ops = {
	.ndo_start_xmit = host_netdev_xmit,
};

static void host_netdev_setup(struct net_device *dev)
{
	ether_setup(dev);
	dev->netdev_ops = &host_netdev_ops;
	dev->needs_free_netdev = true;
	dev->flags |= IFF_NOARP;
	dev->priv_flags |= IFF_LIVE_ADDR_CHANGE | IFF_NO_QUEUE;
	dev->mtu = 1500;
	eth_hw_addr_random(dev);
}

static bool ifaddr_listed(const struct host_net_ifaddr *addr, const struct host_net_ifaddr *addrs, int count)
{
	int i;

	for (i = 0; i < count; i++) {
		if (addrs[i].family == addr->family && addrs[i].prefixlen == addr->prefixlen &&
		    addrs[i].scope == addr->scope && !memcmp(addrs[i].addr, addr->addr, sizeof(addr->addr)))
			return true;
	}
	return false;
}

static void nl_append_attr(struct nlmsghdr *nlh, u16 type, const void *data, size_t len)
{
	struct nlattr *nla = (struct nlattr *)((u8 *)nlh + NLMSG_ALIGN(nlh->nlmsg_len));

	nla->nla_type = type;
	nla->nla_len = NLA_HDRLEN + len;
	memcpy(nla_data(nla), data, len);
	nlh->nlmsg_len = NLMSG_ALIGN(nlh->nlmsg_len) + NLA_ALIGN(nla->nla_len);
}

static void nl_send_addr(struct socket *nlsock, u16 nlmsg_type, const struct host_net_ifaddr *ifa, u32 seq)
{
	bool inet6 = ifa->family == HOST_NET_AF_INET6;
	size_t addr_len = inet6 ? 16 : 4;
	u32 ifa_flags = IFA_F_PERMANENT | (inet6 ? IFA_F_NODAD : 0);
	u8 buf[160] = {};
	u8 ack[128];
	struct nlmsghdr *nlh = (struct nlmsghdr *)buf;
	struct ifaddrmsg *ifm = NLMSG_DATA(nlh);
	struct sockaddr_nl nladdr = {
		.nl_family = AF_NETLINK,
	};
	struct msghdr msg = {
		.msg_name = &nladdr,
		.msg_namelen = sizeof(nladdr),
	};
	struct msghdr rmsg = {};
	struct kvec iov, riov;

	nlh->nlmsg_len = NLMSG_LENGTH(sizeof(*ifm));
	nlh->nlmsg_type = nlmsg_type;
	nlh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	if (nlmsg_type == RTM_NEWADDR)
		nlh->nlmsg_flags |= NLM_F_CREATE | NLM_F_REPLACE;
	nlh->nlmsg_seq = seq;

	ifm->ifa_family = inet6 ? AF_INET6 : AF_INET;
	ifm->ifa_prefixlen = ifa->prefixlen;
	ifm->ifa_flags = ifa_flags;
	ifm->ifa_scope = ifa->scope;
	ifm->ifa_index = host_netdev->ifindex;

	nl_append_attr(nlh, IFA_LOCAL, ifa->addr, addr_len);
	nl_append_attr(nlh, IFA_ADDRESS, ifa->addr, addr_len);
	if (nlmsg_type == RTM_NEWADDR && inet6)
		nl_append_attr(nlh, IFA_FLAGS, &ifa_flags, sizeof(ifa_flags));

	iov.iov_base = buf;
	iov.iov_len = nlh->nlmsg_len;
	if (kernel_sendmsg(nlsock, &msg, &iov, 1, iov.iov_len) < 0)
		return;

	riov.iov_base = ack;
	riov.iov_len = sizeof(ack);
	kernel_recvmsg(nlsock, &rmsg, &riov, 1, sizeof(ack), MSG_DONTWAIT);
}

static void host_ifaddr_sync(struct work_struct *work)
{
	static struct host_net_ifaddr addrs[HOST_NET_MAX_IFADDRS];
	struct socket *nlsock;
	int count, i;
	u32 seq = 1;

	count = ish_host_net_get_ifaddrs(addrs, HOST_NET_MAX_IFADDRS);
	if (count < 0 || sock_create_kern(&init_net, PF_NETLINK, SOCK_RAW, NETLINK_ROUTE, &nlsock) < 0)
		return;

	for (i = 0; i < installed_addr_count; i++) {
		if (!ifaddr_listed(&installed_addrs[i], addrs, count))
			nl_send_addr(nlsock, RTM_DELADDR, &installed_addrs[i], seq++);
	}
	for (i = 0; i < count; i++) {
		if (!ifaddr_listed(&addrs[i], installed_addrs, installed_addr_count))
			nl_send_addr(nlsock, RTM_NEWADDR, &addrs[i], seq++);
	}
	memcpy(installed_addrs, addrs, count * sizeof(*addrs));
	installed_addr_count = count;

	sock_release(nlsock);
}

static DECLARE_WORK(ifaddr_sync_work, host_ifaddr_sync);

static void host_inet_wake(struct host_inet_sock *hsk, const struct host_net_event *event)
{
	struct sock *sk = &hsk->sk;
	u32 events = event->events;
	struct socket_wq *wq;
	__poll_t key = 0;

	if (event->err > 0)
		WRITE_ONCE(sk->sk_err, event->err);
	if (events & (HOST_NET_EVENT_READ | HOST_NET_EVENT_RDHUP | HOST_NET_EVENT_ERR | HOST_NET_EVENT_HUP |
		      HOST_NET_EVENT_RESTART))
		atomic_inc(&hsk->read_seq);
	if (events & (HOST_NET_EVENT_WRITE | HOST_NET_EVENT_ERR | HOST_NET_EVENT_HUP | HOST_NET_EVENT_RESTART))
		atomic_inc(&hsk->write_seq);

	if (events & HOST_NET_EVENT_READ)
		key |= EPOLLIN | EPOLLRDNORM | EPOLLPRI;
	if (events & HOST_NET_EVENT_RDHUP)
		key |= EPOLLRDHUP | EPOLLIN | EPOLLRDNORM;
	if (events & HOST_NET_EVENT_WRITE)
		key |= EPOLLOUT | EPOLLWRNORM | EPOLLWRBAND;
	if (events & HOST_NET_EVENT_ERR)
		key |= EPOLLERR | EPOLLIN | EPOLLOUT;
	if (events & HOST_NET_EVENT_HUP)
		key |= EPOLLHUP | EPOLLIN | EPOLLOUT | EPOLLRDHUP;

	rcu_read_lock();
	wq = rcu_dereference(sk->sk_wq);
	if (skwq_has_sleeper(wq)) {
		if (events & HOST_NET_EVENT_RESTART)
			wake_up_interruptible_all(&wq->wait);
		else
			wake_up_interruptible_sync_poll(&wq->wait, key);
	}
	if (wq && wq->fasync_list) {
		if (events & (HOST_NET_EVENT_ERR | HOST_NET_EVENT_HUP))
			sk_wake_async_rcu(sk, SOCK_WAKE_IO, POLL_ERR);
		else if (events & HOST_NET_EVENT_READ)
			sk_wake_async_rcu(sk, SOCK_WAKE_WAITD, POLL_IN);
		else if (events & HOST_NET_EVENT_WRITE)
			sk_wake_async_rcu(sk, SOCK_WAKE_SPACE, POLL_OUT);
	}
	rcu_read_unlock();
}

static irqreturn_t host_net_interrupt(int irq, void *data)
{
	struct host_net_event events[HOST_NET_EVENT_BATCH];
	struct host_inet_sock *hsk;
	unsigned long flags;
	u32 count, i;

	while ((count = ish_host_net_poll_events(events, ARRAY_SIZE(events)))) {
		for (i = 0; i < count; i++) {
			if (events[i].events & HOST_NET_EVENT_IFADDRS) {
				schedule_work(&ifaddr_sync_work);
				continue;
			}
			xa_lock_irqsave(&host_socks, flags);
			hsk = xa_load(&host_socks, events[i].cookie);
			if (hsk)
				host_inet_wake(hsk, &events[i]);
			xa_unlock_irqrestore(&host_socks, flags);
		}
	}
	return IRQ_HANDLED;
}

static int host_net_probe(struct platform_device *pdev)
{
	int irq = platform_get_irq(pdev, 0);

	if (irq < 0)
		return irq;
	return devm_request_irq(&pdev->dev, irq, host_net_interrupt, 0, "ish-host-net", NULL);
}

static const struct of_device_id host_net_match[] = {
	{ .compatible = "ish,host-net" },
	{}
};

static struct platform_driver host_net_driver = {
	.probe = host_net_probe,
	.driver = {
		.name = "ish-host-net",
		.of_match_table = host_net_match,
	},
};

static int __init ish_inet_init(void)
{
	struct net_device *dev;
	struct inet6_dev *idev;
	int err;

	err = proto_register(&host_inet_prot, 1);
	if (err)
		return err;
	err = proto_register(&host_inet6_prot, 1);
	if (err)
		return err;
	sock_unregister(PF_INET);
	sock_register(&host_inet_family_ops);
	sock_unregister(PF_INET6);
	sock_register(&host_inet6_family_ops);

	dev = alloc_netdev(0, "eth0", NET_NAME_PREDICTABLE, host_netdev_setup);
	if (!dev)
		return -ENOMEM;
	err = register_netdev(dev);
	if (err) {
		free_netdev(dev);
		return err;
	}
	rtnl_lock();
	dev_change_flags(init_net.loopback_dev, init_net.loopback_dev->flags | IFF_UP, NULL);
	idev = __in6_dev_get(dev);
	if (idev) {
		idev->cnf.accept_dad = 0;
		idev->cnf.addr_gen_mode = IN6_ADDR_GEN_MODE_NONE;
	}
	dev_change_flags(dev, dev->flags | IFF_UP, NULL);
	netif_carrier_on(dev);
	rtnl_unlock();
	host_netdev = dev;
	host_ifaddr_sync(&ifaddr_sync_work);

	return platform_driver_register(&host_net_driver);
}
late_initcall(ish_inet_init);
