#define _GNU_SOURCE
#include "mdns.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#define T_A 1
#define T_PTR 12
#define T_TXT 16
#define T_SRV 33
#define T_ANY 255
#define CLASS_IN 1
#define CACHE_FLUSH 0x8000

void mdns_svc_init(struct mdns_svc *s, const char *instance, const char *host, uint16_t port, const char *const *txt)
{
	memset(s, 0, sizeof *s);
	snprintf(s->instance, sizeof s->instance, "%s", instance);
	snprintf(s->host, sizeof s->host, "%s", host);
	s->port = port;
	for (; txt && *txt; txt++) {
		size_t n = strlen(*txt);
		if (n > 100 || s->txt_len + 1 + n > sizeof s->txt)
			continue;
		s->txt[s->txt_len++] = (uint8_t)n;
		memcpy(s->txt + s->txt_len, *txt, n);
		s->txt_len += n;
	}
	if (!s->txt_len)
		s->txt[s->txt_len++] = 0; /* an empty TXT record is a single zero byte */
}

/* ---- writing ---- */

struct wr {
	uint8_t *b;
	size_t cap, n;
	bool over;
};

static void w8(struct wr *w, unsigned v)
{
	if (w->n + 1 > w->cap) {
		w->over = true;
		return;
	}
	w->b[w->n++] = (uint8_t)v;
}
static void w16(struct wr *w, unsigned v)
{
	w8(w, v >> 8);
	w8(w, v & 255);
}
static void w32(struct wr *w, uint32_t v)
{
	w16(w, v >> 16);
	w16(w, v & 0xffff);
}
static void wbytes(struct wr *w, const void *p, size_t n)
{
	if (w->n + n > w->cap) {
		w->over = true;
		return;
	}
	memcpy(w->b + w->n, p, n);
	w->n += n;
}

/* A name from labels separated by dots, but the first label (when `first_raw`) is taken whole, dots and spaces
 * included. */
static void wname(struct wr *w, const char *first_raw, const char *rest)
{
	if (first_raw) {
		size_t n = strlen(first_raw);
		if (n > 63)
			n = 63;
		w8(w, (unsigned)n);
		wbytes(w, first_raw, n);
	}
	while (*rest) {
		const char *dot = strchr(rest, '.');
		size_t n = dot ? (size_t)(dot - rest) : strlen(rest);
		if (n > 63)
			n = 63;
		w8(w, (unsigned)n);
		wbytes(w, rest, n);
		rest += n;
		if (*rest == '.')
			rest++;
	}
	w8(w, 0);
}

static void host_fqdn(const struct mdns_svc *s, char *out, size_t cap)
{
	snprintf(out, cap, "%s.local", s->host);
}

/* the rdata length is written after the data is known */
static size_t rr_begin(struct wr *w, const char *raw_first, const char *rest, unsigned type, bool flush, uint32_t ttl)
{
	wname(w, raw_first, rest);
	w16(w, type);
	w16(w, CLASS_IN | (flush ? CACHE_FLUSH : 0));
	w32(w, ttl);
	w16(w, 0);
	return w->n; /* start of rdata */
}
static void rr_end(struct wr *w, size_t start)
{
	if (!w->over) {
		size_t len = w->n - start;
		w->b[start - 2] = (uint8_t)(len >> 8);
		w->b[start - 1] = (uint8_t)len;
	}
}

