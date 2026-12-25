/* Tests for the socket helpers: listening and connecting over IPv4 and IPv6, the datagram peer of a session in the
 * datagram socket's family, and comparing and printing addresses. The IPv6 socket cases skip on a system without IPv6
 * (fail, with PDISP_REQUIRE_IPV6 set); the address helpers are checked on hand-made addresses either way. */
#include "net.h"
#include "proto.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures;
#define CHECK(cond)                                                                                                    \
	do {                                                                                                           \
		if (!(cond)) {                                                                                         \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);                       \
			failures++;                                                                                    \
		}                                                                                                      \
	} while (0)

static struct net_addr v4(const char *ip, unsigned port)
{
	struct net_addr a;
	memset(&a, 0, sizeof a);
	struct sockaddr_in *s = (struct sockaddr_in *)&a.sa;
	s->sin_family = AF_INET;
	s->sin_port = htons((uint16_t)port);
	inet_pton(AF_INET, ip, &s->sin_addr);
	a.len = sizeof *s;
	return a;
}

static struct net_addr v6(const char *ip, unsigned port, unsigned scope)
{
	struct net_addr a;
	memset(&a, 0, sizeof a);
	struct sockaddr_in6 *s = (struct sockaddr_in6 *)&a.sa;
	s->sin6_family = AF_INET6;
	s->sin6_port = htons((uint16_t)port);
	s->sin6_scope_id = scope;
	inet_pton(AF_INET6, ip, &s->sin6_addr);
	a.len = sizeof *s;
	return a;
}

static unsigned local_port(int fd)
{
	struct sockaddr_storage ss;
	socklen_t l = sizeof ss;
	getsockname(fd, (struct sockaddr *)&ss, &l);
	return ntohs(ss.ss_family == AF_INET6 ? ((struct sockaddr_in6 *)&ss)->sin6_port
					      : ((struct sockaddr_in *)&ss)->sin_port);
}

static bool have_ipv6(void)
{
	int fd = socket(AF_INET6, SOCK_DGRAM, 0);
	if (fd < 0)
		return false;
	struct sockaddr_in6 a = {.sin6_family = AF_INET6, .sin6_addr = IN6ADDR_LOOPBACK_INIT};
	bool ok = bind(fd, (struct sockaddr *)&a, sizeof a) == 0;
	close(fd);
	return ok;
}

static void address_helpers(void)
{
	char s[80];
	struct net_addr a = v4("192.0.2.1", 47110), m = v6("::ffff:192.0.2.1", 47110, 0),
			b = v6("2001:db8::1", 47110, 0);
	CHECK(net_addr_equal(&a, &a));
	CHECK(net_addr_equal(&a, &m) && net_addr_equal(&m, &a)); /* the same IPv4 host, either way it was received */
	CHECK(!net_addr_equal(&a, &b));
	struct net_addr other_port = v4("192.0.2.1", 47111), other_host = v4("192.0.2.2", 47110);
	CHECK(!net_addr_equal(&a, &other_port) && !net_addr_equal(&a, &other_host));
	struct net_addr b2 = v6("2001:db8::1", 47110, 0), ll1 = v6("fe80::1", 5, 2), ll2 = v6("fe80::1", 5, 3);
	CHECK(net_addr_equal(&b, &b2));
	CHECK(!net_addr_equal(&ll1, &ll2)); /* the same link-local address on two interfaces is two peers */
	struct net_addr none = {.len = 0};
	CHECK(!net_addr_equal(&none, &none));

	CHECK(strcmp(net_addr_str(&a, s, sizeof s), "192.0.2.1:47110") == 0);
	CHECK(strcmp(net_addr_str(&m, s, sizeof s), "192.0.2.1:47110") == 0);
	CHECK(strcmp(net_addr_str(&b, s, sizeof s), "[2001:db8::1]:47110") == 0);
	CHECK(strcmp(net_addr_str(&none, s, sizeof s), "(none)") == 0);
}

