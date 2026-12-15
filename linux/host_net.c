#define __APPLE_USE_RFC_3542 1

#include "host_net.h"
#include "kernel/drivers/inet.h"
#include "linux_errno.h"
#include "machine/machine.h"

#include <arpa/inet.h>
#include <assert.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <os/lock.h>
#include <poll.h>
#include <pthread.h>
#include <stdalign.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <unistd.h>

static_assert(sizeof(struct host_net_iov) == sizeof(struct iovec) &&
                  offsetof(struct host_net_iov, base) == offsetof(struct iovec, iov_base) &&
                  offsetof(struct host_net_iov, len) == offsetof(struct iovec, iov_len),
              "host_net_iov must match struct iovec");

enum {
    LINUX_MSG_OOB = 0x1,
    LINUX_MSG_PEEK = 0x2,
    LINUX_MSG_DONTROUTE = 0x4,
    LINUX_MSG_CTRUNC = 0x8,
    LINUX_MSG_TRUNC = 0x20,
    LINUX_MSG_EOR = 0x80,
    LINUX_MSG_ERRQUEUE = 0x2000,

    LINUX_SOL_IP = 0,
    LINUX_SOL_SOCKET = 1,
    LINUX_SOL_TCP = 6,
    LINUX_SOL_IPV6 = 41,
    LINUX_SOL_ICMPV6 = 58,

    LINUX_SO_REUSEADDR = 2,
    LINUX_SO_DONTROUTE = 5,
    LINUX_SO_BROADCAST = 6,
    LINUX_SO_SNDBUF = 7,
    LINUX_SO_RCVBUF = 8,
    LINUX_SO_KEEPALIVE = 9,
    LINUX_SO_OOBINLINE = 10,
    LINUX_SO_LINGER = 13,
    LINUX_SO_REUSEPORT = 15,
    LINUX_SO_RCVLOWAT = 18,
    LINUX_SO_SNDLOWAT = 19,
    LINUX_SO_TIMESTAMP_OLD = 29,
    LINUX_SO_SNDBUFFORCE = 32,
    LINUX_SO_RCVBUFFORCE = 33,
    LINUX_SO_TIMESTAMP_NEW = 63,

    LINUX_IP_TOS = 1,
    LINUX_IP_TTL = 2,
    LINUX_IP_HDRINCL = 3,
    LINUX_IP_OPTIONS = 4,
    LINUX_IP_RETOPTS = 7,
    LINUX_IP_PKTINFO = 8,
    LINUX_IP_MTU_DISCOVER = 10,
    LINUX_IP_RECVERR = 11,
    LINUX_IP_RECVTTL = 12,
    LINUX_IP_RECVTOS = 13,
    LINUX_IP_MTU = 14,
    LINUX_IP_FREEBIND = 15,
    LINUX_IP_TRANSPARENT = 19,
    LINUX_IP_BIND_ADDRESS_NO_PORT = 24,
    LINUX_IP_MULTICAST_IF = 32,
    LINUX_IP_MULTICAST_TTL = 33,
    LINUX_IP_MULTICAST_LOOP = 34,
    LINUX_IP_ADD_MEMBERSHIP = 35,
    LINUX_IP_DROP_MEMBERSHIP = 36,
    LINUX_IP_PMTUDISC_WANT = 1,
    LINUX_IP_PMTUDISC_DO = 2,
    LINUX_IP_PMTUDISC_PROBE = 3,

    LINUX_IPV6_2292PKTINFO = 2,
    LINUX_IPV6_2292HOPLIMIT = 8,
    LINUX_IPV6_UNICAST_HOPS = 16,
    LINUX_IPV6_MULTICAST_IF = 17,
    LINUX_IPV6_MULTICAST_HOPS = 18,
    LINUX_IPV6_MULTICAST_LOOP = 19,
    LINUX_IPV6_ADD_MEMBERSHIP = 20,
    LINUX_IPV6_DROP_MEMBERSHIP = 21,
    LINUX_IPV6_MTU_DISCOVER = 23,
    LINUX_IPV6_MTU = 24,
    LINUX_IPV6_RECVERR = 25,
    LINUX_IPV6_V6ONLY = 26,
    LINUX_IPV6_RECVPKTINFO = 49,
    LINUX_IPV6_RECVHOPLIMIT = 51,
    LINUX_IPV6_DONTFRAG = 62,
    LINUX_IPV6_RECVTCLASS = 66,
    LINUX_IPV6_TCLASS = 67,
    LINUX_IPV6_FREEBIND = 78,

    LINUX_TCP_NODELAY = 1,
    LINUX_TCP_MAXSEG = 2,
    LINUX_TCP_CORK = 3,
    LINUX_TCP_KEEPIDLE = 4,
    LINUX_TCP_KEEPINTVL = 5,
    LINUX_TCP_KEEPCNT = 6,
    LINUX_TCP_SYNCNT = 7,
    LINUX_TCP_LINGER2 = 8,
    LINUX_TCP_DEFER_ACCEPT = 9,
    LINUX_TCP_WINDOW_CLAMP = 10,
    LINUX_TCP_INFO = 11,
    LINUX_TCP_QUICKACK = 12,
    LINUX_TCP_CONGESTION = 13,
    LINUX_TCP_USER_TIMEOUT = 18,
    LINUX_TCP_FASTOPEN = 23,
    LINUX_TCP_NOTSENT_LOWAT = 25,
    LINUX_TCP_FASTOPEN_CONNECT = 30,

    LINUX_ICMP6_FILTER = 1,

    LINUX_RT_SCOPE_UNIVERSE = 0,
    LINUX_RT_SCOPE_LINK = 253,

    SOCK_CHUNK_SHIFT = 10,
    SOCK_CHUNK_SIZE = 1U << SOCK_CHUNK_SHIFT,
    SOCK_MAX_CHUNKS = 64,

    KQ_BATCH_SIZE = 64,

    DEVICE_PAIRING_MIN_PORT = 49152,
    LOCKDOWN_LEN_SIZE = 4,
};

struct linux_ip_mreqn {
    struct in_addr multiaddr;
    struct in_addr address;
    int32_t ifindex;
};

struct linux_tcp_info {
    uint8_t tcpi_state;
    uint8_t tcpi_ca_state;
    uint8_t tcpi_retransmits;
    uint8_t tcpi_probes;
    uint8_t tcpi_backoff;
    uint8_t tcpi_options;
    uint8_t tcpi_snd_wscale : 4, tcpi_rcv_wscale : 4;
    uint8_t tcpi_delivery_rate_app_limited : 1, tcpi_fastopen_client_fail : 2;
    uint32_t tcpi_rto;
    uint32_t tcpi_ato;
    uint32_t tcpi_snd_mss;
    uint32_t tcpi_rcv_mss;
    uint32_t tcpi_unacked;
    uint32_t tcpi_sacked;
    uint32_t tcpi_lost;
    uint32_t tcpi_retrans;
    uint32_t tcpi_fackets;
    uint32_t tcpi_last_data_sent;
    uint32_t tcpi_last_ack_sent;
    uint32_t tcpi_last_data_recv;
    uint32_t tcpi_last_ack_recv;
    uint32_t tcpi_pmtu;
    uint32_t tcpi_rcv_ssthresh;
    uint32_t tcpi_rtt;
    uint32_t tcpi_rttvar;
    uint32_t tcpi_snd_ssthresh;
    uint32_t tcpi_snd_cwnd;
    uint32_t tcpi_advmss;
    uint32_t tcpi_reordering;
    uint32_t tcpi_rcv_rtt;
    uint32_t tcpi_rcv_space;
    uint32_t tcpi_total_retrans;
};

/*
 * Every RPPairing frame starts with "RPPairing" (idevice 49e9584), and lockdownd replies with a
 * 4-byte big-endian length followed by CoreFoundation's fixed XML plist prolog (libimobiledevice 0d84d1c).
 */
static const char REMOTE_PAIRING_SIG[] = "RPPairing";
static const char LOCKDOWN_REPLY_SIG[] = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE plist";

enum {
    REMOTE_PAIRING_SIG_LEN = sizeof(REMOTE_PAIRING_SIG) - 1,
    LOCKDOWN_REPLY_SIG_LEN = sizeof(LOCKDOWN_REPLY_SIG) - 1,
    PAIRING_HEAD_CAP = LOCKDOWN_LEN_SIZE + LOCKDOWN_REPLY_SIG_LEN,
};

struct pairing_stream {
    uint8_t offset;
    uint8_t sig_len;
    uint8_t length;
    bool excluded;
    const char *signature;
    uint8_t head[PAIRING_HEAD_CAP];
};

enum kq_read_mode {
    KQ_READ_NONE,
    KQ_READ_ONESHOT,
    KQ_READ_CLEAR,
};

struct host_sock {
    os_unfair_lock lock;
    uint32_t idx;
    uint32_t gen;
    bool alive;
    int32_t free_next;

    int fd;
    uint8_t family;
    uint8_t type;
    int32_t protocol;
    bool raw_icmp_v4;
    uint64_t cookie;

    bool connecting;
    bool connected;
    bool listening;
    bool peer_eof;
    bool ever_polled;
    uint8_t kq_read;
    bool kq_write;

    struct sockaddr_storage listen_addr;
    socklen_t listen_addrlen;
    int32_t listen_backlog;
    bool opt_reuseaddr;
    bool opt_reuseport;
    int opt_v6only;
    int opt_sndbuf;
    int opt_rcvbuf;

