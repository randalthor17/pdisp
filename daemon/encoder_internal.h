/* The encoder's internal interface: the state shared by encoder.c (the VA-API pipeline and the reference bookkeeping)
 * and the two codec backends (encoder_hevc.c, encoder_h264.c). Not a public API; see encoder.h for that. */
#ifndef ENCODER_INTERNAL_H
#define ENCODER_INTERNAL_H

#include "encoder.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_enc_h264.h>
#include <va/va_enc_hevc.h>
#include <va/va_vpp.h>

struct encoder_backend;

#define NUM_RECON 7 /* reconstruction surfaces: the current picture and up to six retained references */

struct encoder {
	struct encoder_config cfg;
	const struct encoder_backend *be; /* the codec: HEVC or H.264 */
	int drm_fd;
	VADisplay dpy;
	const char *vendor;
	char desc[256];

	unsigned cw, ch;    /* the coded size: the picture size, and for H.264 rounded up to whole macroblocks (cropped
			       when decoded) */
	unsigned w, h;	    /* the coded picture size (the capture size when not scaled) */
	unsigned idr_count; /* IDR pictures so far: H.264 numbers consecutive ones apart (idr_pic_id) */

	VAConfigID enc_cfg, vpp_cfg;
	VAContextID enc_ctx, vpp_ctx;
	VASurfaceID rgb;  /* BGRX upload target */
	VASurfaceID nv12; /* VPP output, encoder input */
	VASurfaceID recon[NUM_RECON];
	VABufferID coded;
	VAImageFormat rgb_fmt;

	uint64_t frame_count;
	unsigned poc;	      /* picture order count since the last IDR */
	unsigned refresh_pos; /* frames since the last IDR, drives the intra refresh sweep */
	struct {
		bool valid; /* held by the decoder and not invalidated: usable as a reference */
		uint64_t idx;
		int poc;
	} pics[NUM_RECON];   /* the picture in recon[i] */
	bool force_idr_next; /* every retained picture was invalidated */
	bool rc_dirty;	     /* the bitrate changed: send new rate control parameters with the next picture */
	bool refine;	     /* encoding refinements of a static screen (encoder_set_refine) */
	unsigned refine_min_qp, refine_start_qp, refine_rate_percent;

	uint8_t *out;
	size_t out_cap;
};

#define VA_OK(call)                                                                                                    \
	do {                                                                                                           \
		VAStatus s_ = (call);                                                                                  \
		if (s_ != VA_STATUS_SUCCESS) {                                                                         \
			fprintf(stderr, "encoder: %s failed: %s (%d)\n", #call, vaErrorStr(s_), s_);                   \
			return -EIO;                                                                                   \
		}                                                                                                      \
	} while (0)

/* the retained pictures, closest first; refs[0] is the one the current frame predicts from */
struct ref_list {
	int n;
	int slot[NUM_RECON];
	int poc[NUM_RECON];
};

/* What differs between the codecs. Everything else (display, surfaces, upload, colour conversion, reference
 * bookkeeping, rate control buffers) is shared. A new codec is a new backend file and one line in encoder_open. */
struct encoder_backend {
	const char *name;
	VAProfile profile;
	/* the size the encoder codes for a picture of w x h (H.264 codes whole macroblocks and crops when decoded) */
	void (*coded_size)(unsigned w, unsigned h, unsigned *cw, unsigned *ch);
	/* the parameter sets as the decoder wants them, ahead of the first IDR */
	size_t (*parameter_sets)(const struct encoder *e, uint8_t *out, size_t cap);
	/* builds and submits the buffers of one picture (sequence parameters on an IDR, picture, slices) */
	int (*encode_picture)(struct encoder *e, bool idr, int cur_slot, const struct ref_list *rl);
};

extern const struct encoder_backend encoder_backend_hevc;
extern const struct encoder_backend encoder_backend_h264;

/* shared helpers for the backends (encoder.c) */
int create_buffer(struct encoder *e, VAContextID ctx, VABufferType type, unsigned size, void *data, VABufferID *id);
int create_misc(struct encoder *e, VAEncMiscParameterType type, const void *payload, size_t len, VABufferID *id);
int add_rate_control(struct encoder *e, bool idr, VABufferID *bufs, int *nb);
int submit_picture(struct encoder *e, VABufferID *bufs, int nb);

#endif
