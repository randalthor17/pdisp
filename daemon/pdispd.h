/* The daemon's internal interface: its state (struct pdispd) and the functions its modules share. Not a public API;
 * pdispd.c holds main, the others the parts named in their first comment (docs/lifecycle.md). */
#ifndef PDISPD_H
#define PDISPD_H

#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <strings.h>
#include <stdatomic.h>
#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <sys/wait.h>
#include <time.h>

#include "codecs.h"
#include "codedsize.h"
#include "control.h"
#include "mdns.h"
#include "ratestep.h"
#include "edid.h"
#include "encoder.h"
#include "handshake.h"
#include "identity.h"
#include "inputseq.h"
#include "net.h"
#include "proto.h"
#include "touch.h"
#include "usblink.h"
#include "usbmux.h"
#include "vdisplay.h"
#include "video.h"
#include "vsend.h"

extern volatile sig_atomic_t pdispd_stop; /* set by SIGINT and SIGTERM */
extern uint64_t pdispd_t_start;		  /* the log's time origin */

/* One log line, written in one piece (sessions run in threads). A session thread's lines carry its tag ("#2 SM-X510").
 */
extern __thread char pdispd_log_tag[48];
void pdispd_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define LOG(...) pdispd_log(__VA_ARGS__)

/* ---- configuration from the command line */

struct config {
	unsigned port, max_hz_mhz, bitrate, max_bitrate, force_w, force_h, force_mhz;
	const char *name, *serial_text, *render_node;
	uint32_t serial;
	int card;
	const char *config_dir; /* identity and authorized_keys live here (default ~/.config/pdisp) */
	int connect_mode; /* what to do when a paired device asks to start a session (PAIR_ASK: the user is asked every
			     time) */
	int pair_mode;	  /* what to do with a device that is not in authorized_keys */
	const char *pair_cmd;	  /* -A: command that asks the user (no terminal under systemd); see ask_command */
	const char *control_path; /* -C: the control socket (default $XDG_RUNTIME_DIR/pdisp/control.sock; "none" turns
				     it off) */
	bool insecure;		  /* development only: no handshake, no encryption (the M4 behaviour) */
	bool no_touch;		  /* do not create a touchscreen for the phone */
	bool no_mdns;		  /* do not announce this PC on the local network */
	const char *touch_hook;	  /* a command run when the touchscreen exists, to bind it to the virtual output
				     (docs/touch.md) */
	unsigned grace_secs;  /* after a lost link, keep the virtual output this long for the phone to come back (0 =
				 tear it down at once) */
	unsigned max_devices; /* -D N: serve up to N devices at once, each in a thread of its own; 0 = the classic loop,
				 one device at a time */
	bool once;	      /* serve one session and exit instead of waiting for the next device */
	bool usb;	  /* look for a USB cable (accessory mode); without -W this replaces listening on the network */
	bool also_net;	  /* -W: with -u, listen on the network as well */
	unsigned usb_vid; /* only consider this USB vendor (0 = any) */
	unsigned codecs;  /* the video codecs a session may use (codecs.h): a set of PROTO_CODEC_*; HEVC is preferred
			     when the phone has it too */
	unsigned coded_percent; /* the encoded picture as a percentage of the virtual output, each way (codedsize.h);
				   100 = native */
	unsigned refine_frames, refine_min_qp, refine_start_qp, refine_rate_percent, refine_gap_ms,
		refine_settle_ms; /* static refinement (see x->D.refine_left); 0 frames = off */
};

/* which settings the command line gave (they win over the settings file a client may change) */
enum {
	CONF_R = 1,
	CONF_B = 2,
	CONF_BMAX = 4,
	CONF_G = 8,
	CONF_F = 16,
	CONF_CODECS = 32,
	CONF_SCALE = 64,
	CONF_Q = 128,
	CONF_D = 256 /* -D */
};

/* ---- the live session */

