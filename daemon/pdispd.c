/* pdispd: the pdisp daemon. Accepts one phone on TCP, creates a virtual monitor sized for it, then captures the
 * monitor, encodes it and streams it over UDP with loss repair (docs/protocol.md). When the phone reports a new display
 * size (rotation) the output, encoder and sender are rebuilt in a new epoch and the phone is told with RECONFIGURE.
 *
 *   pdispd [-p PORT] [-n NAME] [-t SERIAL] [-m WxH@HZ] [-R MAXHZ] [-b KBPS] [-B MAXKBPS] [-F REFINE_FRAMES] [-r NODE]
 * [-d CARD] [-S SECS]
 *
 * Exit: 0 after the phone left or -S elapsed, 1 on error, 3 if there is no free evdi device.
 */
#include <arpa/inet.h>
#include <errno.h>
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

static volatile sig_atomic_t stop;
static void on_signal(int sig)
{
	(void)sig;
	stop = 1;
}

static uint64_t t_start;
#define LOG(...)                                                                                                       \
	do {                                                                                                           \
		fprintf(stderr, "[%8.3f] ", (net_now_us() - t_start) / 1e6);                                           \
		fprintf(stderr, __VA_ARGS__);                                                                          \
		fputc('\n', stderr);                                                                                   \
	} while (0)

/* ---- configuration from the command line */

struct config {
	unsigned port, max_hz_mhz, bitrate, max_bitrate, force_w, force_h, force_mhz;
	const char *name, *serial_text, *render_node;
	uint32_t serial;
	int card;
	const char *config_dir;	  /* identity and authorized_keys live here (default ~/.config/pdisp) */
	int pair_mode;		  /* what to do with a device that is not in authorized_keys */
	const char *pair_cmd;	  /* -A: command that asks the user (no terminal under systemd); see ask_command */
	const char *control_path; /* -C: the control socket (default $XDG_RUNTIME_DIR/pdisp/control.sock; "none" turns
				     it off) */
	bool insecure;		  /* development only: no handshake, no encryption (the M4 behaviour) */
	bool no_touch;		  /* do not create a touchscreen for the phone */
	bool no_mdns;		  /* do not announce this PC on the local network */
	const char *touch_hook;	  /* a command run when the touchscreen exists, to bind it to the virtual output
				     (docs/touch.md) */
	unsigned grace_secs; /* after a lost link, keep the virtual output this long for the phone to come back (0 =
				tear it down at once) */
	bool once;	     /* serve one session and exit instead of waiting for the next device */
	bool usb;	  /* look for a USB cable (accessory mode); without -W this replaces listening on the network */
	bool also_net;	  /* -W: with -u, listen on the network as well */
	unsigned usb_vid; /* only consider this USB vendor (0 = any) */
	unsigned codecs;  /* the video codecs a session may use (codecs.h): a set of PROTO_CODEC_*; HEVC is preferred
			     when the phone has it too */
	unsigned refine_frames, refine_min_qp, refine_start_qp, refine_rate_percent, refine_gap_ms,
		refine_settle_ms; /* static refinement (see x->D.refine_left); 0 frames = off */
};

/* which settings the command line gave (they win over the settings file a client may change) */
enum { CONF_R = 1, CONF_B = 2, CONF_BMAX = 4, CONF_G = 8, CONF_F = 16, CONF_CODECS = 32 };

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
	uint64_t refresh_due_us; /* re-encode the current screen at this time if nothing new arrived (0 = none) */
	uint64_t refine_due_us;	 /* when the next refinement of a static screen is due (0 = none) */
	uint64_t dump_due_us; /* debug (PDISP_DUMP_FRAME): when to write the captured screen to a file, a second after
				 it last changed */
	const char *dump_path;
	unsigned refine_left; /* refinement pictures still to send after the last change of the screen */
	uint64_t frames_encoded, frames_skipped, idr_frames, submit_failures, send_errors, sent_packets, reconfigs,
		pongs;
	double encode_ms_sum, encode_ms_max;
	double iv_up, iv_conv, iv_enc,
		iv_max; /* this report interval: summed upload, convert and encode ms, slowest frame */
	unsigned iv_n;
	uint64_t t_service_us, t_poll_us, auth_drops;
	int card_index; /* the evdi card in use, for finding the connector name */
	int codec;	/* PROTO_CODEC_* the encoder produces; 0 while there is no encoder. Chosen once per session: a
			   reconfiguration keeps it */
	unsigned codec_set; /* what this session may use: the PC's setting and what the phone can decode */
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

	struct ctl_state cs;	   /* the state a GUI shows, kept up to date by the streaming loop */
	atomic_int disconnect_req; /* a client asked to end the session (set by the control thread, taken by the session
				      loop) */
	bool grace_active;	   /* the monitor is being kept for a lost device */
	uint64_t session_start_us, pub_frames, pub_us;
	int exit_code;
};

static void pdispd_init(struct pdispd *x)
{
	memset(x, 0, sizeof *x);
	x->C = (struct config){.port = 47110,
			       .max_hz_mhz = 60000,
			       .bitrate = 12000,
			       .max_bitrate = 40000,
			       .name = "pdisp",
			       .serial_text = "PDISP0001",
			       .serial = 1,
			       .card = -1,
			       .grace_secs = 30,
			       .codecs = CODEC_SET_ALL};
	x->brightness = -1;
	x->brightness_sent = -1;
	x->lfd = -1;
}

enum { PAIR_ASK, PAIR_ACCEPT, PAIR_DENY };

static void cb_invalidate(uint32_t lost, void *user)
{
	struct pdispd *x = user;
	if (x->D.enc)
		encoder_invalidate_frame(x->D.enc, lost);
	if (!x->D.refresh_due_us)
		x->D.refresh_due_us = net_now_us() + 20000; /* on a static screen nothing else would repair it */
}

static void cb_need_idr(void *user)
{
	struct pdispd *x = user;
	x->D.force_idr = true;
	if (!x->D.refresh_due_us)
		x->D.refresh_due_us = net_now_us() + 5000;
}

/* Encodes one screen image and hands it to the sender. */
/* Debug aid for quality checks: the screen exactly as it was captured (what the encoder was given), as a PPM. */
static void dump_frame(const uint8_t *pixels, int stride, unsigned w, unsigned h, const char *path)
{
	FILE *fp = fopen(path, "wb");
	if (!fp)
		return;
	fprintf(fp, "P6\n%u %u\n255\n", w, h);
	uint8_t *row = malloc((size_t)w * 3);
	for (unsigned y = 0; row && y < h; y++) {
		const uint8_t *s = pixels + (size_t)y * (size_t)stride;
		for (unsigned x = 0; x < w; x++) {
			row[x * 3] = s[x * 4 + 2];
			row[x * 3 + 1] = s[x * 4 + 1];
			row[x * 3 + 2] = s[x * 4];
		} /* XRGB8888, little endian: B G R X */
		fwrite(row, 1, (size_t)w * 3, fp);
	}
	free(row);
	fclose(fp);
}

enum pic_kind {
	PIC_NEW,
	PIC_REPAIR,
	PIC_REFINE
}; /* a new capture; the same screen again to repair a loss or a skip; a refinement of a static screen */

static void encode_and_submit(struct pdispd *x, const uint8_t *pixels, int stride, uint64_t capture_us,
			      enum pic_kind kind)
{
	uint64_t now = net_now_us();
	if (vsend_queue_delay_us(x->D.vs) > 20000) { /* the previous frame is still being sent: skip this capture */
		x->D.frames_skipped++;
		/* The screen may not change again, and then this was its last image: look at the current screen again
		 * soon, once the queue has drained. Without this a static screen stays stale on the phone until
		 * something else repaints it. */
		if (kind == PIC_REFINE)
			x->D.refine_due_us = now + 10000;
		else if (!x->D.refresh_due_us)
			x->D.refresh_due_us = now + 10000;
		return;
	}
	encoder_set_refine(x->D.enc, kind == PIC_REFINE, x->C.refine_min_qp, x->C.refine_start_qp,
			   x->C.refine_rate_percent);
	encoder_set_bitrate(x->D.enc, vsend_bitrate_kbps(x->D.vs));
	if (vsend_must_idr(x->D.vs, now)) { /* the newest frames may all depend on a frame the phone never got */
		x->D.force_idr = true;
		x->idr_unres++;
		LOG("%u frames unresolved, rtt %.1f ms: sending an IDR", vsend_unresolved(x->D.vs),
		    vsend_rtt_us(x->D.vs) / 1000.0);
	}
	struct encoder_packet p;
	int rc = encoder_encode(x->D.enc, pixels, stride, x->D.force_idr, &p);
	if (rc != 0) {
		LOG("encode failed: %s", strerror(-rc));
		return;
	}
	x->D.force_idr = false;
	x->D.frames_encoded++;
	double ms = p.upload_ms + p.convert_ms + p.encode_ms;
	x->D.encode_ms_sum += ms;
	if (ms > x->D.encode_ms_max)
		x->D.encode_ms_max = ms;
	x->D.iv_up += p.upload_ms;
	x->D.iv_conv += p.convert_ms;
	x->D.iv_enc += p.encode_ms;
	x->D.iv_n++;
	if (ms > x->D.iv_max)
		x->D.iv_max = ms;
	if (p.idr)
		x->D.idr_frames++;
	uint32_t id = (uint32_t)p.frame_index;
	uint32_t ref = p.idr ? PROTO_NO_REF : id - (uint32_t)p.ref_distance;
	uint8_t vflags = p.idr ? PROTO_VFLAG_IDR : 0;
	if (x->D.new_epoch_pending) {
		vflags |= PROTO_VFLAG_NEW_EPOCH;
		x->D.new_epoch_pending = false;
	}
	rc = vsend_submit(x->D.vs, id, ref, capture_us, vflags, p.data, (uint32_t)p.size, now);
	if (rc != 0) { /* an encoded frame that cannot be sent is a lost frame: keep it out of the reference chain */
		x->D.submit_failures++;
		encoder_invalidate_frame(x->D.enc, p.frame_index);
	}
	x->D.refresh_due_us = 0;
	if (kind != PIC_REFINE && x->D.dump_path)
		x->D.dump_due_us = now + 1000000;
	if (kind == PIC_NEW) { /* the screen changed: if it stops changing, improve the picture a few times */
		x->D.refine_left = x->C.refine_frames;
		x->D.refine_due_us = x->C.refine_frames ? now + x->C.refine_settle_ms * 1000ull
							: 0; /* only once the screen has really settled */
	} else if (kind == PIC_REFINE) {
		x->D.refine_due_us = --x->D.refine_left ? now + x->C.refine_gap_ms * 1000ull : 0;
	}
}

static void on_brightness(unsigned percent, void *user)
{
	struct pdispd *x = user;
	x->brightness = (int)percent;
	LOG("brightness set to %u %% by the host", percent);
}

static void on_frame(const struct vdisplay_frame *f, void *user)
{
	struct pdispd *x = user;
	if (!x->D.streaming)
		return;
	if ((unsigned)f->width != x->D.width || (unsigned)f->height != x->D.height)
		return;
	encode_and_submit(x, f->data, f->stride, f->grab_ns / 1000, PIC_NEW);
}

/* ---- choosing a mode and bringing the pipeline up */

