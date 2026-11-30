/* The decode-only benchmark: feeds a recorded stream to the hardware decoder as fast as it takes it and reports what
 * comes out, with no network, no pacing and no display (output pictures are released without rendering). It measures
 * the decoder's ceiling for a stream, which is what decides the highest refresh rate a device can be offered
 * (docs/quality.md, "Decoder ceiling").
 *
 * The recording is an Annex B file (what tests/enc_synth -o writes, or `ffmpeg -c:v libx265 -x265-params slices=1 -f
 * hevc`) with one slice per picture, the parameter sets in front of the first picture. Pictures are fed in a loop; each
 * pass starts at the IDR. */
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
		LOGI("bench: decoder refused hints %d rate %d (%s): %d", hints, rate, win ? "surface" : "probe",
		     (int)st);
		AMediaCodec_delete(c);
		return NULL;
	}
	return c;
}

/* Reads a recording and splits it into pictures. Returns the number of pictures, or 0 with *err set. */
static size_t bench_load(JNIEnv *env, jstring jpath, int codec, uint8_t **data, struct au **pics, const char **err)
{
	const char *path = (*env)->GetStringUTFChars(env, jpath, NULL);
	FILE *fp = fopen(path, "rb");
	(*env)->ReleaseStringUTFChars(env, jpath, path);
	if (!fp) {
		*err = "error: cannot open the recording";
		return 0;
	}
	fseek(fp, 0, SEEK_END);
	long fsz = ftell(fp);
	fseek(fp, 0, SEEK_SET);
	*data = fsz > 0 ? malloc((size_t)fsz) : NULL;
	if (!*data || fread(*data, 1, (size_t)fsz, fp) != (size_t)fsz) {
		fclose(fp);
		free(*data);
		*err = "error: cannot read the recording";
		return 0;
	}
	fclose(fp);
	size_t n = split_pictures(*data, (size_t)fsz, codec, pics);
	if (n < 2) {
		free(*data);
		free(*pics);
		*err = "error: no pictures found (one slice per picture, Annex B)";
		return 0;
	}
	return n;
}

/* Starts a decoder like the session does (open_codec): which hints work is found with throwaway decoders that have no
 * surface, because a start that fails with the real surface can leave the next decoder dead. `*hints` tells which ones
 * the decoder accepted. */
static AMediaCodec *bench_start(const char *mime, int width, int height, int rate, ANativeWindow *win, int *hints)
{
	static const int order[] = {3, 1, 0};
	for (int k = 0; k < 3; k++) {
		*hints = order[k];
		int r = (*hints & 2) ? rate : 0;
		AMediaCodec *probe = open_decoder(mime, width, height, r, *hints, NULL);
		if (!probe)
			continue;
		AMediaCodec_stop(probe);
		AMediaCodec_delete(probe);
		AMediaCodec *c = open_decoder(mime, width, height, r, *hints, win);
		if (c)
			return c;
	}
	return NULL;
}

/* Returns one line of results, or an error text starting with "error:". */
JNIEXPORT jstring JNICALL Java_dev_pdisp_PdispNative_nativeBenchDecode(JNIEnv *env, jclass cls, jstring jpath,
								       jint codec, jint width, jint height, jint rate,
								       jint seconds, jobject surface)
{
	(void)cls;
	char res[512];
	uint8_t *data = NULL;
	struct au *pics = NULL;
	const char *err = "";
	size_t npics = bench_load(env, jpath, codec, &data, &pics, &err);
	if (!npics)
		return (*env)->NewStringUTF(env, err);

	const char *mime = codec == 4 ? "video/avc" : "video/hevc";
	ANativeWindow *win = ANativeWindow_fromSurface(env, surface);
	int hints = 0;
	AMediaCodec *c = bench_start(mime, width, height, rate, win, &hints);
	if (!c) {
		ANativeWindow_release(win);
		free(data);
		free(pics);
		return (*env)->NewStringUTF(env, "error: the decoder did not start");
	}

	const unsigned WARM = 30;
	size_t maxlat =
		(size_t)(seconds > 0 ? seconds : 10) * 1000 + 4096; /* room for a decoder that is faster than 1000/s */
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
			 "%s %dx%d: %.1f pictures/s, %.0f MP/s over %.1f s (%zu pictures in a stream of %zu); queue to "
			 "output ms: avg %.1f p50 %.1f "
			 "p99 %.1f max %.1f; operating rate %d, real-time priority %s",
			 mime, width, height, fps, fps * width * height / 1e6, secs, measured, npics,
			 lat_sum / measured / 1000.0, lat[measured / 2] / 1000.0, lat[measured * 99 / 100] / 1000.0,
			 lat_max / 1000.0, (hints & 2) ? rate : 0, (hints & 1) ? "yes" : "no");
	}
	free(lat);
	free(data);
	free(pics);
	LOGI("bench: %s", res);
	return (*env)->NewStringUTF(env, res);
}