struct daemon {
	struct vdisplay *vd;
	struct encoder *enc;
	struct vsend *vs;
	unsigned width, height, refresh_mhz;
	uint32_t session_id;
	uint8_t epoch;
	bool streaming;
	bool awaiting_ack; /* RECONFIGURE sent, the phone has not confirmed yet */
	uint64_t ack_deadline_us;
	bool new_epoch_pending; /* the next frame is the first of a new epoch */
	bool force_idr;
	int idr_cause;	      /* why force_idr was set: 1 unresolved frames, 2 the phone asked */
	uint64_t idr_why[4];  /* keyframes sent after the first: unresolved frames, asked by the phone, no reference
				 left, other */
	uint64_t last_new_us; /* when the last new capture was encoded */
	bool held_new;	      /* the capture waiting for refresh_due_us was a new one, not a repair */
	uint64_t frames_coalesced; /* new captures held back to the next frame interval, and encoded then with the
				      newest screen */
	uint64_t refresh_due_us;   /* re-encode the current screen at this time if nothing new arrived (0 = none) */
	uint64_t refine_due_us;	   /* when the next refinement of a static screen is due (0 = none) */
	uint64_t dump_due_us; /* debug (PDISP_DUMP_FRAME): when to write the captured screen to a file, a second after
				 it last changed */
	const char *dump_path;
	unsigned refine_left; /* refinement pictures still to send after the last change of the screen */
	uint64_t frames_encoded, frames_skipped, idr_frames, submit_failures, send_errors, sent_packets, reconfigs,
		pongs;
	double encode_ms_sum, encode_ms_max;
	size_t iv_max_size; /* the largest picture of this report interval, in bytes */
	int send_fd;
	const struct sockaddr_in *send_peer; /* where encode_and_submit sends what is due; NULL before the loop runs */
	uint64_t iv_loop_max_us,
		iv_pass_start_us; /* the longest pass of the session loop this interval (poll included) */
	uint64_t iv_cap_enc_sum_us,
		iv_cap_enc_max_us; /* from the start of the grab to the end of the encode, per picture, this interval */
	double iv_up, iv_conv, iv_enc,
		iv_max; /* this report interval: summed upload, convert and encode ms, slowest frame */
	unsigned iv_n;
	unsigned iv_kind[3]; /* pictures encoded this interval: new capture, repair, refinement */
	uint64_t t_service_us, t_poll_us, auth_drops;
	int card_index; /* the evdi card in use, for finding the connector name */
	int codec;	/* PROTO_CODEC_* the encoder produces; 0 while there is no encoder. Chosen once per session: a
			   reconfiguration keeps it */
	unsigned coded_w, coded_h; /* the size of the encoded picture */
	unsigned codec_set;	   /* what this session may use: the PC's setting and what the phone can decode */
	int codec_pref; /* the codec choose_mode found best for this phone, with the rate it reaches; bring_up tries it
			   first */
};

/* Everything the daemon keeps between calls. One of these lives in main(); every function that needs it takes it as its
 * first argument, and the callbacks the other modules call get it as their `user` pointer. Only the stop flag (set by
 * the signal handler) and the log's time origin are file-level. */
struct pdispd {
	struct config C;  /* the command line and the settings file */
	unsigned cli_set; /* which settings the command line gave (CONF_*) */
	struct daemon D;  /* the live session */

	/* Finding a refresh rate the device can sustain (ratestep.h): the cap is the user's; this is the session's own
	 * limit below it. */
	unsigned rate_limit_mhz; /* 0 = none; else the highest rate this device was found able to sustain */
	unsigned idr_unres;	 /* keyframes forced by unresolved frames so far */
	struct ratestep rs;
	uint64_t prev_frames, prev_lost, prev_pkts, prev_rep; /* the counters at the last rate-governor tick */
	unsigned prev_idr;
	uint64_t probe_due_us;	   /* when to try the next higher rate (0: not planned); set once the current rate has
				      proved stable */
	unsigned probe_failed_mhz; /* a rate that was not healthy this session: not tried again */
	uint32_t prev_presented, prev_dropped; /* the phone's counters and the time of the last report line */
	uint64_t prev_present_us;
	struct proto_hello hello;   /* the device's HELLO, to pick another mode from */
	uint8_t dev_pub[PC_DH_LEN]; /* its key (secure sessions only) */
	bool have_dev_pub, stepped; /* stepped: this session lowered the rate */
	char rates_path[1100];	    /* "learned_rates" beside the settings file */

	volatile int
		brightness;  /* the phone brightness the host last set over DDC/CI (0..100), -1 while it never did */
	int brightness_sent; /* ... and the one the connected phone was last told */

	struct touchdev *touchdev; /* the phone's touchscreen on this PC, while a session is running */
	struct pendev *pendev;	   /* its stylus, if it has one */
	struct input_rx inrx;
	unsigned long touch_events_applied;
	struct {
		unsigned w, h, dpi, slots, caps;
	} touch_sig;	       /* what the current devices were made for */
	struct sec_udp secudp; /* datagram keys of the current session (valid when !C.insecure) */

	int lfd;       /* the listening socket (-1 when only a USB cable is served) */
	bool usb_conn; /* the connection being served arrived over the USB cable (C.usb only says that cables are looked
			  for) */

	struct identity id;
	struct mdns *mdns;
	char ks_path[1100];
	char conf_path[1100]; /* the settings file a client can change; read at start */

