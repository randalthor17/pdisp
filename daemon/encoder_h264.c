/* The H.264 (High profile, CABAC) backend: sequence, picture and slice parameters for VAAPI, and our own SPS/PPS and
 * slice headers. */
#include "encoder_internal.h"
#include "h264_headers.h"

static struct h264_params make_h264_params(const struct encoder *e)
{
	return (struct h264_params){.width = e->cfg.width,
				    .height = e->cfg.height,
				    .fps = e->cfg.fps,
				    .level_idc = h264_level_idc(e->cfg.width, e->cfg.height, e->cfg.fps),
				    .max_num_ref_frames = NUM_RECON - 1,
				    .init_qp = 26,
				    .full_range = false,
				    .colour_primaries = 1,
				    .transfer_characteristics = 13,
				    .matrix_coefficients = 1};
}

static VAPictureH264 h264_pic(const struct encoder *e, int slot, unsigned frame_num, bool ref)
{
	return (VAPictureH264){.picture_id = e->recon[slot],
			       .frame_idx = frame_num & ((1u << H264_LOG2_MAX_FRAME_NUM) - 1),
			       .flags = ref ? VA_PICTURE_H264_SHORT_TERM_REFERENCE : 0,
			       .TopFieldOrderCnt = (int32_t)(2 * frame_num),
			       .BottomFieldOrderCnt = (int32_t)(2 * frame_num)};
}

/* `e->poc` counts the pictures since the IDR: it is the frame number (every picture is a reference) and the POC is
 * twice that */
