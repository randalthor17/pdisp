/* Small POSIX networking helpers shared by the daemon and the test client: monotonic time, TCP and UDP sockets, and a
 * blocking-with-timeout reader/writer for the framed control channel (docs/protocol.md section 2). */
#ifndef PDISP_NET_H
#define PDISP_NET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/types.h>

#include "secure.h"

uint64_t net_now_us(void); /* CLOCK_MONOTONIC in microseconds */

/* Sockets work over IPv4 and IPv6. Listening and bound sockets are dual-stack IPv6 sockets (IPV6_V6ONLY off), so they
 * take both families, and fall back to IPv4 alone where the system has no IPv6. Connecting tries every address the name
 * resolves to, in the resolver's order. */

/* Returns a listening TCP socket on `port` (all interfaces), or a negative errno. */
int net_tcp_listen(unsigned port);
/* Connects to host:port, or returns a negative errno. `host` is a name, an IPv4 address or an IPv6 address (a
 * link-local one with its zone, "fe80::1%wlan0"). */
int net_tcp_connect(const char *host, unsigned port);
/* Same, but ends with -ECANCELED when cancelled(user) turns true and -ETIMEDOUT after timeout_ms (checked every 100
 * ms). The time is shared out between the addresses still to try, so one that does not answer cannot use it all. */
int net_tcp_connect_cancellable(const char *host, unsigned port, int timeout_ms, bool (*cancelled)(void *), void *user);
/* A UDP socket bound to `port` (0 = any), non-blocking. */
int net_udp_bind(unsigned port);
/* Sets TCP_NODELAY, or the low-latency TOS (DSCP AF41-ish) on a UDP socket. Failures are ignored. */
void net_tune_tcp(int fd);
void net_tune_udp(int fd);

/* A peer's address, of either family. */
struct net_addr {
	struct sockaddr_storage sa;
	socklen_t len; /* 0: no address */
};
/* The peer of the connected stream socket `tcp_fd`, with its port replaced by `udp_port`, written in the family of the
 * datagram socket `udp_fd`: an IPv4 peer becomes an IPv4-mapped IPv6 address for a dual-stack socket, and an
 * IPv4-mapped peer a plain IPv4 address for an IPv4 socket. This is where a session's datagrams go. Returns 0 or a
 * negative errno (-EAFNOSUPPORT: an IPv6 peer and an IPv4-only datagram socket). */
int net_addr_peer_for_udp(int tcp_fd, unsigned udp_port, int udp_fd, struct net_addr *out);
/* Same address and port. An IPv4 address and the same address IPv4-mapped are equal. */
bool net_addr_equal(const struct net_addr *a, const struct net_addr *b);
/* "192.0.2.1:47110" or "[2001:db8::1]:47110" (an IPv4-mapped address is written as IPv4). Returns out. */
const char *net_addr_str(const struct net_addr *a, char *out, size_t cap);
/* The largest UDP payload the path of the connected socket `fd` carries without fragmenting, from the kernel's path MTU
 * for its peer, less the IP and UDP headers; at most PROTO_MAX_UDP_PAYLOAD. 0 if it is not known (not a connected IP
 * socket, as over USB). The kernel's figure is the outgoing interface's MTU until path MTU discovery lowers it. */
unsigned net_path_udp_payload(int fd);
/* sendto() and recvfrom() with a net_addr. */
ssize_t net_sendto(int fd, const void *buf, size_t n, int flags, const struct net_addr *to);
ssize_t net_recvfrom(int fd, void *buf, size_t cap, int flags, struct net_addr *from);

/* Framed control channel over a stream socket. */
struct net_ctl {
	int fd;
	uint8_t *buf; /* bytes from the socket */
	size_t len, cap, consumed;
	int secure; /* after net_ctl_secure(): frames are encrypted on the wire */
	struct sec_ctl tx, rx;
	uint8_t *pbuf; /* decrypted frames waiting to be parsed (secure mode only) */
	size_t plen, pcap, pconsumed;
	int sec_err; /* a failed secure frame: reported once the frames decrypted before it were delivered */
};

void net_ctl_init(struct net_ctl *c, int fd);
void net_ctl_close(struct net_ctl *c);
/* Switches the channel to authenticated encryption with the keys from the handshake. Both sides do it at the same point
 * (after the last handshake message); bytes already received after it are treated as secure frames. A frame that fails
 * authentication makes net_ctl_recv() return -EBADMSG and the connection must be dropped. */
void net_ctl_secure(struct net_ctl *c, const uint8_t send_key[PC_KEY_LEN], const uint8_t recv_key[PC_KEY_LEN]);
/* Sends one message. Returns 0, or a negative errno. */
int net_ctl_send(struct net_ctl *c, uint16_t type, const uint8_t *payload, size_t len);
/* Waits up to `timeout_ms` (-1 = forever) for one message. Returns 1 with the message (valid until the next call), 0 on
 * timeout, -ECONNRESET if the peer closed, or another negative errno (-EINVAL for a malformed frame). */
int net_ctl_recv(struct net_ctl *c, uint16_t *type, const uint8_t **payload, size_t *len, int timeout_ms);

#endif
