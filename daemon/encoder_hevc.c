/* The HEVC (Main profile) backend: sequence, picture and slice parameters for VAAPI, and our own VPS/SPS/PPS and slice
 * headers. */
#include "encoder_internal.h"
#include "hevc_headers.h"

#define CTU_SIZE 32
#define HEVC_NAL_TRAIL_R 1
#define HEVC_NAL_IDR_W_RADL 19
#define HEVC_SLICE_P 1
#define HEVC_SLICE_I 2

static unsigned level_idc(unsigned w, unsigned h, unsigned fps)
{
	/* HEVC main tier: MaxLumaSr 267386880 for level 5.0, 534773760 for 5.1, 1069547520 for 5.2 */
	unsigned long long rate = (unsigned long long)w * h * fps;
	if (rate <= 267386880ull)
		return 150;
	if (rate <= 534773760ull)
		return 153;
	return 156;
}

static struct hevc_params make_hevc_params(const struct encoder *e)
{
	return (struct hevc_params){.width = e->cfg.width,
				    .height = e->cfg.height,
				    .fps = e->cfg.fps,
				    .level_idc = level_idc(e->cfg.width, e->cfg.height, e->cfg.fps),
				    .init_qp = 26,
				    .dpb_size = NUM_RECON,
				    .full_range = false,
				    .colour_primaries = 1,
				    .transfer_characteristics = 13,
				    .matrix_coefficients = 1};
}

