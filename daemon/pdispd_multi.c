/* pdispd: sessions in threads (-D N). The main thread accepts the connections (TCP, the cable) and does the secure
 * handshake; every device then gets a thread of its own that works on a copy of the daemon's context (`root` points
 * back at the shared part). A device that was lost leaves its monitor in its thread for the grace period, and the
 * main thread hands the connection of the same device to that thread when it comes back. */
#include "pdispd.h"

#include <sched.h>

void multi_each(struct pdispd *root, void (*fn)(struct pdispd *s, void *arg), void *arg)
{
	pthread_mutex_lock(&root->reg_mu);
	for (int i = 0; i < CTL_MAX_SESSIONS; i++)
		if (root->reg[i])
			fn(root->reg[i], arg);
	pthread_mutex_unlock(&root->reg_mu);
}

static void nap_100ms(void)
{
	struct timespec ts = {0, 100000000};
	nanosleep(&ts, NULL);
}

struct start {
	struct pdispd *x;
	struct conn c;
	double run_secs;
};

/* Waits for the lost device (or gives up). 1: its connection came back (in *c); 0: the wait is over. */
static int wait_return(struct pdispd *x, struct conn *c, uint64_t deadline_us)
{
	for (;;) {
		if (pdispd_stop)
			return 0;
		if (atomic_exchange(&x->disconnect_req, 0)) {
			LOG("a client removed the waiting monitor");
			return 0;
		}
		if (atomic_load(&x->abandon)) {
			LOG("the waiting monitor makes room for another device");
			return 0;
		}
		if (net_now_us() >= deadline_us) {
			LOG("the phone did not come back within %u s", x->C.grace_secs);
			return 0;
		}
		struct pollfd p = {.fd = x->D.vd ? vdisplay_event_fd(x->D.vd) : -1, .events = POLLIN};
		poll(&p, 1, 100);
		service_display(x);
		pthread_mutex_lock(&x->mb->mu);
		if (x->mb->full) {
			*c = x->mb->c;
			x->usb_conn = x->mb->usb;
			x->secudp = x->mb->secudp;
			x->mb->full = false;
			pthread_mutex_unlock(&x->mb->mu);
			return 1;
		}
		pthread_mutex_unlock(&x->mb->mu);
	}
}

/* The datagrams of every network session arrive on one socket: this thread reads them and gives each to the session
 * whose id is in the (clear) header, through that session's socketpair, with the sender's address in front. */
static void *router_main(void *arg)
{
	struct pdispd *root = arg;
	uint8_t b[sizeof(struct sockaddr_in) + 2400];
	while (!atomic_load(&root->router_stop)) {
		struct pollfd p = {.fd = root->shared_ufd, .events = POLLIN};
		if (poll(&p, 1, 200) <= 0)
			continue;
		for (;;) {
			struct sockaddr_in from;
			socklen_t fl = sizeof from;
			ssize_t n = recvfrom(root->shared_ufd, b + sizeof from, sizeof b - sizeof from, 0,
					     (struct sockaddr *)&from, &fl);
			if (n < 0)
				break;
			struct proto_pkt_hdr h;
			if (n < PROTO_PKT_HDR_SIZE || proto_pkt_hdr_read(b + sizeof from, (size_t)n, &h) != 0)
				continue;
			memcpy(b, &from, sizeof from);
			pthread_mutex_lock(&root->reg_mu);
			for (int i = 0; i < CTL_MAX_SESSIONS; i++) {
				struct pdispd *s = root->reg[i];
				if (s && s->route_fd >= 0 && atomic_load(&s->route_id) == h.session_id) {
					(void)!send(s->route_fd, b, sizeof from + (size_t)n,
						    MSG_DONTWAIT | MSG_NOSIGNAL);
					break;
				}
			}
			pthread_mutex_unlock(&root->reg_mu);
		}
	}
	return NULL;
}

