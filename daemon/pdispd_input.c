/* pdispd: the touchscreen and pen the phone's input becomes on this PC (daemon/touch.c makes the devices). */
#include "pdispd.h"

/* (Re)creates the phone's touchscreen for the current virtual output size, and tells the hook (if any). */

void touch_stop(struct pdispd *x)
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

void touch_start(struct pdispd *x, const struct proto_hello *h, unsigned w, unsigned hgt, const struct edid_params *ep)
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
	char tname[40] = "pdisp touchscreen",
	     pname[40] = "pdisp stylus"; /* a second device's are told apart by number */
	if (x->slot) {
		snprintf(tname, sizeof tname, "pdisp touchscreen %d", x->slot + 1);
		snprintf(pname, sizeof pname, "pdisp stylus %d", x->slot + 1);
	}
	struct touch_config tc = {
		.name = tname,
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
	struct pen_config pc = {.name = pname, .width = w, .height = hgt, .dpi = h->density_dpi};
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
		if (pid == 0) { /* the environment is built here, not with setenv: other threads may be running */
			extern char **environ;
			char *envp[256];
			size_t ne = 0;
			for (char **e2 = environ; e2 && *e2 && ne < 240; e2++)
				if (strncmp(*e2, "PDISP_OUTPUT", 12) && strncmp(*e2, "PDISP_TOUCH_DEVICE", 18) &&
				    strncmp(*e2, "PDISP_STYLUS_DEVICE", 19) && strncmp(*e2, "PDISP_WIDTH", 11) &&
				    strncmp(*e2, "PDISP_HEIGHT", 12))
					envp[ne++] = *e2;
			char b[5][200];
			snprintf(b[0], sizeof b[0], "PDISP_OUTPUT=%s", out);
			snprintf(b[1], sizeof b[1], "PDISP_OUTPUT_ID=%s", id);
			snprintf(b[2], sizeof b[2], "PDISP_TOUCH_DEVICE=%s", x->touchdev ? tc.name : "");
			snprintf(b[3], sizeof b[3], "PDISP_STYLUS_DEVICE=%s", x->pendev ? pc.name : "");
			snprintf(b[4], sizeof b[4], "PDISP_WIDTH=%u", w);
			char hb2[40];
			snprintf(hb2, sizeof hb2, "PDISP_HEIGHT=%u", hgt);
			for (int k = 0; k < 5; k++)
				envp[ne++] = b[k];
			envp[ne++] = hb2;
			envp[ne] = NULL;
			char *const av[] = {"sh", "-c", (char *)x->C.touch_hook, NULL};
			execve("/bin/sh", av, envp);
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
void handle_input(struct pdispd *x, const uint8_t *payload, size_t len, int ufd, const struct sockaddr_in *peer)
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