    bool pairing_inspect;
    bool pairing_blocked;
    struct pairing_stream pairing_fwd;
    struct pairing_stream pairing_rev;

    bool in_event_queue;
    uint32_t queued_events;
    int32_t queued_err;
    struct host_sock *ev_prev;
    struct host_sock *ev_next;
};

static struct {
    struct machine *machine;
    bool block_device_pairing;
    int kq_fd;

    os_unfair_lock table_lock;
    _Atomic(struct host_sock *) chunks[SOCK_MAX_CHUNKS];
    _Atomic uint32_t chunk_count;
    int32_t free_head;

    os_unfair_lock ev_lock;
    struct host_sock *ev_head;
    struct host_sock *ev_tail;
    bool ifaddrs_pending;
    bool irq_asserted;

    os_unfair_lock addrs_lock;
    struct host_net_ifaddr addrs[HOST_NET_MAX_IFADDRS];
    uint32_t addr_count;
} g = {
    .table_lock = OS_UNFAIR_LOCK_INIT,
    .free_head = -1,
    .ev_lock = OS_UNFAIR_LOCK_INIT,
    .addrs_lock = OS_UNFAIR_LOCK_INIT,
};

static int32_t status(int result) {
    return result < 0 ? -linux_errno(errno) : 0;
}

/* iOS kills connected sockets on sleep and returns ENOTCONN; getpeername then yields EINVAL. */
static int32_t translate_io_errno(int fd, int err) {
    if (err == ENOTCONN) {
        struct sockaddr_storage ss;
        socklen_t len = sizeof(ss);
        if (getpeername(fd, (struct sockaddr *)&ss, &len) < 0 && errno == EINVAL) {
            return -LINUX_ECONNRESET;
        }
    }
    return -linux_errno(err);
}

/* XNU embeds the scope of a link-local IPv6 address in its bytes 2 and 3. */
static uint16_t take_embedded_scope(uint8_t addr[16]) {
    if (addr[0] != 0xfe || (addr[1] & 0xc0) != 0x80) {
        return 0;
    }
    uint16_t scope = (uint16_t)(addr[2] << 8 | addr[3]);
    addr[2] = 0;
    addr[3] = 0;
    return scope;
}

static uint64_t make_handle(const struct host_sock *s) {
    return (uint64_t)s->gen << 32 | s->idx;
}

static struct host_sock *slot_at(uint32_t idx) {
    struct host_sock *chunk = atomic_load_explicit(&g.chunks[idx >> SOCK_CHUNK_SHIFT], memory_order_acquire);
    return &chunk[idx & (SOCK_CHUNK_SIZE - 1)];
}

static struct host_sock *lock_handle(int64_t handle) {
    struct host_sock *s = slot_at((uint32_t)handle);
    os_unfair_lock_lock(&s->lock);
    if (!s->alive || s->gen != (uint32_t)((uint64_t)handle >> 32)) {
        os_unfair_lock_unlock(&s->lock);
        return NULL;
    }
    return s;
}

static void configure_fd(int fd) {
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
}

static void fill_sock_info(int fd, struct host_net_sock_info *info) {
    int size;
    socklen_t len = sizeof(size);
    getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, &len);
    info->sndbuf = (uint32_t)size;
    len = sizeof(size);
    getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, &len);
    info->rcvbuf = (uint32_t)size;
}

static struct host_sock *alloc_sock(int fd, int family, int type, int protocol, uint64_t cookie,
                                    struct host_net_sock_info *info) {
    os_unfair_lock_lock(&g.table_lock);
    if (g.free_head < 0) {
        uint32_t c = atomic_load_explicit(&g.chunk_count, memory_order_relaxed);
        if (c == SOCK_MAX_CHUNKS) {
            os_unfair_lock_unlock(&g.table_lock);
            return NULL;
        }
        struct host_sock *chunk = calloc(SOCK_CHUNK_SIZE, sizeof(*chunk));
        uint32_t base = c << SOCK_CHUNK_SHIFT;
        for (uint32_t i = 0; i < SOCK_CHUNK_SIZE; i++) {
            chunk[i].lock = OS_UNFAIR_LOCK_INIT;
            chunk[i].idx = base + i;
            chunk[i].free_next = i + 1 < SOCK_CHUNK_SIZE ? (int32_t)(base + i + 1) : -1;
        }
        atomic_store_explicit(&g.chunks[c], chunk, memory_order_release);
        atomic_store_explicit(&g.chunk_count, c + 1, memory_order_release);
        g.free_head = (int32_t)base;
    }
    struct host_sock *s = slot_at((uint32_t)g.free_head);
    g.free_head = s->free_next;
    os_unfair_lock_unlock(&g.table_lock);

    os_unfair_lock_lock(&s->lock);
    s->gen = s->gen + 1 != 0 ? s->gen + 1 : 1;
    s->alive = true;
    s->fd = fd;
    s->family = (uint8_t)family;
    s->type = (uint8_t)type;
    s->protocol = protocol;
    s->raw_icmp_v4 = false;
    s->cookie = cookie;
    s->connecting = false;
    s->connected = false;
    s->listening = false;
    s->peer_eof = false;
    s->ever_polled = false;
    s->kq_read = KQ_READ_NONE;
    s->kq_write = false;
    s->opt_reuseaddr = false;
    s->opt_reuseport = false;
    s->opt_v6only = -1;
    s->opt_sndbuf = 0;
    s->opt_rcvbuf = 0;
    s->pairing_inspect = false;
    s->pairing_blocked = false;
    fill_sock_info(fd, info);
    return s;
}

static void free_sock(struct host_sock *s) {
    os_unfair_lock_lock(&g.table_lock);
    s->free_next = g.free_head;
    g.free_head = (int32_t)s->idx;
    os_unfair_lock_unlock(&g.table_lock);
}

static void set_irq_locked(bool level) {
    if (g.irq_asserted != level) {
        g.irq_asserted = level;
        machine_set_host_net_interrupt(g.machine, level);
    }
}

static void enqueue_sock_event(struct host_sock *s, uint32_t events, int32_t err) {
    os_unfair_lock_lock(&g.ev_lock);
    s->queued_events |= events;
    if (s->queued_err == 0) {
        s->queued_err = err;
    }
    if (!s->in_event_queue) {
        s->in_event_queue = true;
        s->ev_prev = g.ev_tail;
        s->ev_next = NULL;
        if (g.ev_tail) {
            g.ev_tail->ev_next = s;
        } else {
            g.ev_head = s;
        }
        g.ev_tail = s;
    }
    set_irq_locked(true);
    os_unfair_lock_unlock(&g.ev_lock);
}

static void dequeue_sock_event(struct host_sock *s) {
    os_unfair_lock_lock(&g.ev_lock);
    if (s->in_event_queue) {
        if (s->ev_prev) {
            s->ev_prev->ev_next = s->ev_next;
        } else {
            g.ev_head = s->ev_next;
        }
        if (s->ev_next) {
            s->ev_next->ev_prev = s->ev_prev;
        } else {
            g.ev_tail = s->ev_prev;
        }
        s->in_event_queue = false;
    }
    s->queued_events = 0;
    s->queued_err = 0;
    os_unfair_lock_unlock(&g.ev_lock);
}

static void kq_arm_read_locked(struct host_sock *s, uint8_t mode) {
    if (s->kq_read == KQ_READ_CLEAR || s->kq_read == mode) {
        return;
    }
    struct kevent kev;
    EV_SET(&kev, (uintptr_t)s->fd, EVFILT_READ, EV_ADD | EV_ENABLE | (mode == KQ_READ_CLEAR ? EV_CLEAR : EV_ONESHOT),
           0, 0, (void *)(uintptr_t)make_handle(s));
    if (kevent(g.kq_fd, &kev, 1, NULL, 0, NULL) == 0) {
        s->kq_read = mode;
    }
}

static void kq_arm_write_locked(struct host_sock *s) {
    if (s->kq_write) {
        return;
    }
    struct kevent kev;
    EV_SET(&kev, (uintptr_t)s->fd, EVFILT_WRITE, EV_ADD | EV_ENABLE | EV_ONESHOT, 0, 0,
           (void *)(uintptr_t)make_handle(s));
    if (kevent(g.kq_fd, &kev, 1, NULL, 0, NULL) == 0) {
        s->kq_write = true;
    }
}