/* A TCP connection to `host` on a fresh listener, then a datagram each way on the session's sockets. */
static void session_over(const char *host, int want_family)
{
	int lfd = net_tcp_listen(0);
	CHECK(lfd >= 0);
	if (lfd < 0)
		return;
	unsigned port = local_port(lfd);
	int cfd = net_tcp_connect(host, port);
	CHECK(cfd >= 0);
	int sfd = accept(lfd, NULL, NULL);
	CHECK(sfd >= 0);
	if (cfd < 0 || sfd < 0)
		goto out;
	struct sockaddr_storage ps;
	socklen_t pl = sizeof ps;
	getpeername(cfd, (struct sockaddr *)&ps, &pl);
	CHECK(ps.ss_family == want_family);

	/* the PC's datagram socket, and the client's, which sends to the PC's UDP port at the control peer's address */
	int pc_u = net_udp_bind(0), cl_u = net_udp_bind(0);
	CHECK(pc_u >= 0 && cl_u >= 0);
	struct net_addr to;
	CHECK(net_addr_peer_for_udp(cfd, local_port(pc_u), cl_u, &to) == 0);
	CHECK(net_sendto(cl_u, "hello", 5, 0, &to) == 5);
	struct pollfd p = {.fd = pc_u, .events = POLLIN};
	CHECK(poll(&p, 1, 2000) == 1);
	char buf[16];
	struct net_addr from;
	CHECK(net_recvfrom(pc_u, buf, sizeof buf, 0, &from) == 5 && memcmp(buf, "hello", 5) == 0);
	CHECK(from.len > 0);
	/* the PC answers to where the datagram came from, and later datagrams from there match it */
	CHECK(net_sendto(pc_u, "back", 4, 0, &from) == 4);
	p.fd = cl_u;
	CHECK(poll(&p, 1, 2000) == 1);
	struct net_addr from2;
	CHECK(net_recvfrom(cl_u, buf, sizeof buf, 0, &from2) == 4 && memcmp(buf, "back", 4) == 0);
	CHECK(net_addr_equal(&from2, &to));
	CHECK(net_sendto(cl_u, "again", 5, 0, &to) == 5);
	p.fd = pc_u;
	CHECK(poll(&p, 1, 2000) == 1);
	struct net_addr from3;
	CHECK(net_recvfrom(pc_u, buf, sizeof buf, 0, &from3) == 5 && net_addr_equal(&from3, &from));
	close(pc_u);
	close(cl_u);
out:
	if (cfd >= 0)
		close(cfd);
	if (sfd >= 0)
		close(sfd);
	close(lfd);
}

/* the UDP payload a connected socket's path carries: loopback's large MTU is capped at an Ethernet frame's payload; a
 * socket with no IP peer has none */
static void path_payload(void)
{
	int lfd = net_tcp_listen(0);
	int cfd = net_tcp_connect("127.0.0.1", local_port(lfd));
	CHECK(cfd >= 0);
	CHECK(net_path_udp_payload(cfd) == PROTO_MAX_UDP_PAYLOAD);
	close(cfd);
	close(accept(lfd, NULL, NULL));
	CHECK(net_path_udp_payload(lfd) == 0); /* listening: no peer */
	close(lfd);
	int sp[2];
	CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sp) == 0); /* what the USB multiplexer hands out */
	CHECK(net_path_udp_payload(sp[0]) == 0);
	close(sp[0]);
	close(sp[1]);
}

static bool never(void *u)
{
	(void)u;
	return false;
}
static bool always(void *u)
{
	(void)u;
	return true;
}

static void connecting(void)
{
	int lfd = net_tcp_listen(0);
	CHECK(lfd >= 0);
	unsigned port = local_port(lfd);
	int fd = net_tcp_connect_cancellable("127.0.0.1", port, 2000, never, NULL);
	CHECK(fd >= 0);
	if (fd >= 0) {
		close(fd);
		close(accept(lfd, NULL, NULL)); /* the listener's backlog is 1 */
	}
	/* "localhost" may resolve to ::1 before 127.0.0.1: every address is tried */
	fd = net_tcp_connect_cancellable("localhost", port, 2000, never, NULL);
	CHECK(fd >= 0);
	if (fd >= 0) {
		close(fd);
		close(accept(lfd, NULL, NULL)); /* the listener's backlog is 1 */
	}
	fd = net_tcp_connect("localhost", port);
	CHECK(fd >= 0);
	if (fd >= 0) {
		close(fd);
		close(accept(lfd, NULL, NULL)); /* the listener's backlog is 1 */
	}
	close(lfd);
	int r = net_tcp_connect_cancellable("127.0.0.1", port, 2000, always, NULL);
	CHECK(r == -ECANCELED || r == -ECONNREFUSED); /* refused at once, or cancelled before the answer is read */
	CHECK(net_tcp_connect("127.0.0.1", port) == -ECONNREFUSED);
	CHECK(net_tcp_connect("name.invalid", port) == -EHOSTUNREACH);
}

int main(void)
{
	address_helpers();
	session_over("127.0.0.1", AF_INET);
	connecting();
	path_payload();
	if (have_ipv6()) {
		session_over("::1", AF_INET6);
		/* an IPv4 client of a dual-stack listener: the PC sees it IPv4-mapped */
		session_over("127.0.0.1", AF_INET);
	} else if (getenv("PDISP_REQUIRE_IPV6")) { /* CI: a runner with IPv6 must run these cases, not skip them */
		fprintf(stderr, "PDISP_REQUIRE_IPV6 is set, but this system has no IPv6\n");
		failures++;
	} else {
		printf("no IPv6 on this system: the IPv6 socket cases are skipped\n");
		/* the fallback: the sockets are IPv4, and an IPv6 peer cannot be reached from one */
		int u = net_udp_bind(0);
		struct sockaddr_storage ss;
		socklen_t l = sizeof ss;
		CHECK(u >= 0 && getsockname(u, (struct sockaddr *)&ss, &l) == 0 && ss.ss_family == AF_INET);
		close(u);
	}
	if (failures)
		fprintf(stderr, "%d failure(s)\n", failures);
	return failures ? 1 : 0;
}
