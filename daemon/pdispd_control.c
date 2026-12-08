/* pdispd: what the control socket publishes (docs/control.md) and the operations it can call back. */
#include "pdispd.h"

void ctl_publish(struct pdispd *x)
{
	x->cs.usb = x->C.usb && atomic_load(&x->usb_on);
	x->cs.usb_enabled = x->cs.usb;
	x->cs.usb_capable = x->C.usb;
	x->cs.discovery = x->lfd >= 0 && !x->C.no_mdns && atomic_load(&x->discovery_on);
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
	x->cs.coded_scale_percent = x->C.coded_percent;
	codec_set_format(x->C.codecs, x->cs.codecs, sizeof x->cs.codecs);
	control_publish(&x->cs);
}

void ctl_set_usb_state(struct pdispd *x, const char *s)
{
	snprintf(x->cs.usb_state, sizeof x->cs.usb_state, "%s", x->C.usb && atomic_load(&x->usb_on) ? s : "off");
	ctl_publish(x);
}

/* The live numbers of the session being served, called about once a second. */
void ctl_session_numbers(struct pdispd *x, uint64_t now)
{
	const struct vsend_stats *st = vsend_stats(x->D.vs);
	x->cs.width = x->D.width;
	x->cs.height = x->D.height;
	x->cs.coded_width = x->D.coded_w;
	x->cs.coded_height = x->D.coded_h;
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

void ctl_session_begin(struct pdispd *x, const char *device)
{
	snprintf(x->cs.device, sizeof x->cs.device, "%s", device);
	snprintf(x->cs.transport, sizeof x->cs.transport, "%s", x->usb_conn ? "usb" : "network");
	snprintf(x->cs.codec, sizeof x->cs.codec, "%s", codec_name(x->D.codec));
	x->cs.session = true;
	x->session_start_us = x->pub_us = net_now_us();
	x->pub_frames = x->D.frames_encoded;
	ctl_session_numbers(x, x->pub_us);
}

void ctl_session_end(struct pdispd *x)
{
	x->cs.session = false;
	x->cs.fps = x->cs.bitrate_mbps = x->cs.queue_ms = 0;
	ctl_publish(x);
}

void op_disconnect(void *user)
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

int op_devices(void *user, struct jw *w)
{
	struct pdispd *x = user;
	jw_arr_begin(w, "devices");
	if (x->ks_path[0])
		keystore_list(x->ks_path, op_visit, w);
	jw_arr_end(w);
	return 0;
}

int op_remove_device(void *user, const char *prefix)
{
	struct pdispd *x = user;
	if (strlen(prefix) < 4 || !x->ks_path[0])
		return -EINVAL;
	int n = keystore_remove(x->ks_path, prefix);
	if (n > 0 && x->have_dev_pub &&
	    x->cs.session) { /* the device that is connected right now: tell it, and end its session */
		char fp[IDENTITY_FINGERPRINT_LEN];
		identity_fingerprint(x->dev_pub, fp);
		if (!strncasecmp(fp, prefix, strlen(prefix))) {
			atomic_store(&x->forget_notify, 1);
			atomic_store(&x->disconnect_req, 1);
		}
	}
	return n;
}