static void kq_disarm_all_locked(struct host_sock *s) {
    struct kevent kevs[2];
    int n = 0;
    if (s->kq_read != KQ_READ_NONE) {
        EV_SET(&kevs[n++], (uintptr_t)s->fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
        s->kq_read = KQ_READ_NONE;
    }
    if (s->kq_write) {
        EV_SET(&kevs[n++], (uintptr_t)s->fd, EVFILT_WRITE, EV_DELETE, 0, 0, NULL);
        s->kq_write = false;
    }
    if (n > 0) {
        kevent(g.kq_fd, kevs, n, NULL, 0, NULL);
    }
}

static int32_t host_sockaddr(const void *src, uint32_t src_len, struct sockaddr_storage *dst, socklen_t *dst_len) {
    if (src_len < sizeof(uint16_t)) {
        return -LINUX_EINVAL;
    }
    uint16_t family;
    memcpy(&family, src, sizeof(family));
    memset(dst, 0, sizeof(*dst));
    switch (family) {
    case HOST_NET_AF_UNSPEC:
        *dst_len = sizeof(struct sockaddr);
        dst->ss_family = AF_UNSPEC;
        break;
    case HOST_NET_AF_INET:
        if (src_len < sizeof(struct sockaddr_in)) {
            return -LINUX_EINVAL;
        }
        *dst_len = sizeof(struct sockaddr_in);
        memcpy(dst, src, *dst_len);
        dst->ss_family = AF_INET;
        break;
    case HOST_NET_AF_INET6:
        if (src_len < sizeof(struct sockaddr_in6)) {
            return -LINUX_EINVAL;
        }
        *dst_len = sizeof(struct sockaddr_in6);
        memcpy(dst, src, *dst_len);
        dst->ss_family = AF_INET6;
        break;
    default:
        return -LINUX_EAFNOSUPPORT;
    }
    dst->ss_len = (uint8_t)*dst_len;
    return 0;
}

static int32_t linux_sockaddr(const struct sockaddr_storage *src, socklen_t src_len, void *dst, uint32_t dst_cap) {
    struct sockaddr_storage copy = {0};
    memcpy(&copy, src, src_len);
    uint16_t family;
    uint32_t len;
    switch (copy.ss_family) {
    case AF_INET:
        family = HOST_NET_AF_INET;
        len = sizeof(struct sockaddr_in);
        break;
    case AF_INET6: {
        struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)&copy;
        uint16_t scope = take_embedded_scope(sin6->sin6_addr.s6_addr);
        if (sin6->sin6_scope_id == 0) {
            sin6->sin6_scope_id = scope;
        }
        family = HOST_NET_AF_INET6;
        len = sizeof(struct sockaddr_in6);
        break;
    }
    case AF_UNSPEC:
        family = HOST_NET_AF_UNSPEC;
        len = sizeof(family);
        break;
    default:
        return -LINUX_EAFNOSUPPORT;
    }
    memcpy(&copy, &family, sizeof(family));
    memcpy(dst, &copy, dst_cap < len ? dst_cap : len);
    return (int32_t)len;
}

static uint8_t prefix_length(const uint8_t *mask, size_t size) {
    uint8_t bits = 0;
    for (size_t i = 0; i < size; i++) {
        bits += (uint8_t)__builtin_popcount(mask[i]);
    }
    return bits;
}

static int32_t collect_ifaddrs(struct host_net_ifaddr *out, uint32_t max_addrs) {
    struct ifaddrs *ifas;
    if (getifaddrs(&ifas) != 0) {
        return -linux_errno(errno);
    }
    uint32_t count = 0;
    for (struct ifaddrs *ifa = ifas; ifa != NULL && count < max_addrs; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == NULL || (ifa->ifa_flags & IFF_UP) == 0 || (ifa->ifa_flags & IFF_LOOPBACK) != 0) {
            continue;
        }
        const struct sockaddr *mask = ifa->ifa_netmask;
        struct host_net_ifaddr entry = {0};
        if (ifa->ifa_addr->sa_family == AF_INET) {
            const struct sockaddr_in *sin = (const struct sockaddr_in *)ifa->ifa_addr;
            uint32_t ip = ntohl(sin->sin_addr.s_addr);
            if (ip == 0 || ip >> 24 == 127) {
                continue;
            }
            entry.family = HOST_NET_AF_INET;
            entry.scope = LINUX_RT_SCOPE_UNIVERSE;
            memcpy(entry.addr, &sin->sin_addr, 4);
            entry.prefixlen = mask != NULL && mask->sa_family == AF_INET
                                  ? prefix_length((const uint8_t *)&((const struct sockaddr_in *)mask)->sin_addr, 4)
                                  : 24;
        } else if (ifa->ifa_addr->sa_family == AF_INET6) {
            const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)ifa->ifa_addr;
            if (IN6_IS_ADDR_UNSPECIFIED(&sin6->sin6_addr) || IN6_IS_ADDR_LOOPBACK(&sin6->sin6_addr)) {
                continue;
            }
            entry.family = HOST_NET_AF_INET6;
            entry.scope = IN6_IS_ADDR_LINKLOCAL(&sin6->sin6_addr) ? LINUX_RT_SCOPE_LINK : LINUX_RT_SCOPE_UNIVERSE;
            memcpy(entry.addr, &sin6->sin6_addr, 16);
            take_embedded_scope(entry.addr);
            entry.prefixlen =
                mask != NULL && mask->sa_family == AF_INET6
                    ? prefix_length((const uint8_t *)&((const struct sockaddr_in6 *)mask)->sin6_addr, 16)
                    : 64;
        } else {
            continue;
        }
        bool duplicate = false;
        for (uint32_t i = 0; i < count && !duplicate; i++) {
            duplicate = out[i].family == entry.family && memcmp(out[i].addr, entry.addr, 16) == 0;
        }
        if (!duplicate) {
            out[count++] = entry;
        }
    }
    freeifaddrs(ifas);

    os_unfair_lock_lock(&g.addrs_lock);
    memcpy(g.addrs, out, count * sizeof(*out));
    g.addr_count = count;
    os_unfair_lock_unlock(&g.addrs_lock);
    return (int32_t)count;
}

static bool is_cached_host_addr(uint8_t family, const uint8_t addr[16]) {
    os_unfair_lock_lock(&g.addrs_lock);
    bool found = false;
    for (uint32_t i = 0; i < g.addr_count && !found; i++) {
        found = g.addrs[i].family == family && memcmp(g.addrs[i].addr, addr, 16) == 0;
    }
    os_unfair_lock_unlock(&g.addrs_lock);
    return found;
}

static bool is_host_sockaddr(const struct sockaddr_storage *ss, uint16_t *port) {
    uint8_t addr[16] = {0};
    if (ss->ss_family == AF_INET) {
        const struct sockaddr_in *sin = (const struct sockaddr_in *)ss;
        *port = ntohs(sin->sin_port);
        memcpy(addr, &sin->sin_addr, 4);
    } else if (ss->ss_family == AF_INET6) {
        const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)ss;
        *port = ntohs(sin6->sin6_port);
        if (!IN6_IS_ADDR_V4MAPPED(&sin6->sin6_addr)) {
            if (IN6_IS_ADDR_LOOPBACK(&sin6->sin6_addr) || IN6_IS_ADDR_UNSPECIFIED(&sin6->sin6_addr)) {
                return true;
            }
            memcpy(addr, &sin6->sin6_addr, 16);
            take_embedded_scope(addr);
            return is_cached_host_addr(HOST_NET_AF_INET6, addr);
        }
        memcpy(addr, &sin6->sin6_addr.s6_addr[12], 4);
    } else {
        return false;
    }
    if (addr[0] == 127 || (addr[0] | addr[1] | addr[2] | addr[3]) == 0) {
        return true;
    }
    return is_cached_host_addr(HOST_NET_AF_INET, addr);
}

static void pairing_stream_init(struct pairing_stream *st, uint8_t offset, const char *sig, uint8_t sig_len) {
    st->offset = offset;
    st->sig_len = sig_len;
    st->length = 0;
    st->excluded = false;
    st->signature = sig;
}

static bool pairing_stream_feed(struct pairing_stream *st, const uint8_t *data, size_t len) {
    uint8_t target = (uint8_t)(st->offset + st->sig_len);
    if (st->length < target) {
        size_t take = (size_t)(target - st->length);
        if (take > len) {
            take = len;
        }
        memcpy(st->head + st->length, data, take);
        st->length = (uint8_t)(st->length + take);
    }
    if (st->length <= st->offset) {
        return false;
    }
    uint8_t avail = (uint8_t)(st->length - st->offset);
    uint8_t cmp_len = avail < st->sig_len ? avail : st->sig_len;
    if (memcmp(st->head + st->offset, st->signature, cmp_len) != 0) {
        st->excluded = true;
        return false;
    }
    return cmp_len == st->sig_len;
}

static bool pairing_stream_feed_iov(struct pairing_stream *st, const struct host_net_iov *iov, uint32_t iov_count,
                                    size_t limit) {
    for (uint32_t i = 0; i < iov_count && limit > 0 && !st->excluded; i++) {
        size_t n = iov[i].len < limit ? iov[i].len : limit;
        if (n > 0 && pairing_stream_feed(st, iov[i].base, n)) {
            return true;
        }
        limit -= n;
    }
    return false;
}

static void abort_pairing_sock_locked(struct host_sock *s) {
    s->pairing_blocked = true;
    s->pairing_inspect = false;
    struct linger linger = {.l_onoff = 1, .l_linger = 0};
    setsockopt(s->fd, SOL_SOCKET, SO_LINGER_SEC, &linger, sizeof(linger));
    shutdown(s->fd, SHUT_RDWR);
}

