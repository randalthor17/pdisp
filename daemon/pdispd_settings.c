/* pdispd: the settings file a client can change with "set", and its validation (docs/control.md). */
#include "pdispd.h"

/* ---- the settings file: key=value lines, written by set_config, read at start for what the command line did not give
 */
void conf_load(struct pdispd *x)
{
	FILE *f = x->conf_path[0] ? fopen(x->conf_path, "r") : NULL;
	if (!f)
		return;
	char line[128];
	while (fgets(line, sizeof line, f)) {
		char *eq = strchr(line, '=');
		if (!eq || line[0] == '#')
			continue;
		*eq = 0;
		char *val = eq + 1;
		val[strcspn(val, "\r\n")] = 0;
		if (!strcmp(line, "codecs")) {
			unsigned s = codec_set_parse(val);
			if (s && !(x->cli_set & CONF_CODECS))
				x->C.codecs = s;
			continue;
		}
		unsigned v = (unsigned)strtoul(val, NULL, 10);
		if (!strcmp(line, "refresh_cap_hz") && !(x->cli_set & CONF_R) && (v == 0 || (v >= 24 && v <= 480)))
			x->C.max_hz_mhz = v * 1000;
		else if (!strcmp(line, "bitrate_kbps") && !(x->cli_set & CONF_B) && v >= 1000 && v <= 200000)
			x->C.bitrate = v;
		else if (!strcmp(line, "max_bitrate_kbps") && !(x->cli_set & CONF_BMAX) && v >= 2000 && v <= 200000)
			x->C.max_bitrate = v;
		else if (!strcmp(line, "grace_secs") && !(x->cli_set & CONF_G) && v <= 3600)
			x->C.grace_secs = v;
		else if (!strcmp(line, "refine_frames") && !(x->cli_set & CONF_F) && v <= 400)
			x->C.refine_frames = v;
		else if (!strcmp(line, "coded_scale_percent") && !(x->cli_set & CONF_SCALE) && v >= CODED_PERCENT_MIN &&
			 v <= CODED_PERCENT_MAX)
			x->C.coded_percent = v;
	}
	fclose(f);
}

int conf_save(struct pdispd *x)
{
	if (!x->conf_path[0])
		return -ENOENT;
	char tmp[1120];
	snprintf(tmp, sizeof tmp, "%s.tmp", x->conf_path);
	char codecs_text[24];
	codec_set_format(x->C.codecs, codecs_text, sizeof codecs_text);
	FILE *f = fopen(tmp, "w");
	if (!f)
		return -errno;
	fprintf(f,
		"# written by pdisp: settings changed through the control "
		"socket\nrefresh_cap_hz=%u\nbitrate_kbps=%u\nmax_bitrate_kbps=%u\ngrace_secs=%u\nrefine_frames=%"
		"u\ncodecs=%s\ncoded_scale_percent=%u\n",
		x->C.max_hz_mhz / 1000, x->C.bitrate, x->C.max_bitrate, x->C.grace_secs, x->C.refine_frames,
		codecs_text, x->C.coded_percent);
	if (fclose(f) != 0 || rename(tmp, x->conf_path) != 0)
		return -errno;
	return 0;
}

int op_set_config(void *user, const char *key, const char *value, char *err, size_t errcap)
{
	struct pdispd *x = user;
	if (!strcmp(key, "codecs")) { /* the one setting that is text */
		unsigned set = codec_set_parse(value);
		if (!set) {
			snprintf(err, errcap, "codecs must be hevc, h264 or hevc,h264");
			return -EINVAL;
		}
		x->C.codecs = set;
		if (conf_save(x) != 0)
			LOG("cannot save the settings to %s", x->conf_path);
		LOG("setting codecs = %s (from a client; used from the next session on)", value);
		ctl_publish(x);
		return 0;
	}
	char *end;
	unsigned long v = strtoul(value, &end, 10);
	if (*end || !*value) {
		snprintf(err, errcap, "%s must be a whole number", key);
		return -EINVAL;
	}
	if (!strcmp(key, "refresh_cap_hz")) {
		if (v != 0 && (v < 24 || v > 480)) /* 0 is auto */
			goto range;
		x->C.max_hz_mhz = (unsigned)v * 1000;
		rates_clear(x); /* a new cap: find the stable rates again */
	} else if (!strcmp(key, "bitrate_kbps")) {
		if (v < 1000 || v > 200000)
			goto range;
		x->C.bitrate = (unsigned)v;
	} else if (!strcmp(key, "max_bitrate_kbps")) {
		if (v < 2000 || v > 200000)
			goto range;
		x->C.max_bitrate = (unsigned)v;
	} else if (!strcmp(key, "grace_secs")) {
		if (v > 3600)
			goto range;
		x->C.grace_secs = (unsigned)v;
	} else if (!strcmp(key, "refine_frames")) {
		if (v > 400)
			goto range;
		x->C.refine_frames = (unsigned)v;
	} else if (!strcmp(key, "coded_scale_percent")) {
		if (v < CODED_PERCENT_MIN || v > CODED_PERCENT_MAX)
			goto range;
		x->C.coded_percent = (unsigned)v;
	} else {
		snprintf(err, errcap, "unknown setting %s", key);
		return -EINVAL;
	}
	if (conf_save(x) != 0)
		LOG("cannot save the settings to %s", x->conf_path);
	LOG("setting %s = %lu (from a client; used from the next session on)", key, v);
	ctl_publish(x);
	return 0;
range:
	snprintf(err, errcap, "%s is out of range", key);
	return -ERANGE;
}