static int encode_picture_hevc(struct encoder *e, bool idr, int cur_slot, const struct ref_list *rl)
{
	const unsigned w = e->cfg.width, h = e->cfg.height;
	const unsigned ctu_cols = (w + CTU_SIZE - 1) / CTU_SIZE, ctu_rows = (h + CTU_SIZE - 1) / CTU_SIZE;
	const unsigned nslices = e->cfg.slices ? (e->cfg.slices > ctu_rows ? ctu_rows : e->cfg.slices) : 1;
	VABufferID bufs[16 + 2 * 64];
	int nb = 0;

	if (idr) {
		/* a new coded video sequence: sequence parameters and rate control are (re)sent with the IDR */
		VAEncSequenceParameterBufferHEVC seq;
		memset(&seq, 0, sizeof seq);
		seq.general_profile_idc = 1; /* Main */
		seq.general_level_idc = level_idc(w, h, e->cfg.fps);
		seq.general_tier_flag = 0;
		seq.intra_period = 0;
		seq.intra_idr_period = 0;
		seq.ip_period = 1; /* no B-frames */
		seq.bits_per_second = e->cfg.bitrate_kbps * 1000;
		seq.pic_width_in_luma_samples = w;
		seq.pic_height_in_luma_samples = h;
		seq.seq_fields.bits.chroma_format_idc = 1;
		seq.seq_fields.bits.amp_enabled_flag = 1;
		seq.log2_min_luma_coding_block_size_minus3 = 0;	  /* 8x8 */
		seq.log2_diff_max_min_luma_coding_block_size = 2; /* 32x32 CTU */
		seq.log2_min_transform_block_size_minus2 = 0;
		seq.log2_diff_max_min_transform_block_size = 3;
		seq.max_transform_hierarchy_depth_inter = 3;
		seq.max_transform_hierarchy_depth_intra = 3;
		if (create_buffer(e, e->enc_ctx, VAEncSequenceParameterBufferType, sizeof seq, &seq, &bufs[nb++]))
			return -EIO;

		VAEncMiscParameterFrameRate fr;
		memset(&fr, 0, sizeof fr);
		fr.framerate = e->cfg.fps;
		if (create_misc(e, VAEncMiscParameterTypeFrameRate, &fr, sizeof fr, &bufs[nb++]))
			return -EIO;

		/* VPS, SPS and PPS: the driver does not write them, so they travel as a packed sequence header */
		struct hevc_params hp = make_hevc_params(e);
		uint8_t ps[512];
		size_t ps_len = hevc_write_parameter_sets(&hp, ps, sizeof ps);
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

	VAPictureHEVC invalid = {.picture_id = VA_INVALID_ID, .flags = VA_PICTURE_HEVC_INVALID};

	VAEncPictureParameterBufferHEVC pic;
	memset(&pic, 0, sizeof pic);
	pic.decoded_curr_pic = (VAPictureHEVC){.picture_id = e->recon[cur_slot], .pic_order_cnt = (int32_t)e->poc};
	for (int i = 0; i < 15; i++)
		pic.reference_frames[i] = invalid;
	if (!idr)
		for (int i = 0; i < rl->n; i++)
			pic.reference_frames[i] =
				(VAPictureHEVC){.picture_id = e->recon[rl->slot[i]],
						.pic_order_cnt = rl->poc[i],
						.flags = i == 0 ? VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE : 0};
	pic.coded_buf = e->coded;
	pic.collocated_ref_pic_index = 0xff;
	pic.pic_init_qp = 26;
	pic.diff_cu_qp_delta_depth = 0;
	pic.pic_fields.bits.cu_qp_delta_enabled_flag = 1;
	pic.slice_pic_parameter_set_id = 0;
	pic.nal_unit_type = idr ? HEVC_NAL_IDR_W_RADL : HEVC_NAL_TRAIL_R;
	pic.pic_fields.bits.idr_pic_flag = idr;
	pic.pic_fields.bits.coding_type = idr ? 1 : 2; /* 1 = I, 2 = P */
	pic.pic_fields.bits.reference_pic_flag = 1;
	pic.pic_fields.bits.pps_loop_filter_across_slices_enabled_flag = 1;
	if (create_buffer(e, e->enc_ctx, VAEncPictureParameterBufferType, sizeof pic, &pic, &bufs[nb++]))
		return -EIO;

	if (!idr && e->cfg.intra_refresh_frames) {
		/* rolling column refresh: this frame intra-codes `size` CTU columns starting at `offset` */
		unsigned size = (ctu_cols + e->cfg.intra_refresh_frames - 1) / e->cfg.intra_refresh_frames;
		unsigned cycle = (ctu_cols + size - 1) / size;
		VAEncMiscParameterRIR rir;
		memset(&rir, 0, sizeof rir);
		rir.rir_flags.value = VA_ENC_INTRA_REFRESH_ROLLING_COLUMN;
		rir.intra_insertion_location = (uint16_t)((e->refresh_pos % cycle) * size);
		rir.intra_insert_size = (uint16_t)size;
		if (create_misc(e, VAEncMiscParameterTypeRIR, &rir, sizeof rir, &bufs[nb++]))
			return -EIO;
	}

	struct hevc_params hp_slice = {.width = w, .height = h, .fps = e->cfg.fps};
	for (unsigned si = 0; si < nslices; si++) {
		/* equal runs of CTU rows; the first (rows % nslices) slices get one extra row */
		unsigned rows = ctu_rows / nslices + (si < ctu_rows % nslices ? 1 : 0);
		unsigned first_row = si * (ctu_rows / nslices) + (si < ctu_rows % nslices ? si : ctu_rows % nslices);
		unsigned addr = first_row * ctu_cols;

		VAEncSliceParameterBufferHEVC sl;
		memset(&sl, 0, sizeof sl);
		sl.slice_segment_address = addr;
		sl.num_ctu_in_slice = rows * ctu_cols;
		sl.slice_type = idr ? HEVC_SLICE_I : HEVC_SLICE_P;
		sl.slice_pic_parameter_set_id = 0;
		sl.max_num_merge_cand = 5;
		for (int i = 0; i < 15; i++) {
			sl.ref_pic_list0[i] = invalid;
			sl.ref_pic_list1[i] = invalid;
		}
		if (!idr)
			sl.ref_pic_list0[0] = pic.reference_frames[0];
		sl.slice_fields.bits.last_slice_of_pic_flag = si == nslices - 1;
		sl.slice_fields.bits.slice_loop_filter_across_slices_enabled_flag = 1;
		sl.slice_fields.bits.collocated_from_l0_flag = 1;
		if (create_buffer(e, e->enc_ctx, VAEncSliceParameterBufferType, sizeof sl, &sl, &bufs[nb++]))
			return -EIO;

		/* the driver also needs the slice header (it parses it, then lets the hardware write the real one) */
		uint8_t sh[128];
		struct hevc_ref rps[NUM_RECON];
		for (int i = 0; !idr && i < rl->n; i++)
			rps[i] = (struct hevc_ref){.poc = rl->poc[i], .used = i == 0};
		size_t sh_len =
			hevc_write_slice_header(&hp_slice, idr, (int)e->poc, addr, rps, idr ? 0 : rl->n, sh, sizeof sh);
		if (!sh_len)
			return -EINVAL;
		VAEncPackedHeaderParameterBuffer sph = {.type = VAEncPackedHeaderHEVC_Slice,
							.bit_length = (uint32_t)(sh_len * 8),
							.has_emulation_bytes = 1};
		if (create_buffer(e, e->enc_ctx, VAEncPackedHeaderParameterBufferType, sizeof sph, &sph, &bufs[nb++]))
			return -EIO;
		if (create_buffer(e, e->enc_ctx, VAEncPackedHeaderDataBufferType, (unsigned)sh_len, sh, &bufs[nb++]))
			return -EIO;
	}

	return submit_picture(e, bufs, nb);
}

static void hevc_coded_size(unsigned w, unsigned h, unsigned *cw, unsigned *ch)
{
	*cw = w;
	*ch = h;
}

static size_t hevc_parameter_sets(const struct encoder *e, uint8_t *out, size_t cap)
{
	struct hevc_params hp = make_hevc_params(e);
	return hevc_write_parameter_sets(&hp, out, cap);
}

const struct encoder_backend encoder_backend_hevc = {.name = "HEVC",
						     .profile = VAProfileHEVCMain,
						     .coded_size = hevc_coded_size,
						     .parameter_sets = hevc_parameter_sets,
						     .encode_picture = encode_picture_hevc};
