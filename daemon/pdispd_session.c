/* pdispd: the session loop. One connected device from the handshake to the end: acquiring the peer, serving frames and
 * input, renegotiating after a rotation or a rate change, and the monitor's grace period (docs/lifecycle.md). */
#define _GNU_SOURCE // ppoll
#include "pdispd.h"

void cb_invalidate(uint32_t lost, void *user)
{
	struct pdispd *x = user;
	if (x->D.enc)
		encoder_invalidate_frame(x->D.enc, lost);
	if (!x->D.refresh_due_us)
		x->D.refresh_due_us = net_now_us() + 20000; /* on a static screen nothing else would repair it */
}

void cb_need_idr(void *user)
{
	struct pdispd *x = user;
	if (!x->D.force_idr)
		x->D.idr_cause = 2; /* the phone asked */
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

/* Send the packets that are due. Called after each encode as well as from the loop: when several display updates are
 * waiting, the loop encodes them one after another (about 7 ms each) and would otherwise hold the first picture until
 * the last was encoded, 15 to 25 ms of delay on every pointer movement. */
static void send_due(struct pdispd *x)
{
	uint8_t pkt[2048];
	if (!x->D.send_peer)
		return;
	for (int guard = 0; guard < 256; guard++) {
		uint64_t now = net_now_us();
		if (vsend_next_due_us(x->D.vs, now) > now)
			break;
		int n = vsend_next_packet(x->D.vs, now, pkt, sizeof pkt);
		if (n <= 0)
			break;
		if (udp_send(x, x->D.send_fd, pkt, (size_t)n, x->D.send_peer) < 0)
			x->D.send_errors++;
		else
			x->D.sent_packets++;
	}
}

static void encode_and_submit(struct pdispd *x, const uint8_t *pixels, int stride, uint64_t capture_us,
			      enum pic_kind kind)
{
	uint64_t now = net_now_us();
	/* The compositor can deliver more updates than the stream's refresh rate (124 a second on a 90 Hz output while
	 * the pointer moves): the phone can show only one per frame interval, so the others would only cost encode time
	 * and delay the ones that count. Hold a new capture that comes too early; it is encoded at the next slot from
	 * the then newest screen. */
	if (kind == PIC_NEW && x->D.refresh_mhz && x->D.last_new_us) {
		uint64_t interval = 1000000000ull / x->D.refresh_mhz, slack = interval / 10;
		if (now + slack < x->D.last_new_us + interval) {
			x->D.frames_coalesced++;
			x->D.refresh_due_us = x->D.last_new_us + interval;
			x->D.held_new = true;
			return;
		}
	}
	if (kind == PIC_NEW)
		x->D.last_new_us = now;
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
		x->D.idr_cause = 1; /* too many frames unresolved */
		LOG("%u frames unresolved, rtt %.1f ms: sending an IDR", vsend_unresolved(x->D.vs),
		    vsend_rtt_us(x->D.vs) / 1000.0);
	}
	struct encoder_packet p;
	int rc = encoder_encode(x->D.enc, pixels, stride, x->D.force_idr, &p);
	if (rc != 0) {
		LOG("encode failed: %s", strerror(-rc));
		return;
	}
	const bool forced = x->D.force_idr;
	const int cause = x->D.idr_cause;
	x->D.force_idr = false;
	x->D.idr_cause = 0;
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
	x->D.iv_kind[kind]++;
	{
		uint64_t ce = net_now_us() - capture_us; /* grab start to encoded: the grab copies the whole picture,
							    then upload, convert, encode */
		x->D.iv_cap_enc_sum_us += ce;
		if (ce > x->D.iv_cap_enc_max_us)
			x->D.iv_cap_enc_max_us = ce;
	}
	if (p.size > x->D.iv_max_size)
		x->D.iv_max_size = p.size;
	if (ms > x->D.iv_max)
		x->D.iv_max = ms;
	if (p.idr &&
	    x->D.frames_encoded > 1) { /* why this keyframe: asked for, or the encoder had no valid reference left */
		if (forced && cause == 1)
			x->D.idr_why[0]++;
		else if (forced && cause == 2)
			x->D.idr_why[1]++;
		else if (!forced)
			x->D.idr_why[2]++; /* every retained picture had been lost */
		else
			x->D.idr_why[3]++; /* forced for another reason (a new epoch, the first picture of a session) */
	}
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
	send_due(x);
	x->D.refresh_due_us = 0;
	x->D.held_new = false;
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

void on_brightness(unsigned percent, void *user)
{
	struct pdispd *x = user;
	x->brightness = (int)percent;
	__atomic_store_n(&x->root->brightness, (int)percent,
			 __ATOMIC_RELAXED); /* the next device to connect is told too */
	LOG("brightness set to %u %% by the host", percent);
}

void on_frame(const struct vdisplay_frame *f, void *user)
{
	struct pdispd *x = user;
	if (!x->D.streaming)
		return;
	if ((unsigned)f->width != x->D.width || (unsigned)f->height != x->D.height)
		return;
	encode_and_submit(x, f->data, f->stride, f->grab_ns / 1000, PIC_NEW);
}

/* ---- choosing a mode and bringing the pipeline up */

int reject(struct net_ctl *c, uint16_t reason, const char *text)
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

void refuse_busy(struct pdispd *x)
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

/* A datagram from the phone: from the socket of the port, or, in -D mode, the message the router forwarded (the
 * sender's address, then the datagram). */
ssize_t udp_recv(struct pdispd *x, int fd, void *buf, size_t cap, struct sockaddr_in *from)
{
	if (!x->routed) {
		socklen_t fl = sizeof *from;
		return recvfrom(fd, buf, cap, 0, (struct sockaddr *)from, &fl);
	}
	uint8_t m[sizeof *from + 2400];
	ssize_t n = recv(fd, m, sizeof m, 0);
	if (n < (ssize_t)sizeof *from) {
		errno = n < 0 ? errno : EAGAIN;
		return -1;
	}
	memcpy(from, m, sizeof *from);
	n -= (ssize_t)sizeof *from;
	if ((size_t)n > cap)
		n = (ssize_t)cap;
	memcpy(buf, m + sizeof *from, (size_t)n);
	return n;
}

/* a datagram to the phone: sendto() on the network, plain send() on the connected USB socket */
ssize_t udp_send(struct pdispd *x, int fd, const void *buf, size_t n, const struct sockaddr_in *peer)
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

void conn_init(struct conn *c)
{
	memset(c, 0, sizeof *c);
	c->cfd = c->ufd = -1;
	c->ctl.fd = -1;
}

void conn_close(struct conn *c)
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

/* Keeps capturing while nobody is connected, so the compositor's updates to the virtual output never back up. */
void service_display(struct pdispd *x)
{
	if (x->D.vd)
		vdisplay_service(x->D.vd);
}

/* Waits for a phone to connect and pass the secure handshake. `deadline_us` is when to give up (0 = never). Returns 0,
 * -ETIMEDOUT (the grace period ran out), -ECANCELED (shutting down) or another negative errno (fatal). */
int acquire_peer(struct pdispd *x, struct conn *c, uint64_t deadline_us)
{
	for (;;) {
		conn_init(c);
		x->usb_conn = false;
		ctl_set_usb_state(x, "waiting");
		for (;;) { /* in short slices, so the display keeps being serviced and the deadline is honoured; a cable
			      and the network are both watched when both are on */
			if (pdispd_stop)
				return -ECANCELED;
			discovery_apply(x);
			if (initiate_pending(x)) { /* the PC's user chose a device to pair with or connect to */
				if (initiate_connection(x, c)) {
					x->usb_conn = false;
					return 0;
				}
				continue;
			}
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
			if (x->C.usb && !atomic_load(&x->root->usb_on)) {
				ctl_set_usb_state(x, "off"); /* switched off: no cable is looked for */
				if (x->lfd < 0)
					poll(NULL, 0,
					     200); /* a cable is all this daemon serves: nothing else to wait on */
			} else if (x->C.usb && atomic_load(&x->root->usb_sessions)) {
				if (x->lfd < 0)
					poll(NULL, 0, 200); /* the one cable is in use: nothing to look for */
			} else if (x->C.usb) {
				if (!strcmp(x->root->cs.usb_state, "off"))
					ctl_set_usb_state(x, "waiting"); /* just switched on */
				int rd, wr;
				int e = usblink_open(x->lfd >= 0 ? 300 : 500, x->C.usb_vid,
						     (const volatile int *)&pdispd_stop, &c->link, &rd, &wr);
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
		if (x->usb_conn && !x->C.insecure) {
			/* A cable whose app has not asked for anything sends nothing (the app talks over the cable only
			 * when the user taps Pair or Connect over USB): wait for it as long as the cable is there, but
			 * not in front of a network device or a connection the PC's user started. */
			bool alive = false;
			const char *why = NULL;
			while (!alive && !why) {
				if (pdispd_stop) {
					conn_close(c);
					return -ECANCELED;
				}
				discovery_apply(x);
				struct pollfd pw[2] = {{.fd = c->cfd, .events = POLLIN},
						       {.fd = x->lfd, .events = POLLIN}};
				poll(pw, 2, 200);
				service_display(x);
				alive = pw[0].revents != 0;
				if (pw[1].revents & POLLIN)
					why = "a network device is waiting: leaving the silent USB peer";
				else if (initiate_pending(x))
					why = "a connection the PC started is waiting: leaving the silent USB peer";
				else if (usblink_gone(c->link))
					why = "the cable was unplugged";
			}
			if (!alive) {
				LOG("%s", why);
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
int reconfigure(struct pdispd *x, struct net_ctl *ctl, const struct proto_hello *nh, const struct edid_params *nep,
		const struct edid_timing *nt, const uint8_t nedid[EDID_SIZE])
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

/* The rate the daemon would try next, above the current one: the next higher the device offers, within the cap and
 * within what the chosen codec's decoder holds, and below any rate that was not healthy earlier in this session; 0 if
 * there is none. */
static unsigned next_probe_rate(const struct pdispd *x)
{
	unsigned ceiling = x->C.max_hz_mhz;
	for (int i = 0; i < x->hello.n_codecs; i++) {
		const struct proto_codec_offer *o = &x->hello.codecs[i];
		if (o->codec == x->D.codec && o->max_refresh_mhz && (!ceiling || o->max_refresh_mhz < ceiling))
			ceiling = o->max_refresh_mhz;
	}
	unsigned higher = ratestep_next_higher(x->hello.refresh_mhz, x->hello.n_refresh, x->D.refresh_mhz, ceiling);
	if (higher && x->probe_failed_mhz && higher >= x->probe_failed_mhz)
		return 0;
	return higher;
}

/* How long a rate must have been stable before the next higher one is tried: 10 minutes (PDISP_PROBE_SECS changes it,
 * for experiments). */
static uint64_t probe_delay_us(void)
{
	const char *e = getenv("PDISP_PROBE_SECS");
	return (e && atoi(e) > 0 ? (uint64_t)atoi(e) : 600) * 1000000ull;
}

/* Applies x->rate_limit_mhz: chooses the mode under it and reconfigures. 0 when it is done, or when no mode could be
 * chosen (nothing changed); 1 or 2 as reconfigure() returns them. */
static int retarget_rate(struct pdispd *x, struct net_ctl *ctl)
{
	struct edid_params nep;
	struct edid_timing nt;
	uint8_t nedid[EDID_SIZE];
	const char *nwhy = "";
	if (choose_mode(x, &x->hello, &nep, &nt, nedid, &nwhy) != 0)
		return 0;
	return reconfigure(x, ctl, &x->hello, &nep, &nt, nedid);
}

enum end_reason serve(struct pdispd *x, struct conn *c, double run_secs)
{
	struct net_ctl *ctl = &c->ctl;
	uint16_t type;
	const uint8_t *payload;
	size_t plen;
	struct proto_hello hello;
	if (c->have_hello) { /* a connection the PC started: the device's HELLO came with its answer */
		hello = c->hello;
	} else if (net_ctl_recv(ctl, &type, &payload, &plen, x->usb_conn ? 120000 : 10000) != 1 ||
		   type != PROTO_CTL_HELLO || proto_hello_decode(payload, plen, &hello) != 0) {
		LOG("no valid HELLO from the phone");
		return END_REJECTED;
	}
	LOG("phone '%s': %ux%u at %u dpi, %u refresh rates", hello.device_name, hello.native_width, hello.native_height,
	    hello.density_dpi, hello.n_refresh);
	if (hello.proto_min > PROTO_VERSION || hello.proto_max < PROTO_VERSION) {
		reject(ctl, 1, "no common protocol version");
		return END_REJECTED;
	}
	if (hello.purpose == PROTO_PURPOSE_PAIR) { /* only the one-time trust step: no session, no monitor */
		if (x->C.insecure)
			reject(ctl, 2, "pairing needs the secure protocol");
		else
			pair_device(x, ctl, &c->dev, x->ks_path);
		return END_PAIRED; /* nobody was served: a monitor kept for a lost device is as it was */
	}
	if (!x->C.insecure && !c->consented &&
	    !authorize_connect(x, ctl, &c->dev, x->ks_path)) /* consented: the PC's user started it */
		return END_REJECTED;
	/* the video codec: what the phone can decode, within what this PC allows (the encoder is opened in bring_up,
	 * which may find the GPU cannot do the best one) */
	unsigned codec_set = x->C.codecs & codec_set_from_offers(hello.codecs, hello.n_codecs);
	if (!codec_set) {
		char pc[24], ph[24];
		codec_set_format(x->C.codecs, pc, sizeof pc);
		codec_set_format(codec_set_from_offers(hello.codecs, hello.n_codecs), ph, sizeof ph);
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
	if (!codec_kept)
		x->D.codec = 0; /* a different codec: choose_mode and the encoder start again from the phone's offer */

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
	x->probe_due_us = 0;
	x->probe_failed_mhz = 0;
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
	if (x->D.codec_pref && x->D.codec_pref != codec_best(codec_set))
		LOG("codec %s: it holds %.0f Hz on this phone, more than %s", codec_name(x->D.codec_pref),
		    ep.refresh_mhz / 1000.0, codec_name(codec_best(codec_set)));

	/* the monitor: still there from before (a phone that came back in time), or new */
	if (x->D.vd && x->D.enc && codec_kept && x->D.width == ep.width && x->D.height == ep.height &&
	    x->D.refresh_mhz == ep.refresh_mhz) {
		LOG("the virtual output %ux%u is still there: reusing it", x->D.width, x->D.height);
	} else {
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
	x->D.session_id =
		(uint32_t)(net_now_us() * 2654435761u) ^ (uint32_t)getpid() ^ ((uint32_t)x->slot * 0x9e3779b1u);
	if (!x->D.session_id)
		x->D.session_id = 1;
	int ufd = c->ufd, sfd = c->ufd; /* where datagrams are read, and where they are sent from */
	x->routed = !x->usb_conn && x->root->shared_ufd >= 0 && x->sess_fd >= 0;
	if (x->routed) {
		ufd = x->sess_fd;
		sfd = x->root->shared_ufd;
		uint8_t junk[2400];
		while (recv(ufd, junk, sizeof junk, MSG_DONTWAIT) >= 0) /* what an earlier session left */
			;
		atomic_store(&x->route_id, x->D.session_id);
	} else if (!x->usb_conn) {
		ufd = net_udp_bind(x->C.port);
		if (ufd < 0) {
			LOG("cannot bind UDP port %u: %s", x->C.port, strerror(-ufd));
			return END_REJECTED;
		}
		sfd = ufd;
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
	while (!pdispd_stop && !(ready && have_peer) && net_now_us() < deadline) {
		struct pollfd p[2] = {{.fd = c->cfd, .events = POLLIN}, {.fd = ufd, .events = POLLIN}};
		if (poll(p, 2, 100) <= 0) {
			service_display(x);
			continue;
		}
		if (p[1].revents & POLLIN) {
			uint8_t b[2048];
			struct sockaddr_in from;
			socklen_t fl = sizeof from;
			ssize_t n = udp_recv(x, ufd, b, sizeof b, &from);
			(void)fl;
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
	if (pdispd_stop)
		return END_STOP;
	if (!(ready && have_peer)) {
		LOG("the phone did not finish setting up (READY %s, first datagram %s)", ready ? "seen" : "missing",
		    have_peer ? "seen" : "missing");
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
		if (pdispd_stop) {
			end = END_STOP;
			break;
		}
		x->D.send_fd = sfd;
		x->D.send_peer = peer;
		uint64_t now = net_now_us();
		if (x->D.iv_pass_start_us && now - x->D.iv_pass_start_us > x->D.iv_loop_max_us)
			x->D.iv_loop_max_us =
				now - x->D.iv_pass_start_us; /* the whole pass, the wait in poll included */
		x->D.iv_pass_start_us = now;
		if (atomic_exchange(&x->disconnect_req, 0)) {
			LOG("a client asked to end the session");
			end = END_PC_USER;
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
		uint64_t wait_us = due <= now ? 0 : due - now;
		if (wait_us > 10000)
			wait_us = 10000;
		if (x->D.refresh_due_us && x->D.streaming) { /* wake for a capture held to its frame slot: waiting for
							      the next display update would encode it late */
			uint64_t until_due =
				x->D.refresh_due_us > now ? x->D.refresh_due_us - now : 1000; /* never a spin */
			if (until_due < wait_us)
				wait_us = until_due;
		}
		struct pollfd p[4] = {{.fd = evfd, .events = POLLIN},
				      {.fd = ufd, .events = POLLIN},
				      {.fd = c->cfd, .events = POLLIN},
				      {.fd = x->lfd, .events = POLLIN}};
		uint64_t t_a = net_now_us();
		struct timespec wait = {.tv_sec = (time_t)(wait_us / 1000000),
					.tv_nsec = (long)(wait_us % 1000000) * 1000}; /* microseconds: a
					  millisecond wait cost a 120 Hz stream a sixth of its frames */
		ppoll(p, 4, &wait, NULL);
		if (x->lfd >= 0 && (p[3].revents & POLLIN))
			refuse_busy(x); /* a second device must not wait in the listen queue until this session ends */
		now = net_now_us();
		x->D.t_poll_us += now - t_a;

		vdisplay_service(x->D.vd);
		x->D.t_service_us += net_now_us() - now;

		for (;;) { /* feedback, time requests and other packets from the phone */
			struct sockaddr_in from;
			socklen_t fl = sizeof from;
			ssize_t n = udp_recv(x, ufd, pkt, sizeof pkt, &from);
			(void)fl;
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
						udp_send(x, sfd, rp, (size_t)rn, peer);
				}
				continue;
			}
			struct proto_pkt_hdr ih;
			if (proto_pkt_hdr_read(pkt, (size_t)n, &ih) == 0 && ih.type == PROTO_PKT_INPUT &&
			    ih.session_id == x->D.session_id) {
				handle_input(x, pkt + PROTO_PKT_HDR_SIZE, (size_t)n - PROTO_PKT_HDR_SIZE, sfd, peer);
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
										 : why_closed == PROTO_CLOSE_USER
											 ? "the user chose Disconnect"
											 : "it left the app");
					end = why_closed == 1 ? END_LOCK : why_closed == 3 ? END_LINK : END_USER;
					done = 1;
					break;
				}
				if (type == PROTO_CTL_FORGET &&
				    !x->C.insecure) { /* the device forgot this PC: forget it back */
					char fp[IDENTITY_FINGERPRINT_LEN];
					identity_fingerprint(c->dev.pub, fp);
					int removed = keystore_remove(x->ks_path, fp);
					LOG("the device forgot this PC: removed its key (%d removed)", removed);
					end = END_USER;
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
			const bool held = x->D.held_new;
			x->D.refresh_due_us = 0;
			x->D.held_new = false;
			encode_and_submit(
				x, cur.data, cur.stride, now,
				held ? PIC_NEW	    /* a capture held back to its frame slot */
				     : PIC_REPAIR); /* same screen again, predicted from a frame the phone has */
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
			if (udp_send(x, sfd, pkt, (size_t)n, peer) < 0)
				x->D.send_errors++;
			else
				x->D.sent_packets++;
		}

		if (now - last_report >= 2000000) {
			last_report = now;
			const struct vsend_stats *st = vsend_stats(x->D.vs);
			const unsigned fb_dec_x10 = st->fb_decode_max_x10; /* the feedback window is reset below */
			const unsigned fb_queue_us = st->fb_queue_max_us;
			LOG("frames %llu (skipped %llu, idr %llu), %.1f Mbit/s target (sending %.1f), FEC %u%%, "
			    "repairs %llu, nacks "
			    "%llu, lost %llu, "
			    "queue %.1f ms, unresolved %u, phone: queue %.1f ms decode %.1f ms recv >= %.1f Mbit/s",
			    (unsigned long long)x->D.frames_encoded, (unsigned long long)x->D.frames_skipped,
			    (unsigned long long)x->D.idr_frames, vsend_bitrate_kbps(x->D.vs) / 1000.0,
			    vsend_sent_kbps(x->D.vs) / 1000.0, vsend_fec_percent(x->D.vs),
			    (unsigned long long)st->repair_packets, (unsigned long long)st->nacks,
			    (unsigned long long)st->frames_lost, vsend_queue_delay_us(x->D.vs) / 1000.0,
			    vsend_unresolved(x->D.vs), st->fb_queue_max_us / 1000.0, st->fb_decode_max_x10 / 10.0,
			    st->fb_recv_kbps_min / 1000.0);
			if (st->fb_has_present) {
				const double secs = x->prev_present_us ? (now - x->prev_present_us) / 1e6 : 0;
				const uint32_t shown = st->fb_presented - x->prev_presented,
					       skipped = st->fb_dropped - x->prev_dropped;
				if (secs > 0 && (int32_t)shown >= 0 && (int32_t)skipped >= 0)
					LOG("phone shows %.1f pictures/s, skipped %.1f/s to catch up", shown / secs,
					    skipped / secs);
				x->prev_presented = st->fb_presented;
				x->prev_dropped = st->fb_dropped;
				x->prev_present_us = now;
			}
			LOG("keyframes after the first: %llu unresolved frames, %llu asked for by the phone, %llu no "
			    "reference left, %llu other",
			    (unsigned long long)x->D.idr_why[0], (unsigned long long)x->D.idr_why[1],
			    (unsigned long long)x->D.idr_why[2], (unsigned long long)x->D.idr_why[3]);
			if (x->D.iv_n)
				LOG("pipeline per frame (%u frames): upload %.2f ms, convert %.2f ms, encode %.2f ms, "
				    "slowest %.2f ms, largest picture %zu KB",
				    x->D.iv_n, x->D.iv_up / x->D.iv_n, x->D.iv_conv / x->D.iv_n,
				    x->D.iv_enc / x->D.iv_n, x->D.iv_max, x->D.iv_max_size / 1024);
			LOG("pictures this interval: %u new captures, %u repairs, %u refinements; %llu captures held "
			    "to the next frame interval so far",
			    x->D.iv_kind[PIC_NEW], x->D.iv_kind[PIC_REPAIR], x->D.iv_kind[PIC_REFINE],
			    (unsigned long long)x->D.frames_coalesced);
			LOG("timeline per picture: grab start to encoded avg %.1f max %.1f ms; handed to the sender to "
			    "first packet sent avg %.1f max %.1f ms (%llu)",
			    x->D.iv_n ? x->D.iv_cap_enc_sum_us / 1000.0 / x->D.iv_n : 0.0,
			    x->D.iv_cap_enc_max_us / 1000.0,
			    st->pace_wait_n ? st->pace_wait_sum_us / 1000.0 / (double)st->pace_wait_n : 0.0,
			    st->pace_wait_max_us / 1000.0, (unsigned long long)st->pace_wait_n);
			LOG("sender: pacer ahead by up to %.1f ms, packets waiting up to %u new + %u repair; main loop "
			    "pass up to %.1f ms (grab and encode %.1f ms of it at most)",
			    st->pace_debt_max_us / 1000.0, st->q_normal_max, st->q_repair_max,
			    x->D.iv_loop_max_us / 1000.0, x->D.iv_cap_enc_max_us / 1000.0);
			x->D.iv_loop_max_us = 0;
			x->D.iv_cap_enc_sum_us = x->D.iv_cap_enc_max_us = 0;
			x->D.iv_up = x->D.iv_conv = x->D.iv_enc = x->D.iv_max = 0;
			x->D.iv_max_size = 0;
			x->D.iv_n = 0;
			memset(x->D.iv_kind, 0, sizeof x->D.iv_kind);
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
					x->probe_failed_mhz = x->D.refresh_mhz; /* not this one again, this session */
					x->probe_due_us = 0;
					int rr = retarget_rate(x, ctl);
					if (rr) {
						end = rr == 2 ? END_FATAL : END_LINK;
						break;
					}
					evfd = vdisplay_event_fd(x->D.vd);
				}
			} else if (act == RATESTEP_STABLE) {
				if (x->stepped && x->have_dev_pub) {
					LOG("%u Hz is stable for this device: remembering it", x->D.refresh_mhz / 1000);
					rates_save(x, x->dev_pub, x->usb_conn, x->D.refresh_mhz / 1000,
						   x->C.max_hz_mhz / 1000);
				}
				x->probe_due_us = next_probe_rate(x)
							  ? now + probe_delay_us()
							  : 0; /* a higher rate to try later, if there is one */
			}
			if (x->probe_due_us && now >= x->probe_due_us && !x->D.awaiting_ack && x->rs.stable_reported) {
				unsigned higher = next_probe_rate(x);
				x->probe_due_us = 0;
				if (higher) {
					LOG("stable at %u Hz: trying %u Hz", x->D.refresh_mhz / 1000, higher / 1000);
					x->rate_limit_mhz = higher;
					x->stepped = true; /* so that the rate is remembered once it proves stable */
					int rr = retarget_rate(x, ctl);
					if (rr) {
						end = rr == 2 ? END_FATAL : END_LINK;
						break;
					}
					evfd = vdisplay_event_fd(x->D.vd);
				}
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
	if (end == END_STOP || end == END_PC_USER) { /* tell the phone why, so it knows whether to come back */
		uint8_t cb[256];
		struct proto_close cl;
		memset(&cl, 0, sizeof cl);
		if (end == END_PC_USER && atomic_exchange(&x->forget_notify, 0))
			net_ctl_send(ctl, PROTO_CTL_FORGET, NULL,
				     0);  /* the PC removed this device: it should forget the PC too */
		if (end == END_PC_USER) { /* Disconnect on the PC: final */
			cl.reason = PROTO_CLOSE_USER;
			snprintf(cl.text, sizeof cl.text, "the PC ended the session");
		} else if (pdispd_stop == SIGINT) { /* Ctrl-C by hand: final */
			cl.reason = PROTO_CLOSE_USER;
			snprintf(cl.text, sizeof cl.text, "the PC was stopped");
		} else { /* SIGTERM: a stop and a restart look the same, so the phone retries for a while */
			cl.reason = PROTO_CLOSE_GOING_AWAY;
			snprintf(cl.text, sizeof cl.text, "the PC is shutting down");
		}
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

/* The mDNS announcement follows the discovery switch (a client can flip it at run time): started when it is on and the
 * PC listens on the network, stopped when it goes off. Called from the loops that wait, so the change takes effect
 * within a fraction of a second. */
static void announce_start(struct pdispd *x)
{
	char host[64] = "", label[64] = "pdisp", inst[64], fp[IDENTITY_FINGERPRINT_LEN], fptxt[40];
	gethostname(host, sizeof host - 1);
	size_t j = 5;
	for (const char *h = host; *h && j < sizeof label - 1; h++) { /* a DNS label: letters, digits and hyphens */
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
	int me = mdns_start(&ms, &x->root->mdns);
	if (me == 0)
		LOG("announcing \"%s\" on the local network (mDNS)", inst);
	else
		LOG("not announcing on the local network: %s", strerror(-me));
}

void discovery_apply(struct pdispd *x)
{
	/* the PC looks for devices that announce themselves while discovery is on (the same switch as its own
	 * announcement) */
	pthread_mutex_lock(&x->root->initiate_mu);
	if (atomic_load(&x->root->discovery_on) && !x->root->browser && !x->C.insecure) {
		if (mdns_browse_start(MDNS_DEVICE_SERVICE, &x->root->browser) != 0)
			x->root->browser = NULL;
	} else if (!atomic_load(&x->root->discovery_on) && x->root->browser) {
		mdns_browse_stop(x->root->browser);
		x->root->browser = NULL;
	}
	pthread_mutex_unlock(&x->root->initiate_mu);
	const bool want = x->lfd >= 0 && !x->C.no_mdns && atomic_load(&x->root->discovery_on);
	if (want && !x->root->mdns) {
		announce_start(x);
	} else if (!want && x->root->mdns) {
		mdns_stop(x->root->mdns);
		x->root->mdns = NULL;
		LOG("no longer announcing on the local network");
		ctl_publish(x);
	}
}

int run_session(struct pdispd *x, double run_secs)
{
	pdispd_t_start = net_now_us();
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
		discovery_apply(x);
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
							.nearby = op_nearby,
							.initiate = op_initiate,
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

	if (x->C.max_devices) {
		int rc = run_multi(x, run_secs);
		mdns_stop(x->root->mdns);
		x->root->mdns = NULL;
		mdns_browse_stop(x->root->browser);
		x->root->browser = NULL;
		control_stop();
		if (x->lfd >= 0)
			close(x->lfd);
		return rc;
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
		if (end == END_PAIRED) { /* pairing is not the session -S and -o wait for, except that -o ends the
					    daemon after any connection */
			if (x->C.once)
				break;
			continue;
		}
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
	mdns_stop(x->root->mdns);
	x->root->mdns = NULL;
	mdns_browse_stop(x->root->browser);
	x->root->browser = NULL;
	teardown_output(x);
	control_stop();
	if (x->lfd >= 0)
		close(x->lfd);
	return exit_code;
}
