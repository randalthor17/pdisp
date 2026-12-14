/* pdispd: what the control socket publishes (docs/control.md) and the operations it can call back. */
#include "pdispd.h"

/* The state is shared by all sessions: each fills in its own slot (x->slot) under the root's lock, and the whole of it
 * is copied to the control thread. */
void ctl_publish(struct pdispd *x)
{
	struct pdispd *r = x->root;
	pthread_mutex_lock(&r->cs_mu);
	struct ctl_state *cs = &r->cs;
	struct ctl_session *me = &cs->sess[x->slot];
	cs->usb = x->C.usb && atomic_load(&r->usb_on);
	cs->usb_enabled = cs->usb;
	cs->usb_capable = x->C.usb;
	cs->discovery = x->root->lfd >= 0 && !x->C.no_mdns && atomic_load(&r->discovery_on);
	cs->net = x->root->lfd >= 0;
	cs->port = x->C.port;
	me->monitor = x->D.vd != NULL;
	me->used = me->monitor || me->session;
	if (me->monitor)
		connector_name(x, me->connector, sizeof me->connector);
	else
		me->connector[0] = 0;
	me->grace = x->grace_active && me->monitor && !me->session;
	cs->refresh_cap_hz = x->C.max_hz_mhz / 1000;
	cs->bitrate_kbps = x->C.bitrate;
	cs->max_bitrate_kbps = x->C.max_bitrate;
	cs->grace_secs = x->C.grace_secs;
	cs->refine_frames = x->C.refine_frames;
	cs->coded_scale_percent = x->C.coded_percent;
	cs->max_devices = x->C.max_devices ? x->C.max_devices : 1;
	codec_set_format(x->C.codecs, cs->codecs, sizeof cs->codecs);
	control_publish(cs);
	pthread_mutex_unlock(&r->cs_mu);
}

void ctl_set_usb_state(struct pdispd *x, const char *s)
{
	pthread_mutex_lock(&x->root->cs_mu);
	snprintf(x->root->cs.usb_state, sizeof x->root->cs.usb_state, "%s",
		 x->C.usb && atomic_load(&x->root->usb_on) ? s : "off");
	pthread_mutex_unlock(&x->root->cs_mu);
	ctl_publish(x);
}

/* The live numbers of the session being served, called about once a second. */
void ctl_session_numbers(struct pdispd *x, uint64_t now)
{
	const struct vsend_stats *st = vsend_stats(x->D.vs);
	double dt = (now - x->pub_us) / 1e6;
	pthread_mutex_lock(&x->root->cs_mu);
	struct ctl_session *me = &x->root->cs.sess[x->slot];
	me->width = x->D.width;
	me->height = x->D.height;
	me->coded_width = x->D.coded_w;
	me->coded_height = x->D.coded_h;
	me->refresh_hz = x->D.refresh_mhz / 1000.0;
	me->session_secs = (now - x->session_start_us) / 1e6;
	if (dt > 0.2) {
		me->fps = (double)(x->D.frames_encoded - x->pub_frames) / dt;
		x->pub_frames = x->D.frames_encoded;
		x->pub_us = now;
	}
	me->bitrate_mbps = vsend_bitrate_kbps(x->D.vs) / 1000.0;
	me->queue_ms = vsend_queue_delay_us(x->D.vs) / 1000.0;
	me->phone_queue_ms = st->fb_queue_max_us / 1000.0;
	me->phone_decode_ms = st->fb_decode_max_x10 / 10.0;
	me->frames_lost = st->frames_lost;
	me->idr_frames = x->D.idr_frames;
	me->repair_packets = st->repair_packets;
	pthread_mutex_unlock(&x->root->cs_mu);
	ctl_publish(x);
}

void ctl_session_begin(struct pdispd *x, const char *device)
{
	pthread_mutex_lock(&x->root->cs_mu);
	struct ctl_session *me = &x->root->cs.sess[x->slot];
	snprintf(me->device, sizeof me->device, "%s", device);
	snprintf(me->transport, sizeof me->transport, "%s", x->usb_conn ? "usb" : "network");
	snprintf(me->codec, sizeof me->codec, "%s", codec_name(x->D.codec));
	me->session = true;
	if (x->root != x) /* a session thread: its lines say whose they are */
		snprintf(pdispd_log_tag, sizeof pdispd_log_tag, "#%d %.30s", x->slot + 1, device);
	pthread_mutex_unlock(&x->root->cs_mu);
	x->session_start_us = x->pub_us = net_now_us();
	x->pub_frames = x->D.frames_encoded;
	ctl_session_numbers(x, x->pub_us);
}

void ctl_session_end(struct pdispd *x)
{
	pthread_mutex_lock(&x->root->cs_mu);
	struct ctl_session *me = &x->root->cs.sess[x->slot];
	me->session = false;
	me->fps = me->bitrate_mbps = me->queue_ms = 0;
	pthread_mutex_unlock(&x->root->cs_mu);
	ctl_publish(x);
}

static void ask_disconnect(struct pdispd *s, void *arg)
{
	int id = *(const int *)arg;
	if (id < 0 || id == s->slot)
		atomic_store(&s->disconnect_req, 1);
}

/* id: the entry of `sessions` to end, or -1 for all of them */
void op_disconnect(void *user, int id)
{
	struct pdispd *x = user;
	if (id < 0 || id == x->slot)
		atomic_store(&x->disconnect_req, 1);
	multi_each(x->root, ask_disconnect, &id);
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

struct forget_arg {
	const char *prefix;
};

static void forget_if_connected(struct pdispd *s, void *arg)
{
	const struct forget_arg *fa = arg;
	if (!s->have_dev_pub || !s->root->cs.sess[s->slot].session) /* the device that is connected right now */
		return;
	char fp[IDENTITY_FINGERPRINT_LEN];
	identity_fingerprint(s->dev_pub, fp);
	if (!strncasecmp(fp, fa->prefix, strlen(fa->prefix))) { /* tell it, and end its session */
		atomic_store(&s->forget_notify, 1);
		atomic_store(&s->disconnect_req, 1);
	}
}

int op_remove_device(void *user, const char *prefix)
{
	struct pdispd *x = user;
	if (strlen(prefix) < 4 || !x->ks_path[0])
		return -EINVAL;
	int n = keystore_remove(x->ks_path, prefix);
	if (n > 0) {
		struct forget_arg fa = {prefix};
		forget_if_connected(x, &fa);
		multi_each(x->root, forget_if_connected, &fa);
	}
	return n;
}
