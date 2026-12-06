#include "codecs.h"

#include "proto.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

static unsigned bit(int codec)
{
	return codec > 0 && codec < 32 ? 1u << codec : 0;
}

const char *codec_name(int codec)
{
	switch (codec) {
	case PROTO_CODEC_HEVC:
		return "hevc";
	case PROTO_CODEC_H264:
		return "h264";
	default:
		return "?";
	}
}

unsigned codec_set_parse(const char *s)
{
	unsigned set = 0;
	while (*s) {
		char word[16];
		size_t n = 0;
		while (*s && *s != ',' && *s != ' ') {
			if (n + 1 < sizeof word)
				word[n++] = (char)tolower((unsigned char)*s);
			s++;
		}
		word[n] = 0;
		while (*s == ',' || *s == ' ')
			s++;
		if (!n)
			continue;
		if (!strcmp(word, "hevc") || !strcmp(word, "h265"))
			set |= bit(PROTO_CODEC_HEVC);
		else if (!strcmp(word, "h264") || !strcmp(word, "avc"))
			set |= bit(PROTO_CODEC_H264);
		else
			return 0;
	}
	return set;
}

void codec_set_format(unsigned set, char *buf, size_t cap)
{
	if (!cap)
		return;
	buf[0] = 0;
	for (int c = codec_best(set); c; c = codec_next(set, c))
		snprintf(buf + strlen(buf), cap - strlen(buf), "%s%s", buf[0] ? "," : "", codec_name(c));
}

unsigned codec_set_from_offers(const struct proto_codec_offer *offers, unsigned n)
{
	unsigned set = 0;
	for (unsigned i = 0; i < n; i++)
		if (offers[i].codec == PROTO_CODEC_HEVC || offers[i].codec == PROTO_CODEC_H264)
			set |= bit(offers[i].codec);
	return set;
}

struct codec_choice codec_choose(unsigned allowed, const struct proto_codec_offer *offers, unsigned n_offers,
				 const uint32_t *rates_mhz, unsigned n_rates, unsigned limit_mhz)
{
	struct codec_choice best = {0, 0};
	for (int c = codec_best(allowed); c; c = codec_next(allowed, c)) {
		const struct proto_codec_offer *o = NULL;
		for (unsigned i = 0; i < n_offers; i++)
			if (offers[i].codec == c)
				o = &offers[i];
		if (!o)
			continue;
		unsigned cap = limit_mhz;
		if (o->max_refresh_mhz && o->max_refresh_mhz < cap)
			cap = o->max_refresh_mhz;
		unsigned rate = 0;
		for (unsigned i = 0; i < n_rates; i++)
			if (rates_mhz[i] <= cap && rates_mhz[i] > rate)
				rate = rates_mhz[i];
		if (!best.codec ||
		    rate > best.refresh_mhz) { /* strictly higher: the earlier (preferred) codec keeps a tie */
			best.codec = c;
			best.refresh_mhz = rate;
		}
	}
	return best;
}

int codec_best(unsigned set)
{
	return codec_next(set, 0);
}

int codec_next(unsigned set, int after)
{
	static const int order[] = {PROTO_CODEC_HEVC, PROTO_CODEC_H264};
	unsigned i = 0;
	if (after) {
		while (i < sizeof order / sizeof order[0] && order[i] != after)
			i++;
		i++;
	}
	for (; i < sizeof order / sizeof order[0]; i++)
		if (set & bit(order[i]))
			return order[i];
	return 0;
}