size_t mdns_build_response(uint8_t *buf, size_t cap, const struct mdns_svc *s, uint32_t ipv4_be, uint32_t ttl)
{
	struct wr w = {buf, cap, 0, false};
	char host[100];
	host_fqdn(s, host, sizeof host);
	w16(&w, 0);
	w16(&w, 0x8400); /* id 0, response + authoritative */
	w16(&w, 0);
	w16(&w, 1);
	w16(&w, 0);
	w16(&w, 3); /* questions, answers (PTR), authority, additional (SRV, TXT, A) */

	size_t r = rr_begin(&w, NULL, MDNS_SERVICE, T_PTR, false, ttl);
	wname(&w, s->instance, MDNS_SERVICE);
	rr_end(&w, r);

	r = rr_begin(&w, s->instance, MDNS_SERVICE, T_SRV, true, ttl);
	w16(&w, 0);
	w16(&w, 0);
	w16(&w, s->port);
	wname(&w, NULL, host);
	rr_end(&w, r);

	r = rr_begin(&w, s->instance, MDNS_SERVICE, T_TXT, true, ttl);
	wbytes(&w, s->txt, s->txt_len);
	rr_end(&w, r);

	r = rr_begin(&w, NULL, host, T_A, true, ttl);
	wbytes(&w, &ipv4_be, 4);
	rr_end(&w, r);
	return w.over ? 0 : w.n;
}

/* ---- reading a query ---- */

/* Reads a (possibly compressed) name into `out` as "label.label" (labels joined by dots, no trailing dot). Returns the
 * offset after it, or 0. */
static size_t rname(const uint8_t *p, size_t len, size_t off, char *out, size_t cap)
{
	size_t o = 0, next = 0;
	int jumps = 0;
	out[0] = 0;
	for (;;) {
		if (off >= len)
			return 0;
		unsigned c = p[off];
		if ((c & 0xc0) == 0xc0) {
			if (off + 1 >= len || ++jumps > 8)
				return 0;
			if (!next)
				next = off + 2;
			off = ((c & 0x3f) << 8) | p[off + 1];
			continue;
		}
		if (c & 0xc0)
			return 0;
		off++;
		if (c == 0)
			break;
		if (off + c > len || o + c + 2 > cap)
			return 0;
		if (o)
			out[o++] = '.';
		memcpy(out + o, p + off, c);
		o += c;
		out[o] = 0;
		off += c;
	}
	return next ? next : off;
}

bool mdns_query_matches(const uint8_t *p, size_t len, const struct mdns_svc *s)
{
	if (len < 12 || (p[2] & 0x80))
		return false; /* too short, or a response */
	unsigned qd = (p[4] << 8) | p[5];
	char inst[160], host[100], name[260];
	snprintf(inst, sizeof inst, "%s." MDNS_SERVICE, s->instance);
	host_fqdn(s, host, sizeof host);
	size_t off = 12;
	for (unsigned i = 0; i < qd && i < 16; i++) {
		off = rname(p, len, off, name, sizeof name);
		if (!off || off + 4 > len)
			return false;
		unsigned type = (p[off] << 8) | p[off + 1];
		off += 4;
		if (!strcasecmp(name, MDNS_SERVICE) && (type == T_PTR || type == T_ANY))
			return true;
		if (!strcasecmp(name, inst) && (type == T_SRV || type == T_TXT || type == T_ANY))
			return true;
		if (!strcasecmp(name, host) && (type == T_A || type == T_ANY))
			return true;
	}
	return false;
}

/* ---- the responder ---- */

#define MAX_IF 8
struct ifc {
	int index;
	uint32_t addr_be;
	bool joined;
};

struct mdns {
	struct mdns_svc svc;
	int fd;
	int stop_pipe[2];
	pthread_t th;
	struct ifc ifs[MAX_IF];
	int nifs;
};

