#include "net.h"

#include "crypto.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "proto.h"

uint64_t net_now_us(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
}

void net_tune_tcp(int fd)
{
	int one = 1;
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
}

void net_tune_udp(int fd)
{
	int tos = 0x88; /* AF41: Wi-Fi access points map this to the video access category */
	setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof tos); /* IPv4, and IPv4-mapped peers of a dual-stack socket */
	setsockopt(fd, IPPROTO_IPV6, IPV6_TCLASS, &tos, sizeof tos);
	int buf = 4 << 20;
	setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof buf);
	setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf, sizeof buf);
}

/* A socket bound to the wildcard address on `port`: dual-stack IPv6 where the system has IPv6, else IPv4. */
static int bound_socket(int type, unsigned port)
{
	int fd = socket(AF_INET6, type | SOCK_CLOEXEC, 0);
	if (fd >= 0) {
		int zero = 0, one = 1;
		setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof zero);
		if ((type & 0xf) == SOCK_STREAM)
			setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
		struct sockaddr_in6 a = {
			.sin6_family = AF_INET6, .sin6_port = htons((uint16_t)port), .sin6_addr = IN6ADDR_ANY_INIT};
		if (bind(fd, (struct sockaddr *)&a, sizeof a) == 0)
			return fd;
		int e = errno;
		close(fd);
		if (e != EADDRNOTAVAIL && e != EAFNOSUPPORT)
			return -e;
	} else if (errno != EAFNOSUPPORT) {
		return -errno;
	}
	fd = socket(AF_INET, type | SOCK_CLOEXEC, 0); /* no IPv6 here */
	if (fd < 0)
		return -errno;
	int one = 1;
	if ((type & 0xf) == SOCK_STREAM)
		setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	struct sockaddr_in a = {
		.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_ANY)};
	if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0) {
		int e = errno;
		close(fd);
		return -e;
	}
	return fd;
}

int net_tcp_listen(unsigned port)
{
	int fd = bound_socket(SOCK_STREAM, port);
	if (fd < 0)
		return fd;
	if (listen(fd, 1) < 0) {
		int e = errno;
		close(fd);
		return -e;
	}
	return fd;
}

static int resolve(const char *host, unsigned port, struct addrinfo **res)
{
	char p[16];
	snprintf(p, sizeof p, "%u", port);
	struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM, .ai_flags = AI_ADDRCONFIG};
	int r = getaddrinfo(host, p, &hints, res);
	bool retry =
		r == EAI_NONAME; /* AI_ADDRCONFIG ignores loopback: a machine with no other address finds nothing */
#ifdef EAI_ADDRFAMILY
	retry = retry || r == EAI_ADDRFAMILY;
#endif
#ifdef EAI_NODATA
	retry = retry || r == EAI_NODATA;
#endif
	if (retry) {
		hints.ai_flags = 0;
		r = getaddrinfo(host, p, &hints, res);
	}
	return r == 0 ? 0 : -EHOSTUNREACH;
}

int net_tcp_connect(const char *host, unsigned port)
{
	struct addrinfo *res;
	int e = resolve(host, port, &res);
	if (e)
		return e;
	int fd = -1;
	for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
		fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, 0);
		if (fd < 0) {
			e = -errno;
			continue;
		}
		if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0)
			break;
		e = -errno;
		close(fd);
		fd = -1;
	}
	freeaddrinfo(res);
	if (fd < 0)
		return e;
	net_tune_tcp(fd);
	return fd;
}

/* One address of net_tcp_connect_cancellable(). Returns the connected (blocking) socket or a negative errno. */
static int connect_one(const struct addrinfo *ai, int timeout_ms, bool (*cancelled)(void *), void *user)
{
	int fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0)
		return -errno;
	int rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
	if (rc < 0 && errno != EINPROGRESS) {
		int e = errno;
		close(fd);
		return -e;
	}
	for (int waited = 0; rc < 0; waited += 100) {
		if (cancelled && cancelled(user)) {
			close(fd);
			return -ECANCELED;
		}
		if (waited >= timeout_ms) {
			close(fd);
			return -ETIMEDOUT;
		}
		struct pollfd pf = {.fd = fd, .events = POLLOUT};
		int r = poll(&pf, 1, 100);
		if (r < 0 && errno != EINTR) {
			int e = errno;
			close(fd);
			return -e;
		}
		if (r > 0) {
			int err = 0;
			socklen_t l = sizeof err;
			getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &l);
			if (err) {
				close(fd);
				return -err;
			}
			break;
		}
	}
	int fl = fcntl(fd, F_GETFL);
	fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
	return fd;
}