static void *kq_loop(void *arg) {
    (void)arg;
    struct kevent events[KQ_BATCH_SIZE];
    for (;;) {
        int n = kevent(g.kq_fd, NULL, 0, events, KQ_BATCH_SIZE, NULL);
        for (int i = 0; i < n; i++) {
            const struct kevent *ev = &events[i];
            struct host_sock *s = lock_handle((int64_t)(uintptr_t)ev->udata);
            if (!s) {
                continue;
            }
            uint32_t out_ev = 0;
            int32_t out_err = 0;
            if (ev->filter == EVFILT_READ) {
                if (s->kq_read == KQ_READ_ONESHOT) {
                    s->kq_read = KQ_READ_NONE;
                }
                out_ev |= HOST_NET_EVENT_READ;
                if (ev->flags & EV_EOF) {
                    s->peer_eof = true;
                    out_ev |= HOST_NET_EVENT_RDHUP;
                    if (ev->fflags != 0) {
                        out_err = linux_errno((int)ev->fflags);
                        out_ev |= HOST_NET_EVENT_ERR | HOST_NET_EVENT_HUP;
                    }
                }
            } else if (ev->filter == EVFILT_WRITE) {
                s->kq_write = false;
                out_ev |= HOST_NET_EVENT_WRITE;
                if (s->connecting) {
                    s->connecting = false;
                    int so_err = (int)ev->fflags;
                    if (so_err == 0) {
                        socklen_t len = sizeof(so_err);
                        getsockopt(s->fd, SOL_SOCKET, SO_ERROR, &so_err, &len);
                    }
                    if (so_err != 0) {
                        out_err = linux_errno(so_err);
                        out_ev |= HOST_NET_EVENT_ERR | HOST_NET_EVENT_HUP;
                    } else {
                        s->connected = true;
                    }
                } else if (ev->flags & EV_EOF) {
                    out_ev |= HOST_NET_EVENT_HUP;
                    if (ev->fflags != 0) {
                        out_err = linux_errno((int)ev->fflags);
                        out_ev |= HOST_NET_EVENT_ERR;
                    }
                }
            }
            if (ev->flags & EV_ERROR) {
                out_ev |= HOST_NET_EVENT_ERR;
                if (ev->data != 0 && out_err == 0) {
                    out_err = linux_errno((int)ev->data);
                }
            }
            enqueue_sock_event(s, out_ev, out_err);
            os_unfair_lock_unlock(&s->lock);
        }
    }
    return NULL;
}

int host_net_init(struct machine *machine, bool block_device_pairing) {
    g.machine = machine;
    g.block_device_pairing = block_device_pairing;
    g.kq_fd = kqueue();
    if (g.kq_fd < 0) {
        return -errno;
    }
    struct host_net_ifaddr addrs[HOST_NET_MAX_IFADDRS];
    collect_ifaddrs(addrs, HOST_NET_MAX_IFADDRS);
    pthread_t thread;
    return -pthread_create(&thread, NULL, kq_loop, NULL);
}

void host_net_refresh_ifaddrs(void) {
    struct host_net_ifaddr addrs[HOST_NET_MAX_IFADDRS];
    collect_ifaddrs(addrs, HOST_NET_MAX_IFADDRS);
    os_unfair_lock_lock(&g.ev_lock);
    g.ifaddrs_pending = true;
    set_irq_locked(true);
    os_unfair_lock_unlock(&g.ev_lock);
}

static void each_sock(void (*visit)(struct host_sock *s)) {
    os_unfair_lock_lock(&g.table_lock);
    uint32_t chunks = atomic_load_explicit(&g.chunk_count, memory_order_acquire);
    for (uint32_t idx = 0; idx < chunks << SOCK_CHUNK_SHIFT; idx++) {
        struct host_sock *s = slot_at(idx);
        os_unfair_lock_lock(&s->lock);
        if (s->alive) {
            visit(s);
        }
        os_unfair_lock_unlock(&s->lock);
    }
    os_unfair_lock_unlock(&g.table_lock);
}

static bool listener_is_healthy(int fd) {
    int listening = 0;
    socklen_t len = sizeof(listening);
    if (getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &listening, &len) < 0 || listening == 0) {
        return false;
    }
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    return poll(&pfd, 1, 0) >= 0 && (pfd.revents & (POLLERR | POLLNVAL | POLLHUP)) == 0;
}

static void restart_listener(struct host_sock *s) {
    if (!s->listening) {
        return;
    }
    uint8_t kq_read = s->kq_read;
    int fd = socket(s->family, s->type, s->protocol);
    if (fd >= 0) {
        configure_fd(fd);
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (s->opt_reuseport) {
            setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
        }
        if (s->opt_v6only >= 0) {
            setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &s->opt_v6only, sizeof(s->opt_v6only));
        }
        if (s->opt_sndbuf > 0) {
            setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &s->opt_sndbuf, sizeof(s->opt_sndbuf));
        }
        if (s->opt_rcvbuf > 0) {
            setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &s->opt_rcvbuf, sizeof(s->opt_rcvbuf));
        }
        const struct sockaddr *addr = (const struct sockaddr *)&s->listen_addr;
        bool bound = bind(fd, addr, s->listen_addrlen) == 0;
        if (!bound && errno == EADDRINUSE && !listener_is_healthy(s->fd)) {
            kq_disarm_all_locked(s);
            int placeholder = open("/dev/null", O_RDONLY);
            dup2(placeholder, s->fd);
            close(placeholder);
            bound = bind(fd, addr, s->listen_addrlen) == 0;
        }
        if (bound && listen(fd, s->listen_backlog) == 0) {
            kq_disarm_all_locked(s);
            dup2(fd, s->fd);
            if (!s->opt_reuseaddr) {
                int zero = 0;
                setsockopt(s->fd, SOL_SOCKET, SO_REUSEADDR, &zero, sizeof(zero));
            }
        }
        close(fd);
    }
    if (kq_read != KQ_READ_NONE) {
        s->kq_read = KQ_READ_NONE;
        kq_arm_read_locked(s, kq_read);
    }
    enqueue_sock_event(s, HOST_NET_EVENT_RESTART | HOST_NET_EVENT_READ, 0);
}

void host_net_resume(void) {
    each_sock(restart_listener);
    host_net_refresh_ifaddrs();
}

int64_t runtime_net_socket(uint32_t family, uint32_t type, uint32_t protocol, uint64_t cookie,
                           struct host_net_sock_info *info) {
    int d_family;
    if (family == HOST_NET_AF_INET) {
        d_family = AF_INET;
    } else if (family == HOST_NET_AF_INET6) {
        d_family = AF_INET6;
    } else {
        return -LINUX_EAFNOSUPPORT;
    }

    int d_type;
    int d_proto = (int)protocol;
    bool strip_hdr = false;
    bool raw_icmp_v4 = false;
    if (type == HOST_NET_SOCK_STREAM) {
        if (d_proto != 0 && d_proto != IPPROTO_TCP) {
            return -LINUX_EPROTONOSUPPORT;
        }
        d_type = SOCK_STREAM;
        d_proto = IPPROTO_TCP;
    } else if (type == HOST_NET_SOCK_DGRAM) {
        d_type = SOCK_DGRAM;
        if (d_proto == 0 || d_proto == IPPROTO_UDP) {
            d_proto = IPPROTO_UDP;
        } else if (family == HOST_NET_AF_INET && d_proto == IPPROTO_ICMP) {
            /* Unlike those of ICMPv6, Darwin's ICMP datagram sockets receive the IP header unless it is stripped. */
            strip_hdr = true;
        } else if (family != HOST_NET_AF_INET6 || d_proto != IPPROTO_ICMPV6) {
            return -LINUX_EPROTONOSUPPORT;
        }
    } else if (type == HOST_NET_SOCK_RAW) {
        d_type = SOCK_DGRAM;
        if (family == HOST_NET_AF_INET && (d_proto == IPPROTO_ICMP || d_proto == IPPROTO_RAW)) {
            d_proto = IPPROTO_ICMP;
            raw_icmp_v4 = true;
        } else if (family == HOST_NET_AF_INET6 && d_proto == IPPROTO_ICMPV6) {
            d_proto = IPPROTO_ICMPV6;
        } else {
            return -LINUX_EPERM;
        }
    } else {
        return -LINUX_ESOCKTNOSUPPORT;
    }

    int fd = socket(d_family, d_type, d_proto);
    if (fd < 0) {
        return -linux_errno(errno);
    }
    configure_fd(fd);
    if (strip_hdr) {
        int one = 1;
        setsockopt(fd, IPPROTO_IP, IP_STRIPHDR, &one, sizeof(one));
    }
    struct host_sock *s = alloc_sock(fd, d_family, d_type, d_proto, cookie, info);
    if (!s) {
        close(fd);
        return -LINUX_EMFILE;
    }
    s->raw_icmp_v4 = raw_icmp_v4;
    int64_t handle = (int64_t)make_handle(s);
    os_unfair_lock_unlock(&s->lock);
    return handle;
}

int32_t runtime_net_close(int64_t handle) {
    struct host_sock *s = lock_handle(handle);
    if (!s) {
        return -LINUX_EBADF;
    }
    kq_disarm_all_locked(s);
    dequeue_sock_event(s);
    int fd = s->fd;
    s->alive = false;
    os_unfair_lock_unlock(&s->lock);
    close(fd);
    free_sock(s);
    return 0;
}

int32_t runtime_net_bind(int64_t handle, const void *addr, uint32_t addrlen) {
    struct sockaddr_storage ss;
    socklen_t slen;
    int32_t err = host_sockaddr(addr, addrlen, &ss, &slen);
    if (err < 0) {
        return err;
    }
    struct host_sock *s = lock_handle(handle);
    if (!s) {
        return -LINUX_EBADF;
    }
    err = status(bind(s->fd, (const struct sockaddr *)&ss, slen));
    os_unfair_lock_unlock(&s->lock);
    return err;
}