static void scan_ifaces(struct mdns *m)
{
	struct ifaddrs *all, *a;
	if (getifaddrs(&all))
		return;
	for (a = all; a; a = a->ifa_next) {
		if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET)
			continue;
		if (!(a->ifa_flags & IFF_UP) || !(a->ifa_flags & IFF_MULTICAST) || (a->ifa_flags & IFF_LOOPBACK))
			continue;
		int idx = (int)if_nametoindex(a->ifa_name);
		uint32_t addr = ((struct sockaddr_in *)a->ifa_addr)->sin_addr.s_addr;
		struct ifc *f = NULL;
		for (int i = 0; i < m->nifs; i++)
			if (m->ifs[i].index == idx) {
				f = &m->ifs[i];
				break;
			}
		if (!f) {
			if (m->nifs == MAX_IF)
				continue;
			f = &m->ifs[m->nifs++];
			memset(f, 0, sizeof *f);
			f->index = idx;
		}
		f->addr_be = addr;
		if (!f->joined) {
			struct ip_mreqn mr = {.imr_multiaddr.s_addr = inet_addr("224.0.0.251"),
					      .imr_address.s_addr = addr,
					      .imr_ifindex = idx};
			f->joined = setsockopt(m->fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr, sizeof mr) == 0;
		}
	}
	freeifaddrs(all);
}

static void send_on(struct mdns *m, const struct ifc *f, uint32_t ttl)
{
	uint8_t buf[900];
	size_t n = mdns_build_response(buf, sizeof buf, &m->svc, f->addr_be, ttl);
	if (!n)
		return;
	struct ip_mreqn mr = {.imr_address.s_addr = f->addr_be, .imr_ifindex = f->index};
	setsockopt(m->fd, IPPROTO_IP, IP_MULTICAST_IF, &mr, sizeof mr);
	struct sockaddr_in to = {
		.sin_family = AF_INET, .sin_port = htons(5353), .sin_addr.s_addr = inet_addr("224.0.0.251")};
	sendto(m->fd, buf, n, MSG_NOSIGNAL, (struct sockaddr *)&to, sizeof to);
}

static void announce_all(struct mdns *m, uint32_t ttl)
{
	for (int i = 0; i < m->nifs; i++)
		if (m->ifs[i].joined)
			send_on(m, &m->ifs[i], ttl);
}

static void *mdns_thread(void *arg)
{
	struct mdns *m = arg;
	uint8_t pkt[1500];
	int ticks = 0;
	scan_ifaces(m);
	announce_all(m, 120);
	for (;;) {
		struct pollfd pf[2] = {{.fd = m->fd, .events = POLLIN}, {.fd = m->stop_pipe[0], .events = POLLIN}};
		int r = poll(pf, 2, 5000);
		if (r > 0 && (pf[1].revents & POLLIN))
			break;
		if (r > 0 && (pf[0].revents & POLLIN)) {
			char cbuf[CMSG_SPACE(sizeof(struct in_pktinfo))];
			struct iovec iov = {pkt, sizeof pkt};
			struct sockaddr_in from;
			struct msghdr mh = {.msg_name = &from,
					    .msg_namelen = sizeof from,
					    .msg_iov = &iov,
					    .msg_iovlen = 1,
					    .msg_control = cbuf,
					    .msg_controllen = sizeof cbuf};
			ssize_t n = recvmsg(m->fd, &mh, 0);
			if (n > 0 && mdns_query_matches(pkt, (size_t)n, &m->svc)) {
				int idx = 0;
				for (struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c))
					if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO)
						idx = ((struct in_pktinfo *)CMSG_DATA(c))->ipi_ifindex;
				bool sent = false; /* a query we looped back to ourselves reports the loopback
						      interface: then answer on all */
				for (int i = 0; i < m->nifs; i++)
					if (m->ifs[i].joined && m->ifs[i].index == idx) {
						send_on(m, &m->ifs[i], 120);
						sent = true;
					}
				if (!sent)
					announce_all(m, 120);
			}
		}
		if (r == 0 && ++ticks >= 12) {
			ticks = 0;
			announce_all(m, 120);
		} /* every minute */
		if (r == 0)
			scan_ifaces(m); /* a network that came up since */
	}
	announce_all(m, 0);
	return NULL;
}

