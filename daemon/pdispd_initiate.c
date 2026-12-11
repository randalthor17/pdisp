/* pdispd: a pairing or a connection that the PC starts (docs/protocol.md 2.3b). A device that has discovery on
 * announces itself and listens while its app is open; the PC's user picks it in the GUI (or `pdisp pair-device`, `pdisp
 * connect-device`). The PC opens the TCP connection, so it initiates the handshake and says what it wants (INTENT); the
 * device's user answers; the video roles do not change. */
#include "pdispd.h"

/* What the PC-started connection is doing, for the control state and the log. Empty text clears it. */
static void initiate_status(struct pdispd *x, const char *fmt, ...)
{
	char text[sizeof x->root->cs.initiate];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(text, sizeof text, fmt, ap);
	va_end(ap);
	snprintf(x->root->cs.initiate, sizeof x->root->cs.initiate, "%s", text);
	if (text[0])
		LOG("%s", text);
	ctl_publish(x);
}

/* Called from the control thread: remembers the request; the loop that waits for devices does it (one connection at a
 * time). */
int op_initiate(void *user, const char *address, int purpose, char *err, size_t errcap)
{
	struct pdispd *x = user;
	char host[64];
	const char *colon = strrchr(address, ':');
	unsigned port = colon ? (unsigned)atoi(colon + 1) : 0;
	size_t hl = colon ? (size_t)(colon - address) : 0;
	if (!colon || hl == 0 || hl >= sizeof host || port == 0 || port > 65535) {
		snprintf(err, errcap, "the address must be host:port");
		return -EINVAL;
	}
	if (x->C.insecure) {
		snprintf(err, errcap, "this daemon runs without security (-I): it cannot pair or connect to a device");
		return -EINVAL;
	}
	unsigned running = 0,
		 room = x->C.max_devices ? x->C.max_devices : 1; /* devices served now, and how many may be */
	pthread_mutex_lock(&x->root->cs_mu);
	for (int i = 0; i < CTL_MAX_SESSIONS; i++)
		running += x->root->cs.sess[i].used && x->root->cs.sess[i].session;
	pthread_mutex_unlock(&x->root->cs_mu);
	if (running >= room) {
		snprintf(err, errcap,
			 room > 1 ? "this PC serves %u devices already: disconnect one first"
				  : "a device is connected: disconnect it first (one at a time)",
			 room);
		return -EBUSY;
	}
	pthread_mutex_lock(&x->root->initiate_mu);
	bool busy = x->root->initiate.pending || x->root->initiate.active;
	if (!busy) {
		memcpy(x->root->initiate.host, address, hl);
		x->root->initiate.host[hl] = 0;
		x->root->initiate.port = port;
		x->root->initiate.purpose = purpose;
		x->root->initiate.pending = true;
	}
	pthread_mutex_unlock(&x->root->initiate_mu);
	if (busy) {
		snprintf(err, errcap, "another connection is being set up");
		return -EBUSY;
	}
	return 0;
}

bool initiate_pending(struct pdispd *x)
{
	pthread_mutex_lock(&x->root->initiate_mu);
	bool p = x->root->initiate.pending;
	pthread_mutex_unlock(&x->root->initiate_mu);
	return p;
}

static bool stopped(void *user)
{
	(void)user;
	return pdispd_stop != 0;
}

/* Waits up to `ms` for a message, in slices that notice a daemon stop. Returns 1 with the message, 0 on timeout or
 * stop, -errno if the link failed. */
static int wait_msg(struct net_ctl *ctl, uint16_t *type, const uint8_t **payload, size_t *len, int ms)
{
	for (int waited = 0; waited < ms && !pdispd_stop; waited += 200) {
		int r = net_ctl_recv(ctl, type, payload, len, 200);
		if (r != 0)
			return r;
	}
	return 0;
}

static void say_reject(struct pdispd *x, const char *who, const uint8_t *payload, size_t len)
{
	struct proto_reject rj;
	if (proto_reject_decode(payload, len, &rj) == 0)
		initiate_status(x, "%s refused: %s", who, rj.text);
	else
		initiate_status(x, "%s refused", who);
}

/* Runs the request that op_initiate stored. Returns 1 when a connection is ready to be served (c holds it, with the
 * device's HELLO already read and the PC's user's consent given), 0 when it is finished or failed (c is closed). A
 * pairing is finished in here: no session, no monitor. */