static int reject(struct net_ctl *c, uint16_t reason, const char *text)
{
	struct proto_reject r;
	memset(&r, 0, sizeof r);
	r.reason = reason;
	snprintf(r.text, sizeof r.text, "%s", text);
	uint8_t b[256];
	int n = proto_reject_encode(&r, b, sizeof b);
	if (n > 0)
		net_ctl_send(c, PROTO_CTL_REJECT, b, (size_t)n);
	LOG("rejected the phone: %s", text);
	return 1;
}

/* A device connected while another one is being served: say so at once (a plain REJECT, reason 3, before any handshake)
 * and hang up, instead of leaving it in the listen queue to time out. */

static void refuse_busy(struct pdispd *x)
{
	int fd = accept(x->lfd, NULL, NULL);
	if (fd < 0)
		return;
	struct net_ctl c;
	net_ctl_init(&c, fd);
	reject(&c, 3, "this PC is already serving another device");
	shutdown(fd, SHUT_WR); /* the REJECT is delivered before the close */
	net_ctl_close(&c);
}

/* The mode for a phone's display fields: its native size unless forced, the best refresh rate within the cap. Returns
 * 0, or a REJECT reason (with `*why`). */
static int choose_mode(struct pdispd *x, const struct proto_hello *h, struct edid_params *ep, struct edid_timing *t,
		       uint8_t edid[EDID_SIZE], const char **why)
{
	unsigned w = x->C.force_w ? x->C.force_w : h->native_width, hh = x->C.force_h ? x->C.force_h : h->native_height;
	unsigned refresh_mhz = x->C.force_mhz;
	if (!refresh_mhz) {
		unsigned limit = x->C.max_hz_mhz; /* the user's cap is a ceiling; a rate this device was found unable to
						  sustain lowers it for the session */
		if (x->rate_limit_mhz && x->rate_limit_mhz < limit)
			limit = x->rate_limit_mhz;
		for (int i = 0; i < h->n_refresh; i++)
			if (h->refresh_mhz[i] <= limit && h->refresh_mhz[i] > refresh_mhz)
				refresh_mhz = h->refresh_mhz[i];
		if (!refresh_mhz)
			refresh_mhz = h->n_refresh ? h->refresh_mhz[0] : 60000;
	}
	unsigned dpi = h->density_dpi ? h->density_dpi : 160;
	memset(ep, 0, sizeof *ep);
	ep->width = w;
	ep->height = hh;
	ep->refresh_mhz = refresh_mhz;
	ep->mm_width = (unsigned)(w * 25.4 / dpi + 0.5);
	ep->mm_height = (unsigned)(hh * 25.4 / dpi + 0.5);
	memcpy(ep->pnp_id, "PDI", 4);
	ep->product_code = 1;
	ep->serial = x->C.serial;
	ep->year = 2026;
	snprintf(ep->name, sizeof ep->name, "%s", x->C.name);
	snprintf(ep->serial_text, sizeof ep->serial_text, "%s", x->C.serial_text);
	if (w % 8 || hh % 8) {
		*why = "width and height must be multiples of 8";
		return 4;
	}
	if (edid_generate(ep, edid) != 0 || edid_compute_timing(w, hh, refresh_mhz, t) != 0) {
		*why = "this mode cannot be represented in an EDID";
		return 4;
	}
	return 0;
}

/* Brings up (or re-brings up) the virtual output and the encoder for a mode. Returns 0, or a negative errno. */
static int bring_up(struct pdispd *x, const struct edid_params *ep, const struct edid_timing *t,
		    const uint8_t edid[EDID_SIZE])
{
	if (!x->D.vd) {
		int card = x->C.card >= 0 ? x->C.card : vdisplay_find_free_device();
		if (card < 0)
			return -ENODEV;
		struct vdisplay_events ev = {.frame = on_frame, .brightness = on_brightness, .user = x};
		int err = vdisplay_open(card, &ev, &x->D.vd);
		if (err)
			return err;
		if (x->brightness >= 0)
			vdisplay_set_brightness(x->D.vd, (unsigned)x->brightness);
		LOG("using evdi card%d", card);
		x->D.card_index = card;
	} else {
		vdisplay_disconnect(x->D.vd);
	}
	int err = vdisplay_connect(x->D.vd, edid, t->hactive, t->vactive, t->pixel_clock_khz);
	if (err)
		return err;
	x->D.width = ep->width;
	x->D.height = ep->height;
	x->D.refresh_mhz = ep->refresh_mhz;
	LOG("virtual output %ux%u@%.3f", x->D.width, x->D.height, t->refresh_hz);

	if (x->D.enc) {
		encoder_close(x->D.enc);
		x->D.enc = NULL;
	}
	/* The codec is chosen once per session (the best one the phone and the PC both have that this GPU can encode);
	 * a reconfiguration keeps it. */
	err = -ENODEV;
	for (int codec = x->D.codec ? x->D.codec : codec_best(x->D.codec_set); codec;
	     codec = x->D.codec ? 0 : codec_next(x->D.codec_set, codec)) {
		struct encoder_config ec = {.codec = codec == PROTO_CODEC_H264 ? ENCODER_H264 : ENCODER_HEVC,
					    .render_node = x->C.render_node,
					    .width = x->D.width,
					    .height = x->D.height,
					    .fps = (unsigned)(t->refresh_hz + 0.5),
					    .bitrate_kbps = x->C.bitrate,
					    .vbr = true,
					    .target_percent = 50,
					    .vbv_ms = 30};
		err = encoder_open(&ec, &x->D.enc);
		if (!err) {
			x->D.codec = codec;
			break;
		}
		LOG("cannot open a %s encoder: %s", codec_name(codec), strerror(-err));
	}
	if (err)
		return err;
	LOG("encoder: %s, %s", codec_name(x->D.codec), encoder_description(x->D.enc));
	return 0;
}

static void make_params(struct pdispd *x, struct proto_stream_params *p)
{
	memset(p, 0, sizeof *p);
	p->epoch = x->D.epoch;
	p->security = x->C.insecure ? PROTO_SECURITY_NONE : PROTO_SECURITY_CHACHA20POLY1305;
	p->width = (uint16_t)x->D.width;
	p->height = (uint16_t)x->D.height;
	p->refresh_mhz = x->D.refresh_mhz;
	p->codec = (uint8_t)x->D.codec;
	p->color_range = 0;
	p->color_primaries = 1;
	p->color_transfer = 13;
	p->color_matrix = 1;
	p->shard_size = 1200;
	p->fec_percent = 10;
	p->bitrate_kbps = x->C.bitrate;
	p->min_bitrate_kbps = 2000;
	p->max_bitrate_kbps = x->C.max_bitrate;
	p->dpb_frames = 7;
	p->param_sets_len = (uint16_t)encoder_parameter_sets(x->D.enc, p->param_sets, sizeof p->param_sets);
}

static int make_sender(struct pdispd *x)
{
	if (x->D.vs)
		vsend_destroy(x->D.vs);
	struct vsend_config vc = {.session_id = x->D.session_id,
				  .epoch = x->D.epoch,
				  .shard_size = 1200,
				  .bitrate_kbps = x->C.bitrate,
				  .min_bitrate_kbps = 2000,
				  .max_bitrate_kbps = x->C.max_bitrate,
				  .frame_interval_us = x->D.refresh_mhz ? 1000000000ull / x->D.refresh_mhz : 0};
	struct vsend_callbacks vcb = {.invalidate = cb_invalidate, .need_idr = cb_need_idr, .user = x};
	x->D.vs = vsend_create(&vc, &vcb);
	return x->D.vs ? 0 : -ENOMEM;
}

/* a datagram to the phone: sendto() on the network, plain send() on the connected USB socket */
static ssize_t udp_send(struct pdispd *x, int fd, const void *buf, size_t n, const struct sockaddr_in *peer)
{
	uint8_t sealed[2048 + SEC_UDP_OVERHEAD];
	if (!x->C.insecure) {
		if (n > 2048)
			return -1;
		memcpy(sealed, buf, n);
		int sn = sec_udp_seal(&x->secudp, sealed, n, sizeof sealed);
		if (sn < 0)
			return -1;
		buf = sealed;
		n = (size_t)sn;
	}
	if (x->usb_conn)
		return send(fd, buf, n, MSG_DONTWAIT);
	return sendto(fd, buf, n, 0, (const struct sockaddr *)peer, sizeof *peer);
}

static void usage(const char *argv0)
{
	fprintf(stderr,
		"usage: %s [options]\n"
		"  -p PORT     TCP and UDP port (default 47110)\n"
		"  -n NAME     monitor name, up to 13 characters (default pdisp)\n"
		"  -t TEXT     serial text, up to 13 characters (default PDISP0001)\n"
		"  -N SERIAL   binary EDID serial (default 1)\n"
		"  -m WxH@HZ   use this mode instead of the phone's native size\n"
		"  -R MAXHZ    highest refresh rate to pick from the phone's list (default 60)\n"
		"  -b KBPS     initial bitrate (default 12000; the controller raises it while the link allows)\n"
		"  -B KBPS     highest bitrate (default 40000)\n"
		"  -r NODE     VAAPI render node (default: first that can encode the codec)\n"
		"  -c CODECS   video codecs to allow: hevc, h264 or hevc,h264 (default both; HEVC is used when the "
		"phone has it too, else H.264)\n"
		"  -d CARD     evdi card (default: first free)\n"
		"  -S SECS     stop streaming after this long (default: until the phone leaves)\n"
		"  -W          with -u: also listen on the network (a cable and Wi-Fi at the same time)\n"
		"  -u          serve a tablet over USB (AOA accessory mode) instead of the network; keeps waiting for "
		"the next\n"
		"              plug-in after each session unless -S is given\n"
		"  -V VID      with -u, only consider this USB vendor id in hex (e.g. 04e8)\n"
		"  -K DIR      identity and authorized_keys directory (default ~/.config/pdisp)\n"
		"  -P MODE     a device that is not authorised yet: ask (prompt on stdin, the default), accept (add "
		"it: development)\n"
		"  -A COMMAND  with -P ask: run COMMAND (through sh) to ask the user instead of reading stdin; "
		"PDISP_PEER_NAME, PDISP_PEER_KEY and PDISP_PAIR_CODE are set;\n"
		"              exit status 0 allows the device for good, 2 this time only, anything else denies "
		"(contrib/pdisp-pair-prompt)\n"
		"              or deny\n"
		"  -T          do not create a touchscreen for the phone's touches\n"
		"  -M          do not announce this PC on the local network (mDNS, so the app can list it)\n"
		"  -H CMD      run this shell command once the touchscreen exists, with PDISP_OUTPUT (connector, if "
		"known), PDISP_OUTPUT_ID\n"
		"              (\"make model serial\" as the compositor names it), PDISP_TOUCH_DEVICE, PDISP_WIDTH, "
		"PDISP_HEIGHT set: use it\n"
		"              to bind the touchscreen to the virtual output (see docs/touch.md)\n"
		"  -I          INSECURE: no handshake and no encryption; for development only\n"
		"  -g SECS     when the link to the phone is lost (cable pulled, Wi-Fi gone, phone asleep), keep the "
		"virtual monitor this long for\n"
		"              it to come back, so windows stay where they are; then remove it (default 30, 0 = remove "
		"it at once). A phone that\n"
		"              disconnects on purpose or locks its screen is removed at once.\n"
		"  -o          serve one session and exit (default: keep waiting for the next device)\n",
		argv0);
}