static void *session_main(void *arg)
{
	struct start *st = arg;
	struct pdispd *x = st->x;
	snprintf(pdispd_log_tag, sizeof pdispd_log_tag, "#%d", x->slot + 1);
	struct conn c = st->c;
	double run_secs = st->run_secs;
	free(st);
	uint64_t deadline = 0;
	for (;;) {
		enum end_reason end = serve(x, &c, run_secs);
		if (end != END_PAIRED)
			atomic_store(&x->root->served, 1);
		atomic_store(&x->route_id, 0);
		ctl_session_end(x);
		bool was_usb = x->usb_conn;
		conn_close(&c); /* the cable is free only after this */
		if (was_usb)
			atomic_fetch_sub(&x->root->usb_sessions, 1);
		if (end == END_FATAL && x->exit_code)
			x->root->exit_code = x->exit_code;
		bool keep = x->D.vd && !pdispd_stop && !x->C.once && run_secs == 0;
		if (end == END_LINK && keep && x->C.grace_secs) {
			deadline = net_now_us() + (uint64_t)x->C.grace_secs * 1000000;
			LOG("lost the phone: keeping the virtual output for %u s in case it comes back",
			    x->C.grace_secs);
		} else if (!((end == END_REJECTED || end == END_PAIRED) && keep && deadline)) {
			break; /* on purpose, its screen locked, stopped or failed: the monitor goes now */
		}
		x->grace_active = true;
		ctl_publish(x);
		atomic_store(&x->in_grace, 1);
		int back = wait_return(x, &c, deadline);
		atomic_store(&x->in_grace, 0);
		x->grace_active = false;
		if (!back)
			break;
	}
	teardown_output(x);
	ctl_publish(x);
	pthread_mutex_lock(&x->root->reg_mu);
	x->root->reg[x->slot] = NULL;
	pthread_mutex_unlock(&x->root->reg_mu);
	if (x->route_fd >= 0)
		close(x->route_fd); /* the router no longer reaches them */
	if (x->sess_fd >= 0)
		close(x->sess_fd);
	pthread_mutex_destroy(&x->mb->mu);
	free(x->mb);
	free(x);
	return NULL;
}

static int sessions_running(struct pdispd *root)
{
	int n = 0;
	pthread_mutex_lock(&root->reg_mu);
	for (int i = 0; i < CTL_MAX_SESSIONS; i++)
		n += root->reg[i] != NULL;
	pthread_mutex_unlock(&root->reg_mu);
	return n;
}

/* A session in its grace period that holds the same device's monitor, or NULL. The caller holds reg_mu. */
static struct pdispd *find_returning(struct pdispd *root, const struct conn *c)
{
	if (root->C.insecure)
		return NULL;
	for (int i = 0; i < CTL_MAX_SESSIONS; i++) {
		struct pdispd *s = root->reg[i];
		if (s && atomic_load(&s->in_grace) && s->have_dev_pub && !memcmp(s->dev_pub, c->dev.pub, PC_DH_LEN))
			return s;
	}
	return NULL;
}

