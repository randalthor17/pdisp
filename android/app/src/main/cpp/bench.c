/* The decode-only benchmark: feeds a recorded stream to the hardware decoder as fast as it takes it and reports what comes out, with
 * no network, no pacing and no display (output pictures are released without rendering). It measures the decoder's ceiling for a
 * stream, which is what decides the highest refresh rate a device can be offered (docs/quality.md, "Decoder ceiling").
 *
 * The recording is an Annex B file (what tests/enc_synth -o writes, or `ffmpeg -c:v libx265 -x265-params slices=1 -f hevc`) with one
 * slice per picture, the parameter sets in front of the first picture. Pictures are fed in a loop; each pass starts at the IDR. */
#include <android/log.h>
#include <android/native_window_jni.h>
#include <jni.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "pdisp", __VA_ARGS__)

struct au {
	size_t off, len;
};

static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

/* Start codes, then NAL header(s): a picture is every NAL up to and including its (only) slice. */
static bool is_vcl(int codec, uint8_t b)
{
	if (codec == 4) { /* PROTO_CODEC_H264 */
		int t = b & 0x1f;
		return t == 1 || t == 5;
	}
	return ((b >> 1) & 0x3f) < 32; /* HEVC */
}

static size_t split_pictures(const uint8_t *d, size_t n, int codec, struct au **out)
{
	size_t cap = 256, cnt = 0, start = 0;
	struct au *a = malloc(cap * sizeof *a);
	for (size_t i = 0; a && i + 4 < n; i++) {
		if (d[i] || d[i + 1] || d[i + 2] != 1)
			continue;
		size_t hdr = i + 3;
		if (!is_vcl(codec, d[hdr])) {
			i = hdr;
			continue;
		}
		/* the picture ends where the next NAL begins (the next start code, 3 or 4 bytes) */
		size_t j = hdr + 1;
		while (j + 3 <= n && !(d[j] == 0 && d[j + 1] == 0 && d[j + 2] == 1))
			j++;
		size_t end = j + 3 <= n ? j : n;
		if (end > hdr && end < n && d[end - 1] == 0)
			end--; /* the zero of a four-byte start code belongs to the next NAL */
		if (cnt == cap) {
			cap *= 2;
			a = realloc(a, cap * sizeof *a);
			if (!a)
				return 0;
		}
		a[cnt].off = start;
		a[cnt].len = end - start;
		cnt++;
		start = end;
		i = end > i ? end - 1 : i;
	}
	*out = a;
	return cnt;
}

static int cmp_u32(const void *a, const void *b)
{
	uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
	return x < y ? -1 : x > y;
}

/* hints: bit 0 real-time priority, bit 1 operating rate */
static AMediaCodec *open_decoder(const char *mime, int w, int h, int rate, int hints, ANativeWindow *win)
{
	AMediaFormat *f = AMediaFormat_new();
	AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, mime);
	AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_WIDTH, w);
	AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_HEIGHT, h);
	AMediaFormat_setInt32(f, "low-latency", 1);
	if (hints & 1)
		AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_PRIORITY, 0);
	if ((hints & 2) && rate > 0)
		AMediaFormat_setInt32(f, "operating-rate", rate);
	AMediaCodec *c = AMediaCodec_createDecoderByType(mime);
	if (!c) {
		AMediaFormat_delete(f);
		return NULL;
	}
	media_status_t st = AMediaCodec_configure(c, f, win, NULL, 0);
	AMediaFormat_delete(f);
	if (st == AMEDIA_OK)
		st = AMediaCodec_start(c);
	if (st != AMEDIA_OK) {
		LOGI("bench: decoder refused hints %d rate %d (%s): %d", hints, rate, win ? "surface" : "probe", (int)st);
		AMediaCodec_delete(c);
		return NULL;
	}
	return c;
}