static int run_session(struct pdispd *x, double run_secs);

int main(int argc, char **argv)
{
	struct pdispd ctx;
	struct pdispd *x = &ctx;
	pdispd_init(x);
	int opt;
	double run_secs = 0;
	{ /* static refinement settings; environment variables while the defaults are being worked out */
		const char *e;
		/* Static refinement (docs/quality.md): 40 pictures of the same screen, each a little better, once it
		 * has not changed for 150 ms. */
		x->C.refine_frames = (e = getenv("PDISP_REFINE_FRAMES")) ? (unsigned)atoi(e) : 40;
		x->C.refine_min_qp = (e = getenv("PDISP_REFINE_MINQP")) ? (unsigned)atoi(e) : 4;
		x->C.refine_gap_ms = (e = getenv("PDISP_REFINE_GAP_MS")) ? (unsigned)atoi(e) : 50;
		x->C.refine_settle_ms = (e = getenv("PDISP_REFINE_SETTLE_MS")) ? (unsigned)atoi(e) : 150;
		x->C.refine_start_qp = (e = getenv("PDISP_REFINE_QP0")) ? (unsigned)atoi(e) : 22;
		x->C.refine_rate_percent = (e = getenv("PDISP_REFINE_RATE_PCT")) ? (unsigned)atoi(e) : 50;
	}
	while ((opt = getopt(argc, argv, "p:n:t:N:m:R:b:B:r:c:d:S:g:uWV:K:P:A:H:F:C:TMIho")) != -1) {
		switch (opt) {
		case 'p':
			x->C.port = (unsigned)atoi(optarg);
			break;
		case 'F':
			x->C.refine_frames = (unsigned)atoi(optarg);
			x->cli_set |= CONF_F;
			break; /* static refinement pictures; 0 = off */
		case 'n':
			x->C.name = optarg;
			break;
		case 't':
			x->C.serial_text = optarg;
			break;
		case 'N':
			x->C.serial = (uint32_t)strtoul(optarg, NULL, 0);
			break;
		case 'm': {
			double hz;
			if (sscanf(optarg, "%ux%u@%lf", &x->C.force_w, &x->C.force_h, &hz) != 3) {
				usage(argv[0]);
				return 2;
			}
			x->C.force_mhz = (unsigned)(hz * 1000 + 0.5);
			break;
		}
		case 'R':
			x->C.max_hz_mhz = (unsigned)(atof(optarg) * 1000);
			x->cli_set |= CONF_R;
			break;
		case 'b':
			x->C.bitrate = (unsigned)atoi(optarg);
			x->cli_set |= CONF_B;
			break;
		case 'B':
			x->C.max_bitrate = (unsigned)atoi(optarg);
			x->cli_set |= CONF_BMAX;
			break;
		case 'r':
			x->C.render_node = optarg;
			break;
		case 'c':
			x->C.codecs = codec_set_parse(optarg);
			if (!x->C.codecs) {
				fprintf(stderr, "-c: hevc, h264 or hevc,h264\n");
				return 2;
			}
			x->cli_set |= CONF_CODECS;
			break;
		case 'd':
			x->C.card = atoi(optarg);
			break;
		case 'S':
			run_secs = atof(optarg);
			break;
		case 'u':
			x->C.usb = true;
			break;
		case 'W':
			x->C.also_net = true;
			break;
		case 'K':
			x->C.config_dir = optarg;
			break;
		case 'A':
			x->C.pair_cmd = optarg;
			break;
		case 'C':
			x->C.control_path = optarg;
			break;
		case 'P':
			if (!strcmp(optarg, "ask"))
				x->C.pair_mode = PAIR_ASK;
			else if (!strcmp(optarg, "accept"))
				x->C.pair_mode = PAIR_ACCEPT;
			else if (!strcmp(optarg, "deny"))
				x->C.pair_mode = PAIR_DENY;
			else {
				usage(argv[0]);
				return 2;
			}
			break;
		case 'I':
			x->C.insecure = true;
			break;
		case 'T':
			x->C.no_touch = true;
			break;
		case 'M':
			x->C.no_mdns = true;
			break;
		case 'H':
			x->C.touch_hook = optarg;
			break;
		case 'o':
			x->C.once = true;
			break;
		case 'g':
			x->C.grace_secs = (unsigned)atoi(optarg);
			x->cli_set |= CONF_G;
			break;
		case 'V':
			x->C.usb_vid = (unsigned)strtoul(optarg, NULL, 16);
			break;
		default:
			usage(argv[0]);
			return 2;
		}
	}
	struct sigaction sa = {.sa_handler = on_signal};
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);
	t_start = net_now_us();

	if ((x->C.usb || !x->C.once) && run_secs <= 0) {
		/* one child per plug-in: a session leaves the evdi device, encoder and sockets in a state that is
		 * simplest to throw away */
		while (!stop) {
			pid_t pid = fork();
			if (pid < 0) {
				perror("fork");
				return 1;
			}
			if (pid == 0)
				return run_session(x, 0);
			int status = 0;
			while (waitpid(pid, &status, 0) < 0 && errno == EINTR && !stop) {
			}
			if (stop) {
				kill(pid, SIGTERM);
				waitpid(pid, &status, 0);
				break;
			}
			if (WIFEXITED(status) && WEXITSTATUS(status) == 3)
				return 3; /* no evdi device: waiting will not help */
			struct timespec nap = {1, 0};
			nanosleep(&nap, NULL);
		}
		return 0;
	}
	return run_session(x, run_secs);
}

/* The compositor's name for the virtual output (its DRM connector, e.g. DVI-I-1), from sysfs, or "" if it is not there
 * (yet). */
static void connector_name(struct pdispd *x, char *out, size_t cap)
{
	out[0] = 0;
	if (x->D.card_index < 0)
		return;
	char prefix[32], path[320];
	snprintf(prefix, sizeof prefix, "card%d-", x->D.card_index);
	DIR *d = opendir("/sys/class/drm");
	if (!d)
		return;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (strncmp(e->d_name, prefix, strlen(prefix)) != 0)
			continue;
		snprintf(path, sizeof path, "/sys/class/drm/%s/status", e->d_name);
		FILE *f = fopen(path, "r");
		char st[32] = "";
		if (f) {
			if (!fgets(st, sizeof st, f))
				st[0] = 0;
			fclose(f);
		}
		if (strncmp(st, "connected", 9) == 0) {
			snprintf(out, cap, "%s", e->d_name + strlen(prefix));
			break;
		}
	}
	closedir(d);
}

/* (Re)creates the phone's touchscreen for the current virtual output size, and tells the hook (if any). */

static void touch_stop(struct pdispd *x)
{
	if (x->touchdev) {
		touch_close(x->touchdev);
		x->touchdev = NULL;
	}
	if (x->pendev) {
		pen_close(x->pendev);
		x->pendev = NULL;
	}
	memset(&x->touch_sig, 0, sizeof x->touch_sig);
}

static void touch_start(struct pdispd *x, const struct proto_hello *h, unsigned w, unsigned hgt,
			const struct edid_params *ep)
{
	unsigned slots = h->max_touch_points
				 ? (h->max_touch_points > TOUCH_MAX_SLOTS ? TOUCH_MAX_SLOTS : h->max_touch_points)
				 : 1;
	if ((x->touchdev || x->pendev) && x->touch_sig.w == w && x->touch_sig.h == hgt &&
	    x->touch_sig.dpi == h->density_dpi && x->touch_sig.slots == slots &&
	    x->touch_sig.caps == (h->device_caps & (PROTO_CAP_TOUCH | PROTO_CAP_STYLUS))) {
		/* the same phone (or one just like it) came back: the compositor keeps its binding of these devices, so
		 * they stay */
		if (x->touchdev)
			touch_release_all(x->touchdev);
		if (x->pendev)
			pen_release_all(x->pendev);
		input_rx_init(&x->inrx);
		return;
	}
	touch_stop(x);
	x->touch_sig.w = w;
	x->touch_sig.h = hgt;
	x->touch_sig.dpi = h->density_dpi;
	x->touch_sig.slots = slots;
	x->touch_sig.caps = h->device_caps & (PROTO_CAP_TOUCH | PROTO_CAP_STYLUS);
	input_rx_init(&x->inrx);
	if (x->C.no_touch || x->C.insecure || !(h->device_caps & (PROTO_CAP_TOUCH | PROTO_CAP_STYLUS))) {
		LOG("no touchscreen: %s", x->C.no_touch	  ? "disabled with -T"
					  : x->C.insecure ? "not without security (-I)"
							  : "the phone has none");
		return;
	}
	struct touch_config tc = {
		.name = "pdisp touchscreen",
		.width = w,
		.height = hgt,
		.dpi = h->density_dpi,
		.slots = h->max_touch_points
				 ? (h->max_touch_points > TOUCH_MAX_SLOTS ? TOUCH_MAX_SLOTS : h->max_touch_points)
				 : 1};
	int e = 0;
	if (h->device_caps & PROTO_CAP_TOUCH) {
		e = touch_open(&tc, &x->touchdev);
		if (e) {
			LOG("cannot create the touchscreen: %s (touch needs write access to /dev/uinput)",
			    strerror(-e));
			x->touchdev = NULL;
			return;
		}
	}
	struct pen_config pc = {.name = "pdisp stylus", .width = w, .height = hgt, .dpi = h->density_dpi};
	if (h->device_caps & PROTO_CAP_STYLUS) {
		e = pen_open(&pc, &x->pendev);
		if (e) {
			LOG("cannot create the pen tablet: %s", strerror(-e));
			x->pendev = NULL;
		}
	}
	char out[64], id[160];
	connector_name(x, out, sizeof out);
	snprintf(id, sizeof id, "PNP(%s) %s %s", ep->pnp_id, ep->name, ep->serial_text);
	LOG("input devices created: %ux%u, %s%s%s, output '%s' (%s)", w, hgt, x->touchdev ? "touchscreen" : "",
	    x->touchdev && x->pendev ? " and " : "", x->pendev ? "pen tablet" : "", out[0] ? out : "unknown", id);
	if (x->C.touch_hook) {
		signal(SIGCHLD, SIG_IGN); /* nobody waits for the hook */
		pid_t pid = fork();
		if (pid == 0) {
			char wb[16], hb[16];
			snprintf(wb, sizeof wb, "%u", w);
			snprintf(hb, sizeof hb, "%u", hgt);
			setenv("PDISP_OUTPUT", out, 1);
			setenv("PDISP_OUTPUT_ID", id, 1);
			setenv("PDISP_TOUCH_DEVICE", x->touchdev ? tc.name : "", 1);
			setenv("PDISP_STYLUS_DEVICE", x->pendev ? pc.name : "", 1);
			setenv("PDISP_WIDTH", wb, 1);
			setenv("PDISP_HEIGHT", hb, 1);
			execl("/bin/sh", "sh", "-c", x->C.touch_hook, (char *)NULL);
			_exit(127);
		}
	} else {
		LOG("the compositor must map these devices to the virtual output. niri: input { %s%s%s } (see "
		    "docs/touch.md)",
		    x->touchdev ? "touch { map-to-output \"" : "", x->touchdev ? id : "", x->touchdev ? "\" } " : "");
		if (x->pendev)
			LOG("... and for the stylus: input { tablet { map-to-output \"%s\" } }", id);
	}
}