/* Connects like net_tcp_connect, but in 100 ms steps: gives up with -ECANCELED as soon as `cancelled(user)` is true and
 * with -ETIMEDOUT after timeout_ms. A blocking connect to an address that does not answer holds its caller for a minute
 * or more. */
int net_tcp_connect_cancellable(const char *host, unsigned port, int timeout_ms, bool (*cancelled)(void *), void *user)
{
	struct addrinfo *res;
	int e = resolve(host, port, &res);
	if (e)
		return e;
	unsigned left = 0;
	for (struct addrinfo *ai = res; ai; ai = ai->ai_next)
		left++;
	uint64_t deadline = net_now_us() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 0) * 1000;
	int fd = -1;
	for (struct addrinfo *ai = res; ai; ai = ai->ai_next, left--) {
		uint64_t now = net_now_us();
		int remaining = now < deadline ? (int)((deadline - now) / 1000) : 0;
		/* an address that does not answer gets its share of the time, the last one all that is left */
		fd = connect_one(ai, left > 1 ? remaining / (int)left : remaining, cancelled, user);
		if (fd >= 0 || fd == -ECANCELED)
			break;
		e = fd;
	}
	freeaddrinfo(res);
	if (fd == -ECANCELED)
		return fd;
	if (fd < 0)
		return e;
	net_tune_tcp(fd);
	return fd;
}

int net_udp_bind(unsigned port)
{
	int fd = bound_socket(SOCK_DGRAM | SOCK_NONBLOCK, port);
	if (fd < 0)
		return fd;
	net_tune_udp(fd);
	return fd;
}

/* An IPv4 address (plain or IPv4-mapped) as 4 bytes and a port. Returns false for any other address. */
static bool as_ipv4(const struct sockaddr_storage *ss, struct in_addr *a, uint16_t *port)
{
	if (ss->ss_family == AF_INET) {
		const struct sockaddr_in *s4 = (const struct sockaddr_in *)ss;
		*a = s4->sin_addr;
		*port = s4->sin_port;
		return true;
	}
	if (ss->ss_family == AF_INET6) {
		const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)ss;
		if (!IN6_IS_ADDR_V4MAPPED(&s6->sin6_addr))
			return false;
		memcpy(a, &s6->sin6_addr.s6_addr[12], 4);
		*port = s6->sin6_port;
		return true;
	}
	return false;
}

int net_addr_peer_for_udp(int tcp_fd, unsigned udp_port, int udp_fd, struct net_addr *out)
{
	memset(out, 0, sizeof *out);
	struct sockaddr_storage peer, local;
	socklen_t pl = sizeof peer, ll = sizeof local;
	if (getpeername(tcp_fd, (struct sockaddr *)&peer, &pl) < 0 ||
	    getsockname(udp_fd, (struct sockaddr *)&local, &ll) < 0)
		return -errno;
	struct in_addr v4;
	uint16_t ignored;
	bool is_v4 = as_ipv4(&peer, &v4, &ignored);
	if (local.ss_family == AF_INET) {
		if (!is_v4)
			return -EAFNOSUPPORT;
		struct sockaddr_in *s4 = (struct sockaddr_in *)&out->sa;
		s4->sin_family = AF_INET;
		s4->sin_addr = v4;
		s4->sin_port = htons((uint16_t)udp_port);
		out->len = sizeof *s4;
		return 0;
	}
	struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)&out->sa;
	if (is_v4) { /* ::ffff:a.b.c.d */
		s6->sin6_family = AF_INET6;
		s6->sin6_addr.s6_addr[10] = s6->sin6_addr.s6_addr[11] = 0xff;
		memcpy(&s6->sin6_addr.s6_addr[12], &v4, 4);
	} else {
		*s6 = *(struct sockaddr_in6 *)&peer; /* keeps the zone of a link-local address */
	}
	s6->sin6_port = htons((uint16_t)udp_port);
	out->len = sizeof *s6;
	return 0;
}