int32_t runtime_net_connect(int64_t handle, const void *addr, uint32_t addrlen) {
    struct sockaddr_storage ss;
    socklen_t slen;
    int32_t err = host_sockaddr(addr, addrlen, &ss, &slen);
    if (err < 0) {
        return err;
    }
    struct host_sock *s = lock_handle(handle);
    if (!s) {
        return -LINUX_EBADF;
    }
    uint16_t port;
    if (g.block_device_pairing && s->type == SOCK_STREAM && is_host_sockaddr(&ss, &port) &&
        port >= DEVICE_PAIRING_MIN_PORT) {
        s->pairing_inspect = true;
        s->pairing_blocked = false;
        pairing_stream_init(&s->pairing_fwd, 0, REMOTE_PAIRING_SIG, REMOTE_PAIRING_SIG_LEN);
        pairing_stream_init(&s->pairing_rev, LOCKDOWN_LEN_SIZE, LOCKDOWN_REPLY_SIG, LOCKDOWN_REPLY_SIG_LEN);
    }
    s->peer_eof = false;
    if (connect(s->fd, (const struct sockaddr *)&ss, slen) == 0) {
        s->connecting = false;
        s->connected = true;
    } else if (errno == EINPROGRESS) {
        s->connecting = true;
        s->connected = false;
        kq_arm_write_locked(s);
        err = -LINUX_EINPROGRESS;
    } else {
        err = -linux_errno(errno);
    }
    os_unfair_lock_unlock(&s->lock);
    return err;
}

int32_t runtime_net_listen(int64_t handle, int32_t backlog) {
    struct host_sock *s = lock_handle(handle);
    if (!s) {
        return -LINUX_EBADF;
    }
    int32_t err = status(listen(s->fd, backlog));
    if (err == 0) {
        s->listening = true;
        s->listen_backlog = backlog;
        s->listen_addrlen = sizeof(s->listen_addr);
        getsockname(s->fd, (struct sockaddr *)&s->listen_addr, &s->listen_addrlen);
    }
    os_unfair_lock_unlock(&s->lock);
    return err;
}

int64_t runtime_net_accept(int64_t handle, uint64_t new_cookie, uint32_t arm_on_eagain,
                           struct host_net_sock_info *info) {
    struct host_sock *s = lock_handle(handle);
    if (!s) {
        return -LINUX_EBADF;
    }
    int fd = accept(s->fd, NULL, NULL);
    if (fd < 0) {
        int err = errno;
        if (err == EAGAIN && (arm_on_eagain || s->ever_polled)) {
            kq_arm_read_locked(s, KQ_READ_ONESHOT);
        }
        os_unfair_lock_unlock(&s->lock);
        return -linux_errno(err);
    }
    int family = s->family;
    int type = s->type;
    int protocol = s->protocol;
    os_unfair_lock_unlock(&s->lock);

    configure_fd(fd);
    struct host_sock *ns = alloc_sock(fd, family, type, protocol, new_cookie, info);
    if (!ns) {
        close(fd);
        return -LINUX_EMFILE;
    }
    ns->connected = true;
    int64_t new_handle = (int64_t)make_handle(ns);
    os_unfair_lock_unlock(&ns->lock);
    return new_handle;
}

int32_t runtime_net_getname(int64_t handle, uint32_t peer, void *addr, uint32_t addrlen) {
    struct host_sock *s = lock_handle(handle);
    if (!s) {
        return -LINUX_EBADF;
    }
    struct sockaddr_storage ss;
    socklen_t slen = sizeof(ss);
    int32_t err = status(peer ? getpeername(s->fd, (struct sockaddr *)&ss, &slen)
                              : getsockname(s->fd, (struct sockaddr *)&ss, &slen));
    os_unfair_lock_unlock(&s->lock);
    return err < 0 ? err : linux_sockaddr(&ss, slen, addr, addrlen);
}

int32_t runtime_net_shutdown(int64_t handle, int32_t how) {
    struct host_sock *s = lock_handle(handle);
    if (!s) {
        return -LINUX_EBADF;
    }
    int32_t err = status(shutdown(s->fd, how));
    os_unfair_lock_unlock(&s->lock);
    return err;
}

static int translate_send_flags(uint32_t l_flags) {
    int d = MSG_DONTWAIT;
    if (l_flags & LINUX_MSG_OOB) {
        d |= MSG_OOB;
    }
    if (l_flags & LINUX_MSG_DONTROUTE) {
        d |= MSG_DONTROUTE;
    }
    if (l_flags & LINUX_MSG_EOR) {
        d |= MSG_EOR;
    }
    return d;
}

static int translate_recv_flags(uint32_t l_flags) {
    int d = MSG_DONTWAIT;
    if (l_flags & LINUX_MSG_OOB) {
        d |= MSG_OOB;
    }
    if (l_flags & LINUX_MSG_PEEK) {
        d |= MSG_PEEK;
    }
    return d;
}

static uint32_t translate_out_flags(int d_flags) {
    uint32_t l = 0;
    if (d_flags & MSG_OOB) {
        l |= LINUX_MSG_OOB;
    }
    if (d_flags & MSG_EOR) {
        l |= LINUX_MSG_EOR;
    }
    if (d_flags & MSG_TRUNC) {
        l |= LINUX_MSG_TRUNC;
    }
    if (d_flags & MSG_CTRUNC) {
        l |= LINUX_MSG_CTRUNC;
    }
    return l;
}

static socklen_t put_cmsg(uint8_t *control, int level, int type, const void *data, size_t size) {
    struct cmsghdr *cm = (struct cmsghdr *)control;
    cm->cmsg_level = level;
    cm->cmsg_type = type;
    cm->cmsg_len = CMSG_LEN(size);
    memcpy(CMSG_DATA(cm), data, size);
    return CMSG_SPACE(size);
}

static socklen_t encode_send_cmsg(const struct host_net_cmsg *in, uint8_t *control) {
    socklen_t len = 0;
    if (in->mask & HOST_NET_CMSG_IP_PKTINFO) {
        struct in_pktinfo pi = {.ipi_ifindex = in->ip_pktinfo_ifindex};
        memcpy(&pi.ipi_spec_dst, in->ip_pktinfo_spec_dst, sizeof(pi.ipi_spec_dst));
        memcpy(&pi.ipi_addr, in->ip_pktinfo_addr, sizeof(pi.ipi_addr));
        len += put_cmsg(control + len, IPPROTO_IP, IP_PKTINFO, &pi, sizeof(pi));
    }
    if (in->mask & HOST_NET_CMSG_IPV6_PKTINFO) {
        struct in6_pktinfo pi6 = {.ipi6_ifindex = in->ipv6_pktinfo_ifindex};
        memcpy(&pi6.ipi6_addr, in->ipv6_pktinfo_addr, sizeof(pi6.ipi6_addr));
        len += put_cmsg(control + len, IPPROTO_IPV6, IPV6_PKTINFO, &pi6, sizeof(pi6));
    }
    if (in->mask & HOST_NET_CMSG_IPV6_HOPLIMIT) {
        len += put_cmsg(control + len, IPPROTO_IPV6, IPV6_HOPLIMIT, &in->ipv6_hoplimit, sizeof(in->ipv6_hoplimit));
    }
    if (in->mask & HOST_NET_CMSG_IPV6_TCLASS) {
        len += put_cmsg(control + len, IPPROTO_IPV6, IPV6_TCLASS, &in->ipv6_tclass, sizeof(in->ipv6_tclass));
    }
    return len;
}

static void decode_recv_cmsg(struct msghdr *msg, struct host_net_cmsg *out) {
    for (struct cmsghdr *cm = CMSG_FIRSTHDR(msg); cm != NULL; cm = CMSG_NXTHDR(msg, cm)) {
        const uint8_t *data = CMSG_DATA(cm);
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_TIMESTAMP) {
            struct timeval tv;
            memcpy(&tv, data, sizeof(tv));
            out->ts_sec = tv.tv_sec;
            out->ts_usec = tv.tv_usec;
            out->mask |= HOST_NET_CMSG_TIMESTAMP;
        } else if (cm->cmsg_level == IPPROTO_IP && cm->cmsg_type == IP_RECVTTL) {
            out->ip_ttl = data[0];
            out->mask |= HOST_NET_CMSG_IP_TTL;
        } else if (cm->cmsg_level == IPPROTO_IP && cm->cmsg_type == IP_RECVTOS) {
            out->ip_tos = data[0];
            out->mask |= HOST_NET_CMSG_IP_TOS;
        } else if (cm->cmsg_level == IPPROTO_IP && cm->cmsg_type == IP_PKTINFO) {
            struct in_pktinfo pi;
            memcpy(&pi, data, sizeof(pi));
            out->ip_pktinfo_ifindex = pi.ipi_ifindex;
            memcpy(out->ip_pktinfo_spec_dst, &pi.ipi_spec_dst, sizeof(out->ip_pktinfo_spec_dst));
            memcpy(out->ip_pktinfo_addr, &pi.ipi_addr, sizeof(out->ip_pktinfo_addr));
            out->mask |= HOST_NET_CMSG_IP_PKTINFO;
        } else if (cm->cmsg_level == IPPROTO_IPV6 && cm->cmsg_type == IPV6_PKTINFO) {
            struct in6_pktinfo pi6;
            memcpy(&pi6, data, sizeof(pi6));
            out->ipv6_pktinfo_ifindex = pi6.ipi6_ifindex;
            memcpy(out->ipv6_pktinfo_addr, &pi6.ipi6_addr, sizeof(out->ipv6_pktinfo_addr));
            take_embedded_scope(out->ipv6_pktinfo_addr);
            out->mask |= HOST_NET_CMSG_IPV6_PKTINFO;
        } else if (cm->cmsg_level == IPPROTO_IPV6 && cm->cmsg_type == IPV6_HOPLIMIT) {
            memcpy(&out->ipv6_hoplimit, data, sizeof(out->ipv6_hoplimit));
            out->mask |= HOST_NET_CMSG_IPV6_HOPLIMIT;
        } else if (cm->cmsg_level == IPPROTO_IPV6 && cm->cmsg_type == IPV6_TCLASS) {
            memcpy(&out->ipv6_tclass, data, sizeof(out->ipv6_tclass));
            out->mask |= HOST_NET_CMSG_IPV6_TCLASS;
        }
    }
}