/* An INPUT datagram from the phone: apply each new event once, in order, then acknowledge. */
static void handle_input(struct pdispd *x, const uint8_t *payload, size_t len, int ufd, const struct sockaddr_in *peer)
{
	struct proto_input in;
	if (proto_input_decode(payload, len, &in) != 0)
		return;
	struct proto_input_event ev[PROTO_MAX_INPUT_EVENTS];
	int gap;
	unsigned n = input_rx_accept(&x->inrx, &in, ev, &gap);
	if (gap) {
		LOG("input events were lost for good: lifting every finger and the pen");
		if (x->touchdev)
			touch_release_all(x->touchdev);
		if (x->pendev)
			pen_release_all(x->pendev);
	}
	for (unsigned i = 0; i < n; i++) { /* each device takes the events of its own tool and ignores the rest */
		if (x->touchdev)
			touch_event(x->touchdev, &ev[i]);
		if (x->pendev)
			pen_event(x->pendev, &ev[i]);
		x->touch_events_applied++;
	}
	uint8_t body[4], pkt[PROTO_PKT_HDR_SIZE + 4];
	if (proto_u32_encode(input_rx_acked(&x->inrx), body, sizeof body) == 4) {
		int pn = vsend_make_packet(x->D.vs, PROTO_PKT_INPUT_ACK, body, 4, pkt, sizeof pkt);
		if (pn > 0)
			udp_send(x, ufd, pkt, (size_t)pn, peer);
	}
}

/* Waits for one line on stdin (the pairing prompt's answer). Returns its first character lowercased, 0 on end of input
 * or error, or -1 on timeout. */
static int read_answer(int timeout_ms)
{
	struct pollfd p = {.fd = 0, .events = POLLIN};
	int c = 0, first = 1;
	for (;;) {
		int r = poll(&p, 1, timeout_ms);
		if (r == 0)
			return -1;
		if (r < 0) {
			if (errno == EINTR && !stop)
				continue;
			return 0;
		}
		char ch;
		ssize_t n = read(0, &ch, 1);
		if (n <= 0)
			return first ? 0 : c;
		if (ch == '\n')
			return c ? c : 'n';
		if (first && ch != ' ') {
			c = (ch >= 'A' && ch <= 'Z') ? ch - 'A' + 'a' : ch;
			first = 0;
		}
	}
}

/* Runs the pairing prompt command (-A) through sh with PDISP_PEER_NAME, PDISP_PEER_KEY and PDISP_PAIR_CODE set, and
 * waits for it: exit status 0 allows the device for good, 2 allows it this time only, anything else denies. Returns the
 * same letters as read_answer: y, o, n, or -1 on timeout. */
static int ask_command(const char *cmd, const char *name, const char *fp, unsigned code, int timeout_ms)
{
	pid_t pid = fork();
	if (pid < 0)
		return 'n';
	if (pid == 0) {
		char codebuf[16];
		snprintf(codebuf, sizeof codebuf, "%06u", code);
		setenv("PDISP_PEER_NAME", name, 1);
		setenv("PDISP_PEER_KEY", fp, 1);
		setenv("PDISP_PAIR_CODE", codebuf, 1);
		int dn = open("/dev/null", O_RDONLY);
		if (dn >= 0) {
			dup2(dn, 0);
			close(dn);
		}
		execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
		_exit(127);
	}
	uint64_t deadline = net_now_us() + (uint64_t)timeout_ms * 1000;
	int st = 0;
	for (;;) {
		pid_t w = waitpid(pid, &st, WNOHANG);
		if (w == pid)
			break;
		if (w < 0 && errno != EINTR)
			return 'n';
		if (stop || net_now_us() >= deadline) {
			kill(pid, SIGTERM);
			waitpid(pid, &st, 0);
			return stop ? 'n' : -1;
		}
		struct timespec ts = {0, 50 * 1000 * 1000};
		nanosleep(&ts, NULL);
	}
	if (!WIFEXITED(st))
		return 'n';
	return WEXITSTATUS(st) == 0 ? 'y' : WEXITSTATUS(st) == 2 ? 'o' : 'n';
}

/* Decides whether a device whose key the handshake proved may use this PC. Returns 1 to continue; otherwise the device
 * has been told why and the caller ends the session. */
static int authorize(struct pdispd *x, struct net_ctl *ctl, const struct hs_peer *peer, const char *ks_path)
{
	char fp[IDENTITY_FINGERPRINT_LEN], known[64];
	identity_fingerprint(peer->pub, fp);
	int k = keystore_find(ks_path, peer->pub, known, sizeof known);
	if (k > 0) {
		LOG("authorised device '%s' (key %s)", known, fp);
		return 1;
	}
	if (k < 0) {
		LOG("cannot read %s: %s", ks_path, strerror(-k));
		reject(ctl, 2, "this PC cannot read its list of authorised devices");
		return 0;
	}
	LOG("unknown device '%s' (key %s), pairing code %06u", peer->name, fp, peer->sas);
	if (x->C.pair_mode == PAIR_DENY) {
		reject(ctl, 2, "this device is not authorised");
		return 0;
	}
	if (x->C.pair_mode == PAIR_ACCEPT) {
		LOG("WARNING: -P accept: authorising '%s' without asking", peer->name);
		int e = keystore_add(ks_path, peer->pub, peer->name);
		if (e)
			LOG("could not save the key: %s", strerror(-e));
		return 1;
	}
	net_ctl_send(ctl, PROTO_CTL_PAIRING_REQUIRED, NULL, 0); /* the device shows its own copy of the code */
	int a = control_pair_ask(peer->name, fp, peer->sas, 90000,
				 &stop); /* a GUI that listens for pairing requests asks the user */
	if (a != -2) {
		/* answered (or timed out) there */
	} else if (x->C.pair_cmd) {
		a = ask_command(x->C.pair_cmd, peer->name, fp, peer->sas, 90000);
	} else {
		fprintf(stderr,
			"\nA device wants to use this PC as a second monitor.\n   name: %s\n   key:  %s\n   code: %06u "
			"  (it must be the same on the device's screen)\n"
			"Allow it?  [y] always  [o] this time only  [N] no: ",
			peer->name, fp, peer->sas);
		fflush(stderr);
		a = read_answer(90000);
	}
	if (a == 'y' || a == 'o') {
		fprintf(stderr, "\n");
		if (a == 'y') {
			int e = keystore_add(ks_path, peer->pub, peer->name);
			if (e)
				LOG("could not save the key: %s", strerror(-e));
			else
				LOG("authorised '%s' (key %s) for good", peer->name, fp);
		} else {
			LOG("authorised '%s' (key %s) for this session only", peer->name, fp);
		}
		return 1;
	}
	fprintf(stderr, "\n");
	if (a == -1) {
		LOG("no answer: pairing with '%s' timed out", peer->name);
		reject(ctl, 6, "pairing timed out on the PC");
	} else {
		LOG("pairing with '%s' was denied", peer->name);
		reject(ctl, 5, "pairing was denied on the PC");
	}
	return 0;
}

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
	END_LOCK,     /* the phone's screen locked */
	END_LINK,     /* the link failed: the phone may come back */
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
};

/* ================= the control socket (docs/control.md) =================
 * The state a GUI shows, kept up to date by the streaming loop; control.c copies it into its own thread. */

/* ---- the rates learned per device and transport: "<first 16 bytes of its key in hex><u or n> <rate Hz> <the cap in Hz
 * when it was learned>" per line. The device decides what its decoder can do and the transport what the link can: a
 * rate that works over USB says nothing about Wi-Fi. ---- */
#define RATES_KEY_LEN 33
static void rates_key(const uint8_t pub[PC_DH_LEN], bool usb, char out[RATES_KEY_LEN + 1])
{
	for (int i = 0; i < 16; i++)
		snprintf(out + 2 * i, 3, "%02x", pub[i]);
	out[32] = usb ? 'u' : 'n';
	out[33] = 0;
}

/* The rate known to be sustainable for this device, if it was learned under a cap at least as high as today's (a higher
 * cap is a new question). */
static unsigned rates_load(struct pdispd *x, const uint8_t pub[PC_DH_LEN], bool usb)
{
	if (!x->rates_path[0])
		return 0;
	FILE *f = fopen(x->rates_path, "r");
	if (!f)
		return 0;
	char key[RATES_KEY_LEN + 1], line[200];
	unsigned hz = 0, cap, found = 0;
	rates_key(pub, usb, key);
	while (fgets(line, sizeof line, f)) {
		char k[40];
		if (sscanf(line, "%39s %u %u", k, &hz, &cap) == 3 && !strcmp(k, key)) {
			found = (x->C.max_hz_mhz / 1000 <= cap && hz >= 24) ? hz : 0;
			break;
		}
	}
	fclose(f);
	return found;
}

static void rates_save(struct pdispd *x, const uint8_t pub[PC_DH_LEN], bool usb, unsigned hz, unsigned cap)
{
	if (!x->rates_path[0])
		return;
	char key[RATES_KEY_LEN + 1], tmp[1120], line[200];
	rates_key(pub, usb, key);
	snprintf(tmp, sizeof tmp, "%s.tmp", x->rates_path);
	FILE *o = fopen(tmp, "w");
	if (!o)
		return;
	FILE *f = fopen(x->rates_path, "r");
	while (f && fgets(line, sizeof line, f))
		if (strncmp(line, key, RATES_KEY_LEN))
			fputs(line, o);
	fprintf(o, "%s %u %u\n", key, hz, cap);
	if (f)
		fclose(f);
	fclose(o);
	if (rename(tmp, x->rates_path))
		unlink(tmp);
}

static void rates_clear(struct pdispd *x)
{
	if (x->rates_path[0])
		unlink(x->rates_path);
}

static void ctl_publish(struct pdispd *x)
{
	x->cs.usb = x->C.usb;
	x->cs.net = x->lfd >= 0;
	x->cs.port = x->C.port;
	x->cs.monitor = x->D.vd != NULL;
	if (x->cs.monitor)
		connector_name(x, x->cs.connector, sizeof x->cs.connector);
	else
		x->cs.connector[0] = 0;
	x->cs.grace = x->grace_active && x->cs.monitor && !x->cs.session;
	x->cs.refresh_cap_hz = x->C.max_hz_mhz / 1000;
	x->cs.bitrate_kbps = x->C.bitrate;
	x->cs.max_bitrate_kbps = x->C.max_bitrate;
	x->cs.grace_secs = x->C.grace_secs;
	x->cs.refine_frames = x->C.refine_frames;
	codec_set_format(x->C.codecs, x->cs.codecs, sizeof x->cs.codecs);
	control_publish(&x->cs);
}

static void ctl_set_usb_state(struct pdispd *x, const char *s)
{
	snprintf(x->cs.usb_state, sizeof x->cs.usb_state, "%s", x->C.usb ? s : "off");
	ctl_publish(x);
}

