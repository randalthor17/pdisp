/* pdispd: choosing the display mode for a device, and bringing the virtual output, the encoder and the sender up for
 * it. */
#include "pdispd.h"

/* The mode for a phone's display fields: its native size unless forced, the best refresh rate within the cap. Returns
 * 0, or a REJECT reason (with `*why`). */
int choose_mode(struct pdispd *x, const struct proto_hello *h, struct edid_params *ep, struct edid_timing *t,
		uint8_t edid[EDID_SIZE], const char **why)
{
	unsigned w = x->C.force_w ? x->C.force_w : h->native_width, hh = x->C.force_h ? x->C.force_h : h->native_height;
	unsigned refresh_mhz = x->C.force_mhz;
	/* The codec and the rate are chosen together: each codec reaches the highest rate within the cap and within
	 * what the phone says its decoder holds for it. A session keeps its codec across a reconfiguration, so then
	 * only that one is considered. */
	unsigned allowed = x->D.codec_set;
	if (x->D.codec && (allowed & (1u << x->D.codec)))
		allowed = 1u << x->D.codec;
	unsigned cap = x->C.max_hz_mhz; /* 0: auto, no cap */
	if (x->rate_limit_mhz && (!cap || x->rate_limit_mhz < cap))
		cap = x->rate_limit_mhz;
	if (!cap)
		cap = UINT_MAX;
	struct codec_choice cc = codec_choose(allowed, h->codecs, h->n_codecs, h->refresh_mhz, h->n_refresh, cap);
	x->D.codec_pref = cc.codec;
	if (!refresh_mhz) {
		refresh_mhz =
			cc.refresh_mhz; /* within the user's cap, and the rate this device was found able to sustain */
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
	ep->serial = x->C.serial + (unsigned)x->slot; /* each device's monitor is told apart by the compositor */
	ep->year = 2026;
	snprintf(ep->name, sizeof ep->name, "%s", x->C.name);
	if (x->slot) /* the first keeps the text the user knows (and maps the touchscreen by) */
		snprintf(ep->serial_text, sizeof ep->serial_text, "%.*s%02d",
			 (int)(strlen(x->C.serial_text) > 2 ? strlen(x->C.serial_text) - 2 : 0), x->C.serial_text,
			 x->slot + 1); /* PDISP0001 -> PDISP0002 */
	else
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
int bring_up(struct pdispd *x, const struct edid_params *ep, const struct edid_timing *t, const uint8_t edid[EDID_SIZE])
{
	if (!x->D.vd) {
		int card = x->C.card;
		if (card < 0) { /* the first one nobody (in this daemon either) holds */
			for (int attempt = 0; attempt < 40 && card < 0; attempt++) {
				for (int i = 0; i < 32; i++) {
					unsigned long long bit = 1ull << i;
					if ((atomic_load(&x->root->cards_taken) & bit) || vdisplay_check_device(i) != 0)
						continue;
					if (!(atomic_fetch_or(&x->root->cards_taken, bit) & bit)) {
						card = i;
						break;
					}
				}
				/* none free: wait a little if a card is being let go (a session ending, or the kernel
				 * not yet offering it again), not if there is no such thing */
				uint64_t rel = atomic_load(&x->root->card_released_us);
				bool settling = atomic_load(&x->root->cards_taken) != 0 ||
						(rel && net_now_us() - rel < 3000000);
				if (card >= 0 || !settling || pdispd_stop)
					break;
				struct timespec ts = {0, 100 * 1000 * 1000};
				nanosleep(&ts, NULL);
			}
		} else {
			atomic_fetch_or(&x->root->cards_taken, 1ull << card);
		}
		if (card < 0)
			return -ENODEV;
		struct vdisplay_events ev = {.frame = on_frame, .brightness = on_brightness, .user = x};
		int err = vdisplay_open(card, &ev, &x->D.vd);
		if (err) {
			atomic_fetch_and(&x->root->cards_taken, ~(1ull << card));
			return err;
		}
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
	unsigned coded_w, coded_h;
	coded_size_for(x->D.width, x->D.height, x->C.coded_percent, &coded_w, &coded_h);
	/* The codec is chosen once per session: the one choose_mode found reaches the highest rate on this phone, then
	 * the others in order of preference if this GPU cannot encode it. A reconfiguration keeps it. */
	err = -ENODEV;
	int order[4], n_order = 0;
	if (x->D.codec) {
		order[n_order++] = x->D.codec;
	} else {
		if (x->D.codec_pref && (x->D.codec_set & (1u << x->D.codec_pref)))
			order[n_order++] = x->D.codec_pref;
		for (int c = codec_best(x->D.codec_set); c; c = codec_next(x->D.codec_set, c))
			if (c != x->D.codec_pref)
				order[n_order++] = c;
	}
	for (int k = 0; k < n_order; k++) {
		const int codec = order[k];
		struct encoder_config ec = {.codec = codec == PROTO_CODEC_H264 ? ENCODER_H264 : ENCODER_HEVC,
					    .render_node = x->C.render_node,
					    .width = x->D.width,
					    .height = x->D.height,
					    .coded_width = coded_w,
					    .coded_height = coded_h,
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
	encoder_coded_size(x->D.enc, &x->D.coded_w, &x->D.coded_h);
	if (x->D.coded_w != x->D.width || x->D.coded_h != x->D.height)
		LOG("coded picture %ux%u (%u%% of the output)", x->D.coded_w, x->D.coded_h, x->C.coded_percent);
	LOG("encoder: %s, %s", codec_name(x->D.codec), encoder_description(x->D.enc));
	return 0;
}

void make_params(struct pdispd *x, struct proto_stream_params *p)
{
	memset(p, 0, sizeof *p);
	p->epoch = x->D.epoch;
	p->security = x->C.insecure ? PROTO_SECURITY_NONE : PROTO_SECURITY_CHACHA20POLY1305;
	p->width = (uint16_t)x->D.coded_w; /* what is decoded: the phone stretches it over its screen */
	p->height = (uint16_t)x->D.coded_h;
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

int make_sender(struct pdispd *x)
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

/* The compositor's name for the virtual output (its DRM connector, e.g. DVI-I-1), from sysfs, or "" if it is not there
 * (yet). */
void connector_name(struct pdispd *x, char *out, size_t cap)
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

/* Removes the virtual monitor: the compositor moves its windows to the other outputs. */
void teardown_output(struct pdispd *x)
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
		if (x->D.card_index >= 0)
			atomic_fetch_and(&x->root->cards_taken, ~(1ull << x->D.card_index));
		atomic_store(&x->root->card_released_us, net_now_us());
	}
	x->D.streaming = false;
	x->D.width = x->D.height = x->D.refresh_mhz = 0;
	x->D.codec = 0; /* the next session chooses again */
}