	struct pdispd *root;   /* the daemon's shared part (itself, until sessions run in threads of their own): the
				  control state, the switches, the PC-started request */
	pthread_mutex_t cs_mu; /* guards cs, which every session fills in */
	/* the sessions that run in threads (pdispd_multi.c); the root keeps the list */
	pthread_mutex_t reg_mu;
	struct pdispd *reg[CTL_MAX_SESSIONS];
	atomic_int usb_sessions; /* sessions that arrived over the cable: the cable is looked for again when it is 0 */
	atomic_int in_grace;	 /* (a session) its device was lost and its monitor waits for it */
	atomic_int abandon;	 /* (a session) give up waiting for the lost device, the slot is needed */
	int shared_ufd;		 /* (root, -D) the one datagram socket of the port; -1 when there is none */
	atomic_ullong cards_taken; /* (root) evdi cards held by sessions: one process can open a card twice, so the
				      daemon keeps count itself */
	atomic_int served; /* (root) a session that was more than a pairing has ended: -S then stops, as -o does after
			      any connection */
	atomic_ullong card_released_us; /* (root) when a session last let go of its evdi card: the kernel takes a moment
					   to offer it again */
	atomic_int router_stop;
	int route_fd, sess_fd; /* (a session) the two ends of the socketpair the router forwards its datagrams through;
				  -1 without one */
	atomic_uint route_id;  /* (a session) the session id its datagrams carry, 0 while it has none */
	bool routed;	       /* (a session) it reads its datagrams from sess_fd and sends them from shared_ufd */
	struct conn_box *mb;   /* (a session) where the main thread hands a returning device's connection */
	int slot;	       /* the entry of cs.sess this session fills in (0 while the daemon serves one device) */
	struct ctl_state cs;   /* the state a GUI shows, kept up to date by the streaming loop */
	atomic_int discovery_on; /* announce this PC on the network (mDNS); a client can switch it at run time */
	atomic_int usb_on; /* look for USB cables (only meaningful when started with -u); a client can switch it at run
			      time */
	struct mdns_browser *browser; /* the search for devices that announce themselves, while discovery is on */
	pthread_mutex_t initiate_mu;
	struct {
		bool pending,
			active; /* a request waits for the loop that waits for devices; one is being carried out */
		char host[64];
		unsigned port;
		int purpose;	   /* PROTO_PURPOSE_* */
	} initiate;		   /* a pairing or a connection the PC starts (pdispd_initiate.c) */
	atomic_int forget_notify;  /* the device that is connected was removed from the paired list: tell it (FORGET)
				      before the session ends */
	atomic_int disconnect_req; /* a client asked to end the session (set by the control thread, taken by the session
				      loop) */
	bool grace_active;	   /* the monitor is being kept for a lost device */
	uint64_t session_start_us, pub_frames, pub_us;
	int exit_code;
};

enum { PAIR_ASK, PAIR_ACCEPT, PAIR_DENY };

/* ================= sessions and the virtual output's life =================
 *
 * The virtual monitor belongs to the daemon, not to one connection. A phone that disconnects on purpose or locks its
 * screen takes the monitor away at once; a phone that is merely lost (cable pulled, Wi-Fi gone, asleep) leaves it in
 * place for a grace period, so the windows on it stay put and the same phone can pick up where it left off. If nobody
 * comes back the monitor is removed and the compositor moves its windows to the other outputs. A phone coming back to a
 * monitor of the right size reuses it without any change visible to the compositor; one that needs another size gets
 * the monitor reconfigured in place.
 */

enum end_reason {
	END_STOP,     /* the daemon is shutting down */
	END_USER,     /* the phone disconnected on purpose */
	END_PC_USER,  /* the user chose Disconnect on the PC (the control socket): the phone is told it is final */
	END_LOCK,     /* the phone's screen locked */
	END_LINK,     /* the link failed: the phone may come back */
	END_PAIRED,   /* a device was paired (no session): like END_REJECTED, but not a refusal; -S goes on waiting for
			 the session */
	END_REJECTED, /* nobody was served (refused, failed setup): the monitor, if there is one, is as it was */
	END_FATAL,    /* the daemon cannot go on */
};

struct conn {
	int cfd, ufd; /* the control stream and the datagram socket (over USB, the multiplexer's ends) */
	struct usblink *link;
	struct usbmux *mux;
	struct net_ctl ctl;
	struct hs_peer dev; /* the authenticated device */
	struct sockaddr_in peer;
	bool have_hello; /* the HELLO was read already (a connection the PC started): serve() does not read one */
	bool consented;	 /* the PC's user started this connection: serve() does not ask them again */
	struct proto_hello hello;
};