/* The live numbers of the session being served, called about once a second. */
static void ctl_session_numbers(struct pdispd *x, uint64_t now)
{
	const struct vsend_stats *st = vsend_stats(x->D.vs);
	x->cs.width = x->D.width;
	x->cs.height = x->D.height;
	x->cs.refresh_hz = x->D.refresh_mhz / 1000.0;
	x->cs.session_secs = (now - x->session_start_us) / 1e6;
	double dt = (now - x->pub_us) / 1e6;
	if (dt > 0.2) {
		x->cs.fps = (double)(x->D.frames_encoded - x->pub_frames) / dt;
		x->pub_frames = x->D.frames_encoded;
		x->pub_us = now;
	}
	x->cs.bitrate_mbps = vsend_bitrate_kbps(x->D.vs) / 1000.0;
	x->cs.queue_ms = vsend_queue_delay_us(x->D.vs) / 1000.0;
	x->cs.phone_queue_ms = st->fb_queue_max_us / 1000.0;
	x->cs.phone_decode_ms = st->fb_decode_max_x10 / 10.0;
	x->cs.frames_lost = st->frames_lost;
	x->cs.idr_frames = x->D.idr_frames;
	x->cs.repair_packets = st->repair_packets;
	ctl_publish(x);
}

static void ctl_session_begin(struct pdispd *x, const char *device)
{
	snprintf(x->cs.device, sizeof x->cs.device, "%s", device);
	snprintf(x->cs.transport, sizeof x->cs.transport, "%s", x->usb_conn ? "usb" : "network");
	snprintf(x->cs.codec, sizeof x->cs.codec, "%s", codec_name(x->D.codec));
	x->cs.session = true;
	x->session_start_us = x->pub_us = net_now_us();
	x->pub_frames = x->D.frames_encoded;
	ctl_session_numbers(x, x->pub_us);
}

static void ctl_session_end(struct pdispd *x)
{
	x->cs.session = false;
	x->cs.fps = x->cs.bitrate_mbps = x->cs.queue_ms = 0;
	ctl_publish(x);
}

/* ---- the settings file: key=value lines, written by set_config, read at start for what the command line did not give
 */
static void conf_load(struct pdispd *x)
{
	FILE *f = x->conf_path[0] ? fopen(x->conf_path, "r") : NULL;
	if (!f)
		return;
	char line[128];
	while (fgets(line, sizeof line, f)) {
		char *eq = strchr(line, '=');
		if (!eq || line[0] == '#')
			continue;
		*eq = 0;
		char *val = eq + 1;
		val[strcspn(val, "\r\n")] = 0;
		if (!strcmp(line, "codecs")) {
			unsigned s = codec_set_parse(val);
			if (s && !(x->cli_set & CONF_CODECS))
				x->C.codecs = s;
			continue;
		}
		unsigned v = (unsigned)strtoul(val, NULL, 10);
		if (!strcmp(line, "refresh_cap_hz") && !(x->cli_set & CONF_R) && v >= 24 && v <= 480)
			x->C.max_hz_mhz = v * 1000;
		else if (!strcmp(line, "bitrate_kbps") && !(x->cli_set & CONF_B) && v >= 1000 && v <= 200000)
			x->C.bitrate = v;
		else if (!strcmp(line, "max_bitrate_kbps") && !(x->cli_set & CONF_BMAX) && v >= 2000 && v <= 200000)
			x->C.max_bitrate = v;
		else if (!strcmp(line, "grace_secs") && !(x->cli_set & CONF_G) && v <= 3600)
			x->C.grace_secs = v;
		else if (!strcmp(line, "refine_frames") && !(x->cli_set & CONF_F) && v <= 400)
			x->C.refine_frames = v;
	}
	fclose(f);
}

static int conf_save(struct pdispd *x)
{
	if (!x->conf_path[0])
		return -ENOENT;
	char tmp[1120];
	snprintf(tmp, sizeof tmp, "%s.tmp", x->conf_path);
	char codecs_text[24];
	codec_set_format(x->C.codecs, codecs_text, sizeof codecs_text);
	FILE *f = fopen(tmp, "w");
	if (!f)
		return -errno;
	fprintf(f,
		"# written by pdisp: settings changed through the control "
		"socket\nrefresh_cap_hz=%u\nbitrate_kbps=%u\nmax_bitrate_kbps=%u\ngrace_secs=%u\nrefine_frames=%"
		"u\ncodecs=%s\n",
		x->C.max_hz_mhz / 1000, x->C.bitrate, x->C.max_bitrate, x->C.grace_secs, x->C.refine_frames,
		codecs_text);
	if (fclose(f) != 0 || rename(tmp, x->conf_path) != 0)
		return -errno;
	return 0;
}

static void op_disconnect(void *user)
{
	struct pdispd *x = user;
	atomic_store(&x->disconnect_req, 1);
}

static void op_visit(const struct keystore_entry *e, void *user)
{
	struct jw *w = user;
	char fp[IDENTITY_FINGERPRINT_LEN];
	identity_fingerprint(e->pub, fp);
	jw_obj_begin(w);
	jw_str(w, "fingerprint", fp);
	jw_str(w, "name", e->name);
	jw_obj_end(w);
}

static int op_devices(void *user, struct jw *w)
{
	struct pdispd *x = user;
	jw_arr_begin(w, "devices");
	if (x->ks_path[0])
		keystore_list(x->ks_path, op_visit, w);
	jw_arr_end(w);
	return 0;
}

static int op_remove_device(void *user, const char *prefix)
{
	struct pdispd *x = user;
	if (strlen(prefix) < 4 || !x->ks_path[0])
		return -EINVAL;
	return keystore_remove(x->ks_path, prefix);
}

static int op_set_config(void *user, const char *key, const char *value, char *err, size_t errcap)
{
	struct pdispd *x = user;
	if (!strcmp(key, "codecs")) { /* the one setting that is text */
		unsigned set = codec_set_parse(value);
		if (!set) {
			snprintf(err, errcap, "codecs must be hevc, h264 or hevc,h264");
			return -EINVAL;
		}
		x->C.codecs = set;
		if (conf_save(x) != 0)
			LOG("cannot save the settings to %s", x->conf_path);
		LOG("setting codecs = %s (from a client; used from the next session on)", value);
		ctl_publish(x);
		return 0;
	}
	char *end;
	unsigned long v = strtoul(value, &end, 10);
	if (*end || !*value) {
		snprintf(err, errcap, "%s must be a whole number", key);
		return -EINVAL;
	}
	if (!strcmp(key, "refresh_cap_hz")) {
		if (v < 24 || v > 480)
			goto range;
		x->C.max_hz_mhz = (unsigned)v * 1000;
		rates_clear(x); /* a new cap: find the stable rates again */
	} else if (!strcmp(key, "bitrate_kbps")) {
		if (v < 1000 || v > 200000)
			goto range;
		x->C.bitrate = (unsigned)v;
	} else if (!strcmp(key, "max_bitrate_kbps")) {
		if (v < 2000 || v > 200000)
			goto range;
		x->C.max_bitrate = (unsigned)v;
	} else if (!strcmp(key, "grace_secs")) {
		if (v > 3600)
			goto range;
		x->C.grace_secs = (unsigned)v;
	} else if (!strcmp(key, "refine_frames")) {
		if (v > 400)
			goto range;
		x->C.refine_frames = (unsigned)v;
	} else {
		snprintf(err, errcap, "unknown setting %s", key);
		return -EINVAL;
	}
	if (conf_save(x) != 0)
		LOG("cannot save the settings to %s", x->conf_path);
	LOG("setting %s = %lu (from a client; used from the next session on)", key, v);
	ctl_publish(x);
	return 0;
range:
	snprintf(err, errcap, "%s is out of range", key);
	return -ERANGE;
}

static void conn_init(struct conn *c)
{
	memset(c, 0, sizeof *c);
	c->cfd = c->ufd = -1;
	c->ctl.fd = -1;
}

static void conn_close(struct conn *c)
{
	net_ctl_close(&c->ctl); /* closes cfd */
	if (c->ufd >= 0)
		close(c->ufd);
	if (c->mux)
		usbmux_stop(c->mux);
	if (c->link)
		usblink_close(c->link);
	conn_init(c);
}

/* Removes the virtual monitor: the compositor moves its windows to the other outputs. */
static void teardown_output(struct pdispd *x)
{
	if (!x->D.vd && !x->D.enc)
		return;
	LOG("removing the virtual output");
	touch_stop(x);
	if (x->D.vs) {
		vsend_destroy(x->D.vs);
		x->D.vs = NULL;
	}
	if (x->D.enc) {
		encoder_close(x->D.enc);
		x->D.enc = NULL;
	}
	if (x->D.vd) {
		vdisplay_close(x->D.vd);
		x->D.vd = NULL;
	}
	x->D.streaming = false;
	x->D.width = x->D.height = x->D.refresh_mhz = 0;
	x->D.codec = 0; /* the next session chooses again */
}

/* Keeps capturing while nobody is connected, so the compositor's updates to the virtual output never back up. */
static void service_display(struct pdispd *x)
{
	if (x->D.vd)
		vdisplay_service(x->D.vd);
}

/* Waits for a phone to connect and pass the secure handshake. `deadline_us` is when to give up (0 = never). Returns 0,
 * -ETIMEDOUT (the grace period ran out), -ECANCELED (shutting down) or another negative errno (fatal). */
static int acquire_peer(struct pdispd *x, struct conn *c, uint64_t deadline_us)
{
	for (;;) {
		conn_init(c);
		x->usb_conn = false;
		ctl_set_usb_state(x, "waiting");
		for (;;) { /* in short slices, so the display keeps being serviced and the deadline is honoured; a cable
			      and the network are both watched when both are on */
			if (stop)
				return -ECANCELED;
			if (atomic_exchange(&x->disconnect_req, 0))
				return -ECONNABORTED; /* a client asked to remove the monitor that is waiting for a lost
							 device */
			if (deadline_us && net_now_us() >= deadline_us)
				return -ETIMEDOUT;
			if (x->lfd >= 0) {
				struct pollfd lp[2] = {
					{.fd = x->lfd, .events = POLLIN},
					{.fd = x->D.vd ? vdisplay_event_fd(x->D.vd) : -1, .events = POLLIN}};
				poll(lp, 2, x->C.usb ? 100 : 200);
				service_display(x);
				if (lp[0].revents & POLLIN) {
					c->cfd = accept(x->lfd, NULL, NULL);
					if (c->cfd < 0) {
						if (errno == EINTR || errno == EAGAIN)
							continue;
						perror("accept");
						return -errno;
					}
					net_tune_tcp(c->cfd);
					break;
				}
			} else {
				service_display(x);
			}
			if (x->C.usb) {
				int rd, wr;
				int e = usblink_open(x->lfd >= 0 ? 300 : 500, x->C.usb_vid, (const volatile int *)&stop,
						     &c->link, &rd, &wr);
				if (e == -ETIMEDOUT)
					continue;
				if (e == -ECANCELED)
					return e;
				if (e) {
					LOG("cannot open the USB device: %s (is the udev rule installed? see "
					    "contrib/udev)",
					    strerror(-e));
					return e;
				}
				LOG("USB accessory %s", usblink_description(c->link));
				ctl_set_usb_state(x, "accessory");
				int usb_dgram;
				e = usbmux_start(rd, wr, 0, &c->mux, &c->cfd, &usb_dgram);
				if (e) {
					LOG("cannot start the USB multiplexer: %s", strerror(-e));
					usblink_close(c->link);
					c->link = NULL;
					return e;
				}
				fcntl(usb_dgram, F_SETFL, fcntl(usb_dgram, F_GETFL) | O_NONBLOCK);
				c->ufd = usb_dgram;
				x->usb_conn = true;
				break;
			}
		}
		net_ctl_init(&c->ctl, c->cfd);
		if (x->usb_conn && x->lfd >= 0 && !x->C.insecure) {
			/* A cable whose app is not running sends nothing: do not keep a network device waiting behind
			 * it for the whole handshake timeout. */
			bool alive = false, net_waiting = false;
			for (int waited = 0; waited < 10000 && !alive && !net_waiting; waited += 200) {
				if (stop) {
					conn_close(c);
					return -ECANCELED;
				}
				struct pollfd pw[2] = {{.fd = c->cfd, .events = POLLIN},
						       {.fd = x->lfd, .events = POLLIN}};
				poll(pw, 2, 200);
				service_display(x);
				alive = pw[0].revents != 0;
				net_waiting = (pw[1].revents & POLLIN) != 0;
			}
			if (!alive) {
				LOG(net_waiting ? "a network device is waiting: leaving the silent USB peer"
						: "a peer failed the handshake (no answer over USB): dropped");
				conn_close(c);
				continue;
			}
		}
		if (x->C.insecure)
			return 0;
		int r = hs_respond(&c->ctl, &x->id, x->C.name, 10000, &c->dev, &x->secudp);
		if (r == 0)
			return 0;
		LOG("a peer failed the handshake (%s): dropped", strerror(-r));
		conn_close(c);
	}
}