int initiate_connection(struct pdispd *x, struct conn *c)
{
	char host[64];
	unsigned port;
	int purpose;
	pthread_mutex_lock(&x->root->initiate_mu);
	if (!x->root->initiate.pending) {
		pthread_mutex_unlock(&x->root->initiate_mu);
		return 0;
	}
	snprintf(host, sizeof host, "%s", x->root->initiate.host);
	port = x->root->initiate.port;
	purpose = x->root->initiate.purpose;
	x->root->initiate.pending = false;
	x->root->initiate.active = true;
	pthread_mutex_unlock(&x->root->initiate_mu);

	int ret = 0;
	initiate_status(x, "connecting to %s:%u", host, port);
	conn_init(c);
	c->cfd = net_tcp_connect_cancellable(host, port, 5000, stopped, NULL);
	if (c->cfd < 0) {
		initiate_status(x, "cannot reach %s:%u: %s", host, port, strerror(-c->cfd));
		c->cfd = -1;
		goto done;
	}
	net_tune_tcp(c->cfd);
	net_ctl_init(&c->ctl, c->cfd);
	int e = hs_initiate(&c->ctl, &x->id, x->C.name, 10000, &c->dev, &x->secudp);
	if (e) {
		initiate_status(x, "%s:%u did not complete the secure handshake: %s", host, port, strerror(-e));
		conn_close(c);
		goto done;
	}
	char fp[IDENTITY_FINGERPRINT_LEN], known[64];
	identity_fingerprint(c->dev.pub, fp);
	const char *who = c->dev.name[0] ? c->dev.name : host;
	const bool paired = keystore_find(x->ks_path, c->dev.pub, known, sizeof known) > 0;
	if (purpose == PROTO_PURPOSE_CONNECT && !paired) { /* no trust on first use, on this side either */
		initiate_status(x, "%s is not paired with this PC: pair it first", who);
		conn_close(c);
		goto done;
	}
	struct proto_intent want = {.purpose = (uint8_t)purpose};
	snprintf(want.name, sizeof want.name, "%s", x->C.name);
	uint8_t ib[128];
	int in = proto_intent_encode(&want, ib, sizeof ib);
	if (in <= 0 || net_ctl_send(&c->ctl, PROTO_CTL_INTENT, ib, (size_t)in) != 0) {
		initiate_status(x, "cannot talk to %s", who);
		conn_close(c);
		goto done;
	}
	uint16_t type;
	const uint8_t *payload;
	size_t plen;
	if (purpose == PROTO_PURPOSE_PAIR) {
		initiate_status(x, "waiting for %s to accept the pairing (the code on its screen must be %06u)", who,
				c->dev.sas);
		int r = wait_msg(&c->ctl, &type, &payload, &plen, 90000);
		if (r == 1 &&
		    type == PROTO_CTL_ACCEPT) { /* the device's user accepted: the PC's user confirms the same code */
			int a = x->C.pair_mode == PAIR_ACCEPT ? 'y'
				: x->C.pair_mode == PAIR_DENY ? 'n'
							      : ask_pc_user(x, "pair", who, fp, c->dev.sas, 90000);
			if (a == 'y') {
				int ke = keystore_add(x->ks_path, c->dev.pub, c->dev.name[0] ? c->dev.name : who);
				if (ke) {
					initiate_status(x, "cannot save the pairing: %s", strerror(-ke));
					reject(&c->ctl, 2, "this PC could not save the pairing");
				} else {
					net_ctl_send(&c->ctl, PROTO_CTL_PAIRED, NULL, 0);
					initiate_status(x, "paired with %s", who);
				}
			} else {
				reject(&c->ctl, 5, "pairing was denied on the PC");
				initiate_status(x, "the pairing with %s was not confirmed on this PC", who);
			}
		} else if (r == 1 && type == PROTO_CTL_REJECT) {
			say_reject(x, who, payload, plen);
		} else {
			initiate_status(x, "%s did not answer the pairing", who);
		}
		conn_close(c);
		goto done;
	}
	initiate_status(x, "waiting for %s to accept the connection", who);
	int r = wait_msg(&c->ctl, &type, &payload, &plen, 40000);
	if (r == 1 && type == PROTO_CTL_HELLO && proto_hello_decode(payload, plen, &c->hello) == 0) {
		c->have_hello = true;
		c->consented = true; /* the PC's user started this: no second question */
		initiate_status(x, "");
		ret = 1;
		goto done;
	}
	if (r == 1 && type == PROTO_CTL_REJECT)
		say_reject(x, who, payload, plen);
	else
		initiate_status(x, "%s did not answer the connection", who);
	conn_close(c);
done:
	pthread_mutex_lock(&x->root->initiate_mu);
	x->root->initiate.active = false;
	pthread_mutex_unlock(&x->root->initiate_mu);
	return ret;
}

struct nearby_ctx {
	const char *fp;
	bool paired;
};

static void match_fp(const struct keystore_entry *e, void *user)
{
	struct nearby_ctx *c = user;
	char fp[IDENTITY_FINGERPRINT_LEN];
	identity_fingerprint(e->pub, fp);
	if (!strcmp(fp, c->fp))
		c->paired = true;
}

/* The devices that announced themselves, for the GUI and `pdisp nearby`: name, address (host:port), key fingerprint and
 * whether this PC has paired it. */
int op_nearby(void *user, struct jw *w)
{
	struct pdispd *x = user;
	struct mdns_found list[16];
	int n = 0;
	pthread_mutex_lock(&x->root->initiate_mu); /* also guards the browser pointer against discovery_apply */
	if (x->root->browser)
		n = mdns_browse_list(x->root->browser, list, 16);
	pthread_mutex_unlock(&x->root->initiate_mu);
	jw_arr_begin(w, "nearby");
	for (int i = 0; i < n; i++) {
		char addr[48];
		struct in_addr ia = {.s_addr = list[i].ipv4_be};
		snprintf(addr, sizeof addr, "%s:%u", inet_ntoa(ia), list[i].port);
		struct nearby_ctx ctx = {.fp = list[i].fp, .paired = false};
		if (list[i].fp[0] && x->ks_path[0])
			keystore_list(x->ks_path, match_fp, &ctx);
		jw_obj_begin(w);
		jw_str(w, "name", list[i].instance);
		jw_str(w, "address", addr);
		jw_str(w, "fingerprint", list[i].fp);
		jw_bool(w, "paired", ctx.paired);
		jw_obj_end(w);
	}
	jw_arr_end(w);
	return 0;
}