/* Returns one line of results, or an error text starting with "error:". */
JNIEXPORT jstring JNICALL Java_dev_pdisp_PdispNative_nativeBenchDecode(JNIEnv *env, jclass cls, jstring jpath, jint codec,
								       jint width, jint height, jint rate, jint seconds,
								       jobject surface)
{
	(void)cls;
	char res[512];
	const char *path = (*env)->GetStringUTFChars(env, jpath, NULL);
	FILE *fp = fopen(path, "rb");
	if (!fp) {
		snprintf(res, sizeof res, "error: cannot open %s", path);
		(*env)->ReleaseStringUTFChars(env, jpath, path);
		return (*env)->NewStringUTF(env, res);
	}
	(*env)->ReleaseStringUTFChars(env, jpath, path);
	fseek(fp, 0, SEEK_END);
	long fsz = ftell(fp);
	fseek(fp, 0, SEEK_SET);
	uint8_t *data = fsz > 0 ? malloc((size_t)fsz) : NULL;
	if (!data || fread(data, 1, (size_t)fsz, fp) != (size_t)fsz) {
		fclose(fp);
		free(data);
		return (*env)->NewStringUTF(env, "error: cannot read the recording");
	}
	fclose(fp);
	struct au *pics = NULL;
	size_t npics = split_pictures(data, (size_t)fsz, codec, &pics);
	if (npics < 2) {
		free(data);
		free(pics);
		return (*env)->NewStringUTF(env, "error: no pictures found (one slice per picture, Annex B)");
	}

	const char *mime = codec == 4 ? "video/avc" : "video/hevc";
	ANativeWindow *win = ANativeWindow_fromSurface(env, surface);
	/* like the session (open_codec): which hints start is found with throwaway decoders that have no surface, because a start that
	 * fails with the real surface can leave the next decoder dead */
	int hints = 3;
	AMediaCodec *c = NULL;
	static const int order[] = {3, 1, 0};
	for (int k = 0; k < 3 && !c; k++) {
		hints = order[k];
		int r = (hints & 2) ? rate : 0;
		AMediaCodec *probe = open_decoder(mime, width, height, r, hints, NULL);
		if (!probe)
			continue;
		AMediaCodec_stop(probe);
		AMediaCodec_delete(probe);
		c = open_decoder(mime, width, height, r, hints, win);
	}
	if (!c) {
		ANativeWindow_release(win);
		free(data);
		free(pics);
		return (*env)->NewStringUTF(env, "error: the decoder did not start");
	}

	const unsigned WARM = 30;
	size_t maxlat = (size_t)(seconds > 0 ? seconds : 10) * 1000 + 4096; /* room for a decoder that is faster than 1000/s */
	uint32_t *lat = malloc(maxlat * sizeof *lat);
	uint64_t in_ns[512] = {0};
	uint64_t fed = 0, out = 0, measured = 0, t_begin = 0, t_end;
	double lat_sum = 0;
	uint32_t lat_max = 0;
	const uint64_t budget = (uint64_t)(seconds > 0 ? seconds : 10) * 1000000000ull;
	const uint64_t hard_stop = now_ns() + budget + 10000000000ull; /* a decoder that stalls must not hang the app */
	bool stalled = false;

	for (;;) {
		bool progress = false;
		ssize_t i = AMediaCodec_dequeueInputBuffer(c, 0);
		if (i >= 0) {
			size_t cap;
			uint8_t *buf = AMediaCodec_getInputBuffer(c, (size_t)i, &cap);
			const struct au *p = &pics[fed % npics];
			if (buf && p->len <= cap) {
				memcpy(buf, data + p->off, p->len);
				in_ns[fed % 512] = now_ns();
				AMediaCodec_queueInputBuffer(c, (size_t)i, 0, p->len, fed * 1000, 0);
				fed++;
			} else {
				AMediaCodec_queueInputBuffer(c, (size_t)i, 0, 0, 0, 0);
			}
			progress = true;
		}
		AMediaCodecBufferInfo info;
		ssize_t o = AMediaCodec_dequeueOutputBuffer(c, &info, 0);
		if (o >= 0) {
			uint64_t t = now_ns();
			uint64_t id = (uint64_t)info.presentationTimeUs / 1000;
			AMediaCodec_releaseOutputBuffer(c, (size_t)o, false);
			out++;
			if (out == WARM) {
				t_begin = t;
				measured = 0;
			} else if (out > WARM && id < fed && measured < maxlat) {
				uint64_t d = (t - in_ns[id % 512]) / 1000; /* microseconds from queueing to output */
				lat[measured] = (uint32_t)(d > 4000000 ? 4000000 : d);
				lat_sum += (double)lat[measured];
				if (lat[measured] > lat_max)
					lat_max = lat[measured];
				measured++;
			}
			progress = true;
		}
		uint64_t t = now_ns();
		if (t_begin && t - t_begin >= budget)
			break;
		if (t > hard_stop) {
			stalled = true;
			break;
		}
		if (!progress)
			usleep(100);
	}
	t_end = now_ns();
	AMediaCodec_stop(c);
	AMediaCodec_delete(c);
	ANativeWindow_release(win);

	if (stalled || !measured || t_end <= t_begin) {
		snprintf(res, sizeof res, "error: the decoder stalled after %llu pictures", (unsigned long long)out);
	} else {
		qsort(lat, measured, sizeof *lat, cmp_u32);
		double secs = (double)(t_end - t_begin) / 1e9, fps = (double)measured / secs;
		snprintf(res, sizeof res,
			 "%s %dx%d: %.1f pictures/s, %.0f MP/s over %.1f s (%zu pictures in a stream of %zu); queue to output ms: avg %.1f p50 %.1f "
			 "p99 %.1f max %.1f; operating rate %d, real-time priority %s",
			 mime, width, height, fps, fps * width * height / 1e6, secs, measured, npics, lat_sum / measured / 1000.0,
			 lat[measured / 2] / 1000.0, lat[measured * 99 / 100] / 1000.0, lat_max / 1000.0,
			 (hints & 2) ? rate : 0, (hints & 1) ? "yes" : "no");
	}
	free(lat);
	free(data);
	free(pics);
	LOGI("bench: %s", res);
	return (*env)->NewStringUTF(env, res);
}