/* One phone, from its HELLO to the end of the stream. The virtual output and encoder outlive this call (see above). */
/* Rebuilds the output, encoder and sender for a new mode and tells the device (RECONFIGURE). 0, 1 (the link is
 * unusable) or 2 (fatal). */
static int reconfigure(struct pdispd *x, struct net_ctl *ctl, const struct proto_hello *nh,
		       const struct edid_params *nep, const struct edid_timing *nt, const uint8_t nedid[EDID_SIZE])
{
	x->D.streaming = false;
	x->D.refresh_due_us = 0;
	x->D.refine_due_us = 0;
	if (bring_up(x, nep, nt, nedid) != 0 || ++x->D.epoch == 0) {
		LOG("reconfiguration failed");
		return 1;
	}
	touch_start(x, nh, x->D.width, x->D.height, nep); /* the coordinate range may have changed with the size */
	if (make_sender(x) != 0)
		return 2;
	if (!x->C.insecure)
		sec_udp_set_epoch(&x->secudp, x->D.epoch); /* sequence numbers restart: new datagram keys */
	struct proto_stream_params rp;
	make_params(x, &rp);
	uint8_t rb[1400];
	int rn = proto_stream_params_encode(&rp, rb, sizeof rb);
	if (rn < 0 || net_ctl_send(ctl, PROTO_CTL_RECONFIGURE, rb, (size_t)rn) != 0)
		return 1;
	x->D.awaiting_ack = true;
	x->D.ack_deadline_us = net_now_us() + 10000000;
	x->D.reconfigs++;
	ratestep_reset(&x->rs);
	return 0;
}

static enum end_reason serve(struct pdispd *x, struct conn *c, double run_secs)
{
	struct net_ctl *ctl = &c->ctl;
	uint16_t type;
	const uint8_t *payload;
	size_t plen;
	struct proto_hello hello;
	if (net_ctl_recv(ctl, &type, &payload, &plen, x->usb_conn ? 120000 : 10000) != 1 || type != PROTO_CTL_HELLO ||
	    proto_hello_decode(payload, plen, &hello) != 0) {
		LOG("no valid HELLO from the phone");
		return END_REJECTED;
	}
	LOG("phone '%s': %ux%u at %u dpi, %u refresh rates", hello.device_name, hello.native_width, hello.native_height,
	    hello.density_dpi, hello.n_refresh);
	if (!x->C.insecure && !authorize(x, ctl, &c->dev, x->ks_path))
		return END_REJECTED;
	if (hello.proto_min > PROTO_VERSION || hello.proto_max < PROTO_VERSION) {
		reject(ctl, 1, "no common protocol version");
		return END_REJECTED;
	}
	/* the video codec: what the phone can decode, within what this PC allows (the encoder is opened in bring_up,
	 * which may find the GPU cannot do the best one) */
	unsigned codec_set = x->C.codecs & codec_set_from_list(hello.codecs, hello.n_codecs);
	if (!codec_set) {
		char pc[24], ph[24];
		codec_set_format(x->C.codecs, pc, sizeof pc);
		codec_set_format(codec_set_from_list(hello.codecs, hello.n_codecs), ph, sizeof ph);
		LOG("no video codec in common: this PC allows %s, the phone offers %s", pc, *ph ? ph : "none of them");
		char why[PROTO_TEXT_MAX];
		snprintf(why, sizeof why, "no video codec in common (this PC allows %s, the phone can decode %s)", pc,
			 *ph ? ph : "neither");
		reject(ctl, 4, why);
		return END_REJECTED;
	}
	x->D.codec_set = codec_set;
	bool codec_kept =
		x->D.codec &&
		(codec_set & (1u << x->D.codec)); /* the encoder kept for a returning phone can serve this one */

	x->hello = hello;
	x->have_dev_pub = !x->C.insecure;
	if (x->have_dev_pub)
		memcpy(x->dev_pub, c->dev.pub, PC_DH_LEN);
	x->rate_limit_mhz = x->have_dev_pub ? rates_load(x, x->dev_pub, x->usb_conn) * 1000
					    : 0; /* what this device was found able to sustain, under today's cap */
	if (x->rate_limit_mhz)
		LOG("this device sustains %u Hz over %s (found earlier): starting there", x->rate_limit_mhz / 1000,
		    x->usb_conn ? "USB" : "the network");
	x->stepped = false;
	x->idr_unres = 0;
	ratestep_reset(&x->rs);
	struct edid_params ep;
	struct edid_timing timing;
	uint8_t edid[EDID_SIZE];
	const char *why = "";
	int reason = choose_mode(x, &hello, &ep, &timing, edid, &why);
	if (reason) {
		reject(ctl, (uint16_t)reason, why);
		return END_REJECTED;
	}

	/* the monitor: still there from before (a phone that came back in time), or new */
	if (x->D.vd && x->D.enc && codec_kept && x->D.width == ep.width && x->D.height == ep.height &&
	    x->D.refresh_mhz == ep.refresh_mhz) {
		LOG("the virtual output %ux%u is still there: reusing it", x->D.width, x->D.height);
	} else {
		if (!codec_kept)
			x->D.codec = 0; /* a different codec: the encoder is opened again */
		int err = bring_up(x, &ep, &timing, edid);
		if (err == -ENODEV && !x->D.vd) {
			LOG("no free evdi device");
			reject(ctl, 3, "no virtual display available");
			x->exit_code = 3;
			return END_FATAL;
		}
		if (err) {
			LOG("cannot bring up the output and encoder: %s", strerror(-err));
			reject(ctl, 4, "no video encoder or display");
			return END_REJECTED;
		}
	}
	touch_start(x, &hello, x->D.width, x->D.height, &ep);
	x->D.epoch = 0;
	x->D.awaiting_ack = false;
	x->D.new_epoch_pending = false;
	x->D.force_idr = true; /* the stream starts from a keyframe, whatever the encoder sent before */
	x->D.refresh_due_us = 0;
	x->D.refine_due_us = 0;
	x->D.refine_left = 0;
	x->D.dump_due_us = 0;
	x->D.dump_path = getenv("PDISP_DUMP_FRAME");

	/* ---- SETUP */
	x->D.session_id = (uint32_t)(net_now_us() * 2654435761u) ^ (uint32_t)getpid();
	int ufd = c->ufd;
	if (!x->usb_conn) {
		ufd = net_udp_bind(x->C.port);
		if (ufd < 0) {
			LOG("cannot bind UDP port %u: %s", x->C.port, strerror(-ufd));
			return END_REJECTED;
		}
		c->ufd = ufd;
	}
	struct proto_setup su;
	memset(&su, 0, sizeof su);
	su.proto_version = PROTO_VERSION;
	su.session_id = x->D.session_id;
	su.udp_port = (uint16_t)x->C.port;
	make_params(x, &su.params);
	uint8_t sb[1400];
	int sn = proto_setup_encode(&su, sb, sizeof sb);
	if (sn < 0 || net_ctl_send(ctl, PROTO_CTL_SETUP, sb, (size_t)sn) != 0) {
		LOG("cannot send SETUP");
		return END_LINK;
	}
	if (make_sender(x) != 0)
		return END_FATAL;

	/* ---- wait for READY (TCP) and the phone's first UDP packet */
	struct sockaddr_in *peer = &c->peer;
	bool have_peer = x->usb_conn, ready = false; /* over USB the datagram socket is already connected */
	uint64_t deadline = net_now_us() + 15000000;
	while (!stop && !(ready && have_peer) && net_now_us() < deadline) {
		struct pollfd p[2] = {{.fd = c->cfd, .events = POLLIN}, {.fd = ufd, .events = POLLIN}};
		if (poll(p, 2, 100) <= 0) {
			service_display(x);
			continue;
		}
		if (p[1].revents & POLLIN) {
			uint8_t b[2048];
			struct sockaddr_in from;
			socklen_t fl = sizeof from;
			ssize_t n = recvfrom(ufd, b, sizeof b, 0, (struct sockaddr *)&from, &fl);
			if (n > 0 && !x->C.insecure) {
				int o = sec_udp_open(&x->secudp, b, (size_t)n);
				n = o < 0 ? -1 : o;
				x->D.auth_drops += o < 0;
			}
			struct proto_pkt_hdr h;
			if (n >= PROTO_PKT_HDR_SIZE && proto_pkt_hdr_read(b, (size_t)n, &h) == 0 &&
			    h.session_id == x->D.session_id && h.type == PROTO_PKT_HELLO_UDP) {
				*peer = from;
				have_peer = true;
			}
		}
		if (p[0].revents & POLLIN) {
			int r = net_ctl_recv(ctl, &type, &payload, &plen, 0);
			if (r == 1 && type == PROTO_CTL_READY)
				ready = true;
			else if (r < 0) {
				LOG("phone went away during setup");
				return END_LINK;
			}
		}
	}
	if (stop)
		return END_STOP;
	if (!(ready && have_peer)) {
		LOG("the phone did not finish setting up");
		return END_LINK;
	}
	char addr[64];
	inet_ntop(AF_INET, &peer->sin_addr, addr, sizeof addr);
	LOG("streaming to %s:%u (session %08x)", addr, ntohs(peer->sin_port), x->D.session_id);
	ctl_session_begin(x, hello.device_name);

	/* ---- stream: the first frame is the current screen, so a static desktop shows up at once */
	x->brightness_sent = -1; /* a phone that connects is told the level the host set earlier */
	x->D.streaming = true;
	struct vdisplay_frame cur;
	if (vdisplay_current_frame(x->D.vd, &cur))
		encode_and_submit(x, cur.data, cur.stride, net_now_us(), PIC_NEW);
	else
		x->D.refresh_due_us = net_now_us() + 100000;