/* Gives the connection to a session: the one waiting for this device, or a new one in a free slot. 0 or -EBUSY. */
static int dispatch(struct pdispd *root, struct conn *c, double run_secs)
{
	for (int attempt = 0; attempt < 30; attempt++) {
		pthread_mutex_lock(&root->reg_mu);
		struct pdispd *back = find_returning(root, c);
		if (back) {
			pthread_mutex_lock(&back->mb->mu);
			back->mb->c = *c;
			back->mb->usb = root->usb_conn;
			back->mb->secudp = root->secudp; /* the keys of the handshake just done */
			back->mb->full = true;
			pthread_mutex_unlock(&back->mb->mu);
			if (root->usb_conn)
				atomic_fetch_add(&root->usb_sessions, 1);
			pthread_mutex_unlock(&root->reg_mu);
			return 0;
		}
		int free_slot = -1, running = 0;
		struct pdispd *waiting = NULL;
		for (int i = 0; i < CTL_MAX_SESSIONS; i++) {
			if (root->reg[i]) {
				running++;
				if (atomic_load(&root->reg[i]->in_grace) && !waiting)
					waiting = root->reg[i];
			} else if (free_slot < 0) {
				free_slot = i;
			}
		}
		if (free_slot >= 0 && (unsigned)running < root->C.max_devices) {
			struct pdispd *s = malloc(sizeof *s);
			struct start *st = malloc(sizeof *st);
			if (!s || !st) {
				free(s);
				free(st);
				pthread_mutex_unlock(&root->reg_mu);
				return -ENOMEM;
			}
			memcpy(s, root, sizeof *s); /* the settings as they are now */
			memset(&s->D, 0, sizeof s->D);
			s->brightness = __atomic_load_n(&root->brightness, __ATOMIC_RELAXED);
			s->brightness_sent = -1;
			s->touchdev = NULL;
			s->pendev = NULL;
			s->lfd = -1; /* a session never accepts */
			s->slot = free_slot;
			s->root = root;
			s->grace_active = false;
			atomic_store(&s->disconnect_req, 0);
			atomic_store(&s->forget_notify, 0);
			atomic_store(&s->in_grace, 0);
			atomic_store(&s->abandon, 0);
			s->have_dev_pub = false;
			s->route_fd = s->sess_fd = -1;
			atomic_store(&s->route_id, 0);
			if (root->shared_ufd >= 0) {
				int sv[2];
				if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, sv) == 0) {
					s->route_fd = sv[0];
					s->sess_fd = sv[1];
				}
			}
			s->mb = calloc(1, sizeof *s->mb);
			if (!s->mb) {
				if (s->route_fd >= 0) {
					close(s->route_fd);
					close(s->sess_fd);
				}
				free(s);
				free(st);
				pthread_mutex_unlock(&root->reg_mu);
				return -ENOMEM;
			}
			pthread_mutex_init(&s->mb->mu, NULL);
			st->x = s;
			st->c = *c;
			st->run_secs = run_secs;
			root->reg[free_slot] = s;
			if (root->usb_conn)
				atomic_fetch_add(&root->usb_sessions, 1);
			pthread_t t;
			pthread_attr_t at;
			pthread_attr_init(&at);
			pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
			int e = pthread_create(&t, &at, session_main, st);
			pthread_attr_destroy(&at);
			if (e) {
				root->reg[free_slot] = NULL;
				if (root->usb_conn)
					atomic_fetch_sub(&root->usb_sessions, 1);
				if (s->route_fd >= 0) {
					close(s->route_fd);
					close(s->sess_fd);
				}
				pthread_mutex_destroy(&s->mb->mu);
				free(s->mb);
				free(s);
				free(st);
				pthread_mutex_unlock(&root->reg_mu);
				return -e;
			}
			pthread_mutex_unlock(&root->reg_mu);
			return 0;
		}
		if (waiting)
			atomic_store(&waiting->abandon, 1); /* a monitor waiting for a lost device makes room */
		pthread_mutex_unlock(&root->reg_mu);
		if (!waiting)
			return -EBUSY;
		nap_100ms();
	}
	return -EBUSY;
}

int run_multi(struct pdispd *x, double run_secs)
{
	bool single = x->C.once || run_secs > 0;
	ctl_set_usb_state(x, "waiting");
	LOG("serving up to %u devices at once", x->C.max_devices);
	int exit_code = 0;
	pthread_t router;
	bool have_router = false;
	if (x->lfd >= 0) { /* the network sessions share the one datagram socket of the port */
		x->shared_ufd = net_udp_bind(x->C.port);
		if (x->shared_ufd < 0) {
			fprintf(stderr, "cannot bind UDP port %u: %s\n", x->C.port, strerror(-x->shared_ufd));
			x->shared_ufd = -1;
			return 1;
		}
		have_router = pthread_create(&router, NULL, router_main, x) == 0;
	}
	for (;;) {
		struct conn c;
		int r = acquire_peer(x, &c, 0);
		if (r == -ECANCELED)
			break;
		if (r == -ECONNABORTED)
			continue;		   /* a Disconnect meant for the sessions */
		if (r == -EBUSY || r == -ENODEV) { /* the cable is still being let go by a session, or went away */
			nap_100ms();
			continue;
		}
		if (r) {
			exit_code = 1;
			break;
		}
		int e = dispatch(x, &c, run_secs);
		if (e) {
			LOG("cannot serve another device (%s)", e == -EBUSY ? "all slots are in use" : strerror(-e));
			reject(&c.ctl, 3, "this PC is already serving as many devices as it may");
			shutdown(c.cfd, SHUT_WR);
			conn_close(&c);
			continue;
		}
		if (single) {
			while (sessions_running(x) && !pdispd_stop)
				nap_100ms();
			if (x->C.once || atomic_load(&x->served) || pdispd_stop)
				break; /* a pairing alone is not the session -S waits for */
		}
	}
	for (int i = 0; i < 100 && sessions_running(x); i++) /* they end on the stop flag */
		nap_100ms();
	atomic_store(&x->router_stop, 1);
	if (have_router)
		pthread_join(router, NULL);
	if (x->shared_ufd >= 0)
		close(x->shared_ufd);
	x->shared_ufd = -1;
	return x->exit_code ? x->exit_code : exit_code;
}