/* a connection handed to a session that waits for its device to come back */
struct conn_box {
	pthread_mutex_t mu;
	bool full, usb;
	struct sec_udp secudp;
	struct conn c;
};

/* ---- pdispd_multi.c: sessions in threads */
int run_multi(struct pdispd *x, double run_secs);
void multi_each(struct pdispd *root, void (*fn)(struct pdispd *s, void *arg), void *arg);

/* ---- pdispd_settings.c: the settings file and the "set" command */
void conf_load(struct pdispd *x);
int conf_save(struct pdispd *x);
int op_set_config(void *user, const char *key, const char *value, char *err, size_t errcap);

/* ---- pdispd_rates.c: the refresh rates learned per device and transport */
unsigned rates_load(struct pdispd *x, const uint8_t pub[PC_DH_LEN], bool usb);
void rates_save(struct pdispd *x, const uint8_t pub[PC_DH_LEN], bool usb, unsigned hz, unsigned cap);
void rates_clear(struct pdispd *x);

/* ---- pdispd_mode.c: choosing the display mode and bringing the virtual output, the encoder and the sender up */
int choose_mode(struct pdispd *x, const struct proto_hello *h, struct edid_params *ep, struct edid_timing *t,
		uint8_t edid[EDID_SIZE], const char **why);
int bring_up(struct pdispd *x, const struct edid_params *ep, const struct edid_timing *t,
	     const uint8_t edid[EDID_SIZE]);
void make_params(struct pdispd *x, struct proto_stream_params *p);
int make_sender(struct pdispd *x);
void connector_name(struct pdispd *x, char *out, size_t cap);
void teardown_output(struct pdispd *x);

/* ---- pdispd_pairing.c: asking whether a new device may connect */
int pair_device(struct pdispd *x, struct net_ctl *ctl, const struct hs_peer *peer, const char *ks_path);
int authorize_connect(struct pdispd *x, struct net_ctl *ctl, const struct hs_peer *peer, const char *ks_path);
int ask_pc_user(struct pdispd *x, const char *kind, const char *name, const char *fp, unsigned code, int timeout_ms);

/* ---- pdispd_initiate.c: a pairing or a connection the PC starts */
int op_initiate(void *user, const char *address, int purpose, char *err, size_t errcap);
bool initiate_pending(struct pdispd *x);
int initiate_connection(struct pdispd *x, struct conn *c);
int op_nearby(void *user, struct jw *w);

/* ---- pdispd_input.c: the phone's touchscreen and pen on this PC */
void touch_stop(struct pdispd *x);
void touch_start(struct pdispd *x, const struct proto_hello *h, unsigned w, unsigned hgt, const struct edid_params *ep);
void handle_input(struct pdispd *x, const uint8_t *payload, size_t len, int ufd, const struct sockaddr_in *peer);

/* ---- pdispd_control.c: what the control socket shows and does */
void ctl_publish(struct pdispd *x);
void discovery_apply(
	struct pdispd *x); /* start or stop the mDNS announcement to match the discovery switch (pdispd_session.c) */
void ctl_set_usb_state(struct pdispd *x, const char *s);
void ctl_session_numbers(struct pdispd *x, uint64_t now);
void ctl_session_begin(struct pdispd *x, const char *device);
void ctl_session_end(struct pdispd *x);
void op_disconnect(void *user, int id);
int op_devices(void *user, struct jw *w);
int op_remove_device(void *user, const char *prefix);

/* ---- pdispd_session.c: the session loop: one connected device, from the handshake to the end */
void cb_invalidate(uint32_t lost, void *user);
void cb_need_idr(void *user);
void on_brightness(unsigned percent, void *user);
void on_frame(const struct vdisplay_frame *f, void *user);
int reject(struct net_ctl *c, uint16_t reason, const char *text);
void refuse_busy(struct pdispd *x);
ssize_t udp_send(struct pdispd *x, int fd, const void *buf, size_t n, const struct sockaddr_in *peer);
ssize_t udp_recv(struct pdispd *x, int fd, void *buf, size_t cap, struct sockaddr_in *from);
void conn_init(struct conn *c);
void conn_close(struct conn *c);
void service_display(struct pdispd *x);
int acquire_peer(struct pdispd *x, struct conn *c, uint64_t deadline_us);
int reconfigure(struct pdispd *x, struct net_ctl *ctl, const struct proto_hello *nh, const struct edid_params *nep,
		const struct edid_timing *nt, const uint8_t nedid[EDID_SIZE]);
enum end_reason serve(struct pdispd *x, struct conn *c, double run_secs);
int run_session(struct pdispd *x, double run_secs);

#endif