	enum end_reason end = END_LINK;
	uint64_t last_rx = net_now_us(), end_us = run_secs > 0 ? net_now_us() + (uint64_t)(run_secs * 1e6) : 0;
	uint64_t last_pub = net_now_us();
	uint64_t last_report = net_now_us(), next_ping = net_now_us() + 2000000,
		 next_usb_nudge = net_now_us() + 3000000, last_pong = net_now_us();
	int evfd = vdisplay_event_fd(x->D.vd);
	uint8_t pkt[2048];
	int done = 0;
	while (!done) {
		if (stop) {
			end = END_STOP;
			break;
		}
		uint64_t now = net_now_us();
		if (atomic_exchange(&x->disconnect_req, 0)) {
			LOG("a client asked to end the session");
			end = END_USER;
			break;
		}
		if (now - last_pub >= 1000000) {
			last_pub = now;
			ctl_session_numbers(x, now);
		}
		if (end_us && now >= end_us) {
			end = END_STOP;
			break;
		}
		uint64_t due = vsend_next_due_us(x->D.vs, now);
		int timeout_ms = due <= now ? 0 : (int)((due - now + 999) / 1000);
		if (timeout_ms > 10)
			timeout_ms = 10;
		struct pollfd p[4] = {{.fd = evfd, .events = POLLIN},
				      {.fd = ufd, .events = POLLIN},
				      {.fd = c->cfd, .events = POLLIN},
				      {.fd = x->lfd, .events = POLLIN}};
		uint64_t t_a = net_now_us();
		poll(p, 4, timeout_ms);
		if (x->lfd >= 0 && (p[3].revents & POLLIN))
			refuse_busy(x); /* a second device must not wait in the listen queue until this session ends */
		now = net_now_us();
		x->D.t_poll_us += now - t_a;

		vdisplay_service(x->D.vd);
		x->D.t_service_us += net_now_us() - now;

		for (;;) { /* feedback, time requests and other packets from the phone */
			struct sockaddr_in from;
			socklen_t fl = sizeof from;
			ssize_t n = recvfrom(ufd, pkt, sizeof pkt, 0, (struct sockaddr *)&from, &fl);
			if (n < 0)
				break;
			if (!x->C.insecure) { /* anything that does not authenticate (or is a replay) never reaches the
					      protocol code */
				int o = sec_udp_open(&x->secudp, pkt, (size_t)n);
				if (o < 0) {
					x->D.auth_drops++;
					continue;
				}
				n = o;
			}
			if (!x->usb_conn &&
			    (from.sin_addr.s_addr != peer->sin_addr.s_addr || from.sin_port != peer->sin_port))
				continue;
			last_rx = now;
			struct proto_pkt_hdr ph;
			if (n >= PROTO_PKT_HDR_SIZE + 8 && proto_pkt_hdr_read(pkt, (size_t)n, &ph) == 0 &&
			    ph.type == PROTO_PKT_TIME_REQ && ph.session_id == x->D.session_id) {
				/* clock sync: t2 is when this arrived, t3 when the answer leaves */
				struct proto_time_resp tr = {.t2 = net_now_us()};
				uint8_t rp[PROTO_PKT_HDR_SIZE + 24], body[24];
				if (proto_token_decode(pkt + PROTO_PKT_HDR_SIZE, 8, &tr.t1) == 0) {
					tr.t3 = net_now_us();
					int bn = proto_time_resp_encode(&tr, body, sizeof body);
					int rn = bn > 0 ? vsend_make_packet(x->D.vs, PROTO_PKT_TIME_RESP, body,
									    (size_t)bn, rp, sizeof rp)
							: -1;
					if (rn > 0)
						udp_send(x, ufd, rp, (size_t)rn, peer);
				}
				continue;
			}
			struct proto_pkt_hdr ih;
			if (proto_pkt_hdr_read(pkt, (size_t)n, &ih) == 0 && ih.type == PROTO_PKT_INPUT &&
			    ih.session_id == x->D.session_id) {
				handle_input(x, pkt + PROTO_PKT_HDR_SIZE, (size_t)n - PROTO_PKT_HDR_SIZE, ufd, peer);
				continue;
			}
			vsend_on_packet(x->D.vs, pkt, (size_t)n, now);
		}

		/* the control channel */
		if (p[2].revents & (POLLIN | POLLHUP)) {
			for (;;) {
				int r = net_ctl_recv(ctl, &type, &payload, &plen, 0);
				if (r == 0)
					break;
				if (r < 0) {
					LOG("control connection closed");
					end = END_LINK;
					done = 1;
					break;
				}
				if (type == PROTO_CTL_CLOSE) {
					struct proto_close cl;
					uint16_t why_closed =
						proto_close_decode(payload, plen, &cl) == 0 ? cl.reason : 0;
					LOG("the phone closed the session (%s)", why_closed == 1   ? "its screen locked"
										 : why_closed == 3 ? "error"
												   : "on purpose");
					end = why_closed == 1 ? END_LOCK : why_closed == 3 ? END_LINK : END_USER;
					done = 1;
					break;
				}
				if (type == PROTO_CTL_PING)
					net_ctl_send(ctl, PROTO_CTL_PONG, payload, plen);
				else if (type == PROTO_CTL_PONG) {
					x->D.pongs++;
					last_pong = now;
				} else if (type == PROTO_CTL_RECONFIGURE_ACK && x->D.awaiting_ack) {
					x->D.awaiting_ack = false;
					x->D.streaming = true;
					x->D.new_epoch_pending = true;
					x->D.force_idr = true;
					LOG("the phone confirmed epoch %u: streaming %ux%u", x->D.epoch, x->D.width,
					    x->D.height);
					if (vdisplay_current_frame(x->D.vd, &cur) &&
					    (unsigned)cur.width == x->D.width && (unsigned)cur.height == x->D.height)
						encode_and_submit(x, cur.data, cur.stride, net_now_us(), PIC_NEW);
				} else if (type == PROTO_CTL_DISPLAY_CHANGED) {
					struct proto_hello nh;
					struct edid_params nep;
					struct edid_timing nt;
					uint8_t nedid[EDID_SIZE];
					const char *nwhy = "";
					if (proto_hello_decode(payload, plen, &nh) != 0 ||
					    choose_mode(x, &nh, &nep, &nt, nedid, &nwhy) != 0) {
						LOG("ignoring a display change that cannot be honoured: %s", nwhy);
					} else if (nep.width == x->D.width && nep.height == x->D.height &&
						   nep.refresh_mhz == x->D.refresh_mhz) {
						LOG("display change without a mode change: nothing to do");
					} else {
						LOG("the phone's display changed to %ux%u: reconfiguring", nep.width,
						    nep.height);
						x->hello = nh;
						int rr = reconfigure(x, ctl, &nh, &nep, &nt, nedid);
						if (rr) {
							end = rr == 2 ? END_FATAL : END_LINK;
							done = 1;
							break;
						}
						evfd = vdisplay_event_fd(x->D.vd);
					}
				}
			}
			if (done)
				break;
		}
		if (x->brightness >= 0 && x->brightness != x->brightness_sent && !x->D.awaiting_ack) {
			uint8_t bb = (uint8_t)x->brightness;
			x->brightness_sent = x->brightness;
			net_ctl_send(ctl, PROTO_CTL_BRIGHTNESS, &bb, 1);
		}
		if (x->D.awaiting_ack && now > x->D.ack_deadline_us) {
			LOG("the phone did not confirm the reconfiguration");
			end = END_LINK;
			break;
		}
		if (now > next_ping) { /* liveness of the control channel itself */
			next_ping = now + 2000000;
			uint8_t tb[8];
			if (proto_token_encode(now, tb, sizeof tb) == 8)
				net_ctl_send(ctl, PROTO_CTL_PING, tb, 8);
		}
		if (x->C.usb && !x->usb_conn &&
		    now > next_usb_nudge) { /* a network session, and a cable may be plugged in: move to it (the app
					       switches when the accessory appears) */
			next_usb_nudge = now + 3000000;
			if (usblink_nudge(x->C.usb_vid) > 0)
				LOG("an Android device is plugged into this PC: asking it to switch to the cable");
		}
		if (now - last_pong > 8000000 && x->D.pongs) {
			LOG("no PONG for 8 s: the control channel is dead");
			end = END_LINK;
			break;
		}
		if (x->usb_conn && usblink_gone(c->link)) {
			LOG("the USB cable was unplugged");
			end = END_LINK;
			break;
		}
		if (now - last_rx > 3000000 && !x->D.awaiting_ack) {
			LOG("no packets from the phone for 3 s");
			end = END_LINK;
			break;
		}

		if (x->D.refresh_due_us && now >= x->D.refresh_due_us && x->D.streaming &&
		    vdisplay_current_frame(x->D.vd, &cur) && (unsigned)cur.width == x->D.width &&
		    (unsigned)cur.height == x->D.height) {
			x->D.refresh_due_us = 0;
			encode_and_submit(x, cur.data, cur.stride, now,
					  PIC_REPAIR); /* same screen again, predicted from a frame the phone has */
		}
		if (x->D.dump_due_us && now >= x->D.dump_due_us && x->D.streaming &&
		    vdisplay_current_frame(x->D.vd, &cur) && (unsigned)cur.width == x->D.width &&
		    (unsigned)cur.height == x->D.height) {
			x->D.dump_due_us = 0;
			dump_frame(cur.data, cur.stride, x->D.width, x->D.height, x->D.dump_path);
		}
		if (x->D.refine_due_us && now >= x->D.refine_due_us &&
		    (vsend_queue_delay_us(x->D.vs) > 20000 || vsend_bitrate_kbps(x->D.vs) < 12000))
			x->D.refine_due_us =
				now +
				x->C.refine_gap_ms * 1000ull; /* the link is busy or slow: refinement frames would only
							      queue up, get lost and keep the rate down. Wait. */
		if (x->D.refine_due_us && now >= x->D.refine_due_us && x->D.streaming &&
		    vdisplay_current_frame(x->D.vd, &cur) && (unsigned)cur.width == x->D.width &&
		    (unsigned)cur.height == x->D.height) {
			x->D.refine_due_us = 0;
			encode_and_submit(x, cur.data, cur.stride, now,
					  PIC_REFINE); /* the screen stopped changing: better quality for it */
		}

		for (int guard = 0; guard < 256; guard++) { /* send what is due */
			now = net_now_us();
			if (vsend_next_due_us(x->D.vs, now) > now)
				break;
			int n = vsend_next_packet(x->D.vs, now, pkt, sizeof pkt);
			if (n <= 0)
				break;
			if (udp_send(x, ufd, pkt, (size_t)n, peer) < 0)
				x->D.send_errors++;
			else
				x->D.sent_packets++;
		}

		if (now - last_report >= 2000000) {
			last_report = now;
			const struct vsend_stats *st = vsend_stats(x->D.vs);
			const unsigned fb_dec_x10 = st->fb_decode_max_x10; /* the feedback window is reset below */
			const unsigned fb_queue_us = st->fb_queue_max_us;
			LOG("frames %llu (skipped %llu, idr %llu), %.1f Mbit/s target, FEC %u%%, repairs %llu, nacks "
			    "%llu, lost %llu, "
			    "queue %.1f ms, unresolved %u, phone: queue %.1f ms decode %.1f ms recv >= %.1f Mbit/s",
			    (unsigned long long)x->D.frames_encoded, (unsigned long long)x->D.frames_skipped,
			    (unsigned long long)x->D.idr_frames, vsend_bitrate_kbps(x->D.vs) / 1000.0,
			    vsend_fec_percent(x->D.vs), (unsigned long long)st->repair_packets,
			    (unsigned long long)st->nacks, (unsigned long long)st->frames_lost,
			    vsend_queue_delay_us(x->D.vs) / 1000.0, vsend_unresolved(x->D.vs),
			    st->fb_queue_max_us / 1000.0, st->fb_decode_max_x10 / 10.0, st->fb_recv_kbps_min / 1000.0);
			if (x->D.iv_n)
				LOG("pipeline per frame (%u frames): upload %.2f ms, convert %.2f ms, encode %.2f ms, "
				    "slowest %.2f ms",
				    x->D.iv_n, x->D.iv_up / x->D.iv_n, x->D.iv_conv / x->D.iv_n,
				    x->D.iv_enc / x->D.iv_n, x->D.iv_max);
			x->D.iv_up = x->D.iv_conv = x->D.iv_enc = x->D.iv_max = 0;
			x->D.iv_n = 0;
			vsend_reset_report(x->D.vs);

			/* is this rate sustainable? A quiet screen proves nothing; trouble over most of 12 s steps down
			 * to the next rate the device offers */
			struct ratestep_sample rs = {.active = x->D.frames_encoded > x->prev_frames && x->D.streaming,
						     .idr_unresolved = x->idr_unres - x->prev_idr,
						     .frames_lost = (unsigned)(st->frames_lost - x->prev_lost),
						     .phone_slow = fb_dec_x10 >= 500,
						     .low_rate = vsend_bitrate_kbps(x->D.vs) < 6000,
						     .heavy_repair = (st->repair_packets - x->prev_rep) * 100 >
									     (st->packets - x->prev_pkts) * 12 &&
								     st->packets > x->prev_pkts + 50,
						     .queue_high = vsend_queue_delay_us(x->D.vs) > 40000 ||
								   fb_queue_us > 40000};
			x->prev_frames = x->D.frames_encoded;
			x->prev_lost = st->frames_lost;
			x->prev_idr = x->idr_unres;
			x->prev_pkts = st->packets;
			x->prev_rep = st->repair_packets;
			enum ratestep_action act = x->D.awaiting_ack ? RATESTEP_NONE : ratestep_tick(&x->rs, &rs);
			if (act == RATESTEP_DOWN) {
				unsigned lower = ratestep_next_lower(x->hello.refresh_mhz, x->hello.n_refresh,
								     x->D.refresh_mhz, 30000);
				struct edid_params nep;
				struct edid_timing nt;
				uint8_t nedid[EDID_SIZE];
				const char *nwhy = "";
				if (!lower)
					LOG("the stream is not healthy at %u Hz and the device offers nothing lower",
					    x->D.refresh_mhz / 1000);
				else {
					LOG("the stream is not healthy at %u Hz (keyframes forced %u, lost %u, decode "
					    "up to %.0f ms, target %.1f Mbit/s, repairs %s): trying %u Hz",
					    x->D.refresh_mhz / 1000, rs.idr_unresolved, rs.frames_lost,
					    fb_dec_x10 / 10.0, vsend_bitrate_kbps(x->D.vs) / 1000.0,
					    rs.heavy_repair ? "heavy" : "light", lower / 1000);
					x->rate_limit_mhz = lower;
					x->stepped = true;
					if (choose_mode(x, &x->hello, &nep, &nt, nedid, &nwhy) == 0) {
						int rr = reconfigure(x, ctl, &x->hello, &nep, &nt, nedid);
						if (rr) {
							end = rr == 2 ? END_FATAL : END_LINK;
							break;
						}
						evfd = vdisplay_event_fd(x->D.vd);
					}
				}
			} else if (act == RATESTEP_STABLE && x->stepped && x->have_dev_pub) {
				LOG("%u Hz is stable for this device: remembering it", x->D.refresh_mhz / 1000);
				rates_save(x, x->dev_pub, x->usb_conn, x->D.refresh_mhz / 1000, x->C.max_hz_mhz / 1000);
			}
		}
	}