static void arm_after_eagain(int64_t handle, uint32_t arm_on_eagain, bool write) {
    struct host_sock *s = lock_handle(handle);
    if (!s) {
        return;
    }
    if (arm_on_eagain || s->ever_polled) {
        if (write) {
            kq_arm_write_locked(s);
        } else {
            kq_arm_read_locked(s, KQ_READ_ONESHOT);
        }
    }
    os_unfair_lock_unlock(&s->lock);
}

int64_t runtime_net_send(int64_t handle, const struct host_net_send_req *req) {
    struct sockaddr_storage ss;
    socklen_t slen = 0;
    if (req->addr && req->addrlen > 0) {
        int32_t err = host_sockaddr(req->addr, req->addrlen, &ss, &slen);
        if (err < 0) {
            return err;
        }
    }

    struct host_sock *s = lock_handle(handle);
    if (!s) {
        return -LINUX_EBADF;
    }
    if (s->pairing_inspect && !s->pairing_fwd.excluded &&
        pairing_stream_feed_iov(&s->pairing_fwd, req->iov, req->iov_count, SIZE_MAX)) {
        abort_pairing_sock_locked(s);
    } else if (s->pairing_inspect && s->pairing_fwd.excluded && s->pairing_rev.excluded) {
        s->pairing_inspect = false;
    }
    if (s->pairing_blocked) {
        os_unfair_lock_unlock(&s->lock);
        return -LINUX_ECONNRESET;
    }
    int fd = s->fd;
    os_unfair_lock_unlock(&s->lock);

    alignas(struct cmsghdr) uint8_t control[256];
    struct msghdr msg = {
        .msg_name = slen > 0 ? &ss : NULL,
        .msg_namelen = slen,
        .msg_iov = (struct iovec *)(uintptr_t)req->iov,
        .msg_iovlen = (int)req->iov_count,
    };
    if (req->cmsg) {
        msg.msg_controllen = encode_send_cmsg(req->cmsg, control);
        msg.msg_control = msg.msg_controllen > 0 ? control : NULL;
    }

    ssize_t sent;
    do {
        sent = sendmsg(fd, &msg, translate_send_flags(req->flags));
    } while (sent < 0 && errno == EINTR);
    if (sent >= 0) {
        return sent;
    }
    if (errno == EAGAIN) {
        arm_after_eagain(handle, req->arm_on_eagain, true);
        return -LINUX_EAGAIN;
    }
    return translate_io_errno(fd, errno);
}

int64_t runtime_net_recv(int64_t handle, struct host_net_recv_req *req) {
    if (req->flags & LINUX_MSG_ERRQUEUE) {
        return -LINUX_EAGAIN;
    }

    struct host_sock *s = lock_handle(handle);
    if (!s) {
        return -LINUX_EBADF;
    }
    if (s->pairing_blocked) {
        os_unfair_lock_unlock(&s->lock);
        return -LINUX_ECONNRESET;
    }
    int fd = s->fd;
    bool stream = s->type == SOCK_STREAM;
    bool raw_icmp_v4 = s->raw_icmp_v4;
    bool pairing_inspect = s->pairing_inspect;
    os_unfair_lock_unlock(&s->lock);

    int dgram_len = 0;
    if ((req->flags & LINUX_MSG_TRUNC) && !stream) {
        socklen_t len = sizeof(dgram_len);
        getsockopt(fd, SOL_SOCKET, SO_NREAD, &dgram_len, &len);
    }

    struct sockaddr_storage ss;
    alignas(struct cmsghdr) uint8_t control[512];
    struct msghdr msg = {
        .msg_name = req->addr && req->addrlen > 0 ? &ss : NULL,
        .msg_namelen = req->addr && req->addrlen > 0 ? sizeof(ss) : 0,
        .msg_iov = (struct iovec *)(uintptr_t)req->iov,
        .msg_iovlen = (int)req->iov_count,
        .msg_control = req->cmsg ? control : NULL,
        .msg_controllen = req->cmsg ? sizeof(control) : 0,
    };
    ssize_t recvd;
    do {
        recvd = recvmsg(fd, &msg, translate_recv_flags(req->flags));
    } while (recvd < 0 && errno == EINTR);
    if (recvd < 0) {
        if (errno == EAGAIN) {
            arm_after_eagain(handle, req->arm_on_eagain, false);
            return -LINUX_EAGAIN;
        }
        return translate_io_errno(fd, errno);
    }

    if (pairing_inspect && recvd > 0) {
        s = lock_handle(handle);
        if (s) {
            bool rejected = s->pairing_blocked;
            if (!rejected && s->pairing_inspect && !s->pairing_rev.excluded) {
                if (req->flags & LINUX_MSG_PEEK) {
                    struct pairing_stream peek = s->pairing_rev;
                    rejected = pairing_stream_feed_iov(&peek, req->iov, req->iov_count, (size_t)recvd);
                } else {
                    rejected = pairing_stream_feed_iov(&s->pairing_rev, req->iov, req->iov_count, (size_t)recvd);
                    if (!rejected && s->pairing_fwd.excluded && s->pairing_rev.excluded) {
                        s->pairing_inspect = false;
                    }
                }
                if (rejected) {
                    abort_pairing_sock_locked(s);
                }
            }
            os_unfair_lock_unlock(&s->lock);
            if (rejected) {
                memset(req->iov[0].base, 0, (size_t)recvd);
                return -LINUX_ECONNRESET;
            }
        }
    }

    /* Darwin's raw ICMP sockets give ip_len in host byte order, without the header length. */
    if (raw_icmp_v4 && recvd >= 20) {
        uint16_t total = htons((uint16_t)recvd);
        memcpy((uint8_t *)req->iov[0].base + 2, &total, sizeof(total));
    }

    if (msg.msg_name) {
        int32_t len = msg.msg_namelen > 0 ? linux_sockaddr(&ss, msg.msg_namelen, req->addr, req->addrlen) : 0;
        req->addrlen = len > 0 ? (uint32_t)len : 0;
    }
    req->out_flags = translate_out_flags(msg.msg_flags);
    if (req->cmsg) {
        decode_recv_cmsg(&msg, req->cmsg);
    }
    if (dgram_len > recvd) {
        req->out_flags |= LINUX_MSG_TRUNC;
        return dgram_len;
    }
    return recvd;
}

static const struct sockopt {
    int32_t level;
    int32_t name;
    int d_level;
    int d_name;
} sockopts[] = {
    {LINUX_SOL_SOCKET, LINUX_SO_REUSEADDR, SOL_SOCKET, SO_REUSEADDR},
    {LINUX_SOL_SOCKET, LINUX_SO_REUSEPORT, SOL_SOCKET, SO_REUSEPORT},
    {LINUX_SOL_SOCKET, LINUX_SO_KEEPALIVE, SOL_SOCKET, SO_KEEPALIVE},
    {LINUX_SOL_SOCKET, LINUX_SO_DONTROUTE, SOL_SOCKET, SO_DONTROUTE},
    {LINUX_SOL_SOCKET, LINUX_SO_BROADCAST, SOL_SOCKET, SO_BROADCAST},
    {LINUX_SOL_SOCKET, LINUX_SO_OOBINLINE, SOL_SOCKET, SO_OOBINLINE},
    {LINUX_SOL_SOCKET, LINUX_SO_RCVLOWAT, SOL_SOCKET, SO_RCVLOWAT},
    {LINUX_SOL_SOCKET, LINUX_SO_SNDLOWAT, SOL_SOCKET, SO_SNDLOWAT},
    {LINUX_SOL_SOCKET, LINUX_SO_TIMESTAMP_OLD, SOL_SOCKET, SO_TIMESTAMP},
    {LINUX_SOL_SOCKET, LINUX_SO_TIMESTAMP_NEW, SOL_SOCKET, SO_TIMESTAMP},
    {LINUX_SOL_SOCKET, LINUX_SO_LINGER, SOL_SOCKET, SO_LINGER_SEC},
    {LINUX_SOL_IP, LINUX_IP_TOS, IPPROTO_IP, IP_TOS},
    {LINUX_SOL_IP, LINUX_IP_TTL, IPPROTO_IP, IP_TTL},
    {LINUX_SOL_IP, LINUX_IP_HDRINCL, IPPROTO_IP, IP_HDRINCL},
    {LINUX_SOL_IP, LINUX_IP_OPTIONS, IPPROTO_IP, IP_OPTIONS},
    {LINUX_SOL_IP, LINUX_IP_RETOPTS, IPPROTO_IP, IP_RETOPTS},
    {LINUX_SOL_IP, LINUX_IP_PKTINFO, IPPROTO_IP, IP_PKTINFO},
    {LINUX_SOL_IP, LINUX_IP_RECVTTL, IPPROTO_IP, IP_RECVTTL},
    {LINUX_SOL_IP, LINUX_IP_RECVTOS, IPPROTO_IP, IP_RECVTOS},
    {LINUX_SOL_IPV6, LINUX_IPV6_UNICAST_HOPS, IPPROTO_IPV6, IPV6_UNICAST_HOPS},
    {LINUX_SOL_IPV6, LINUX_IPV6_MULTICAST_IF, IPPROTO_IPV6, IPV6_MULTICAST_IF},
    {LINUX_SOL_IPV6, LINUX_IPV6_MULTICAST_HOPS, IPPROTO_IPV6, IPV6_MULTICAST_HOPS},
    {LINUX_SOL_IPV6, LINUX_IPV6_MULTICAST_LOOP, IPPROTO_IPV6, IPV6_MULTICAST_LOOP},
    {LINUX_SOL_IPV6, LINUX_IPV6_ADD_MEMBERSHIP, IPPROTO_IPV6, IPV6_JOIN_GROUP},
    {LINUX_SOL_IPV6, LINUX_IPV6_DROP_MEMBERSHIP, IPPROTO_IPV6, IPV6_LEAVE_GROUP},
    {LINUX_SOL_IPV6, LINUX_IPV6_V6ONLY, IPPROTO_IPV6, IPV6_V6ONLY},
    {LINUX_SOL_IPV6, LINUX_IPV6_2292PKTINFO, IPPROTO_IPV6, IPV6_RECVPKTINFO},
    {LINUX_SOL_IPV6, LINUX_IPV6_RECVPKTINFO, IPPROTO_IPV6, IPV6_RECVPKTINFO},
    {LINUX_SOL_IPV6, LINUX_IPV6_2292HOPLIMIT, IPPROTO_IPV6, IPV6_RECVHOPLIMIT},
    {LINUX_SOL_IPV6, LINUX_IPV6_RECVHOPLIMIT, IPPROTO_IPV6, IPV6_RECVHOPLIMIT},
    {LINUX_SOL_IPV6, LINUX_IPV6_RECVTCLASS, IPPROTO_IPV6, IPV6_RECVTCLASS},
    {LINUX_SOL_IPV6, LINUX_IPV6_TCLASS, IPPROTO_IPV6, IPV6_TCLASS},
    {LINUX_SOL_IPV6, LINUX_IPV6_DONTFRAG, IPPROTO_IPV6, IPV6_DONTFRAG},
    {LINUX_SOL_TCP, LINUX_TCP_NODELAY, IPPROTO_TCP, TCP_NODELAY},
    {LINUX_SOL_TCP, LINUX_TCP_MAXSEG, IPPROTO_TCP, TCP_MAXSEG},
    {LINUX_SOL_TCP, LINUX_TCP_CORK, IPPROTO_TCP, TCP_NOPUSH},
    {LINUX_SOL_TCP, LINUX_TCP_KEEPIDLE, IPPROTO_TCP, TCP_KEEPALIVE},
    {LINUX_SOL_TCP, LINUX_TCP_KEEPINTVL, IPPROTO_TCP, TCP_KEEPINTVL},
    {LINUX_SOL_TCP, LINUX_TCP_KEEPCNT, IPPROTO_TCP, TCP_KEEPCNT},
    {LINUX_SOL_TCP, LINUX_TCP_NOTSENT_LOWAT, IPPROTO_TCP, TCP_NOTSENT_LOWAT},
};