bool net_addr_equal(const struct net_addr *a, const struct net_addr *b)
{
	if (!a->len || !b->len)
		return false;
	struct in_addr a4, b4;
	uint16_t ap, bp;
	bool av4 = as_ipv4(&a->sa, &a4, &ap), bv4 = as_ipv4(&b->sa, &b4, &bp);
	if (av4 || bv4)
		return av4 && bv4 && a4.s_addr == b4.s_addr && ap == bp;
	if (a->sa.ss_family != AF_INET6 || b->sa.ss_family != AF_INET6)
		return false;
	const struct sockaddr_in6 *x = (const struct sockaddr_in6 *)&a->sa, *y = (const struct sockaddr_in6 *)&b->sa;
	return x->sin6_port == y->sin6_port && x->sin6_scope_id == y->sin6_scope_id &&
	       memcmp(&x->sin6_addr, &y->sin6_addr, sizeof x->sin6_addr) == 0;
}

const char *net_addr_str(const struct net_addr *a, char *out, size_t cap)
{
	char h[INET6_ADDRSTRLEN];
	struct in_addr v4;
	uint16_t port;
	if (!a->len)
		snprintf(out, cap, "(none)");
	else if (as_ipv4(&a->sa, &v4, &port))
		snprintf(out, cap, "%s:%u", inet_ntop(AF_INET, &v4, h, sizeof h), ntohs(port));
	else if (a->sa.ss_family == AF_INET6) {
		const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)&a->sa;
		snprintf(out, cap, "[%s]:%u", inet_ntop(AF_INET6, &s6->sin6_addr, h, sizeof h), ntohs(s6->sin6_port));
	} else
		snprintf(out, cap, "(family %d)", a->sa.ss_family);
	return out;
}

#ifndef IP_MTU
#define IP_MTU 14 /* Linux, <linux/in.h>; not exposed under _POSIX_C_SOURCE alone */
#endif
#ifndef IPV6_MTU
#define IPV6_MTU 24
#endif

unsigned net_path_udp_payload(int fd)
{
	struct sockaddr_storage local, peer;
	socklen_t ll = sizeof local, pl = sizeof peer;
	if (getsockname(fd, (struct sockaddr *)&local, &ll) < 0 || getpeername(fd, (struct sockaddr *)&peer, &pl) < 0)
		return 0;
	int mtu = 0;
	socklen_t ml = sizeof mtu;
	unsigned ip_hdr;
	struct in_addr v4;
	uint16_t port;
	if (local.ss_family == AF_INET) {
		if (getsockopt(fd, IPPROTO_IP, IP_MTU, &mtu, &ml) < 0)
			return 0;
		ip_hdr = 20;
	} else if (local.ss_family == AF_INET6) {
		if (getsockopt(fd, IPPROTO_IPV6, IPV6_MTU, &mtu, &ml) < 0)
			return 0;
		ip_hdr = as_ipv4(&peer, &v4, &port) ? 20 : 40; /* an IPv4-mapped peer travels as IPv4 */
	} else {
		return 0;
	}
	if (mtu <= (int)(ip_hdr + 8))
		return 0;
	unsigned payload = (unsigned)mtu - ip_hdr - 8;
	return payload < PROTO_MAX_UDP_PAYLOAD ? payload : PROTO_MAX_UDP_PAYLOAD;
}

ssize_t net_sendto(int fd, const void *buf, size_t n, int flags, const struct net_addr *to)
{
	return sendto(fd, buf, n, flags, (const struct sockaddr *)&to->sa, to->len);
}

ssize_t net_recvfrom(int fd, void *buf, size_t cap, int flags, struct net_addr *from)
{
	from->len = sizeof from->sa;
	ssize_t n = recvfrom(fd, buf, cap, flags, (struct sockaddr *)&from->sa, &from->len);
	if (n < 0)
		from->len = 0;
	return n;
}

void net_ctl_init(struct net_ctl *c, int fd)
{
	memset(c, 0, sizeof *c);
	c->fd = fd;
}

void net_ctl_close(struct net_ctl *c)
{
	if (c->fd >= 0)
		close(c->fd);
	free(c->buf);
	if (c->pbuf) {
		pc_wipe(c->pbuf, c->pcap);
		free(c->pbuf);
	}
	pc_wipe(c, sizeof *c);
	c->fd = -1;
}

void net_ctl_secure(struct net_ctl *c, const uint8_t send_key[PC_KEY_LEN], const uint8_t recv_key[PC_KEY_LEN])
{
	if (c->consumed) { /* the last plain frame (the final handshake message) is done with */
		memmove(c->buf, c->buf + c->consumed, c->len - c->consumed);
		c->len -= c->consumed;
		c->consumed = 0;
	}
	sec_ctl_init(&c->tx, send_key);
	sec_ctl_init(&c->rx, recv_key);
	c->secure = 1;
}