int mdns_start(const struct mdns_svc *s, struct mdns **out)
{
	struct mdns *m = calloc(1, sizeof *m);
	if (!m)
		return -ENOMEM;
	m->svc = *s;
	m->fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (m->fd < 0) {
		int e = -errno;
		free(m);
		return e;
	}
	int one = 1, ttl = 255;
	setsockopt(m->fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	setsockopt(m->fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
	setsockopt(m->fd, IPPROTO_IP, IP_PKTINFO, &one, sizeof one);
	setsockopt(m->fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
	struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(5353), .sin_addr.s_addr = htonl(INADDR_ANY)};
	if (bind(m->fd, (struct sockaddr *)&a, sizeof a)) {
		int e = -errno;
		close(m->fd);
		free(m);
		return e;
	}
	if (pipe2(m->stop_pipe, O_CLOEXEC)) {
		int e = -errno;
		close(m->fd);
		free(m);
		return e;
	}
	if (pthread_create(&m->th, NULL, mdns_thread, m)) {
		close(m->fd);
		close(m->stop_pipe[0]);
		close(m->stop_pipe[1]);
		free(m);
		return -EAGAIN;
	}
	*out = m;
	return 0;
}

void mdns_stop(struct mdns *m)
{
	if (!m)
		return;
	(void)!write(m->stop_pipe[1], "x", 1);
	pthread_join(m->th, NULL);
	close(m->fd);
	close(m->stop_pipe[0]);
	close(m->stop_pipe[1]);
	free(m);
}

/* ---- finding devices ---- */

size_t mdns_build_query(uint8_t *buf, size_t cap, const char *service)
{
	struct wr w = {buf, cap, 0, false};
	w16(&w, 0); /* id */
	w16(&w, 0); /* flags: a query */
	w16(&w, 1); /* one question */
	w16(&w, 0);
	w16(&w, 0);
	w16(&w, 0);
	wname(&w, NULL, service);
	w16(&w, T_PTR);
	w16(&w, CLASS_IN);
	return w.over ? 0 : w.n;
}

struct rr {
	char name[260];
	unsigned type;
	uint32_t ttl;
	size_t rdoff, rdlen;
};

#define MAX_RR 48

static unsigned be16(const uint8_t *p)
{
	return (unsigned)(p[0] << 8) | p[1];
}

/* Reads the question and the resource records of a response into `rrs`. Returns how many, or -1. */
static int read_records(const uint8_t *p, size_t len, struct rr *rrs)
{
	if (len < 12 || !(p[2] & 0x80))
		return -1; /* too short, or not a response */
	unsigned qd = be16(p + 4), total = be16(p + 6) + be16(p + 8) + be16(p + 10);
	size_t off = 12;
	char nm[260];
	for (unsigned i = 0; i < qd && i < 16; i++) {
		off = rname(p, len, off, nm, sizeof nm);
		if (!off || off + 4 > len)
			return -1;
		off += 4;
	}
	int n = 0;
	for (unsigned i = 0; i < total && i < 128; i++) {
		off = rname(p, len, off, nm, sizeof nm);
		if (!off || off + 10 > len)
			break;
		unsigned type = be16(p + off), rdlen = be16(p + off + 8);
		uint32_t ttl = ((uint32_t)p[off + 4] << 24) | ((uint32_t)p[off + 5] << 16) |
			       ((uint32_t)p[off + 6] << 8) | p[off + 7];
		size_t rd = off + 10;
		if (rd + rdlen > len)
			break;
		if (n < MAX_RR) {
			snprintf(rrs[n].name, sizeof rrs[n].name, "%s", nm);
			rrs[n].type = type;
			rrs[n].ttl = ttl;
			rrs[n].rdoff = rd;
			rrs[n].rdlen = rdlen;
			n++;
		}
		off = rd + rdlen;
	}
	return n;
}

int mdns_parse_found(const uint8_t *p, size_t len, const char *service, struct mdns_found *out, bool *gone,
		     uint32_t *ttl, int max)
{
	struct rr rrs[MAX_RR];
	int n = read_records(p, len, rrs), found = 0;
	if (n <= 0)
		return 0;
	char suffix[100];
	snprintf(suffix, sizeof suffix, ".%s", service);
	for (int i = 0; i < n && found < max; i++) {
		if (rrs[i].type != T_PTR || strcasecmp(rrs[i].name, service))
			continue;
		char inst[260];
		if (!rname(p, len, rrs[i].rdoff, inst, sizeof inst))
			continue;
		struct mdns_found *f = &out[found];
		memset(f, 0, sizeof *f);
		gone[found] = rrs[i].ttl == 0;
		ttl[found] = rrs[i].ttl;
		size_t il = strlen(inst), sl = strlen(suffix);
		snprintf(f->instance, sizeof f->instance, "%.*s",
			 (int)(il > sl && !strcasecmp(inst + il - sl, suffix) ? il - sl : il), inst);
		char target[160] = "";
		for (int j = 0; j < n; j++) {
			if (strcasecmp(rrs[j].name, inst))
				continue;
			if (rrs[j].type == T_SRV && rrs[j].rdlen >= 7) { /* priority, weight, port, target */
				f->port = (uint16_t)be16(p + rrs[j].rdoff + 4);
				rname(p, len, rrs[j].rdoff + 6, target, sizeof target);
			} else if (rrs[j].type == T_TXT) {
				for (size_t o = rrs[j].rdoff; o < rrs[j].rdoff + rrs[j].rdlen;) {
					size_t l = p[o++];
					if (o + l > rrs[j].rdoff + rrs[j].rdlen)
						break;
					if (l > 3 && !strncmp((const char *)p + o, "fp=", 3))
						snprintf(f->fp, sizeof f->fp, "%.*s", (int)(l - 3),
							 (const char *)p + o + 3);
					o += l;
				}
			}
		}
		for (int j = 0; j < n && target[0]; j++)
			if (rrs[j].type == T_A && rrs[j].rdlen == 4 && !strcasecmp(rrs[j].name, target))
				memcpy(&f->ipv4_be, p + rrs[j].rdoff, 4);
		if (gone[found] || (f->port && f->ipv4_be))
			found++; /* one that left needs no address; a live one must have both */
	}
	return found;
}

/* The browser: a thread that asks every few seconds and keeps a short list. */
#define MAX_FOUND 16

struct browse_entry {
	struct mdns_found f;
	uint64_t expires_us;
};

struct mdns_browser {
	struct mdns m; /* the socket and the interfaces (the responder's code is reused to join the groups) */
	char service[64];
	pthread_mutex_t mu;
	struct browse_entry list[MAX_FOUND];
};

static uint64_t now_us(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000ull + (uint64_t)t.tv_nsec / 1000;
}

static void browse_update(struct mdns_browser *b, const struct mdns_found *f, bool gone, uint32_t ttl)
{
	pthread_mutex_lock(&b->mu);
	int slot = -1, free_slot = -1;
	for (int i = 0; i < MAX_FOUND; i++) {
		if (b->list[i].expires_us && !strcmp(b->list[i].f.instance, f->instance))
			slot = i;
		if (!b->list[i].expires_us && free_slot < 0)
			free_slot = i;
	}
	if (gone) {
		if (slot >= 0)
			b->list[slot].expires_us = 0;
	} else if (slot >= 0 || free_slot >= 0) {
		struct browse_entry *e = &b->list[slot >= 0 ? slot : free_slot];
		e->f = *f;
		e->expires_us = now_us() + (uint64_t)(ttl > 300 ? 300 : ttl ? ttl : 1) * 1000000ull;
	}
	pthread_mutex_unlock(&b->mu);
}

static void *browse_thread(void *arg)
{
	struct mdns_browser *b = arg;
	struct mdns *m = &b->m;
	uint8_t pkt[1500], q[300];
	size_t qn = mdns_build_query(q, sizeof q, b->service);
	uint64_t next_query = 0;
	int queries = 0;
	scan_ifaces(m);
	for (;;) {
		struct pollfd pf[2] = {{.fd = m->fd, .events = POLLIN}, {.fd = m->stop_pipe[0], .events = POLLIN}};
		int r = poll(pf, 2, 500);
		if (r > 0 && (pf[1].revents & POLLIN))
			break;
		if (r > 0 && (pf[0].revents & POLLIN)) {
			ssize_t n = recv(m->fd, pkt, sizeof pkt, 0);
			struct mdns_found got[4];
			bool gone[4];
			uint32_t ttl[4];
			int k = n > 0 ? mdns_parse_found(pkt, (size_t)n, b->service, got, gone, ttl, 4) : 0;
			for (int i = 0; i < k; i++)
				browse_update(b, &got[i], gone[i], ttl[i]);
		}
		uint64_t now = now_us();
		if (now >= next_query) { /* every 3 s at first, so a device that has just appeared is found quickly,
					    then every 30 s */
			next_query = now + (queries++ < 8 ? 3000000ull : 30000000ull);
			scan_ifaces(m);
			for (int i = 0; i < m->nifs; i++) {
				if (!m->ifs[i].joined)
					continue;
				struct ip_mreqn mr = {.imr_address.s_addr = m->ifs[i].addr_be,
						      .imr_ifindex = m->ifs[i].index};
				setsockopt(m->fd, IPPROTO_IP, IP_MULTICAST_IF, &mr, sizeof mr);
				struct sockaddr_in to = {.sin_family = AF_INET,
							 .sin_port = htons(5353),
							 .sin_addr.s_addr = inet_addr("224.0.0.251")};
				if (qn)
					sendto(m->fd, q, qn, MSG_NOSIGNAL, (struct sockaddr *)&to, sizeof to);
			}
		}
	}
	return NULL;
}

int mdns_browse_start(const char *service, struct mdns_browser **out)
{
	struct mdns_browser *b = calloc(1, sizeof *b);
	if (!b)
		return -ENOMEM;
	snprintf(b->service, sizeof b->service, "%s", service);
	pthread_mutex_init(&b->mu, NULL);
	struct mdns *m = &b->m;
	m->fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (m->fd < 0) {
		int e = -errno;
		free(b);
		return e;
	}
	int one = 1, ttl = 255;
	setsockopt(m->fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	setsockopt(m->fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
	setsockopt(m->fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
	struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(5353), .sin_addr.s_addr = htonl(INADDR_ANY)};
	if (bind(m->fd, (struct sockaddr *)&a, sizeof a) || pipe2(m->stop_pipe, O_CLOEXEC)) {
		int e = -errno;
		close(m->fd);
		free(b);
		return e;
	}
	if (pthread_create(&m->th, NULL, browse_thread, b)) {
		close(m->fd);
		close(m->stop_pipe[0]);
		close(m->stop_pipe[1]);
		free(b);
		return -EAGAIN;
	}
	*out = b;
	return 0;
}

int mdns_browse_list(struct mdns_browser *b, struct mdns_found *out, int max)
{
	int n = 0;
	uint64_t now = now_us();
	pthread_mutex_lock(&b->mu);
	for (int i = 0; i < MAX_FOUND && n < max; i++) {
		if (b->list[i].expires_us && b->list[i].expires_us < now)
			b->list[i].expires_us = 0;
		if (b->list[i].expires_us)
			out[n++] = b->list[i].f;
	}
	pthread_mutex_unlock(&b->mu);
	return n;
}

void mdns_browse_stop(struct mdns_browser *b)
{
	if (!b)
		return;
	(void)!write(b->m.stop_pipe[1], "x", 1);
	pthread_join(b->m.th, NULL);
	close(b->m.fd);
	close(b->m.stop_pipe[0]);
	close(b->m.stop_pipe[1]);
	pthread_mutex_destroy(&b->mu);
	free(b);
}
