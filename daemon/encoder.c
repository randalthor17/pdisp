#include "encoder_internal.h"

#include <fcntl.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static double now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

/* ---- display and capability selection */

static int try_open_display(struct encoder *e, const char *node)
{
	int fd = open(node, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	VADisplay dpy = vaGetDisplayDRM(fd);
	int major, minor;
	if (!vaDisplayIsValid(dpy) || vaInitialize(dpy, &major, &minor) != VA_STATUS_SUCCESS) {
		close(fd);
		return -ENODEV;
	}

	int n = vaMaxNumEntrypoints(dpy);
	VAEntrypoint *eps = malloc(sizeof *eps * n);
	bool ok = false;
	if (eps && vaQueryConfigEntrypoints(dpy, e->be->profile, eps, &n) == VA_STATUS_SUCCESS)
		for (int i = 0; i < n; i++)
			if (eps[i] == VAEntrypointEncSlice)
				ok = true;
	free(eps);
	if (!ok) {
		vaTerminate(dpy);
		close(fd);
		return -ENODEV;
	}

	e->drm_fd = fd;
	e->dpy = dpy;
	e->vendor = vaQueryVendorString(dpy);
	snprintf(e->desc, sizeof e->desc, "%s on %s (libva %d.%d)", e->vendor ? e->vendor : "?", node, major, minor);
	return 0;
}

static int open_display(struct encoder *e)
{
	if (e->cfg.render_node)
		return try_open_display(e, e->cfg.render_node);
	char path[64];
	for (int i = 128; i < 144; i++) {
		snprintf(path, sizeof path, "/dev/dri/renderD%d", i);
		if (try_open_display(e, path) == 0)
			return 0;
	}
	return -ENODEV;
}

/* ---- buffers */

int create_buffer(struct encoder *e, VAContextID ctx, VABufferType type, unsigned size, void *data, VABufferID *id)
{
	VA_OK(vaCreateBuffer(e->dpy, ctx, type, size, 1, data, id));
	return 0;
}

int create_misc(struct encoder *e, VAEncMiscParameterType type, const void *payload, size_t len, VABufferID *id)
{
	size_t total = sizeof(VAEncMiscParameterBuffer) + len;
	VAEncMiscParameterBuffer *p;
	VA_OK(vaCreateBuffer(e->dpy, e->enc_ctx, VAEncMiscParameterBufferType, total, 1, NULL, id));
	VA_OK(vaMapBuffer(e->dpy, *id, (void **)&p));
	p->type = type;
	memcpy(p->data, payload, len);
	VA_OK(vaUnmapBuffer(e->dpy, *id));
	return 0;
}

void encoder_set_refine(struct encoder *e, bool on, unsigned min_qp, unsigned start_qp, unsigned rate_percent)
{
	if (e->refine == on && (!on || (e->refine_min_qp == min_qp && e->refine_start_qp == start_qp &&
					e->refine_rate_percent == rate_percent)))
		return;
	e->refine = on;
	e->refine_min_qp = min_qp;
	e->refine_start_qp = start_qp;
	e->refine_rate_percent = rate_percent ? rate_percent : 100;
	e->rc_dirty = true;
}

size_t encoder_parameter_sets(const struct encoder *e, uint8_t *out, size_t cap)
{
	return e->be->parameter_sets(e, out, cap);
}

void encoder_set_bitrate(struct encoder *e, unsigned bitrate_kbps)
{
	if (bitrate_kbps == 0 || bitrate_kbps == e->cfg.bitrate_kbps)
		return;
	e->cfg.bitrate_kbps = bitrate_kbps;
	e->rc_dirty = true;
}

/* ---- open / close */

int encoder_open(const struct encoder_config *cfg, struct encoder **out)
{
	if (cfg->width < 64 || cfg->height < 64 || cfg->width % 8 || cfg->height % 8 || cfg->width > 8192 ||
	    cfg->height > 4352 || cfg->fps == 0 || cfg->bitrate_kbps == 0)
		return -EINVAL;
	const unsigned coded_w = cfg->coded_width ? cfg->coded_width : cfg->width,
		       coded_h = cfg->coded_height ? cfg->coded_height : cfg->height;
	if (coded_w < 64 || coded_h < 64 || coded_w % 8 || coded_h % 8 || coded_w > cfg->width || coded_h > cfg->height)
		return -EINVAL; /* the picture can be scaled down, not up */

	struct encoder *e = calloc(1, sizeof *e);
	if (!e)
		return -ENOMEM;
	e->cfg = *cfg;
	e->be = cfg->codec == ENCODER_H264 ? &encoder_backend_h264 : &encoder_backend_hevc;
	e->drm_fd = -1;
	int rc = open_display(e);
	if (rc) {
		free(e);
		return rc;
	}
	const unsigned w = cfg->width, h = cfg->height; /* the capture: the upload surface */
	e->w = coded_w;					/* the picture that is encoded */
	e->h = coded_h;
	unsigned cw, ch;
	e->be->coded_size(e->w, e->h, &cw, &ch);
	e->cw = cw;
	e->ch = ch;

	/* VPP: RGB -> NV12 */
	if (vaCreateConfig(e->dpy, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &e->vpp_cfg) != VA_STATUS_SUCCESS)
		goto fail;

	/* RGB upload surface, BGRX byte order (what evdi delivers) */
	VASurfaceAttrib attr = {.type = VASurfaceAttribPixelFormat,
				.flags = VA_SURFACE_ATTRIB_SETTABLE,
				.value = {.type = VAGenericValueTypeInteger, .value = {.i = VA_FOURCC_BGRX}}};
	if (vaCreateSurfaces(e->dpy, VA_RT_FORMAT_RGB32, w, h, &e->rgb, 1, &attr, 1) != VA_STATUS_SUCCESS)
		goto fail;

	/* the image format used to fill it */
	int nfmt = vaMaxNumImageFormats(e->dpy);
	VAImageFormat *fmts = malloc(sizeof *fmts * nfmt);
	bool found = false;
	if (fmts && vaQueryImageFormats(e->dpy, fmts, &nfmt) == VA_STATUS_SUCCESS)
		for (int i = 0; i < nfmt && !found; i++)
			if (fmts[i].fourcc == VA_FOURCC_BGRX || fmts[i].fourcc == VA_FOURCC_BGRA) {
				e->rgb_fmt = fmts[i];
				found = true;
			}
	free(fmts);
	if (!found)
		goto fail;

	/* NV12 + reconstruction surfaces */
	if (vaCreateSurfaces(e->dpy, VA_RT_FORMAT_YUV420, cw, ch, &e->nv12, 1, NULL, 0) != VA_STATUS_SUCCESS)
		goto fail;
	if (vaCreateSurfaces(e->dpy, VA_RT_FORMAT_YUV420, cw, ch, e->recon, NUM_RECON, NULL, 0) != VA_STATUS_SUCCESS)
		goto fail;
	if (vaCreateContext(e->dpy, e->vpp_cfg, cw, ch, VA_PROGRESSIVE, &e->nv12, 1, &e->vpp_ctx) != VA_STATUS_SUCCESS)
		goto fail;

	/* encoder: HEVC Main or H.264 High, CBR or VBR; the parameter sets and slice headers are ours (packed headers)
	 */
	VAConfigAttrib attribs[4] = {
		{.type = VAConfigAttribRTFormat, .value = VA_RT_FORMAT_YUV420},
		{.type = VAConfigAttribRateControl, .value = e->cfg.vbr ? VA_RC_VBR : VA_RC_CBR},
		{.type = VAConfigAttribEncPackedHeaders,
		 .value = VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_SLICE},
	};
	int nattr = 3;
	if (e->cfg.intra_refresh_frames) {
		attribs[nattr].type = VAConfigAttribEncIntraRefresh;
		attribs[nattr].value = VA_ENC_INTRA_REFRESH_ROLLING_COLUMN;
		nattr++;
	}
	if (vaCreateConfig(e->dpy, e->be->profile, VAEntrypointEncSlice, attribs, nattr, &e->enc_cfg) !=
	    VA_STATUS_SUCCESS)
		goto fail;
	VASurfaceID targets[1 + NUM_RECON];
	targets[0] = e->nv12;
	for (int i = 0; i < NUM_RECON; i++)
		targets[1 + i] = e->recon[i];
	if (vaCreateContext(e->dpy, e->enc_cfg, cw, ch, VA_PROGRESSIVE, targets, 1 + NUM_RECON, &e->enc_ctx) !=
	    VA_STATUS_SUCCESS)
		goto fail;

	unsigned coded_size = cw * ch; /* generous: far above any CBR frame */
	if (vaCreateBuffer(e->dpy, e->enc_ctx, VAEncCodedBufferType, coded_size, 1, NULL, &e->coded) !=
	    VA_STATUS_SUCCESS)
		goto fail;

	e->out_cap = coded_size;
	e->out = malloc(e->out_cap);
	if (!e->out)
		goto fail;

	*out = e;
	return 0;

fail:
	encoder_close(e);
	return -EIO;
}

const char *encoder_description(const struct encoder *enc)
{
	return enc->desc;
}

void encoder_coded_size(const struct encoder *enc, unsigned *width, unsigned *height)
{
	*width = enc->w;
	*height = enc->h;
}

void encoder_close(struct encoder *e)
{
	if (!e)
		return;
	if (e->dpy) {
		if (e->coded)
			vaDestroyBuffer(e->dpy, e->coded);
		if (e->enc_ctx)
			vaDestroyContext(e->dpy, e->enc_ctx);
		if (e->vpp_ctx)
			vaDestroyContext(e->dpy, e->vpp_ctx);
		if (e->enc_cfg)
			vaDestroyConfig(e->dpy, e->enc_cfg);
		if (e->vpp_cfg)
			vaDestroyConfig(e->dpy, e->vpp_cfg);
		VASurfaceID s[2 + NUM_RECON];
		int n = 0;
		if (e->rgb)
			s[n++] = e->rgb;
		if (e->nv12)
			s[n++] = e->nv12;
		for (int i = 0; i < NUM_RECON; i++)
			if (e->recon[i])
				s[n++] = e->recon[i];
		if (n)
			vaDestroySurfaces(e->dpy, s, n);
		vaTerminate(e->dpy);
	}
	if (e->drm_fd >= 0)
		close(e->drm_fd);
	free(e->out);
	free(e);
}

/* ---- per-frame work */

static int upload(struct encoder *e, const uint8_t *bgra, int stride)
{
	VAImage img;
	void *dst;
	VA_OK(vaCreateImage(e->dpy, &e->rgb_fmt, e->cfg.width, e->cfg.height, &img));
	VAStatus s = vaMapBuffer(e->dpy, img.buf, &dst);
	if (s != VA_STATUS_SUCCESS) {
		vaDestroyImage(e->dpy, img.image_id);
		fprintf(stderr, "encoder: vaMapBuffer(image) failed: %s\n", vaErrorStr(s));
		return -EIO;
	}
	size_t row = (size_t)e->cfg.width * 4;
	for (unsigned y = 0; y < e->cfg.height; y++)
		memcpy((uint8_t *)dst + img.offsets[0] + (size_t)img.pitches[0] * y, bgra + (size_t)stride * y, row);
	vaUnmapBuffer(e->dpy, img.buf);
	s = vaPutImage(e->dpy, e->rgb, img.image_id, 0, 0, e->cfg.width, e->cfg.height, 0, 0, e->cfg.width,
		       e->cfg.height);
	vaDestroyImage(e->dpy, img.image_id);
	if (s != VA_STATUS_SUCCESS) {
		fprintf(stderr, "encoder: vaPutImage failed: %s\n", vaErrorStr(s));
		return -EIO;
	}
	return 0;
}

static int convert(struct encoder *e)
{
	VAProcPipelineParameterBuffer pp;
	memset(&pp, 0, sizeof pp);
	pp.surface = e->rgb;
	pp.output_background_color = 0xff000000;
	pp.surface_color_standard = VAProcColorStandardNone;
	pp.output_color_standard = VAProcColorStandardBT709;
	pp.input_color_properties.color_range = VA_SOURCE_RANGE_FULL;
	pp.input_color_properties.colour_primaries = 1;
	pp.input_color_properties.transfer_characteristics = 13; /* sRGB */
	pp.input_color_properties.matrix_coefficients = 0;	 /* RGB */
	pp.output_color_properties.color_range = VA_SOURCE_RANGE_REDUCED;
	pp.output_color_properties.colour_primaries = 1;
	pp.output_color_properties.transfer_characteristics = 13;
	pp.output_color_properties.matrix_coefficients = 1; /* BT.709 */

	/* The coded picture can be smaller than the capture (the VPP scales the whole source into the output region),
	 * and H.264 codes whole macroblocks: the picture goes in the top left of the larger surface (it is cropped away
	 * when decoded). */
	VARectangle out_region = {0, 0, (uint16_t)e->w, (uint16_t)e->h};
	if (e->cw != e->cfg.width || e->ch != e->cfg.height || e->w != e->cfg.width || e->h != e->cfg.height)
		pp.output_region = &out_region;
	if (e->w != e->cfg.width || e->h != e->cfg.height)
		pp.filter_flags = VA_FILTER_SCALING_HQ;

	VABufferID buf;
	VA_OK(vaCreateBuffer(e->dpy, e->vpp_ctx, VAProcPipelineParameterBufferType, sizeof pp, 1, &pp, &buf));
	VAStatus s = vaBeginPicture(e->dpy, e->vpp_ctx, e->nv12);
	if (s == VA_STATUS_SUCCESS)
		s = vaRenderPicture(e->dpy, e->vpp_ctx, &buf, 1);
	if (s == VA_STATUS_SUCCESS)
		s = vaEndPicture(e->dpy, e->vpp_ctx);
	vaDestroyBuffer(e->dpy, buf);
	if (s != VA_STATUS_SUCCESS) {
		fprintf(stderr, "encoder: colour conversion failed: %s\n", vaErrorStr(s));
		return -EIO;
	}
	VA_OK(vaSyncSurface(e->dpy, e->nv12));
	return 0;
}

/* Submits the parameter buffers of one picture to the encoder, destroys them and waits for the picture. */
int submit_picture(struct encoder *e, VABufferID *bufs, int nb)
{
	VAStatus s = vaBeginPicture(e->dpy, e->enc_ctx, e->nv12);
	if (s == VA_STATUS_SUCCESS)
		s = vaRenderPicture(e->dpy, e->enc_ctx, bufs, nb);
	if (s == VA_STATUS_SUCCESS)
		s = vaEndPicture(e->dpy, e->enc_ctx);
	for (int i = 0; i < nb; i++)
		vaDestroyBuffer(e->dpy, bufs[i]);
	if (s != VA_STATUS_SUCCESS) {
		fprintf(stderr, "encoder: encode submit failed: %s\n", vaErrorStr(s));
		return -EIO;
	}
	VA_OK(vaSyncSurface(e->dpy, e->nv12));
	return 0;
}

/* Rate control and the HRD buffer: with every IDR, and whenever the target bitrate changes. Appends the buffers to
 * `bufs`. */
int add_rate_control(struct encoder *e, bool idr, VABufferID *bufs, int *nb)
{
	if (!idr && !e->rc_dirty)
		return 0;
	VAEncMiscParameterRateControl rc;
	memset(&rc, 0, sizeof rc);
	rc.bits_per_second =
		(uint32_t)((uint64_t)e->cfg.bitrate_kbps * 1000 * (e->refine ? e->refine_rate_percent : 100) / 100);
	rc.target_percentage = e->cfg.vbr && !e->refine ? (e->cfg.target_percent ? e->cfg.target_percent : 50) : 100;
	rc.window_size = e->cfg.vbv_ms;
	rc.initial_qp = e->refine ? e->refine_start_qp : 26;
	rc.min_qp = e->refine ? e->refine_min_qp : 10;
	if (create_misc(e, VAEncMiscParameterTypeRateControl, &rc, sizeof rc, &bufs[(*nb)++]))
		return -EIO;

	VAEncMiscParameterHRD hrd;
	memset(&hrd, 0, sizeof hrd);
	hrd.buffer_size = (uint64_t)rc.bits_per_second / 1000 * e->cfg.vbv_ms;
	hrd.initial_buffer_fullness = hrd.buffer_size / 2;
	if (create_misc(e, VAEncMiscParameterTypeHRD, &hrd, sizeof hrd, &bufs[(*nb)++]))
		return -EIO;

	e->rc_dirty = false;
	return 0;
}

static int fetch_coded(struct encoder *e, size_t *size)
{
	VACodedBufferSegment *seg;
	VA_OK(vaMapBuffer(e->dpy, e->coded, (void **)&seg));
	size_t n = 0;
	for (; seg; seg = seg->next) {
		if (n + seg->size > e->out_cap) {
			vaUnmapBuffer(e->dpy, e->coded);
			return -ENOSPC;
		}
		memcpy(e->out + n, seg->buf, seg->size);
		n += seg->size;
	}
	vaUnmapBuffer(e->dpy, e->coded);
	*size = n;
	return 0;
}

void encoder_invalidate_from(struct encoder *e, uint64_t first_lost)
{
	for (int i = 0; i < NUM_RECON; i++)
		if (e->pics[i].valid && e->pics[i].idx >= first_lost)
			e->pics[i].valid = false;
	bool any = false;
	for (int i = 0; i < NUM_RECON; i++)
		any |= e->pics[i].valid;
	if (!any)
		e->force_idr_next = true;
}

void encoder_invalidate_frame(struct encoder *e, uint64_t lost)
{
	for (int i = 0; i < NUM_RECON; i++)
		if (e->pics[i].valid && e->pics[i].idx == lost)
			e->pics[i].valid = false;
	bool any = false;
	for (int i = 0; i < NUM_RECON; i++)
		any |= e->pics[i].valid;
	if (!any)
		e->force_idr_next = true;
}

static void build_ref_list(const struct encoder *e, int cur_slot, struct ref_list *rl)
{
	rl->n = 0;
	for (int i = 0; i < NUM_RECON; i++) {
		if (i == cur_slot || !e->pics[i].valid)
			continue;
		/* insertion sort by decreasing POC: closest first */
		int j = rl->n++;
		while (j > 0 && rl->poc[j - 1] < e->pics[i].poc) {
			rl->poc[j] = rl->poc[j - 1];
			rl->slot[j] = rl->slot[j - 1];
			j--;
		}
		rl->poc[j] = e->pics[i].poc;
		rl->slot[j] = i;
	}
}

int encoder_encode(struct encoder *e, const uint8_t *bgra, int stride, bool force_idr, struct encoder_packet *out)
{
	bool idr = force_idr || e->frame_count == 0 || e->force_idr_next;
	double t0 = now_ms();
	int rc = upload(e, bgra, stride);
	if (rc)
		return rc;
	double t1 = now_ms();
	rc = convert(e);
	if (rc)
		return rc;
	double t2 = now_ms();

	/* the current picture overwrites the oldest slot, which may have been the last valid reference */
	int cur_slot = (int)(e->frame_count % NUM_RECON);
	e->pics[cur_slot].valid = false;
	struct ref_list rl;
	build_ref_list(e, cur_slot, &rl);
	if (!idr && rl.n == 0)
		idr = true;
	if (idr) {
		e->poc = 0;
		e->refresh_pos = 0;
		e->force_idr_next = false;
		for (int i = 0; i < NUM_RECON; i++)
			e->pics[i].valid = false; /* an IDR flushes the decoder's buffer */
		rl.n = 0;
	}
	rc = e->be->encode_picture(e, idr, cur_slot, &rl);
	if (rc)
		return rc;
	if (idr)
		e->idr_count++; /* the next IDR gets another idr_pic_id (H.264) */
	double t3 = now_ms();

	size_t size = 0;
	rc = fetch_coded(e, &size);
	if (rc)
		return rc;

	e->pics[cur_slot].valid = true;
	e->pics[cur_slot].idx = e->frame_count;
	e->pics[cur_slot].poc = (int)e->poc;

	out->data = e->out;
	out->size = size;
	out->idr = idr;
	out->frame_index = e->frame_count;
	out->ref_distance = idr ? 0 : (int)(e->poc - (unsigned)rl.poc[0]);
	out->upload_ms = t1 - t0;
	out->convert_ms = t2 - t1;
	out->encode_ms = t3 - t2;

	e->frame_count++;
	e->poc++;
	e->refresh_pos++;
	return 0;
}