struct lat_set {
	uint32_t *v;
	size_t n, cap;
};

static void lat_add(struct lat_set *s, uint64_t us)
{
	if (s->n < s->cap)
		s->v[s->n++] = (uint32_t)(us > 4000000 ? 4000000 : us);
}

static void lat_text(struct lat_set *s, const char *name, char *out, size_t cap)
{
	if (!s->n) {
		snprintf(out + strlen(out), cap - strlen(out), "%s: none; ", name);
		return;
	}
	qsort(s->v, s->n, sizeof *s->v, cmp_u32);
	snprintf(out + strlen(out), cap - strlen(out), "%s: n=%zu p50 %.1f p99 %.1f max %.1f ms; ", name, s->n,
		 s->v[s->n / 2] / 1000.0, s->v[s->n * 99 / 100] / 1000.0, s->v[s->n - 1] / 1000.0);
}

/* The decoder as a source of delay when traffic is sparse: pictures arrive on a clock, a trickle (idle_fps for idle_ms)
 * and then a burst at busy_fps for busy_ms, `rounds` times, like a still screen and then a moving pointer. A picture's
 * latency runs from the moment it was due to the moment the decoder returned it, so waiting for a free input buffer
 * (what blocks the session's receive loop) counts. The recording should be a still image, so every picture is tiny and
 * the decoder's clocks, not the work, are what is measured. Reports the latency of idle pictures, of the first 0.33 s
 * of each burst (the wake-up) and of the rest of the burst. */