int net_ctl_send(struct net_ctl *c, uint16_t type, const uint8_t *payload, size_t len)
{
	uint8_t *frame = malloc(len + 8);
	if (!frame)
		return -ENOMEM;
	int n = proto_ctl_frame_write(type, payload, len, frame, len + 8);
	if (n < 0) {
		free(frame);
		return n;
	}
	if (c->secure) { /* the whole plain frame becomes the plaintext of one secure frame */
		uint8_t *sealed = malloc((size_t)n + 4 + PC_TAG_LEN);
		if (!sealed) {
			free(frame);
			return -ENOMEM;
		}
		int sn = sec_ctl_seal(&c->tx, frame, (size_t)n, sealed, (size_t)n + 4 + PC_TAG_LEN);
		pc_wipe(frame, (size_t)n);
		free(frame);
		if (sn < 0) {
			free(sealed);
			return sn;
		}
		frame = sealed;
		n = sn;
	}
	size_t off = 0;
	while (off < (size_t)n) {
		ssize_t w = send(c->fd, frame + off, (size_t)n - off, MSG_NOSIGNAL);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			int e = errno;
			free(frame);
			return -e;
		}
		off += (size_t)w;
	}
	free(frame);
	return 0;
}

int net_ctl_recv(struct net_ctl *c, uint16_t *type, const uint8_t **payload, size_t *len, int timeout_ms)
{
	/* the buffer whose bytes are plain frames: the socket's, or in secure mode the decrypted one */
	uint8_t **fb = c->secure ? &c->pbuf : &c->buf;
	size_t *flen = c->secure ? &c->plen : &c->len, *fcons = c->secure ? &c->pconsumed : &c->consumed;
	if (*fcons) { /* drop the message handed out by the previous call */
		memmove(*fb, *fb + *fcons, *flen - *fcons);
		*flen -= *fcons;
		*fcons = 0;
	}
	for (;;) {
		int n = proto_ctl_frame_parse(*fb, *flen, type, payload, len);
		if (n < 0)
			return -EINVAL;
		if (n > 0) {
			*fcons = (size_t)n;
			return 1;
		}

		if (c->secure) { /* decrypt every complete secure frame that has arrived */
			if (c->sec_err)
				return c->sec_err;
			int progress = 0;
			for (;;) {
				if (c->pcap - c->plen < 65536) {
					size_t nc = c->pcap ? c->pcap * 2 : 131072;
					while (nc - c->plen < 65536)
						nc *= 2;
					uint8_t *nb = realloc(c->pbuf, nc);
					if (!nb)
						return -ENOMEM;
					c->pbuf = nb;
					c->pcap = nc;
				}
				size_t pl = 0;
				int r = sec_ctl_open(&c->rx, c->buf, c->len, c->pbuf + c->plen, c->pcap - c->plen, &pl);
				if (r == -ENOSPC) { /* a big frame: make room for it */
					size_t nc = c->pcap * 2;
					uint8_t *nb = realloc(c->pbuf, nc);
					if (!nb || nc > SEC_CTL_MAX_PLAIN * 4)
						return -ENOMEM;
					c->pbuf = nb;
					c->pcap = nc;
					continue;
				}
				if (r < 0) { /* -EBADMSG or -EMSGSIZE: forged, replayed, reordered or truncated: the
					      * connection is finished, but frames that authenticated before this one
					      * are still delivered first */
					c->sec_err = r;
					if (progress)
						break;
					return r;
				}
				if (r == 0)
					break;
				c->plen += pl;
				memmove(c->buf, c->buf + r, c->len - (size_t)r);
				c->len -= (size_t)r;
				progress = 1;
			}
			if (progress)
				continue;
		}
		if (c->secure && c->sec_err)
			return c->sec_err;

		struct pollfd p = {.fd = c->fd, .events = POLLIN};
		int r = poll(&p, 1, timeout_ms);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (r == 0)
			return 0;
		if (c->len + 4096 > c->cap) {
			size_t nc = c->cap ? c->cap * 2 : 8192;
			uint8_t *nb = realloc(c->buf, nc);
			if (!nb)
				return -ENOMEM;
			c->buf = nb;
			c->cap = nc;
		}
		ssize_t got = recv(c->fd, c->buf + c->len, c->cap - c->len, 0);
		if (got == 0)
			return -ECONNRESET;
		if (got < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			return -errno;
		}
		c->len += (size_t)got;
		if (!c->secure && c->len > PROTO_MAX_CTL_PAYLOAD + 16)
			return -EMSGSIZE; /* (secure frames are bounded by sec_ctl_open) */
	}
}