static const struct sockopt *find_sockopt(int32_t level, int32_t name) {
    for (size_t i = 0; i < sizeof(sockopts) / sizeof(sockopts[0]); i++) {
        if (sockopts[i].level == level && sockopts[i].name == name) {
            return &sockopts[i];
        }
    }
    return NULL;
}

static void set_buffer_size(int fd, int name, int size) {
    static const int limits[] = {INT32_MAX, 4 << 20, 2 << 20, 1 << 20, 512 << 10, 256 << 10};
    for (size_t i = 0; i < sizeof(limits) / sizeof(limits[0]); i++) {
        int value = size < limits[i] ? size : limits[i];
        if (setsockopt(fd, SOL_SOCKET, name, &value, sizeof(value)) == 0 || errno != ENOBUFS) {
            return;
        }
    }
}

static int32_t set_sockopt(struct host_sock *s, int32_t level, int32_t name, const void *value, uint32_t len) {
    int integer = 0;
    if (len >= sizeof(integer)) {
        memcpy(&integer, value, sizeof(integer));
    }
    switch (level) {
    case LINUX_SOL_SOCKET:
        switch (name) {
        case LINUX_SO_REUSEADDR:
            s->opt_reuseaddr = integer != 0;
            break;
        case LINUX_SO_REUSEPORT:
            s->opt_reuseport = integer != 0;
            break;
        case LINUX_SO_SNDBUF:
        case LINUX_SO_SNDBUFFORCE:
            if (integer > 0) {
                s->opt_sndbuf = integer;
                set_buffer_size(s->fd, SO_SNDBUF, integer);
            }
            return 0;
        case LINUX_SO_RCVBUF:
        case LINUX_SO_RCVBUFFORCE:
            if (integer > 0) {
                s->opt_rcvbuf = integer;
                set_buffer_size(s->fd, SO_RCVBUF, integer);
            }
            return 0;
        }
        break;
    case LINUX_SOL_IP:
        switch (name) {
        case LINUX_IP_MTU_DISCOVER: {
            int dontfrag = integer == LINUX_IP_PMTUDISC_DO || integer == LINUX_IP_PMTUDISC_PROBE;
            setsockopt(s->fd, IPPROTO_IP, IP_DONTFRAG, &dontfrag, sizeof(dontfrag));
            return 0;
        }
        case LINUX_IP_RECVERR:
        case LINUX_IP_FREEBIND:
        case LINUX_IP_TRANSPARENT:
        case LINUX_IP_BIND_ADDRESS_NO_PORT:
            return 0;
        case LINUX_IP_MULTICAST_TTL:
        case LINUX_IP_MULTICAST_LOOP: {
            if (len == 0) {
                return -LINUX_EINVAL;
            }
            if (len < sizeof(integer)) {
                integer = *(const uint8_t *)value;
            }
            if (name == LINUX_IP_MULTICAST_LOOP) {
                uint8_t loop = integer != 0;
                return status(setsockopt(s->fd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop)));
            }
            uint8_t ttl = integer < 0 ? 1 : (uint8_t)integer;
            return status(setsockopt(s->fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl)));
        }
        case LINUX_IP_MULTICAST_IF: {
            struct linux_ip_mreqn mreqn = {0};
            if (len >= sizeof(struct ip_mreq)) {
                memcpy(&mreqn, value, len < sizeof(mreqn) ? len : sizeof(mreqn));
            } else if (len >= sizeof(struct in_addr)) {
                memcpy(&mreqn.address, value, sizeof(mreqn.address));
            } else {
                return -LINUX_EINVAL;
            }
            if (mreqn.address.s_addr == INADDR_ANY && mreqn.ifindex != 0) {
                return status(
                    setsockopt(s->fd, IPPROTO_IP, IP_MULTICAST_IFINDEX, &mreqn.ifindex, sizeof(mreqn.ifindex)));
            }
            return status(setsockopt(s->fd, IPPROTO_IP, IP_MULTICAST_IF, &mreqn.address, sizeof(mreqn.address)));
        }
        case LINUX_IP_ADD_MEMBERSHIP:
        case LINUX_IP_DROP_MEMBERSHIP:
            if (len < sizeof(struct ip_mreq)) {
                return -LINUX_EINVAL;
            }
            return status(setsockopt(s->fd, IPPROTO_IP,
                                     name == LINUX_IP_ADD_MEMBERSHIP ? IP_ADD_MEMBERSHIP : IP_DROP_MEMBERSHIP, value,
                                     sizeof(struct ip_mreq)));
        }
        break;
    case LINUX_SOL_IPV6:
        switch (name) {
        case LINUX_IPV6_V6ONLY:
            s->opt_v6only = integer;
            break;
        case LINUX_IPV6_MTU_DISCOVER:
        case LINUX_IPV6_RECVERR:
        case LINUX_IPV6_FREEBIND:
            return 0;
        }
        break;
    case LINUX_SOL_TCP:
        switch (name) {
        case LINUX_TCP_USER_TIMEOUT: {
            int seconds = integer > 0 ? (integer + 999) / 1000 : 0;
            setsockopt(s->fd, IPPROTO_TCP, TCP_RXT_CONNDROPTIME, &seconds, sizeof(seconds));
            return 0;
        }
        case LINUX_TCP_CONGESTION:
            return len >= 5 && memcmp(value, "cubic", 5) == 0 ? 0 : -LINUX_ENOENT;
        case LINUX_TCP_DEFER_ACCEPT:
        case LINUX_TCP_QUICKACK:
        case LINUX_TCP_SYNCNT:
        case LINUX_TCP_LINGER2:
        case LINUX_TCP_WINDOW_CLAMP:
        case LINUX_TCP_FASTOPEN:
        case LINUX_TCP_FASTOPEN_CONNECT:
            return 0;
        }
        break;
    case LINUX_SOL_ICMPV6:
        if (name == LINUX_ICMP6_FILTER) {
            return 0;
        }
        break;
    }
    const struct sockopt *opt = find_sockopt(level, name);
    if (!opt) {
        return level == LINUX_SOL_SOCKET ? 0 : -LINUX_ENOPROTOOPT;
    }
    return status(setsockopt(s->fd, opt->d_level, opt->d_name, value, len));
}

static int32_t put_sockopt(void *value, socklen_t *len, const void *data, socklen_t size) {
    if (*len > size) {
        *len = size;
    }
    memcpy(value, data, *len);
    return 0;
}

