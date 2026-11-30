/* Which video codecs a session may use: the PC's setting ("hevc,h264"), what the phone offers, and the order the PC
 * prefers. A set is a bit mask with bit PROTO_CODEC_* (proto.h) set for every member. Only HEVC and H.264 can be
 * encoded. */
#ifndef PDISP_CODECS_H
#define PDISP_CODECS_H

#include <stddef.h>
#include <stdint.h>

#include "proto.h"

#define CODEC_SET_ALL ((1u << PROTO_CODEC_HEVC) | (1u << PROTO_CODEC_H264))

/* "hevc", "h264", "hevc,h264" (any order, case-insensitive, "avc" for h264, "h265" for hevc) to a set. Returns 0 for an
 * empty or invalid list. */
unsigned codec_set_parse(const char *s);

/* The set as "hevc,h264" (preference order). `buf` always ends in a NUL. */
void codec_set_format(unsigned set, char *buf, size_t cap);

/* The codecs of a HELLO codec list that the PC can encode, as a set. */
unsigned codec_set_from_offers(const struct proto_codec_offer *offers, unsigned n);

struct codec_choice {
	int codec;	      /* PROTO_CODEC_*, 0 if `allowed` has none of the offered codecs */
	unsigned refresh_mhz; /* the rate that codec reaches (see codec_choose), 0 if no listed rate is within its
				 limits */
};

/* Chooses the codec and the display rate together. For every codec in `allowed` that the phone offers, the rate it
 * reaches is the highest of `rates_mhz` that is at most `limit_mhz` (the cap, and what the device was found to sustain)
 * and at most the codec's own `max_refresh_mhz` from the phone (0 = no limit). The codec that reaches the highest rate
 * wins, and HEVC wins a tie (it is the more efficient one). So a device whose HEVC decoder holds 90 Hz but whose H.264
 * decoder holds 120 Hz gets H.264 at 120 when the cap allows it, and HEVC otherwise. */
struct codec_choice codec_choose(unsigned allowed, const struct proto_codec_offer *offers, unsigned n_offers,
				 const uint32_t *rates_mhz, unsigned n_rates, unsigned limit_mhz);

/* The best codec in `set`: HEVC (more efficient) before H.264. Returns its PROTO_CODEC_* value, or 0 if the set is
 * empty. */
int codec_best(unsigned set);

/* The next best after `after` (an earlier result of codec_best or this), or 0. Used to try another encoder when one
 * cannot be opened. */
int codec_next(unsigned set, int after);

const char *codec_name(int codec); /* "hevc", "h264", or "?" */

#endif