	const struct vsend_stats *st = vsend_stats(x->D.vs);
	printf("DAEMON frames=%llu skipped=%llu idr=%llu packets=%llu repair_packets=%llu nacks=%llu frames_lost=%llu "
	       "encode_ms_avg=%.2f encode_ms_max=%.2f reconfigs=%llu pongs=%llu auth_drops=%llu touch_events=%lu\n",
	       (unsigned long long)x->D.frames_encoded, (unsigned long long)x->D.frames_skipped,
	       (unsigned long long)x->D.idr_frames, (unsigned long long)st->packets,
	       (unsigned long long)st->repair_packets, (unsigned long long)st->nacks,
	       (unsigned long long)st->frames_lost,
	       x->D.frames_encoded ? x->D.encode_ms_sum / x->D.frames_encoded : 0.0, x->D.encode_ms_max,
	       (unsigned long long)x->D.reconfigs, (unsigned long long)x->D.pongs, (unsigned long long)x->D.auth_drops,
	       x->touch_events_applied);
	fflush(stdout);
	if (end == END_STOP) { /* tell the phone we are going away on purpose */
		uint8_t cb[64];
		struct proto_close cl;
		memset(&cl, 0, sizeof cl);
		int cn = proto_close_encode(&cl, cb, sizeof cb);
		if (cn > 0)
			net_ctl_send(ctl, PROTO_CTL_CLOSE, cb, (size_t)cn);
	}
	/* the session is over: no more video, fingers lifted; the monitor and encoder stay for the caller to decide
	 * about */
	x->D.streaming = false;
	if (x->D.vs) {
		vsend_destroy(x->D.vs);
		x->D.vs = NULL;
	}
	if (x->touchdev)
		touch_release_all(x->touchdev);
	if (x->pendev)
		pen_release_all(x->pendev);
	return end;
}

static int run_session(struct pdispd *x, double run_secs)
{
	t_start = net_now_us();
	if (x->C.insecure) {
		LOG("WARNING: running without authentication or encryption (-I): development only");
	} else {
		char cdir[900];
		if (x->C.config_dir)
			snprintf(cdir, sizeof cdir, "%s", x->C.config_dir);
		else if (identity_default_dir(cdir, sizeof cdir) != 0) {
			LOG("cannot work out the config directory: use -K DIR");
			return 1;
		}
		int created, e = identity_load_or_create(cdir, &x->id, &created);
		if (e) {
			LOG("cannot use the identity in %s: %s", cdir, strerror(-e));
			return 1;
		}
		char fp[IDENTITY_FINGERPRINT_LEN];
		identity_fingerprint(x->id.pub, fp);
		LOG("%s identity in %s, key %s", created ? "created a new" : "using the", cdir, fp);
		snprintf(x->ks_path, sizeof x->ks_path, "%s/authorized_keys", cdir);
		snprintf(x->conf_path, sizeof x->conf_path, "%s/pdispd.conf", cdir);
		snprintf(x->rates_path, sizeof x->rates_path, "%s/learned_rates", cdir);
		conf_load(x);
	}
	if (!x->C.usb || x->C.also_net) {
		x->lfd = net_tcp_listen(x->C.port);
		if (x->lfd < 0) {
			fprintf(stderr, "cannot listen on %u: %s\n", x->C.port, strerror(-x->lfd));
			return 1;
		}
		LOG("listening on port %u", x->C.port);
		if (!x->C.no_mdns) {
			char host[64] = "", label[64] = "pdisp", inst[64], fp[IDENTITY_FINGERPRINT_LEN], fptxt[40];
			gethostname(host, sizeof host - 1);
			size_t j = 5;
			for (const char *h = host; *h && j < sizeof label - 1;
			     h++) { /* a DNS label: letters, digits and hyphens */
				if (j == 5)
					label[j++] = '-';
				label[j++] = (*h >= 'A' && *h <= 'Z')				      ? *h + 32
					     : ((*h >= 'a' && *h <= 'z') || (*h >= '0' && *h <= '9')) ? *h
												      : '-';
			}
			label[j] = 0;
			snprintf(inst, sizeof inst, "pdisp on %s", host[0] ? host : "this PC");
			const char *txt[3] = {"v=1", NULL, NULL};
			if (!x->C.insecure) {
				identity_fingerprint(x->id.pub, fp);
				snprintf(fptxt, sizeof fptxt, "fp=%s", fp);
				txt[1] = fptxt;
			}
			struct mdns_svc ms;
			mdns_svc_init(&ms, inst, label, (uint16_t)x->C.port, txt);
			int me = mdns_start(&ms, &x->mdns);
			if (me == 0)
				LOG("announcing \"%s\" on the local network (mDNS)", inst);
			else
				LOG("not announcing on the local network: %s", strerror(-me));
		}
	} else {
		LOG("waiting for a tablet on USB");
	}
	{ /* the control socket for a GUI or a script (docs/control.md) */
		char cpath[200] = "";
		const char *rt = getenv("XDG_RUNTIME_DIR");
		if (x->C.control_path)
			snprintf(cpath, sizeof cpath, "%s", x->C.control_path);
		else if (rt && *rt)
			snprintf(cpath, sizeof cpath, "%s/pdisp/control.sock", rt);
		if (cpath[0] && strcmp(cpath, "none")) {
			const struct control_ops ops = {.disconnect = op_disconnect,
							.devices = op_devices,
							.remove_device = op_remove_device,
							.set_config = op_set_config,
							.user = x};
			int ce = control_start(cpath, &ops);
			if (ce == 0)
				LOG("control socket %s", cpath);
			else
				LOG("no control socket (%s): %s", cpath, strerror(-ce));
		}
		ctl_set_usb_state(x, "waiting");
	}

	bool single = x->C.once || run_secs > 0; /* -o and -S serve one session and exit */
	uint64_t grace_deadline = 0;		 /* while the monitor waits for a lost phone: when it gives up */
	int exit_code = 0;
	for (;;) {
		struct conn c;
		int r = acquire_peer(x, &c, grace_deadline);
		if (r == -ECANCELED)
			break;
		if (r == -ECONNABORTED) {
			LOG("a client removed the waiting monitor");
			teardown_output(x);
			grace_deadline = 0;
			x->grace_active = false;
			ctl_publish(x);
			continue;
		}
		if (r == -ETIMEDOUT) {
			LOG("the phone did not come back within %u s", x->C.grace_secs);
			teardown_output(x);
			grace_deadline = 0;
			x->grace_active = false;
			ctl_publish(x);
			if (single)
				break;
			continue;
		}
		if (r) {
			exit_code = 1;
			break;
		}
		enum end_reason end = serve(x, &c, run_secs);
		ctl_session_end(x);
		conn_close(&c);
		if (end == END_FATAL) {
			exit_code = x->exit_code ? x->exit_code : 1;
			break;
		}
		if (end == END_STOP)
			break;
		if (end == END_REJECTED) {
			if (single)
				break;
			continue;
		} /* the monitor and any grace period are as they were */
		if (single)
			break;
		if (end == END_LINK && x->C.grace_secs && x->D.vd) {
			grace_deadline = net_now_us() + (uint64_t)x->C.grace_secs * 1000000;
			x->grace_active = true;
			ctl_publish(x);
			LOG("lost the phone: keeping the virtual output for %u s in case it comes back",
			    x->C.grace_secs);
		} else {
			teardown_output(x); /* on purpose, or its screen locked, or no grace period: the compositor
					      moves the windows away now */
			grace_deadline = 0;
			x->grace_active = false;
			ctl_publish(x);
		}
	}
	mdns_stop(x->mdns);
	x->mdns = NULL;
	teardown_output(x);
	control_stop();
	if (x->lfd >= 0)
		close(x->lfd);
	return exit_code;
}