static int32_t get_tcp_info(int fd, void *value, socklen_t *len) {
    struct tcp_connection_info ci;
    socklen_t ci_len = sizeof(ci);
    if (getsockopt(fd, IPPROTO_TCP, TCP_CONNECTION_INFO, &ci, &ci_len) < 0) {
        return -linux_errno(errno);
    }
    static const uint8_t linux_tcp_states[] = {7, 10, 2, 3, 1, 8, 4, 11, 9, 5, 6};
    struct linux_tcp_info info = {
        .tcpi_state = linux_tcp_states[ci.tcpi_state],
        .tcpi_options = ci.tcpi_options,
        .tcpi_snd_wscale = ci.tcpi_snd_wscale & 0xf,
        .tcpi_rcv_wscale = ci.tcpi_rcv_wscale & 0xf,
        .tcpi_rto = ci.tcpi_rto * 1000U,
        .tcpi_snd_mss = ci.tcpi_maxseg,
        .tcpi_rtt = ci.tcpi_srtt * 1000U,
        .tcpi_rttvar = ci.tcpi_rttvar * 1000U,
        .tcpi_snd_ssthresh = ci.tcpi_snd_ssthresh,
        .tcpi_snd_cwnd = ci.tcpi_maxseg ? ci.tcpi_snd_cwnd / ci.tcpi_maxseg : 0,
        .tcpi_total_retrans = (uint32_t)ci.tcpi_txretransmitpackets,
    };
    return put_sockopt(value, len, &info, sizeof(info));
}

static int32_t get_sockopt(int fd, int32_t level, int32_t name, void *value, socklen_t *len) {
    switch (level) {
    case LINUX_SOL_IP:
        switch (name) {
        case LINUX_IP_MULTICAST_TTL:
        case LINUX_IP_MULTICAST_LOOP: {
            uint8_t byte;
            socklen_t byte_len = sizeof(byte);
            if (getsockopt(fd, IPPROTO_IP, name == LINUX_IP_MULTICAST_TTL ? IP_MULTICAST_TTL : IP_MULTICAST_LOOP,
                           &byte, &byte_len) < 0) {
                return -linux_errno(errno);
            }
            return put_sockopt(value, len, &(int){byte}, sizeof(int));
        }
        case LINUX_IP_MTU_DISCOVER:
            return put_sockopt(value, len, &(int){LINUX_IP_PMTUDISC_WANT}, sizeof(int));
        case LINUX_IP_RECVERR:
            return put_sockopt(value, len, &(int){0}, sizeof(int));
        case LINUX_IP_MTU:
            return put_sockopt(value, len, &(int){1500}, sizeof(int));
        }
        break;
    case LINUX_SOL_IPV6:
        switch (name) {
        case LINUX_IPV6_MTU_DISCOVER:
            return put_sockopt(value, len, &(int){LINUX_IP_PMTUDISC_WANT}, sizeof(int));
        case LINUX_IPV6_RECVERR:
            return put_sockopt(value, len, &(int){0}, sizeof(int));
        case LINUX_IPV6_MTU:
            return put_sockopt(value, len, &(int){1500}, sizeof(int));
        }
        break;
    case LINUX_SOL_TCP:
        switch (name) {
        case LINUX_TCP_CONGESTION:
            return put_sockopt(value, len, "cubic", 5);
        case LINUX_TCP_DEFER_ACCEPT:
            return put_sockopt(value, len, &(int){0}, sizeof(int));
        case LINUX_TCP_QUICKACK:
            return put_sockopt(value, len, &(int){1}, sizeof(int));
        case LINUX_TCP_USER_TIMEOUT: {
            int seconds = 0;
            socklen_t seconds_len = sizeof(seconds);
            getsockopt(fd, IPPROTO_TCP, TCP_RXT_CONNDROPTIME, &seconds, &seconds_len);
            return put_sockopt(value, len, &(int){seconds * 1000}, sizeof(int));
        }
        case LINUX_TCP_INFO:
            return get_tcp_info(fd, value, len);
        }
        break;
    }
    const struct sockopt *opt = find_sockopt(level, name);
    if (!opt) {
        return -LINUX_ENOPROTOOPT;
    }
    return status(getsockopt(fd, opt->d_level, opt->d_name, value, len));
}

int32_t runtime_net_setsockopt(int64_t handle, int32_t level, int32_t optname, const void *optval, uint32_t optlen) {
    struct host_sock *s = lock_handle(handle);
    if (!s) {
        return -LINUX_EBADF;
    }
    int32_t err = set_sockopt(s, level, optname, optval, optlen);
    os_unfair_lock_unlock(&s->lock);
    return err;
}

int32_t runtime_net_getsockopt(int64_t handle, int32_t level, int32_t optname, void *optval, uint32_t *optlen) {
    struct host_sock *s = lock_handle(handle);
    if (!s) {
        return -LINUX_EBADF;
    }
    socklen_t len = *optlen;
    int32_t err = get_sockopt(s->fd, level, optname, optval, &len);
    os_unfair_lock_unlock(&s->lock);
    *optlen = len;
    return err;
}

int32_t runtime_net_ioctl(int64_t handle, uint32_t cmd, int32_t *value) {
    struct host_sock *s = lock_handle(handle);
    if (!s) {
        return -LINUX_EBADF;
    }
    int32_t err;
    if (cmd == HOST_NET_IOCTL_INQ) {
        err = status(ioctl(s->fd, FIONREAD, value));
    } else {
        socklen_t len = sizeof(*value);
        err = status(getsockopt(s->fd, SOL_SOCKET, SO_NWRITE, value, &len));
    }
    os_unfair_lock_unlock(&s->lock);
    return err;
}

uint32_t runtime_net_poll(int64_t handle, uint32_t want_events, uint32_t watch, int32_t *so_err_out) {
    *so_err_out = 0;
    struct host_sock *s = lock_handle(handle);
    if (!s) {
        return HOST_NET_POLL_ERR | HOST_NET_POLL_HUP;
    }
    if (s->pairing_blocked) {
        *so_err_out = LINUX_ECONNRESET;
        os_unfair_lock_unlock(&s->lock);
        return HOST_NET_POLL_ERR | HOST_NET_POLL_HUP;
    }

    struct pollfd pfd = {.fd = s->fd, .events = POLLIN | POLLOUT | POLLPRI};
    uint32_t rev = 0;
    if (poll(&pfd, 1, 0) > 0) {
        if (pfd.revents & POLLIN) {
            rev |= HOST_NET_POLL_IN;
        }
        if (pfd.revents & POLLOUT) {
            rev |= HOST_NET_POLL_OUT;
        }
        if (pfd.revents & POLLPRI) {
            rev |= HOST_NET_POLL_PRI;
        }
        if (pfd.revents & (POLLERR | POLLNVAL)) {
            rev |= HOST_NET_POLL_ERR;
        }
        if (pfd.revents & POLLHUP) {
            rev |= HOST_NET_POLL_HUP;
        }
    }

    bool connect_done = s->connecting && (rev & (HOST_NET_POLL_OUT | HOST_NET_POLL_ERR | HOST_NET_POLL_HUP));
    if (connect_done || (rev & HOST_NET_POLL_ERR)) {
        int so_err = 0;
        socklen_t len = sizeof(so_err);
        getsockopt(s->fd, SOL_SOCKET, SO_ERROR, &so_err, &len);
        if (so_err != 0) {
            *so_err_out = linux_errno(so_err);
        }
        if (connect_done) {
            s->connecting = false;
            if (so_err != 0) {
                rev |= HOST_NET_POLL_ERR | HOST_NET_POLL_HUP;
            } else {
                s->connected = true;
            }
        }
    }

    if (s->type == SOCK_STREAM && s->connected && !s->listening && (rev & HOST_NET_POLL_IN)) {
        int avail = 0;
        if (!s->peer_eof && ioctl(s->fd, FIONREAD, &avail) == 0 && avail == 0) {
            s->peer_eof = true;
        }
        if (s->peer_eof) {
            rev |= HOST_NET_POLL_RDHUP;
        }
    }

    if (watch) {
        s->ever_polled = true;
        kq_arm_read_locked(s, KQ_READ_CLEAR);
    } else if ((want_events & (HOST_NET_POLL_IN | HOST_NET_POLL_RDHUP)) && !(rev & HOST_NET_POLL_IN)) {
        kq_arm_read_locked(s, KQ_READ_ONESHOT);
    }
    if ((want_events & HOST_NET_POLL_OUT) && !(rev & (HOST_NET_POLL_OUT | HOST_NET_POLL_ERR | HOST_NET_POLL_HUP))) {
        kq_arm_write_locked(s);
    }
    os_unfair_lock_unlock(&s->lock);
    return rev;
}

uint32_t runtime_net_poll_events(struct host_net_event *events, uint32_t max_events) {
    uint32_t count = 0;
    os_unfair_lock_lock(&g.ev_lock);
    if (g.ifaddrs_pending) {
        g.ifaddrs_pending = false;
        events[count++] = (struct host_net_event){.events = HOST_NET_EVENT_IFADDRS};
    }
    while (count < max_events && g.ev_head != NULL) {
        struct host_sock *s = g.ev_head;
        g.ev_head = s->ev_next;
        if (g.ev_head) {
            g.ev_head->ev_prev = NULL;
        } else {
            g.ev_tail = NULL;
        }
        s->in_event_queue = false;
        events[count++] = (struct host_net_event){
            .cookie = s->cookie,
            .events = s->queued_events,
            .err = s->queued_err,
        };
        s->queued_events = 0;
        s->queued_err = 0;
    }
    if (!g.ifaddrs_pending && g.ev_head == NULL) {
        set_irq_locked(false);
    }
    os_unfair_lock_unlock(&g.ev_lock);
    return count;
}

int32_t runtime_net_get_ifaddrs(struct host_net_ifaddr *addrs, uint32_t max_addrs) {
    return collect_ifaddrs(addrs, max_addrs);
}