static int encode_picture_h264(struct encoder *e, bool idr, int cur_slot, const struct ref_list *rl)
{
	const struct h264_params hp = make_h264_params(e);
	const unsigned mb_cols = h264_mb_columns(&hp), mb_rows = h264_mb_rows(&hp);
	const unsigned nslices = e->cfg.slices ? (e->cfg.slices > mb_rows ? mb_rows : e->cfg.slices) : 1;
	VABufferID bufs[16 + 3 * 64];
	int nb = 0;

	if (idr) {
		VAEncSequenceParameterBufferH264 seq;
		memset(&seq, 0, sizeof seq);
		seq.level_idc = (uint8_t)hp.level_idc;
		seq.ip_period = 1; /* no B-frames; no periodic IDR or I */
		seq.bits_per_second = e->cfg.bitrate_kbps * 1000;
		seq.max_num_ref_frames = hp.max_num_ref_frames;
		seq.picture_width_in_mbs = (uint16_t)mb_cols;
		seq.picture_height_in_mbs = (uint16_t)mb_rows;
		seq.seq_fields.bits.chroma_format_idc = 1;
		seq.seq_fields.bits.frame_mbs_only_flag = 1;
		seq.seq_fields.bits.direct_8x8_inference_flag = 1;
		seq.seq_fields.bits.log2_max_frame_num_minus4 = H264_LOG2_MAX_FRAME_NUM - 4;
		seq.seq_fields.bits.pic_order_cnt_type = 2;
		if (e->cw != e->cfg.width || e->ch != e->cfg.height) {
			seq.frame_cropping_flag = 1;
			seq.frame_crop_right_offset = (e->cw - e->cfg.width) / 2;
			seq.frame_crop_bottom_offset = (e->ch - e->cfg.height) / 2;
		}
		if (create_buffer(e, e->enc_ctx, VAEncSequenceParameterBufferType, sizeof seq, &seq, &bufs[nb++]))
			return -EIO;

		VAEncMiscParameterFrameRate fr;
		memset(&fr, 0, sizeof fr);
		fr.framerate = e->cfg.fps;
		if (create_misc(e, VAEncMiscParameterTypeFrameRate, &fr, sizeof fr, &bufs[nb++]))
			return -EIO;

		/* SPS and PPS as one packed sequence header */
		uint8_t ps[512];
		size_t ps_len = h264_write_parameter_sets(&hp, ps, sizeof ps);
		if (!ps_len)
			return -EINVAL;
		VAEncPackedHeaderParameterBuffer ph = {.type = VAEncPackedHeaderSequence,
						       .bit_length = (uint32_t)(ps_len * 8),
						       .has_emulation_bytes = 1};
		if (create_buffer(e, e->enc_ctx, VAEncPackedHeaderParameterBufferType, sizeof ph, &ph, &bufs[nb++]))
			return -EIO;
		if (create_buffer(e, e->enc_ctx, VAEncPackedHeaderDataBufferType, (unsigned)ps_len, ps, &bufs[nb++]))
			return -EIO;
	}

	if (add_rate_control(e, idr, bufs, &nb))
		return -EIO;

	VAEncPictureParameterBufferH264 pic;
	memset(&pic, 0, sizeof pic);
	pic.CurrPic = h264_pic(e, cur_slot, e->poc, true);
	for (int i = 0; i < 16; i++)
		pic.ReferenceFrames[i] =
			(VAPictureH264){.picture_id = VA_INVALID_SURFACE, .flags = VA_PICTURE_H264_INVALID};
	if (!idr)
		for (int i = 0; i < rl->n; i++)
			pic.ReferenceFrames[i] = h264_pic(e, rl->slot[i], (unsigned)rl->poc[i], true);
	pic.coded_buf = e->coded;
	pic.frame_num = (uint16_t)(e->poc & ((1u << H264_LOG2_MAX_FRAME_NUM) - 1));
	pic.pic_init_qp = 26;
	pic.pic_fields.bits.idr_pic_flag = idr;
	pic.pic_fields.bits.reference_pic_flag = 1;
	pic.pic_fields.bits.entropy_coding_mode_flag = 1;
	pic.pic_fields.bits.transform_8x8_mode_flag = 1;
	if (create_buffer(e, e->enc_ctx, VAEncPictureParameterBufferType, sizeof pic, &pic, &bufs[nb++]))
		return -EIO;

	if (!idr && e->cfg.intra_refresh_frames) {
		/* rolling column refresh: this frame intra-codes `size` macroblock columns starting at `offset` */
		unsigned size = (mb_cols + e->cfg.intra_refresh_frames - 1) / e->cfg.intra_refresh_frames;
		unsigned cycle = (mb_cols + size - 1) / size;
		VAEncMiscParameterRIR rir;
		memset(&rir, 0, sizeof rir);
		rir.rir_flags.value = VA_ENC_INTRA_REFRESH_ROLLING_COLUMN;
		rir.intra_insertion_location = (uint16_t)((e->refresh_pos % cycle) * size);
		rir.intra_insert_size = (uint16_t)size;
		if (create_misc(e, VAEncMiscParameterTypeRIR, &rir, sizeof rir, &bufs[nb++]))
			return -EIO;
	}

	for (unsigned si = 0; si < nslices; si++) {
		/* equal runs of macroblock rows; the first (rows % nslices) slices get one extra row */
		unsigned rows = mb_rows / nslices + (si < mb_rows % nslices ? 1 : 0);
		unsigned first_row = si * (mb_rows / nslices) + (si < mb_rows % nslices ? si : mb_rows % nslices);
		unsigned first_mb = first_row * mb_cols;

		VAEncSliceParameterBufferH264 sl;
		memset(&sl, 0, sizeof sl);
		sl.macroblock_address = first_mb;
		sl.num_macroblocks = rows * mb_cols;
		sl.macroblock_info = VA_INVALID_ID;
		sl.slice_type = idr ? 2 : 0; /* I or P */
		sl.idr_pic_id = (uint16_t)e->idr_count;
		for (int i = 0; i < 32; i++) {
			sl.RefPicList0[i] =
				(VAPictureH264){.picture_id = VA_INVALID_SURFACE, .flags = VA_PICTURE_H264_INVALID};
			sl.RefPicList1[i] = sl.RefPicList0[i];
		}
		if (!idr)
			sl.RefPicList0[0] = pic.ReferenceFrames[0];
		if (create_buffer(e, e->enc_ctx, VAEncSliceParameterBufferType, sizeof sl, &sl, &bufs[nb++]))
			return -EIO;

		/* the driver also needs the slice header (it parses it, then lets the hardware write the real one) */
		uint8_t sh[64];
		size_t sh_len =
			h264_write_slice_header(&hp, idr, e->poc, e->idr_count, idr ? 0 : e->poc - (unsigned)rl->poc[0],
						first_mb, sh, sizeof sh);
		if (!sh_len)
			return -EINVAL;
		VAEncPackedHeaderParameterBuffer sph = {
			.type = VAEncPackedHeaderSlice, .bit_length = (uint32_t)(sh_len * 8), .has_emulation_bytes = 1};
		if (create_buffer(e, e->enc_ctx, VAEncPackedHeaderParameterBufferType, sizeof sph, &sph, &bufs[nb++]))
			return -EIO;
		if (create_buffer(e, e->enc_ctx, VAEncPackedHeaderDataBufferType, (unsigned)sh_len, sh, &bufs[nb++]))
			return -EIO;
	}

	return submit_picture(e, bufs, nb);
}

static void h264_coded_size(unsigned w, unsigned h, unsigned *cw, unsigned *ch)
{
	*cw = (w + 15) / 16 * 16;
	*ch = (h + 15) / 16 * 16;
}

static size_t h264_parameter_sets(const struct encoder *e, uint8_t *out, size_t cap)
{
	struct h264_params hp = make_h264_params(e);
	return h264_write_parameter_sets(&hp, out, cap);
}

const struct encoder_backend encoder_backend_h264 = {.name = "H.264",
						     .profile = VAProfileH264High,
						     .coded_size = h264_coded_size,
						     .parameter_sets = h264_parameter_sets,
						     .encode_picture = encode_picture_h264};