JNIEXPORT jstring JNICALL Java_dev_pdisp_PdispNative_nativeBenchPaced(JNIEnv *env, jclass cls, jstring jpath,
								      jint codec, jint width, jint height, jint rate,
								      jint idle_fps, jint busy_fps, jint idle_ms,
								      jint busy_ms, jint rounds, jobject surface)
{
	(void)cls;
	uint8_t *data = NULL;
	struct au *pics = NULL;
	const char *err = "";
	size_t npics = bench_load(env, jpath, codec, &data, &pics, &err);
	if (!npics)
		return (*env)->NewStringUTF(env, err);
	if (idle_fps < 1 || busy_fps < 1 || idle_ms < 1 || busy_ms < 1 || rounds < 1)
		return (*env)->NewStringUTF(env,
					    "error: idle_fps, busy_fps, idle_ms, busy_ms and rounds must be positive");
	const char *mime = codec == 4 ? "video/avc" : "video/hevc";
	ANativeWindow *win = ANativeWindow_fromSurface(env, surface);
	int hints = 0;
	AMediaCodec *c = bench_start(mime, width, height, rate, win, &hints);
	if (!c) {
		ANativeWindow_release(win);
		free(data);
		free(pics);
		return (*env)->NewStringUTF(env, "error: the decoder did not start");
	}

	const size_t cap = (size_t)rounds * ((size_t)idle_fps * (size_t)idle_ms / 1000 +
					     (size_t)busy_fps * (size_t)busy_ms / 1000 + 4) +
			   64;
	struct lat_set idle = {malloc(cap * 4), 0, cap}, wake = {malloc(cap * 4), 0, cap},
		       steady = {malloc(cap * 4), 0, cap}, slice1 = {malloc(cap * 4), 0, cap}, slice2 = {malloc(cap * 4), 0, cap};
	uint64_t due_ns[512] = {0};
	uint8_t kind[512] = {
		0}; /* 0 idle, 1 wake-up part of a burst, 2 the rest of it, 3 the first picture (not measured) */
	const unsigned WAKE_FRAMES = (unsigned)busy_fps / 3;
	uint64_t fed = 0, out = 0, no_buffer = 0;
	const uint64_t t0 = now_ns() + 200000000ull; /* a short start-up first */
	uint64_t phase_start = t0, next_due = t0;
	int round = 0;
	bool busy = false;
	unsigned in_phase = 0;
	const uint64_t hard_stop = t0 + (uint64_t)rounds * ((uint64_t)(idle_ms + busy_ms) * 1000000ull) + 5000000000ull;
	bool done_feeding = false;
	uint64_t last_out = 0;

	for (;;) {
		uint64_t t = now_ns();
		/* the schedule: this picture is due at next_due; a phase lasts its time, then the other begins */
		if (!done_feeding && t >= next_due) {
			ssize_t i = AMediaCodec_dequeueInputBuffer(c, 0);
			if (i >= 0) {
				size_t bcap;
				uint8_t *buf = AMediaCodec_getInputBuffer(c, (size_t)i, &bcap);
				const struct au *p =
					&pics[fed == 0 ? 0 : 1 + (fed - 1) % (npics - 1)]; /* the keyframe once, then
											      only still pictures */
				if (buf && p->len <= bcap) {
					memcpy(buf, data + p->off, p->len);
					due_ns[fed % 512] = next_due;
					kind[fed % 512] = fed == 0 ? 3 : !busy ? 0 : in_phase < WAKE_FRAMES ? 1 : in_phase < 2 * WAKE_FRAMES ? 4 : in_phase < 3 * WAKE_FRAMES ? 5 : 2;
					AMediaCodec_queueInputBuffer(c, (size_t)i, 0, p->len, fed * 1000, 0);
					fed++;
				} else {
					AMediaCodec_queueInputBuffer(c, (size_t)i, 0, 0, 0, 0);
				}
				in_phase++;
				uint64_t interval = 1000000000ull / (uint64_t)(busy ? busy_fps : idle_fps);
				next_due += interval; /* on the clock, whatever the delay was */
				if (next_due >= phase_start + (uint64_t)(busy ? busy_ms : idle_ms) * 1000000ull) {
					phase_start = next_due;
					in_phase = 0;
					if (busy && ++round >= rounds)
						done_feeding = true;
					busy = !busy;
				}
			} else if (t > next_due + 2000000) {
				no_buffer++; /* the decoder has no free input buffer: the receive loop would be waiting
						here */
			}
		}
		AMediaCodecBufferInfo info;
		ssize_t o = AMediaCodec_dequeueOutputBuffer(c, &info, 0);
		if (o >= 0) {
			uint64_t tt = now_ns();
			uint64_t id = (uint64_t)info.presentationTimeUs / 1000;
			AMediaCodec_releaseOutputBuffer(c, (size_t)o, false);
			out++;
			last_out = tt;
			if (id < fed) {
				uint64_t d = tt > due_ns[id % 512] ? (tt - due_ns[id % 512]) / 1000 : 0;
				switch (kind[id % 512]) {
				case 0:
					lat_add(&idle, d);
					break;
				case 1:
					lat_add(&wake, d);
					break;
				case 2:
					lat_add(&steady, d);
					break;
				case 4:
					lat_add(&slice1, d);
					break;
				case 5:
					lat_add(&slice2, d);
					break;
				default:
					break;
				}
			}
		}
		if (done_feeding && (out >= fed || t > last_out + 1000000000ull))
			break;
		if (t > hard_stop)
			break;
		if (o < 0)
			usleep(200);
	}
	AMediaCodec_stop(c);
	AMediaCodec_delete(c);
	ANativeWindow_release(win);

	char res[1200];
	snprintf(res, sizeof res,
		 "%s %dx%d paced, idle %d fps %d ms then %d fps %d ms x%d (operating rate %d, real-time priority %s); "
		 "due to output: ",
		 mime, width, height, idle_fps, idle_ms, busy_fps, busy_ms, rounds, (hints & 2) ? rate : 0,
		 (hints & 1) ? "yes" : "no");
	lat_text(&idle, "idle", res, sizeof res);
	lat_text(&wake, "burst 0-0.33 s", res, sizeof res);
	lat_text(&slice1, "burst 0.33-0.67 s", res, sizeof res);
	lat_text(&slice2, "burst 0.67-1 s", res, sizeof res);
	lat_text(&steady, "burst after 1 s", res, sizeof res);
	snprintf(res + strlen(res), sizeof res - strlen(res), "no free input buffer %llu times",
		 (unsigned long long)no_buffer);
	free(idle.v);
	free(wake.v);
	free(steady.v);
	free(slice1.v);
	free(slice2.v);
	free(data);
	free(pics);
	LOGI("bench: %s", res);
	return (*env)->NewStringUTF(env, res);
}
