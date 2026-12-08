/* One streaming session on the phone: TCP handshake, UDP receive with loss repair (the shared proto library), and
 * hardware HEVC or H.264 decode with AMediaCodec straight onto the SurfaceView's window. Runs on its own thread; Kotlin
 * only starts, stops and reads a status line. */
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <arpa/inet.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <errno.h>
#include <jni.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/system_properties.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <time.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "handshake.h"
#include "identity.h"
#include "inputseq.h"
#include "jitter.h"
#include "net.h"
#include "palm.h"
#include "proto.h"
#include "timesync.h"
#include "usbmux.h"
#include "vrecv.h"

#define TAG "pdisp"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

/* the codec calls, timed: 0 dequeueInputBuffer, 1 queueInputBuffer, 2 dequeueOutputBuffer, 3
 * releaseOutputBuffer(AtTime), 4 copying the frame into the input buffer */
#define CALL(kind, expr)                                                                                               \
	({                                                                                                             \
		uint64_t _t0 = net_now_us();                                                                           \
		__typeof__(expr) _r = (expr);                                                                          \
		uint64_t _d = net_now_us() - _t0;                                                                      \
		s->call_us[kind] += _d;                                                                                \
		s->call_n[kind]++;                                                                                     \
		if (_d > s->call_max[kind])                                                                            \
			s->call_max[kind] = _d;                                                                        \
		_r;                                                                                                    \
	})

#define FQ_SLOTS                                                                                                       \
	16 /* frames that may wait for the decoder thread (the receiver keeps more of them itself, see                 \
	      VRECV_DECODE_BUSY) */

struct session {
	pthread_t thread;
	atomic_bool stop, finished;
	atomic_int close_reason; /* what to tell the PC when we leave: 0 on purpose, 1 the screen locked, 3 error */
	atomic_int end_kind;	 /* why the session ended: 0 we stopped it, 1 the link failed (try again), 2 refused or
				    impossible (do not retry), 3 paired, 4 not paired (pair first) */
	int purpose;		 /* PROTO_PURPOSE_CONNECT or PROTO_PURPOSE_PAIR */
	char peer_fp[IDENTITY_FINGERPRINT_LEN]; /* the PC's key fingerprint, once the handshake is done */
	atomic_int forget_on_exit; /* the user forgot this PC while connected: tell it (FORGET) when leaving */
	int accepted_fd; /* >= 0: a PC opened this connection (docs/protocol.md 2.3b) and this is it; the handshake is
			    answered, not started */
	atomic_int decision;	   /* this device's user's answer to a PC that asks: 0 none yet, 1 accept, 2 refuse */
	atomic_int intent_purpose; /* what that PC wants (PROTO_PURPOSE_*), -1 until it has said */
	char intent_name[PROTO_NAME_MAX]; /* its name */
	atomic_int retry_secs;	/* after the PC closed the session: how long to keep trying (proto_close_retry_secs: 0
				   not at all, -1 as for a lost link) */
	atomic_int stage;	/* what the connection is doing, for the UI: STAGE_* */
	atomic_uint pair_code;	/* the pairing code to compare, while stage is STAGE_PAIRING */
	atomic_uint stream_mhz; /* the refresh rate of the stream being decoded (0 before the PC has set one up); the
				   app shows the panel in the matching mode */
	atomic_uint info[8];	/* live numbers while streaming: width, height, fps x 10, decoded, lost frames, IDR
				   requests, touches sent, touches acknowledged */
	atomic_int brightness;	/* the screen brightness the PC asked for, 0..100, or -1 while it never did */
	ANativeWindow *window;
	char host[128], name[PROTO_NAME_MAX];
	atomic_uint pending_w, pending_h; /* a new display size reported by the UI thread, sent by the session thread */
	char identity_dir[512]; /* the app's private files directory: the device key and the PCs it has paired with */
	int usb_fd;		/* >= 0: talk over this USB accessory descriptor instead of the network */
	unsigned port, width, height, dpi, n_rates, rates_mhz[PROTO_MAX_RATES];
	unsigned codec_max_mhz[8]; /* per PROTO_CODEC_*: the highest display rate that codec's decoder holds (0: not
				      probed, no limit) */

	pthread_mutex_t ctl_mu; /* guards ctl_fd */
	int ctl_fd; /* the control socket while the session thread has it open: nativeStop shuts it down to wake a
		       blocked handshake */
	pthread_mutex_t in_mu; /* guards in_tx: touches arrive on the UI thread, the session thread sends them */
	struct input_tx in_tx;
	struct palm_filter palm; /* guarded by in_mu too */
	unsigned device_caps;	 /* PROTO_CAP_TOUCH, plus PROTO_CAP_STYLUS if the screen has a digitiser pen */
	unsigned codecs; /* the video codecs offered to the PC: a mask with bit PROTO_CODEC_* set for each (HEVC, H.264)
			  */
	uint64_t touch_pushed, touch_acked;
	pthread_mutex_t status_mu;
	char status[256];

	/* The codec is used by the decoder thread (feeding it, draining its output) and rebuilt by the session thread
	 * on a reconfiguration, under codec_rw (shared for the two codec threads, exclusive for open_codec). The
	 * session thread never waits on the codec otherwise: it only copies a complete frame into the queue below. */
	pthread_rwlock_t
		codec_rw; /* both codec threads hold it (shared) while they work; open_codec holds it exclusively */
	atomic_bool codec_swapping; /* set while open_codec waits for the lock, so that the threads let it in */
	pthread_t out_thread;
	bool out_thread_started;
	uint64_t out_iter_max_us;
	pthread_t dec_thread;
	bool dec_thread_started;
	atomic_bool dec_stop;
	pthread_mutex_t fq_mu; /* guards the queue of frames waiting for the decoder thread */
	pthread_cond_t fq_cv;
	struct qframe {
		uint8_t *data; /* malloc'd: owned by whoever takes the frame out of the queue */
		size_t size;
		uint64_t capture_us;
		bool idr;
	} fq[FQ_SLOTS];
	unsigned fq_head, fq_count;
	atomic_bool feed_error; /* the decoder thread could not feed a frame: the session thread asks the PC for a
				   keyframe */
	bool flush_to_idr;	/* decoder thread only: after a feed error, drop frames until a keyframe */
	unsigned fq_max_depth;	/* decoder thread statistics for the periodic report: deepest queue, longest iteration,
				   longest feed */
	uint64_t dec_iter_max_us, feed_max_us;
	uint64_t call_us[5], call_n[5], call_max[5]; /* per kind of codec call: total time, count, longest (see CALL) */
	AMediaCodec *codec;
	atomic_bool decoder_failed;
	uint64_t decoded, rendered, input_refused, dropped_in_drain;
	uint64_t last_drain_us, outputs, slow_logged; /* for the slow-frame log */
	struct jitter jit; /* arrival spread of the decoded pictures: sets how deep a backlog is kept (jitter.h) */
	uint64_t frame_ns, next_slot_ns; /* the presentation grid: one slot per frame interval */

	/* render cadence: intervals between presented pictures, for the periodic report */
	uint64_t last_render_us;
	uint32_t intervals_us[1024];
	unsigned n_intervals;
	unsigned long over25, over40, over70;
	/* the same for complete frames reaching the decoder: separates network jitter from decode delay */
	/* decode latency: time from queueing a frame to its picture being ready, keyed by presentation timestamp */
	uint64_t in_time_us[64], in_pts[64];
	atomic_uint dec_recent_us; /* the slowest decode since the last feedback packet */
	uint32_t dec_us[1024];
	unsigned n_dec;
	/* clock sync with the PC and the end-to-end latency it makes measurable: PC capture time to the picture being
	 * ready and to the vsync it was scheduled for */
	struct timesync ts;
	atomic_llong offset_us; /* server_time = phone_time + offset */
	atomic_bool have_offset;
	int64_t sync_rtt_us;
	uint64_t time_resp;
	uint32_t lat_ready_us[1024], lat_present_us[1024];
	unsigned n_lat;
	uint64_t last_arrival_us;
	uint32_t last_offered_id;
	void *perf_session, *perf_report; /* the performance hint session of the receive thread, and its report function
					     (NULL when unavailable) */
	uint64_t input_busy; /* times the decoder had no free input buffer when a frame was offered (the receiver
				offered it again later) */
	uint32_t arrivals_us[1024];
	unsigned n_arrivals;
	/* where a frame's time goes before the decoder, per frame (clocks synchronised with the PC): the PC from
	 * capture to its first packet being sent, that packet's way to the phone, and the rest of the frame arriving */
	uint32_t bd_pc_us[1024], bd_transit_us[1024], bd_assemble_us[1024];
	unsigned n_bd;
	/* where the delay is: how long each datagram waited in the kernel's socket buffer before the receive loop read
	 * it (kernel receive timestamps), and how long one pass of the loop took. A large wait means this app was busy;
	 * a small wait with late frames means they were late before they reached the phone. */
	uint32_t sockwait_us[2048];
	unsigned n_sockwait;
	uint64_t work_max_us;
	unsigned work_over20, work_over50, loops;
	/* where one pass of the loop spends its time: receive loop, control socket, drain_output, vrecv_tick, the sends
	 * before the feedback, the feedback send, the rest; and the longest single sendto */
	uint64_t sec_us[7], worst_sec_us[7], last_lap_us, pass_send_max_us, worst_send_max_us;
};

#ifndef SO_TIMESTAMPNS
#define SO_TIMESTAMPNS 35
#endif

/* Media calls (dequeue, queue, release) are IPC to the codec service, and right after the tablet has been idle each one
 * cost about 5 ms where 0.3 ms is normal: a clump of 17 to 39 frames then took 100 to 190 ms in one pass, and the
 * frames behind it timed out. The receive thread asks the system for what a thread with a deadline gets: a higher
 * priority, and a performance hint session (Android 13 and newer, looked up at run time) that tells the scheduler to
 * give it a fast core and clock. */
typedef void *(*perf_mgr_fn)(void);
typedef void *(*perf_create_fn)(void *, const int32_t *, size_t, int64_t);
typedef int (*perf_report_fn)(void *, int64_t);

static void boost_thread(void **session, void **report)
{
	pid_t tid = (pid_t)syscall(SYS_gettid);
	if (setpriority(PRIO_PROCESS, (id_t)tid, -8) == 0)
		LOGI("thread priority raised (nice -8)");
	else
		LOGI("thread priority not raised: %s", strerror(errno));
	perf_mgr_fn get_mgr = (perf_mgr_fn)dlsym(RTLD_DEFAULT, "APerformanceHint_getManager");
	perf_create_fn create = (perf_create_fn)dlsym(RTLD_DEFAULT, "APerformanceHint_createSession");
	*report = (void *)dlsym(RTLD_DEFAULT, "APerformanceHint_reportActualWorkDuration");
	void *mgr = get_mgr ? get_mgr() : NULL;
	if (mgr && create && *report) {
		int32_t ids[1] = {(int32_t)tid};
		*session = create(mgr, ids, 1,
				  6000000); /* a pass of the loop should take well under a frame (11 ms at 90 Hz) */
	}
	LOGI("performance hint session: %s", *session ? "created" : "not available");
}

static int cmp_u32(const void *a, const void *b)
{
	uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
	return x < y ? -1 : x > y;
}

/* What the session thread knows, reported every 5 s: how the frames arrived, how long datagrams waited in the socket
 * buffer, and where its own loop spends its time. (The decoder thread reports the numbers it owns in report_decoder.)
 */
static void report_receive(struct session *s)
{
	if (s->n_arrivals >= 10) {
		qsort(s->arrivals_us, s->n_arrivals, sizeof s->arrivals_us[0], cmp_u32);
		unsigned m = s->n_arrivals;
		LOGI("ARRIVAL n=%u frame_gap_ms p50=%.1f p95=%.1f p99=%.1f max=%.1f", m, s->arrivals_us[m / 2] / 1000.0,
		     s->arrivals_us[m * 95 / 100] / 1000.0, s->arrivals_us[m * 99 / 100] / 1000.0,
		     s->arrivals_us[m - 1] / 1000.0);
	}
	if (s->n_bd >= 10) {
		qsort(s->bd_pc_us, s->n_bd, sizeof s->bd_pc_us[0], cmp_u32);
		qsort(s->bd_transit_us, s->n_bd, sizeof s->bd_transit_us[0], cmp_u32);
		qsort(s->bd_assemble_us, s->n_bd, sizeof s->bd_assemble_us[0], cmp_u32);
		unsigned m = s->n_bd;
		LOGI("DELAY n=%u ms p50/p95/max: PC capture to first packet sent %.1f/%.1f/%.1f, first packet to the "
		     "phone %.1f/%.1f/%.1f, rest of the frame "
		     "arriving %.1f/%.1f/%.1f",
		     m, s->bd_pc_us[m / 2] / 1000.0, s->bd_pc_us[m * 95 / 100] / 1000.0, s->bd_pc_us[m - 1] / 1000.0,
		     s->bd_transit_us[m / 2] / 1000.0, s->bd_transit_us[m * 95 / 100] / 1000.0,
		     s->bd_transit_us[m - 1] / 1000.0, s->bd_assemble_us[m / 2] / 1000.0,
		     s->bd_assemble_us[m * 95 / 100] / 1000.0, s->bd_assemble_us[m - 1] / 1000.0);
	}
	if (s->n_sockwait >= 10) {
		qsort(s->sockwait_us, s->n_sockwait, sizeof s->sockwait_us[0], cmp_u32);
		unsigned m = s->n_sockwait;
		LOGI("SOCKWAIT n=%u ms_in_socket_buffer p50=%.1f p95=%.1f p99=%.1f max=%.1f", m,
		     s->sockwait_us[m / 2] / 1000.0, s->sockwait_us[m * 95 / 100] / 1000.0,
		     s->sockwait_us[m * 99 / 100] / 1000.0, s->sockwait_us[m - 1] / 1000.0);
	}
	if (s->loops > 10) { /* also over USB, where there are no kernel timestamps */
		LOGI("RECEIVE LOOP %u passes, longest %.1f ms, over20=%u over50=%u, frames deferred as busy %llu",
		     s->loops, s->work_max_us / 1000.0, s->work_over20, s->work_over50,
		     (unsigned long long)s->input_busy);
		LOGI("  slowest pass: receive loop %.1f ms, control socket %.1f, vrecv_tick %.1f, sends %.1f, feedback "
		     "send %.1f, "
		     "rest %.1f; longest single sendto %.1f ms",
		     s->worst_sec_us[0] / 1000.0, s->worst_sec_us[1] / 1000.0, s->worst_sec_us[3] / 1000.0,
		     s->worst_sec_us[4] / 1000.0, s->worst_sec_us[5] / 1000.0, s->worst_sec_us[6] / 1000.0,
		     s->worst_send_max_us / 1000.0);
	}
	s->n_arrivals = 0;
	s->n_bd = 0;
	s->n_sockwait = 0;
	s->work_max_us = 0;
	memset(s->worst_sec_us, 0, sizeof s->worst_sec_us);
	s->worst_send_max_us = 0;
	s->work_over20 = s->work_over50 = s->loops = 0;
}

/* What the decoder thread owns, reported by it every 5 s: the presentation cadence, the decode latency, the end-to-end
 * latency, and its own queue and timing. */
static void report_decoder(struct session *s)
{
	if (s->n_intervals >= 10) {
		qsort(s->intervals_us, s->n_intervals, sizeof s->intervals_us[0], cmp_u32);
		unsigned n = s->n_intervals;
		LOGI("CADENCE n=%u interval_ms p50=%.1f p95=%.1f p99=%.1f max=%.1f  over25=%lu over40=%lu over70=%lu  "
		     "dropped_in_drain=%llu refused=%llu",
		     n, s->intervals_us[n / 2] / 1000.0, s->intervals_us[n * 95 / 100] / 1000.0,
		     s->intervals_us[n * 99 / 100] / 1000.0, s->intervals_us[n - 1] / 1000.0, s->over25, s->over40,
		     s->over70, (unsigned long long)s->dropped_in_drain, (unsigned long long)s->input_refused);
	}
	if (s->n_dec >= 10) {
		qsort(s->dec_us, s->n_dec, sizeof s->dec_us[0], cmp_u32);
		unsigned m = s->n_dec;
		LOGI("DECODE n=%u latency_ms p50=%.1f p95=%.1f p99=%.1f max=%.1f", m, s->dec_us[m / 2] / 1000.0,
		     s->dec_us[m * 95 / 100] / 1000.0, s->dec_us[m * 99 / 100] / 1000.0, s->dec_us[m - 1] / 1000.0);
	}
	if (s->n_lat >= 10) {
		qsort(s->lat_ready_us, s->n_lat, sizeof s->lat_ready_us[0], cmp_u32);
		qsort(s->lat_present_us, s->n_lat, sizeof s->lat_present_us[0], cmp_u32);
		unsigned m = s->n_lat;
		LOGI("LATENCY n=%u capture_to_decoded_ms p50=%.1f p95=%.1f p99=%.1f  capture_to_vsync_ms p50=%.1f "
		     "p95=%.1f p99=%.1f max=%.1f  clock_rtt_ms=%.1f",
		     m, s->lat_ready_us[m / 2] / 1000.0, s->lat_ready_us[m * 95 / 100] / 1000.0,
		     s->lat_ready_us[m * 99 / 100] / 1000.0, s->lat_present_us[m / 2] / 1000.0,
		     s->lat_present_us[m * 95 / 100] / 1000.0, s->lat_present_us[m * 99 / 100] / 1000.0,
		     s->lat_present_us[m - 1] / 1000.0, s->sync_rtt_us / 1000.0);
	}
	LOGI("DECODER OUTPUT longest pass %.1f ms; dequeueOutput avg/max %.2f/%.1f ms (%llu), release avg/max "
	     "%.2f/%.1f ms (%llu)",
	     s->out_iter_max_us / 1000.0, s->call_n[2] ? s->call_us[2] / 1000.0 / (double)s->call_n[2] : 0.0,
	     s->call_max[2] / 1000.0, (unsigned long long)s->call_n[2],
	     s->call_n[3] ? s->call_us[3] / 1000.0 / (double)s->call_n[3] : 0.0, s->call_max[3] / 1000.0,
	     (unsigned long long)s->call_n[3]);
	s->call_us[2] = s->call_us[3] = s->call_n[2] = s->call_n[3] = s->call_max[2] = s->call_max[3] = 0;
	s->out_iter_max_us = 0;
	s->n_lat = 0;
	s->n_dec = 0;
	s->n_intervals = 0;
	s->over25 = s->over40 = s->over70 = 0;
}

/* What the feeding thread owns, reported by it every 5 s: the queue, and the cost of its codec calls. */
static void report_feeder(struct session *s)
{
	LOGI("DECODER FEED queue depth max %u of %d, longest feed (a wait for a buffer included) %.1f ms; dequeueInput "
	     "avg/max %.2f/%.1f ms, queueInput "
	     "%.2f/%.1f ms (%llu frames)",
	     s->fq_max_depth, FQ_SLOTS, s->feed_max_us / 1000.0,
	     s->call_n[0] ? s->call_us[0] / 1000.0 / (double)s->call_n[0] : 0.0, s->call_max[0] / 1000.0,
	     s->call_n[1] ? s->call_us[1] / 1000.0 / (double)s->call_n[1] : 0.0, s->call_max[1] / 1000.0,
	     (unsigned long long)s->call_n[1]);
	s->call_us[0] = s->call_us[1] = s->call_n[0] = s->call_n[1] = s->call_max[0] = s->call_max[1] = 0;
	s->fq_max_depth = 0;
	s->feed_max_us = 0;
}

enum {
	STAGE_CONNECTING,
	STAGE_USB_WAIT,
	STAGE_SECURING,
	STAGE_MONITOR,
	STAGE_PAIRING,
	STAGE_VIDEO,
	STAGE_STREAMING,
	STAGE_ACCEPT,  /* waiting for the PC's user to accept this connection */
	STAGE_ASK_USER /* a PC opened the connection and says what it wants: this device's user is asked */
};

static void set_status(struct session *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void set_status(struct session *s, const char *fmt, ...)
{
	pthread_mutex_lock(&s->status_mu);
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(s->status, sizeof s->status, fmt, ap);
	va_end(ap);
	pthread_mutex_unlock(&s->status_mu);
	LOGI("%s", s->status);
}

static bool session_stopped(void *u)
{
	return atomic_load(&((struct session *)u)->stop);
}

static void frameq_clear(struct session *s);

static void close_codec(struct session *s)
{
	if (s->codec) {
		AMediaCodec_stop(s->codec);
		AMediaCodec_delete(s->codec);
		s->codec = NULL;
	}
}

static const char *mime_of(int codec)
{
	return codec == PROTO_CODEC_H264 ? "video/avc" : "video/hevc";
}
static const char *codec_label(int codec)
{
	return codec == PROTO_CODEC_H264 ? "H.264" : "HEVC";
}

/* The parameter sets as codec-specific data: HEVC takes VPS, SPS and PPS together in csd-0; H.264 takes the SPS in
 * csd-0 and the PPS in csd-1 (both Annex B, so the second start code is where to split). */
static void set_csd(AMediaFormat *f, const struct proto_stream_params *p)
{
	if (!p->param_sets_len)
		return;
	if (p->codec == PROTO_CODEC_H264) {
		for (size_t i = 4; i + 4 <= p->param_sets_len; i++)
			if (!p->param_sets[i] && !p->param_sets[i + 1] && !p->param_sets[i + 2] &&
			    p->param_sets[i + 3] == 1) {
				AMediaFormat_setBuffer(f, "csd-0", p->param_sets, i);
				AMediaFormat_setBuffer(f, "csd-1", p->param_sets + i, p->param_sets_len - i);
				return;
			}
	}
	AMediaFormat_setBuffer(f, "csd-0", p->param_sets, p->param_sets_len);
}

/* Tries to start a decoder for a stream: the parameter sets go in as codec-specific data, output goes to the window.
 * `hints` asks for real-time scheduling, which some vendors (Exynos) refuse; the caller then retries without. */
static int try_codec(struct session *s, const struct proto_stream_params *p, int hints, int rate, bool probe)
{
	AMediaFormat *f = AMediaFormat_new();
	AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, mime_of(p->codec));
	AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_WIDTH, p->width);
	AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_HEIGHT, p->height);
	set_csd(f, p);
	AMediaFormat_setInt32(f, "low-latency", 1); /* no output reordering delay */
	if (hints & 1)
		AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_PRIORITY, 0); /* real-time */
	if ((hints & 2) && rate > 0)
		AMediaFormat_setInt32(f, "operating-rate", rate); /* clocks the decoder for this many frames a second */
	s->codec = AMediaCodec_createDecoderByType(mime_of(p->codec));
	if (!s->codec) {
		AMediaFormat_delete(f);
		LOGE("no %s decoder", codec_label(p->codec));
		return -1;
	}
	media_status_t st = AMediaCodec_configure(s->codec, f, probe ? NULL : s->window, NULL, 0);
	AMediaFormat_delete(f);
	if (st == AMEDIA_OK)
		st = AMediaCodec_start(s->codec);
	if (st != AMEDIA_OK) {
		LOGI("decoder refused hints %d rate %d: %d", hints, rate, (int)st);
		close_codec(s);
		return -1;
	}
	if (probe)
		close_codec(s); /* it only had to start */
	return 0;
}

static int open_codec_locked(struct session *s, const struct proto_stream_params *p)
{
	close_codec(s);
	/* The operating rate tells the decoder how fast to clock itself, and it matters a great deal: a 1440x2304
	 * stream at 60 fps decoded in 20 ms (p95 60-70 ms, with 4 frames in flight) on a Galaxy Tab S9 FE with no rate,
	 * and 14 ms (p95 22 ms) with 90-100. But vendors refuse a rate above what they can reserve in real time (that
	 * tablet: 110 and 120 fail, 100 works), so ask for the highest and step down. The priority hint (real-time) is
	 * separate; some vendors refuse that too. `setprop debug.pdisp.oprate N` forces one rate (experiments). */
	static const int ladder[] = {120, 110, 100, 90, 80, 70};
	char v[PROP_VALUE_MAX] = "";
	int forced = __system_property_get("debug.pdisp.oprate", v) > 0 ? atoi(v) : -1;
	int ok = -1, ok_rate = 0;
	/* Which rates start is found with throwaway decoders that have no display surface: a start that fails with the
	 * real Surface attached leaves the decoder that follows it dead (no picture is ever delivered; measured on the
	 * Tab S9 FE after two refusals). */
	if (forced > 0) {
		if (try_codec(s, p, 3, forced, true) == 0 && try_codec(s, p, 3, forced, false) == 0) {
			ok = 3;
			ok_rate = forced;
		}
	} else if (forced < 0) {
		for (unsigned i = 0; i < sizeof ladder / sizeof ladder[0] && ok < 0; i++)
			if (try_codec(s, p, 3, ladder[i], true) == 0 && try_codec(s, p, 3, ladder[i], false) == 0) {
				ok = 3;
				ok_rate = ladder[i];
			}
	}
	if (ok < 0 && try_codec(s, p, 1, 0, true) == 0 && try_codec(s, p, 1, 0, false) == 0)
		ok = 1;
	if (ok < 0 && try_codec(s, p, 0, 0, false) == 0)
		ok = 0;
	if (ok < 0)
		return -1;
	LOGI("decoder started: real-time priority %s, operating rate %d", (ok & 1) ? "yes" : "no", ok_rate);
	atomic_store(&s->decoder_failed, false);
	atomic_store(&s->stream_mhz, p->refresh_mhz);
	s->frame_ns = p->refresh_mhz ? 1000000000000ull / p->refresh_mhz : 16666667;
	s->next_slot_ns = 0;
	memset(&s->jit, 0, sizeof s->jit);
	{ /* run the panel at the stream's rate, not a 90 Hz multiple that judders (API 30, so looked up at run time) */
		typedef int32_t (*set_frame_rate_fn)(ANativeWindow *, float, int8_t);
		set_frame_rate_fn fn = (set_frame_rate_fn)dlsym(RTLD_DEFAULT, "ANativeWindow_setFrameRate");
		if (fn)
			fn(s->window, (float)p->refresh_mhz / 1000.0f, 1 /* FIXED_SOURCE */);
	}
	return 0;
}

/* (Re)builds the decoder, under the codec lock so the decoder thread is not using the old one, and forgets the frames
 * that were waiting for it. */
static int open_codec(struct session *s, const struct proto_stream_params *p)
{
	atomic_store(&s->codec_swapping, true); /* the codec threads finish what they are doing and wait */
	pthread_rwlock_wrlock(&s->codec_rw);
	int rc = open_codec_locked(s, p);
	frameq_clear(s);
	s->flush_to_idr = false;
	pthread_rwlock_unlock(&s->codec_rw);
	atomic_store(&s->codec_swapping, false);
	return rc;
}

static void drain_output(struct session *s, int first_timeout_us);

static void lap(struct session *s, int section)
{
	uint64_t t = net_now_us();
	s->sec_us[section] += t - s->last_lap_us;
	s->last_lap_us = t;
}

/* Which of the display's refresh rates each codec's decoder can really sustain: a vendor refuses an operating rate
 * above what it can reserve in real time (the Tab S9 FE refuses 110 and 120 although its panel runs 120, and that can
 * differ between HEVC and H.264). The result goes to the PC in HELLO as a limit per codec, and the PC picks the codec
 * and the rate together. Every display rate stays in the list; the lowest always counts as held. Throwaway decoders
 * without a surface, like in open_codec. */
static void probe_codec_limits(struct session *s)
{
	if (s->n_rates < 2)
		return; /* nothing to choose between: no limit */
	unsigned lowest = s->rates_mhz[0];
	for (unsigned i = 0; i < s->n_rates; i++)
		if (s->rates_mhz[i] < lowest)
			lowest = s->rates_mhz[i];
	static const int codecs[] = {PROTO_CODEC_HEVC, PROTO_CODEC_H264};
	for (unsigned k = 0; k < sizeof codecs / sizeof codecs[0]; k++) {
		const int c = codecs[k];
		if (!(s->codecs & (1u << c)))
			continue;
		struct proto_stream_params p;
		memset(&p, 0, sizeof p);
		p.width = (uint16_t)s->width;
		p.height = (uint16_t)s->height;
		p.codec = (uint8_t)c;
		unsigned best = lowest;
		for (unsigned i = 0; i < s->n_rates; i++) {
			unsigned hz = (s->rates_mhz[i] + 500) / 1000;
			if (s->rates_mhz[i] > best && try_codec(s, &p, 3, (int)hz, true) == 0)
				best = s->rates_mhz[i];
		}
		s->codec_max_mhz[c] = best;
		LOGI("%s decoder holds up to %u Hz of the display's rates", codec_label(c), (best + 500) / 1000);
	}
}

/* vrecv's decode callback: copy the access unit into a free codec input buffer. Non-zero means the decoder could not
 * take it, which makes the receiver ask for an IDR. */
/* Complete frames wait in a small queue for the decoder thread. */
static void frameq_clear(struct session *s)
{
	pthread_mutex_lock(&s->fq_mu);
	while (s->fq_count) {
		free(s->fq[s->fq_head].data);
		s->fq[s->fq_head].data = NULL;
		s->fq_head = (s->fq_head + 1) % FQ_SLOTS;
		s->fq_count--;
	}
	pthread_mutex_unlock(&s->fq_mu);
}

/* vrecv's decode callback, on the session thread: copy the complete frame into the queue for the decoder thread and
 * return at once. It must never wait. The thread that calls it also receives packets and sends the feedback, and every
 * call into the codec is IPC that costs milliseconds (about 5 ms a frame right after the tablet has been idle, 36
 * frames of it in one pass held the thread for 180 ms, and the frames behind it timed out). VRECV_DECODE_BUSY when the
 * queue is full: the receiver keeps the frame and offers it again. */
static int decode_cb(const struct vrecv_frame *f, void *user)
{
	struct session *s = user;
	if (!s->codec || atomic_load(&s->decoder_failed))
		return -1;
	if (f->frame_id != s->last_offered_id ||
	    !s->last_arrival_us) { /* a frame offered again because the queue was full is not a new arrival */
		s->last_offered_id = f->frame_id;
		uint64_t t = net_now_us();
		if (s->last_arrival_us && s->n_arrivals < 1024) {
			uint64_t d = t - s->last_arrival_us;
			s->arrivals_us[s->n_arrivals++] = (uint32_t)(d > 4000000 ? 4000000 : d);
		}
		s->last_arrival_us = t;
		if (atomic_load(&s->have_offset) && s->n_bd < 1024 && f->first_send_us) {
			int64_t off = atomic_load(&s->offset_us);
			int32_t pc = (int32_t)((uint32_t)f->first_send_us - (uint32_t)f->capture_us);
			int32_t tr = (int32_t)((uint32_t)(f->first_seen_us + (uint64_t)off) - f->first_send_us);
			int32_t as = (int32_t)(f->complete_us - f->first_seen_us);
			unsigned k = s->n_bd++;
			s->bd_pc_us[k] = pc < 0 ? 0 : pc > 4000000 ? 4000000 : (uint32_t)pc;
			s->bd_transit_us[k] = tr < 0 ? 0 : tr > 4000000 ? 4000000 : (uint32_t)tr;
			s->bd_assemble_us[k] = as < 0 ? 0 : as > 4000000 ? 4000000 : (uint32_t)as;
		}
	}
	if (__atomic_load_n(&s->fq_count, __ATOMIC_RELAXED) >= FQ_SLOTS) {
		s->input_busy++;
		return VRECV_DECODE_BUSY;
	}
	uint8_t *copy = malloc(f->size ? f->size : 1);
	if (!copy)
		return -1;
	memcpy(copy, f->data, f->size);
	pthread_mutex_lock(&s->fq_mu);
	if (s->fq_count >= FQ_SLOTS) {
		pthread_mutex_unlock(&s->fq_mu);
		free(copy);
		s->input_busy++;
		return VRECV_DECODE_BUSY;
	}
	struct qframe *q = &s->fq[(s->fq_head + s->fq_count) % FQ_SLOTS];
	q->data = copy;
	q->size = f->size;
	q->capture_us = f->capture_us;
	q->idr = f->ref_frame_id == PROTO_NO_REF;
	s->fq_count++;
	pthread_cond_signal(&s->fq_cv);
	pthread_mutex_unlock(&s->fq_mu);
	return 0;
}

/* Presents decoded pictures on a regular grid of display times. A picture that is ready is not shown "now" (the display
 * then takes it at whatever refresh comes next, and a second picture ready in the same moment replaces it): each gets
 * the next free slot, one frame interval after the previous, and SurfaceFlinger shows it at the vsync at or after that
 * time. Only when the backlog is more than one frame deep (the decoder was stalled and caught up) are the oldest
 * pictures dropped. */
static uint64_t mono_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

/* Takes the pictures the codec has finished and presents them. The first call waits up to `first_timeout_us` for one.
 */
static void drain_output(struct session *s, int first_timeout_us)
{
	if (!s->codec)
		return;
	AMediaCodecBufferInfo info;
	uint64_t drain_now_us = net_now_us(), since_drain_us = s->last_drain_us ? drain_now_us - s->last_drain_us : 0;
	s->last_drain_us = drain_now_us;
	for (int guard = 0; guard < 16; guard++) {
		ssize_t idx =
			CALL(2, AMediaCodec_dequeueOutputBuffer(s->codec, &info, guard == 0 ? first_timeout_us : 0));
		if (idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED || idx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED)
			continue;
		if (idx == AMEDIACODEC_INFO_TRY_AGAIN_LATER)
			break;
		if (idx < 0) {
			LOGE("decoder output error %zd", idx);
			atomic_store(&s->decoder_failed, true);
			break;
		}
		for (unsigned k = 0; k < 64; k++) /* when did this picture go in? */
			if (s->in_pts[k] == (uint64_t)info.presentationTimeUs && s->in_time_us[k]) {
				uint32_t took = (uint32_t)(net_now_us() - s->in_time_us[k]);
				if (s->n_dec < 1024)
					s->dec_us[s->n_dec++] = took;
				unsigned prev = atomic_load(&s->dec_recent_us);
				while (took > prev && !atomic_compare_exchange_weak(&s->dec_recent_us, &prev, took)) {
				}
				s->outputs++;
				if (took > 60000 &&
				    s->slow_logged <
					    60) { /* which is slow: the decoder, or whoever collects its pictures? */
					s->slow_logged++;
					LOGI("SLOW decode %.1f ms, previous drain %.1f ms ago, %llu frames in flight",
					     took / 1000.0, since_drain_us / 1000.0,
					     (unsigned long long)(s->decoded - s->outputs));
				}
				s->in_time_us[k] = 0;
				break;
			}
		uint64_t now = mono_ns(), step = s->frame_ns ? s->frame_ns : 16666667;
		jitter_note(&s->jit, now, step);
		uint64_t slot = s->next_slot_ns > now ? s->next_slot_ns : now;
		if (slot >
		    now + jitter_budget_ns(&s->jit,
					   step)) { /* behind by more than the jitter budget (a time, not a frame
					   count): skip this picture so the grid catches up (latency over smoothness) */
			CALL(3, AMediaCodec_releaseOutputBuffer(s->codec, (size_t)idx, false));
			s->dropped_in_drain++;
			continue;
		}
		CALL(3, AMediaCodec_releaseOutputBufferAtTime(s->codec, (size_t)idx, (int64_t)slot));
		if (atomic_load(&s->have_offset) && s->n_lat < 1024) {
			int64_t off = atomic_load(&s->offset_us), cap = info.presentationTimeUs;
			int64_t ready = (int64_t)net_now_us() + off - cap, vsync = (int64_t)(slot / 1000) + off - cap;
			if (ready > 0 && ready < 5000000 && vsync > 0) {
				s->lat_ready_us[s->n_lat] = (uint32_t)ready;
				s->lat_present_us[s->n_lat++] = (uint32_t)vsync;
			}
		}
		s->next_slot_ns = slot + step;
		s->rendered++;
		uint64_t t = slot / 1000;
		if (s->last_render_us) {
			uint64_t d = t - s->last_render_us;
			if (s->n_intervals < 1024)
				s->intervals_us[s->n_intervals++] = (uint32_t)(d > 4000000 ? 4000000 : d);
			if (d > 25000)
				s->over25++;
			if (d > 40000)
				s->over40++;
			if (d > 70000)
				s->over70++;
		}
		s->last_render_us = t;
	}
}

/* Gives one frame to the codec (codec_rw held shared, feeder thread). 0 when it went in; -1 when the codec would not
 * take it (the caller asks the PC for a keyframe). */
static int feed_frame(struct session *s, const struct qframe *q)
{
	if (!s->codec || atomic_load(&s->decoder_failed))
		return -1;
	/* A hardware decoder has only a few input buffers, and the first frames after start() find it still warming up:
	 * wait for one, showing finished pictures meanwhile (which is what frees buffers), but not for ever. This
	 * thread may wait: nothing else needs it. */
	uint64_t give_up_us = net_now_us() + (s->decoded < 8 ? 500000 : 100000);
	ssize_t idx = CALL(0, AMediaCodec_dequeueInputBuffer(s->codec, 0));
	while (idx < 0 && net_now_us() < give_up_us) /* the output thread frees buffers by presenting pictures */
		idx = CALL(0, AMediaCodec_dequeueInputBuffer(s->codec, 2000));
	if (idx < 0) {
		s->input_refused++;
		return -1;
	}
	size_t cap = 0;
	uint8_t *buf = AMediaCodec_getInputBuffer(s->codec, (size_t)idx, &cap);
	if (!buf || cap < q->size) {
		AMediaCodec_queueInputBuffer(s->codec, (size_t)idx, 0, 0, 0, 0);
		return -1;
	}
	CALL(4, memcpy(buf, q->data, q->size));
	if (CALL(1, AMediaCodec_queueInputBuffer(s->codec, (size_t)idx, 0, q->size, q->capture_us, 0)) != AMEDIA_OK)
		return -1;
	{ /* read by the output thread: the time goes last, and is zero while the entry is being written */
		unsigned k = s->decoded % 64;
		__atomic_store_n(&s->in_time_us[k], 0, __ATOMIC_RELEASE);
		s->in_pts[k] = q->capture_us;
		__atomic_store_n(&s->in_time_us[k], net_now_us(), __ATOMIC_RELEASE);
	}
	__atomic_add_fetch(&s->decoded, 1, __ATOMIC_RELAXED);
	return 0;
}

/* Waits while a reconfiguration is rebuilding the codec, then takes the shared lock. */
static void codec_enter(struct session *s)
{
	while (atomic_load(&s->codec_swapping) && !atomic_load(&s->dec_stop))
		usleep(500);
	pthread_rwlock_rdlock(&s->codec_rw);
}

/* One of the two threads that talk to the codec: takes frames from the queue and feeds them. (The other presents the
 * pictures.) Each codec call is IPC that costs 0.6 to 3 ms, about 6 ms a frame in all, which is over half of one thread
 * at 90 pictures a second and more than all of it in a burst; on two threads the input side and the output side
 * overlap. The session thread receives, repairs and acknowledges, and never waits for the codec. */
static void *feeder_thread(void *arg)
{
	struct session *s = arg;
	void *perf_session = NULL, *perf_report = NULL;
	boost_thread(&perf_session, &perf_report);
	uint64_t last_report = net_now_us();
	while (!atomic_load(&s->dec_stop)) {
		struct qframe q = {0};
		bool have = false;
		pthread_mutex_lock(&s->fq_mu);
		if (!s->fq_count && !atomic_load(&s->dec_stop)) {
			struct timespec ts;
			clock_gettime(CLOCK_REALTIME, &ts);
			ts.tv_nsec += 5000000;
			if (ts.tv_nsec >= 1000000000) {
				ts.tv_sec++;
				ts.tv_nsec -= 1000000000;
			}
			pthread_cond_timedwait(&s->fq_cv, &s->fq_mu, &ts);
		}
		if (s->fq_count) {
			if (s->fq_count > s->fq_max_depth)
				s->fq_max_depth = s->fq_count;
			q = s->fq[s->fq_head];
			s->fq[s->fq_head].data = NULL;
			s->fq_head = (s->fq_head + 1) % FQ_SLOTS;
			s->fq_count--;
			have = true;
		}
		pthread_mutex_unlock(&s->fq_mu);
		if (have) {
			uint64_t t0 = net_now_us();
			codec_enter(s);
			if (!(s->flush_to_idr && !q.idr)) { /* after a failure, frames that predict from lost ones are
							       dropped until a keyframe */
				s->flush_to_idr = false;
				int rc = feed_frame(s, &q);
				if (rc != 0) {
					s->flush_to_idr = true;
					atomic_store(&s->feed_error, true);
				}
			}
			pthread_rwlock_unlock(&s->codec_rw);
			uint64_t w = net_now_us() - t0;
			if (w > s->feed_max_us)
				s->feed_max_us = w;
			if (perf_session && perf_report && w > 1000)
				((perf_report_fn)perf_report)(perf_session, (int64_t)w * 1000);
		}
		free(q.data);
		uint64_t now = net_now_us();
		if (now - last_report >= 5000000) {
			last_report = now;
			report_feeder(s);
		}
	}
	frameq_clear(s);
	if (perf_session) {
		void (*close_fn)(void *) = (void (*)(void *))dlsym(RTLD_DEFAULT, "APerformanceHint_closeSession");
		if (close_fn)
			close_fn(perf_session);
	}
	return NULL;
}

/* The other codec thread: takes the finished pictures out of the codec and presents them, waiting up to 3 ms for the
 * next one instead of polling. It owns the presentation statistics. */
static void *output_thread(void *arg)
{
	struct session *s = arg;
	void *perf_session = NULL, *perf_report = NULL;
	boost_thread(&perf_session, &perf_report);
	uint64_t last_report = net_now_us();
	while (!atomic_load(&s->dec_stop)) {
		uint64_t t0 = net_now_us();
		codec_enter(s);
		drain_output(s, 3000);
		pthread_rwlock_unlock(&s->codec_rw);
		uint64_t w = net_now_us() - t0;
		if (w > s->out_iter_max_us)
			s->out_iter_max_us = w;
		if (perf_session && perf_report && w > 4000) /* a pass that waited for a picture is not work */
			((perf_report_fn)perf_report)(perf_session, (int64_t)w * 1000);
		if (t0 - last_report >= 5000000) {
			last_report = t0;
			report_decoder(s);
		}
	}
	if (perf_session) {
		void (*close_fn)(void *) = (void (*)(void *))dlsym(RTLD_DEFAULT, "APerformanceHint_closeSession");
		if (close_fn)
			close_fn(perf_session);
	}
	return NULL;
}

static int send_hello(struct session *s, struct net_ctl *ctl, uint16_t type)
{
	struct proto_hello h;
	memset(&h, 0, sizeof h);
	h.proto_min = h.proto_max = PROTO_VERSION;
	snprintf(h.device_name, sizeof h.device_name, "%s", s->name);
	h.device_caps = s->device_caps;
	h.purpose = (uint8_t)s->purpose;
	h.native_width = (uint16_t)s->width;
	h.native_height = (uint16_t)s->height;
	h.orientation = s->height > s->width ? 1 : 0;
	h.density_dpi = (uint16_t)s->dpi;
	for (unsigned i = 0; i < s->n_rates && i < PROTO_MAX_RATES; i++)
		h.refresh_mhz[h.n_refresh++] = s->rates_mhz[i];
	if (s->codecs & (1u << PROTO_CODEC_HEVC))
		h.codecs[h.n_codecs++] =
			(struct proto_codec_offer){PROTO_CODEC_HEVC, s->codec_max_mhz[PROTO_CODEC_HEVC]};
	if (s->codecs & (1u << PROTO_CODEC_H264))
		h.codecs[h.n_codecs++] =
			(struct proto_codec_offer){PROTO_CODEC_H264, s->codec_max_mhz[PROTO_CODEC_H264]};
	h.max_touch_points = 10;
	h.max_udp_payload = 1472;
	snprintf(h.app_version, sizeof h.app_version, "0.1");
	uint8_t b[512];
	int n = proto_hello_encode(&h, b, sizeof b);
	return n < 0 ? n : net_ctl_send(ctl, type, b, (size_t)n);
}

/* a datagram to the PC: sealed with the session keys, sent on the connected USB socket or to the PC's UDP port */
static ssize_t dsend(struct session *s, int ufd, struct sec_udp *udp, const struct sockaddr_in *to, const uint8_t *buf,
		     size_t n)
{
	uint8_t tmp[2048 + SEC_UDP_OVERHEAD];
	if (n > 2048)
		return -1;
	memcpy(tmp, buf, n);
	int sn = sec_udp_seal(udp, tmp, n, sizeof tmp);
	if (sn < 0)
		return -1;
	if (s->usb_fd >= 0)
		return send(ufd, tmp, (size_t)sn, MSG_DONTWAIT);
	{
		uint64_t t0 = net_now_us();
		ssize_t r = sendto(ufd, tmp, (size_t)sn, 0, (const struct sockaddr *)to, sizeof *to);
		uint64_t d = net_now_us() - t0;
		if (d > s->pass_send_max_us)
			s->pass_send_max_us = d;
		return r;
	}
}

static void send_reject(struct net_ctl *ctl, unsigned reason, const char *text)
{
	struct proto_reject rj = {.reason = (uint16_t)reason};
	snprintf(rj.text, sizeof rj.text, "%s", text);
	uint8_t b[256];
	int n = proto_reject_encode(&rj, b, sizeof b);
	if (n > 0)
		net_ctl_send(ctl, PROTO_CTL_REJECT, b, (size_t)n);
}

/* A PC opened the connection and the handshake is done. It says what it wants (INTENT); this device's user is asked,
 * every time (the app shows the question while the session is in STAGE_ASK_USER and answers with nativeAnswer). Returns
 * 1 to go on with a session (a connection the user accepted), 0 when it is over: a refused or unanswered question, or a
 * pairing, which is finished in here (docs/protocol.md 2.3b). end_kind and the status say how it ended. */
static int responder_consent(struct session *s, struct net_ctl *ctl, const struct hs_peer *pc, bool new_pc,
			     const char *pcs_path)
{
	uint16_t type;
	const uint8_t *payload;
	size_t plen;
	int r = 0;
	for (int i = 0; i < 100 && !atomic_load(&s->stop) && (r = net_ctl_recv(ctl, &type, &payload, &plen, 200)) == 0;
	     i++) {
	}
	if (atomic_load(&s->stop))
		return 0;
	struct proto_intent want;
	if (r != 1 || type != PROTO_CTL_INTENT || proto_intent_decode(payload, plen, &want) != 0) {
		set_status(s, "the PC did not say what it wants");
		atomic_store(&s->end_kind, 2);
		return 0;
	}
	const bool pairing = want.purpose == PROTO_PURPOSE_PAIR;
	snprintf(s->intent_name, sizeof s->intent_name, "%s", want.name[0] ? want.name : pc->name);
	atomic_store(&s->intent_purpose, want.purpose);
	if (!pairing && new_pc) { /* a session needs a pairing first, on this side too */
		send_reject(ctl, 7, "this device is not paired with that PC: pair first");
		set_status(s, "%s tried to connect, but this device is not paired with it", s->intent_name);
		atomic_store(&s->end_kind, 2);
		return 0;
	}
	atomic_store(&s->pair_code, pc->sas);
	atomic_store(&s->decision, 0);
	atomic_store(&s->stage, STAGE_ASK_USER);
	set_status(s, "%s wants to %s", s->intent_name, pairing ? "pair" : "connect");
	for (int i = 0; i < 150 && !atomic_load(&s->stop) && atomic_load(&s->decision) == 0;
	     i++) /* 30 s: the PC waits 40 s for a connection */
		usleep(200000);
	if (atomic_load(&s->stop))
		return 0;
	const int d = atomic_load(&s->decision);
	if (d != 1) { /* refused (2), or nobody answered (0) */
		if (d == 2)
			send_reject(ctl, pairing ? 5 : 8,
				    pairing ? "pairing was refused on the device"
					    : "the connection was refused on the device");
		else
			send_reject(ctl, pairing ? 6 : 9, "nobody answered on the device in time");
		set_status(s, d == 2 ? "you refused %s" : "nobody answered %s in time", s->intent_name);
		atomic_store(&s->end_kind, 2);
		return 0;
	}
	if (!pairing)
		return 1; /* accepted: HELLO follows, and the session goes on as any other */
	net_ctl_send(ctl, PROTO_CTL_ACCEPT, NULL, 0);
	atomic_store(&s->stage, STAGE_PAIRING); /* the code stays on the screen while the PC's user compares it */
	set_status(s, "Pairing: the PC's user confirms the code, which must be %06u", pc->sas);
	for (int i = 0; i < 600 && !atomic_load(&s->stop) && (r = net_ctl_recv(ctl, &type, &payload, &plen, 200)) == 0;
	     i++) {
	}
	if (atomic_load(&s->stop))
		return 0;
	if (r == 1 && type == PROTO_CTL_PAIRED) {
		keystore_add(pcs_path, pc->pub, pc->name);
		set_status(s, "paired with %s", s->intent_name);
		atomic_store(&s->end_kind, 3);
		return 0;
	}
	set_status(s, "the PC did not confirm the pairing");
	atomic_store(&s->end_kind, 2);
	return 0;
}

static void *run(void *arg)
{
	struct session *s = arg;
	boost_thread(&s->perf_session, &s->perf_report);
	int cfd = -1, usb_dgram = -1;
	struct usbmux *mux = NULL;
	if (s->usb_fd >= 0) {
		atomic_store(&s->stage, STAGE_USB_WAIT);
		set_status(s, "connected over USB, waiting for the PC");
		int e = usbmux_start(s->usb_fd, s->usb_fd, USBMUX_LINK_BLOCKING_READ, &mux, &cfd, &usb_dgram);
		if (e) {
			set_status(s, "cannot start the USB link: %s", strerror(-e));
			atomic_store(&s->finished, true);
			return NULL;
		}
		fcntl(usb_dgram, F_SETFL, fcntl(usb_dgram, F_GETFL) | O_NONBLOCK);
	} else if (s->accepted_fd >= 0) { /* a PC opened the connection */
		atomic_store(&s->stage, STAGE_CONNECTING);
		set_status(s, "a PC is connecting");
		cfd = s->accepted_fd;
		net_tune_tcp(cfd);
	} else {
		atomic_store(&s->stage, STAGE_CONNECTING);
		set_status(s, "connecting to %s:%u", s->host, s->port);
		cfd = net_tcp_connect_cancellable(s->host, s->port, 10000, session_stopped,
						  s); // ends at once when the user cancels
		if (cfd < 0) {
			set_status(s, "cannot connect to %s:%u: %s", s->host, s->port, strerror(-cfd));
			atomic_store(&s->finished, true);
			return NULL;
		}
		net_tune_tcp(cfd);
	}
	struct net_ctl ctl;
	net_ctl_init(&ctl, cfd);
	pthread_mutex_lock(&s->ctl_mu);
	s->ctl_fd = cfd;
	pthread_mutex_unlock(&s->ctl_mu);
	struct vrecv *vr = NULL;
	int ufd = -1;
	if (atomic_load(&s->stop))
		goto out; /* stopped before the control socket was registered */

	/* ---- the secure handshake: who is the PC, and does it know us? */
	struct sec_udp udp;
	struct hs_peer pc;
	char pcs_path[640];
	bool new_pc = false;
	{
		struct identity id;
		int created, e = identity_load_or_create(s->identity_dir, &id, &created);
		if (e) {
			set_status(s, "cannot use this device's key: %s", strerror(-e));
			atomic_store(&s->end_kind, 2);
			goto out;
		}
		atomic_store(&s->stage, STAGE_SECURING);
		set_status(s, "securing the connection");
		e = s->accepted_fd >= 0 ? hs_respond(&ctl, &id, s->name, 10000, &pc, &udp)
					: hs_initiate(&ctl, &id, s->name, 10000, &pc, &udp);
		pc_wipe(&id, sizeof id);
		if (e == -EBUSY) { /* the PC is serving another device */
			set_status(s, "the PC is busy with another device");
			atomic_store(&s->end_kind, 2);
			goto out;
		}
		if (e == -EPROTO) {
			set_status(s, "the PC does not use the secure protocol: update pdispd");
			/* Over USB the first bytes after a reconnect can be left over from the previous session (seen
			 * after the app was restarted): the next attempt starts clean, so retry. Over the network a PC
			 * that does not speak the protocol will not start to. */
			atomic_store(&s->end_kind, s->usb_fd >= 0 ? 1 : 2);
			goto out;
		}
		if (e) {
			set_status(s, "the secure handshake failed: %s", strerror(-e));
			goto out;
		}
		snprintf(pcs_path, sizeof pcs_path, "%s/known_pcs", s->identity_dir);
		new_pc = keystore_find(pcs_path, pc.pub, NULL, 0) <= 0;
		char fp[IDENTITY_FINGERPRINT_LEN];
		identity_fingerprint(pc.pub, fp);
		snprintf(s->peer_fp, sizeof s->peer_fp, "%s", fp);
		LOGI("PC '%s' key %s%s, code %06u", pc.name, fp, new_pc ? " (not paired before)" : "", pc.sas);
	}

	if (s->accepted_fd >= 0 && !responder_consent(s, &ctl, &pc, new_pc, pcs_path))
		goto out; /* a PC opened the connection: its question is answered here (a pairing is finished in there)
			   */
	if (s->accepted_fd < 0 && s->purpose == PROTO_PURPOSE_CONNECT &&
	    new_pc) { /* no trust on first use: a session needs a pairing first */
		set_status(s, "this PC is not paired: pair it first");
		atomic_store(&s->end_kind, 4);
		goto out;
	}

	uint16_t type;
	const uint8_t *payload;
	size_t plen;
	probe_codec_limits(s);
	if (send_hello(s, &ctl, PROTO_CTL_HELLO) != 0) {
		set_status(s, "cannot send HELLO");
		goto out;
	}
	atomic_store(&s->stage, STAGE_MONITOR);
	set_status(s, "waiting for the PC to create the monitor (%ux%u)", s->width, s->height);
	int r = 0;
	while (!atomic_load(&s->stop) && (r = net_ctl_recv(&ctl, &type, &payload, &plen, 200)) == 0) {
	}
	if (atomic_load(&s->stop))
		goto out;
	if (r == 1 && type == PROTO_CTL_PAIRING_REQUIRED) { /* the PC asks its user to approve this device: show the
							       code to compare */
		atomic_store(&s->pair_code, pc.sas);
		atomic_store(&s->stage, STAGE_PAIRING);
		set_status(s, "Pairing: approve this device on the PC. The code there must be %06u", pc.sas);
		for (int i = 0;
		     i < 600 && !atomic_load(&s->stop) && (r = net_ctl_recv(&ctl, &type, &payload, &plen, 200)) == 0;
		     i++) {
		}
		if (atomic_load(&s->stop))
			goto out;
	}
	if (r == 1 && type == PROTO_CTL_CONNECT_PENDING) { /* the PC asks its user to accept this connection */
		atomic_store(&s->stage, STAGE_ACCEPT);
		set_status(s, "Waiting for the PC's user to accept this connection");
		for (int i = 0;
		     i < 250 && !atomic_load(&s->stop) && (r = net_ctl_recv(&ctl, &type, &payload, &plen, 200)) == 0;
		     i++) {
		}
		if (atomic_load(&s->stop))
			goto out;
	}
	if (r == 1 &&
	    type == PROTO_CTL_PAIRED) { /* the pairing step is done: the PC stored our key, and we store its key */
		if (s->purpose == PROTO_PURPOSE_PAIR) {
			keystore_add(pcs_path, pc.pub, pc.name);
			set_status(s, "paired with %s", pc.name);
			atomic_store(&s->end_kind, 3);
		} else {
			set_status(s, "unexpected answer from the PC");
		}
		goto out;
	}
	if (r != 1) {
		set_status(s, r == 0 ? "the PC did not answer in time" : "the PC closed the connection");
		goto out;
	}
	if (type == PROTO_CTL_REJECT) {
		struct proto_reject rj;
		bool decoded = proto_reject_decode(payload, plen, &rj) == 0;
		if (decoded &&
		    rj.reason == 7) { /* the PC does not know us (it forgot this device): our pairing is stale */
			char fp[IDENTITY_FINGERPRINT_LEN];
			identity_fingerprint(pc.pub, fp);
			keystore_remove(pcs_path, fp);
			set_status(s, "the PC does not know this device: pair it first");
			atomic_store(&s->end_kind, 4);
			goto out;
		}
		if (decoded)
			set_status(s, "the PC refused: %s", rj.text);
		else
			set_status(s, "the PC refused the connection");
		atomic_store(&s->end_kind, 2);
		goto out;
	}
	struct proto_setup su;
	if (type != PROTO_CTL_SETUP || proto_setup_decode(payload, plen, &su) != 0) {
		set_status(s, "bad SETUP from the PC");
		goto out;
	}
	if (su.params.codec >= 32 || !(s->codecs & (1u << su.params.codec))) {
		set_status(s, "the PC chose a video codec this device did not offer");
		atomic_store(&s->end_kind, 2);
		goto out;
	}
	LOGI("the PC chose %s", codec_label(su.params.codec));
	if (open_codec(s, &su.params) != 0) {
		set_status(s, "this device cannot decode the %s stream", codec_label(su.params.codec));
		atomic_store(&s->end_kind, 2);
		goto out;
	}

	struct vrecv_config rc = {.session_id = su.session_id, .shard_size = su.params.shard_size};
	struct vrecv_callbacks rcb = {.decode = decode_cb, .user = s};
	vr = vrecv_create(&rc, &rcb);
	atomic_store(&s->dec_stop, false);
	if (pthread_create(&s->dec_thread, NULL, feeder_thread, s) != 0) {
		set_status(s, "cannot start the decoder thread");
		goto out;
	}
	s->dec_thread_started = true;
	if (pthread_create(&s->out_thread, NULL, output_thread, s) != 0) {
		set_status(s, "cannot start the decoder thread");
		goto out;
	}
	s->out_thread_started = true;
	ufd = s->usb_fd >= 0 ? usb_dgram : net_udp_bind(0);
	if (s->usb_fd < 0)
		net_tune_udp(ufd);
	if (s->usb_fd < 0) {
		int on = 1;
		setsockopt(ufd, SOL_SOCKET, SO_TIMESTAMPNS, &on,
			   sizeof on); /* kernel receive times, to tell a busy app from a late network */
	}
	{ /* keyframes arrive as bursts of 100+ packets: the default receive buffer overflows */
		int rcvbuf = 4 << 20;
		setsockopt(ufd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);
		socklen_t ol = sizeof rcvbuf;
		getsockopt(ufd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, &ol);
		LOGI("UDP receive buffer %d bytes", rcvbuf);
	}
	struct sockaddr_in to;
	memset(&to, 0, sizeof to);
	if (s->usb_fd < 0) {
		/* The peer of the control connection is where the video's datagrams go. A connection this device
		 * accepted (a PC that found it on the network) comes in on Java's dual-stack socket, so its peer is an
		 * IPv4-mapped IPv6 address: reading it into a sockaddr_in left the address as garbage and the first
		 * datagram never reached the PC. Read it as whatever family it is. */
		struct sockaddr_storage ps;
		socklen_t pl = sizeof ps;
		memset(&ps, 0, sizeof ps);
		if (getpeername(cfd, (struct sockaddr *)&ps, &pl) == 0) {
			to.sin_family = AF_INET;
			if (ps.ss_family == AF_INET6) /* ::ffff:a.b.c.d: the four bytes at the end */
				memcpy(&to.sin_addr, &((struct sockaddr_in6 *)&ps)->sin6_addr.s6_addr[12], 4);
			else
				to.sin_addr = ((struct sockaddr_in *)&ps)->sin_addr;
		}
		to.sin_port = htons(su.udp_port);
	}
#define DSEND(buf, n) dsend(s, ufd, &udp, &to, (buf), (n))
	uint8_t hb[PROTO_PKT_HDR_SIZE], pkt[2048];
	/* all our datagrams come from one sequence space: it is the AEAD nonce, two counters would reuse nonces */
	int hn = vrecv_make_packet(vr, PROTO_PKT_HELLO_UDP, NULL, 0, hb, sizeof hb);
	if (hn > 0)
		DSEND(hb, (size_t)hn);
	net_ctl_send(&ctl, PROTO_CTL_READY, NULL, 0);

	uint64_t t0 = net_now_us(), next_fb = t0 + 10000, next_hello = t0 + 100000, next_ping = t0 + 1000000,
		 last_stat = t0;
	unsigned dec_report_us = 0;
	uint64_t last_rx = t0, last_rendered = 0, last_pong = t0, last_cadence = t0, next_time = 0, last_given_up = 0;
	timesync_init(&s->ts);
	bool streaming = false;
	unsigned width = su.params.width, height = su.params.height;
	atomic_store(&s->stage, STAGE_VIDEO);
	set_status(s, "connected, waiting for video");
	while (!atomic_load(&s->stop)) {
		struct pollfd p[2] = {{.fd = ufd, .events = POLLIN}, {.fd = cfd, .events = POLLIN}};
		poll(p, 2, 2);
		uint64_t now = net_now_us();
		s->last_lap_us = now;
		for (;;) {
			struct iovec iov = {pkt, sizeof pkt};
			union {
				char buf[CMSG_SPACE(sizeof(struct timespec))];
				struct cmsghdr align;
			} ctl_buf;
			struct msghdr mh = {.msg_iov = &iov,
					    .msg_iovlen = 1,
					    .msg_control = ctl_buf.buf,
					    .msg_controllen = sizeof ctl_buf.buf};
			ssize_t got = recvmsg(ufd, &mh, 0);
			if (got < 0)
				break;
			for (struct cmsghdr *cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm))
				if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SO_TIMESTAMPNS &&
				    s->n_sockwait < 2048) {
					struct timespec kt, rt;
					memcpy(&kt, CMSG_DATA(cm), sizeof kt);
					clock_gettime(CLOCK_REALTIME, &rt);
					int64_t w = ((int64_t)rt.tv_sec - kt.tv_sec) * 1000000 +
						    (rt.tv_nsec - kt.tv_nsec) / 1000;
					s->sockwait_us[s->n_sockwait++] = (uint32_t)(w < 0	   ? 0
										     : w > 4000000 ? 4000000
												   : w);
				}
			{ /* only authenticated, fresh datagrams reach the protocol code */
				int o = sec_udp_open(&udp, pkt, (size_t)got);
				if (o < 0)
					continue;
				got = o;
			}
			last_rx = now;
			streaming = true;
			struct proto_pkt_hdr ph;
			if (got >= PROTO_PKT_HDR_SIZE + 24 && proto_pkt_hdr_read(pkt, (size_t)got, &ph) == 0 &&
			    ph.type == PROTO_PKT_TIME_RESP) {
				struct proto_time_resp tr;
				uint64_t t4 = net_now_us();
				if (proto_time_resp_decode(pkt + PROTO_PKT_HDR_SIZE, (size_t)got - PROTO_PKT_HDR_SIZE,
							   &tr) == 0) {
					timesync_add(&s->ts, tr.t1, tr.t2, tr.t3, t4);
					int64_t off, rtt;
					if (timesync_estimate(&s->ts, &off, &rtt)) {
						atomic_store(&s->offset_us, off);
						atomic_store(&s->have_offset, true);
						s->sync_rtt_us = rtt;
					}
					s->time_resp++;
				}
			}
			if (got >= PROTO_PKT_HDR_SIZE + 4 && proto_pkt_hdr_read(pkt, (size_t)got, &ph) == 0 &&
			    ph.type == PROTO_PKT_INPUT_ACK) {
				uint32_t acked;
				if (proto_u32_decode(pkt + PROTO_PKT_HDR_SIZE, (size_t)got - PROTO_PKT_HDR_SIZE,
						     &acked) == 0) {
					pthread_mutex_lock(&s->in_mu);
					input_tx_ack(&s->in_tx, acked);
					if (acked > s->touch_acked)
						s->touch_acked = acked;
					pthread_mutex_unlock(&s->in_mu);
				}
				/* the PC numbers every datagram it sends, acknowledgements included: leaving this one
				 * out of the receiver's accounting would read as a lost packet, so every touch or pen
				 * stroke would look like packet loss and the PC would cut the bitrate */
				vrecv_on_packet(vr, pkt, (size_t)got, now);
				continue;
			}
			vrecv_on_packet(vr, pkt, (size_t)got, now);
		}
		lap(s, 0);
		if (p[1].revents & (POLLIN | POLLHUP)) {
			for (;;) {
				r = net_ctl_recv(&ctl, &type, &payload, &plen, 0);
				if (r == 0)
					break;
				if (r < 0) {
					set_status(s, "the PC closed the connection");
					goto out;
				}
				if (type ==
				    PROTO_CTL_FORGET) { /* the PC removed this device: forget the PC too, and end */
					keystore_remove(pcs_path, s->peer_fp);
					set_status(s, "the PC forgot this device");
					atomic_store(&s->end_kind, 4);
					goto out;
				}
				if (type ==
				    PROTO_CTL_CLOSE) { /* the PC says why: the reason decides whether to try again */
					struct proto_close cl;
					int secs = proto_close_decode(payload, plen, &cl) == 0
							   ? proto_close_retry_secs(cl.reason)
							   : PROTO_RETRY_AS_LOST;
					atomic_store(&s->retry_secs, secs);
					if (secs == 0) {
						set_status(s, "the PC ended the session");
						atomic_store(&s->end_kind, 2); /* on purpose: do not retry */
					} else {
						set_status(s, "the PC went away");
					}
					goto out;
				}
				if (type == PROTO_CTL_PING)
					net_ctl_send(&ctl, PROTO_CTL_PONG, payload, plen);
				else if (type == PROTO_CTL_PONG)
					last_pong = now;
				else if (type == PROTO_CTL_BRIGHTNESS) {
					if (plen == 1 && payload[0] <= 100)
						atomic_store(&s->brightness, payload[0]);
				} else if (type == PROTO_CTL_RECONFIGURE) {
					struct proto_stream_params np;
					if (proto_stream_params_decode(payload, plen, &np) != 0 ||
					    open_codec(s, &np) != 0) {
						set_status(s, "cannot follow the PC's display change");
						goto out;
					}
					vrecv_destroy(vr);
					struct vrecv_config nrc = {.session_id = su.session_id,
								   .shard_size = np.shard_size};
					vr = vrecv_create(&nrc, &rcb);
					vrecv_set_epoch(vr, np.epoch);
					sec_udp_set_epoch(&udp,
							  np.epoch); /* sequence numbers restart: new datagram keys */
					width = np.width;
					height = np.height;
					net_ctl_send(&ctl, PROTO_CTL_RECONFIGURE_ACK, NULL, 0);
				}
			}
		}
		if (atomic_exchange(&s->decoder_failed, false)) {
			/* the codec broke (not just a refused frame): rebuild it and ask for a keyframe */
			struct proto_stream_params cur = su.params;
			cur.width = (uint16_t)width;
			cur.height = (uint16_t)height;
			if (open_codec(s, &cur) != 0) {
				set_status(s, "the decoder failed");
				goto out;
			}
			vrecv_decoder_error(vr);
		}
		if (atomic_exchange(&s->feed_error, false))
			vrecv_decoder_error(vr); /* the decoder thread could not feed a frame: ask for a keyframe */
		lap(s, 1);
		{ /* the UI thread reported a rotation: tell the PC, which answers with RECONFIGURE */
			unsigned pw = atomic_exchange(&s->pending_w, 0), ph2 = atomic_exchange(&s->pending_h, 0);
			if (pw && ph2 && (pw != s->width || ph2 != s->height)) {
				s->width = pw;
				s->height = ph2;
				if (send_hello(s, &ctl, PROTO_CTL_DISPLAY_CHANGED) == 0)
					set_status(s, "display changed to %ux%u, waiting for the PC", pw, ph2);
			}
		}
		lap(s, 2);
		vrecv_tick(vr, now);
		{ /* when does the receiver give up on frames? (startup bursts versus steady state) */
			const struct vrecv_stats *gs = vrecv_stats(vr);
			if (gs->frames_given_up != last_given_up) {
				LOGI("GIVEUP total=%llu (+%llu) at %.2f s into the stream, decoded %llu, refused %llu",
				     (unsigned long long)gs->frames_given_up,
				     (unsigned long long)(gs->frames_given_up - last_given_up), (now - t0) / 1e6,
				     (unsigned long long)s->decoded, (unsigned long long)s->input_refused);
				last_given_up = gs->frames_given_up;
			}
		}
		lap(s, 3);
		if (!streaming && now >= next_hello) { /* until video arrives keep telling the PC where we are */
			next_hello = now + 100000;
			hn = vrecv_make_packet(vr, PROTO_PKT_HELLO_UDP, NULL, 0, hb, sizeof hb);
			if (hn > 0)
				DSEND(hb, (size_t)hn);
		}
		if (streaming && now >= next_time) { /* ask for the PC's clock: every 100 ms at first to settle, then
							once a second */
			next_time = now + (s->time_resp < 5 ? 100000 : 1000000);
			uint8_t tb[8], tp[PROTO_PKT_HDR_SIZE + 8];
			if (proto_time_req_encode(net_now_us(), tb, sizeof tb) == 8) {
				int tn = vrecv_make_packet(vr, PROTO_PKT_TIME_REQ, tb, 8, tp, sizeof tp);
				if (tn > 0)
					DSEND(tp, (size_t)tn);
			}
		}
		{ /* the phone's touches: new events at once, unacknowledged ones again every 12 ms */
			uint8_t ib[PROTO_MAX_INPUT_EVENTS * 24 + 16], ip[sizeof ib + PROTO_PKT_HDR_SIZE];
			pthread_mutex_lock(&s->in_mu);
			int in_n = input_tx_build(&s->in_tx, now, 12000, ib, sizeof ib);
			pthread_mutex_unlock(&s->in_mu);
			if (in_n > 0) {
				int pn = vrecv_make_packet(vr, PROTO_PKT_INPUT, ib, (size_t)in_n, ip, sizeof ip);
				if (pn > 0)
					DSEND(ip, (size_t)pn);
			}
		}
		lap(s, 4);
		if (now >= next_fb) {
			next_fb = now + 10000;
			{ /* the slowest decode of the last ~100 ms: the newest slow one counts fully, older ones fade
			     out */
				unsigned recent = atomic_exchange(&s->dec_recent_us, 0);
				dec_report_us = recent > dec_report_us * 9 / 10 ? recent : dec_report_us * 9 / 10;
				vrecv_set_decode_x10(vr, dec_report_us / 100);
				vrecv_set_presented(vr, (uint32_t)__atomic_load_n(&s->rendered, __ATOMIC_RELAXED),
						    (uint32_t)__atomic_load_n(&s->dropped_in_drain, __ATOMIC_RELAXED));
			}
			int fn = vrecv_feedback_packet(vr, now, pkt, sizeof pkt);
			if (fn > 0)
				DSEND(pkt, (size_t)fn);
		}
		lap(s, 5);
		if (now >= next_ping) {
			next_ping = now + 1000000;
			uint8_t tb[8];
			if (proto_token_encode(now, tb, sizeof tb) == 8)
				net_ctl_send(&ctl, PROTO_CTL_PING, tb, 8);
		}
		if (now - last_pong > 8000000 && streaming) {
			set_status(s, "lost contact with the PC");
			goto out;
		}
		if (streaming && now - last_rx > 5000000) {
			set_status(s, "no data from the PC for 5 s");
			goto out;
		}
		if (now - last_stat >= 500000) {
			double secs = (now - last_stat) / 1e6;
			const struct vrecv_stats *st = vrecv_stats(vr);
			set_status(
				s,
				"%ux%u  %.0f fps  decoded %llu  lost frames %llu  IDR requests %llu  touches %llu/%llu",
				width, height, (s->rendered - last_rendered) / secs,
				(unsigned long long)st->frames_decoded, (unsigned long long)st->frames_given_up,
				(unsigned long long)st->idr_decoded, (unsigned long long)s->touch_pushed,
				(unsigned long long)s->touch_acked);
			atomic_store(&s->stage, STAGE_STREAMING);
			atomic_store(&s->info[0], width);
			atomic_store(&s->info[1], height);
			atomic_store(&s->info[2], (unsigned)((s->rendered - last_rendered) / secs * 10.0 + 0.5));
			atomic_store(&s->info[3], (unsigned)st->frames_decoded);
			atomic_store(&s->info[4], (unsigned)st->frames_given_up);
			atomic_store(&s->info[5], (unsigned)st->idr_decoded);
			atomic_store(&s->info[6], (unsigned)s->touch_pushed);
			atomic_store(&s->info[7], (unsigned)s->touch_acked);
			last_stat = now;
			last_rendered = s->rendered;
			if (now - last_cadence >= 5000000) {
				last_cadence = now;
				report_receive(s);
			}
		}
		{ /* how long this pass took, apart from the wait in poll */
			lap(s, 6);
			uint64_t w = net_now_us() - now;
			if (s->perf_session && w > 1000) /* the actual duration of the passes that did work: the
							    scheduler sizes its boost from it */
				((perf_report_fn)s->perf_report)(s->perf_session, (int64_t)w * 1000);
			s->loops++;
			if (w > s->work_max_us) {
				s->work_max_us = w;
			}
			memset(s->sec_us, 0, sizeof s->sec_us);
			s->pass_send_max_us = 0;
			if (w > 20000)
				s->work_over20++;
			if (w > 50000)
				s->work_over50++;
		}
	}
	/* tell the PC we are leaving */
	if (atomic_load(&s->forget_on_exit))
		net_ctl_send(&ctl, PROTO_CTL_FORGET, NULL,
			     0); /* the user forgot this PC: it should forget this device too */
	{
		struct proto_close cl;
		memset(&cl, 0, sizeof cl);
		cl.reason = (uint16_t)atomic_load(&s->close_reason);
		uint8_t cb[64];
		int cn = proto_close_encode(&cl, cb, sizeof cb);
		if (cn > 0)
			net_ctl_send(&ctl, PROTO_CTL_CLOSE, cb, (size_t)cn);
	}
out:
	if (atomic_load(&s->stop))
		atomic_store(&s->end_kind, 0); /* we asked for it: the app decides what happens next */
	if (s->dec_thread_started) {	       /* the decoder thread uses the codec: it ends first */
		atomic_store(&s->dec_stop, true);
		pthread_mutex_lock(&s->fq_mu);
		pthread_cond_broadcast(&s->fq_cv);
		pthread_mutex_unlock(&s->fq_mu);
		pthread_join(s->dec_thread, NULL);
		s->dec_thread_started = false;
	}
	if (s->out_thread_started) {
		atomic_store(&s->dec_stop, true);
		pthread_join(s->out_thread, NULL);
		s->out_thread_started = false;
	}
	close_codec(s);
	if (s->perf_session) {
		void (*close_fn)(void *) = (void (*)(void *))dlsym(RTLD_DEFAULT, "APerformanceHint_closeSession");
		if (close_fn)
			close_fn(s->perf_session);
		s->perf_session = NULL;
	}
	if (vr)
		vrecv_destroy(vr);
	if (ufd >= 0)
		close(ufd);
	pthread_mutex_lock(&s->ctl_mu);
	s->ctl_fd = -1;
	pthread_mutex_unlock(&s->ctl_mu);
	net_ctl_close(&ctl);
	if (mux)
		usbmux_stop(mux);
	/* The accessory descriptor is ours to close. While it stays open Android treats the accessory as in use and
	 * ignores the PC's next request to switch to it, so a cable pulled and replugged never reconnects. A reader
	 * still blocked on it (usbmux detached it) holds its own reference to the file and ends when the link does; the
	 * thread never reads again after stop, so the number is not reused under it. */
	if (s->usb_fd >= 0) {
		close(s->usb_fd);
		s->usb_fd = -1;
	}
	atomic_store(&s->finished, true);
	return NULL;
}

static jlong start_common(JNIEnv *env, jstring host, jint port, jint usb_fd, jobject surface, jint width, jint height,
			  jint dpi, jintArray rates, jstring name, jstring identity_dir, jint caps, jint codecs,
			  jint purpose, jint accepted_fd)
{
	struct session *s = calloc(1, sizeof *s);
	if (!s)
		return 0;
	s->usb_fd = usb_fd;
	s->purpose = purpose == PROTO_PURPOSE_PAIR ? PROTO_PURPOSE_PAIR : PROTO_PURPOSE_CONNECT;
	s->accepted_fd = accepted_fd;
	atomic_store(&s->intent_purpose, -1);
	atomic_store(&s->brightness, -1);
	s->ctl_fd = -1;
	pthread_mutex_init(&s->ctl_mu, NULL);
	pthread_mutex_init(&s->status_mu, NULL);
	pthread_rwlock_init(&s->codec_rw, NULL);
	pthread_mutex_init(&s->fq_mu, NULL);
	pthread_cond_init(&s->fq_cv, NULL);
	pthread_mutex_init(&s->in_mu, NULL);
	atomic_store(&s->end_kind, 1);
	atomic_store(&s->retry_secs, PROTO_RETRY_AS_LOST);
	input_tx_init(&s->in_tx);
	palm_init(&s->palm, &(struct palm_config){.enabled = 1});
	s->device_caps = (unsigned)caps;
	s->codecs = codecs ? (unsigned)codecs : (1u << PROTO_CODEC_HEVC); /* never offer nothing */
	{
		const char *d = (*env)->GetStringUTFChars(env, identity_dir, NULL);
		snprintf(s->identity_dir, sizeof s->identity_dir, "%s", d);
		(*env)->ReleaseStringUTFChars(env, identity_dir, d);
	}
	if (host) {
		const char *h = (*env)->GetStringUTFChars(env, host, NULL);
		snprintf(s->host, sizeof s->host, "%s", h);
		(*env)->ReleaseStringUTFChars(env, host, h);
	}
	const char *n = (*env)->GetStringUTFChars(env, name, NULL);
	snprintf(s->name, sizeof s->name, "%s", n);
	(*env)->ReleaseStringUTFChars(env, name, n);
	s->port = (unsigned)port;
	s->width = (unsigned)width;
	s->height = (unsigned)height;
	s->dpi = (unsigned)dpi;
	jsize nr = (*env)->GetArrayLength(env, rates);
	if (nr > PROTO_MAX_RATES)
		nr = PROTO_MAX_RATES;
	jint tmp[PROTO_MAX_RATES];
	(*env)->GetIntArrayRegion(env, rates, 0, nr, tmp);
	for (jsize i = 0; i < nr; i++)
		s->rates_mhz[s->n_rates++] = (unsigned)tmp[i];
	s->window = ANativeWindow_fromSurface(env, surface);
	if (!s->window) {
		free(s);
		return 0;
	}
	if (pthread_create(&s->thread, NULL, run, s) != 0) {
		ANativeWindow_release(s->window);
		free(s);
		return 0;
	}
	return (jlong)(intptr_t)s;
}

JNIEXPORT jlong JNICALL Java_dev_pdisp_PdispNative_nativeStart(JNIEnv *env, jclass cls, jstring host, jint port,
							       jobject surface, jint width, jint height, jint dpi,
							       jintArray rates, jstring name, jstring identity_dir,
							       jint caps, jint codecs, jint purpose)
{
	(void)cls;
	return start_common(env, host, port, -1, surface, width, height, dpi, rates, name, identity_dir, caps, codecs,
			    purpose, -1);
}

/* The user forgot the PC this session is connected to: its key goes now, and the PC is told (FORGET) when the session
 * ends. */
JNIEXPORT void JNICALL Java_dev_pdisp_PdispNative_nativeForget(JNIEnv *env, jclass cls, jlong handle)
{
	(void)env;
	(void)cls;
	struct session *s = (struct session *)(intptr_t)handle;
	if (!s)
		return;
	char path[640];
	snprintf(path, sizeof path, "%s/known_pcs", s->identity_dir);
	if (s->peer_fp[0])
		keystore_remove(path, s->peer_fp);
	atomic_store(&s->forget_on_exit, 1);
}

/* Removes a PC's key by its fingerprint (the user forgot it while no session was running). Returns how many were
 * removed. */
JNIEXPORT jint JNICALL Java_dev_pdisp_PdispNative_nativeForgetKey(JNIEnv *env, jclass cls, jstring dir, jstring fp)
{
	(void)cls;
	const char *d = (*env)->GetStringUTFChars(env, dir, NULL);
	const char *f = (*env)->GetStringUTFChars(env, fp, NULL);
	char path[640];
	snprintf(path, sizeof path, "%s/known_pcs", d);
	int n = f[0] ? keystore_remove(path, f) : 0;
	(*env)->ReleaseStringUTFChars(env, dir, d);
	(*env)->ReleaseStringUTFChars(env, fp, f);
	return n;
}

/* The fingerprint of the PC this session is with, once the handshake is done; empty before. */
JNIEXPORT jstring JNICALL Java_dev_pdisp_PdispNative_nativePeerFingerprint(JNIEnv *env, jclass cls, jlong handle)
{
	(void)cls;
	struct session *s = (struct session *)(intptr_t)handle;
	return (*env)->NewStringUTF(env, s ? s->peer_fp : "");
}

/* A PC opened the connection to this device (it found it on the network): `fd` is the accepted TCP socket, ownership
 * passes to the native side. */
JNIEXPORT jlong JNICALL Java_dev_pdisp_PdispNative_nativeStartAccepted(JNIEnv *env, jclass cls, jint fd,
								       jobject surface, jint width, jint height,
								       jint dpi, jintArray rates, jstring name,
								       jstring identity_dir, jint caps, jint codecs)
{
	(void)cls;
	return start_common(env, NULL, 0, -1, surface, width, height, dpi, rates, name, identity_dir, caps, codecs,
			    PROTO_PURPOSE_CONNECT, fd);
}

/* This device's user answered a PC that asked (the STAGE_ASK_USER screen): 1 accept, 2 refuse. */
JNIEXPORT void JNICALL Java_dev_pdisp_PdispNative_nativeAnswer(JNIEnv *env, jclass cls, jlong handle, jint answer)
{
	(void)env;
	(void)cls;
	struct session *s = (struct session *)(intptr_t)handle;
	if (s)
		atomic_store(&s->decision, answer == 1 ? 1 : 2);
}

/* What the PC wants, once it has said: "pair" or "connect", a tab, and its name; empty before. */
JNIEXPORT jstring JNICALL Java_dev_pdisp_PdispNative_nativeIntent(JNIEnv *env, jclass cls, jlong handle)
{
	(void)cls;
	struct session *s = (struct session *)(intptr_t)handle;
	int p = s ? atomic_load(&s->intent_purpose) : -1;
	char out[PROTO_NAME_MAX + 16] = "";
	if (p >= 0)
		snprintf(out, sizeof out, "%s\t%s", p == PROTO_PURPOSE_PAIR ? "pair" : "connect", s->intent_name);
	return (*env)->NewStringUTF(env, out);
}

/* This device's key fingerprint (created on first use), for the mDNS announcement. Empty if the identity cannot be
 * used. */
JNIEXPORT jstring JNICALL Java_dev_pdisp_PdispNative_nativeFingerprint(JNIEnv *env, jclass cls, jstring dir)
{
	(void)cls;
	const char *d = (*env)->GetStringUTFChars(env, dir, NULL);
	struct identity id;
	int created;
	char fp[IDENTITY_FINGERPRINT_LEN] = "";
	if (identity_load_or_create(d, &id, &created) == 0) {
		identity_fingerprint(id.pub, fp);
		pc_wipe(&id, sizeof id);
	}
	(*env)->ReleaseStringUTFChars(env, dir, d);
	return (*env)->NewStringUTF(env, fp);
}

/* `fd` is the descriptor of the open USB accessory; ownership passes to the native side. */
JNIEXPORT jlong JNICALL Java_dev_pdisp_PdispNative_nativeStartUsb(JNIEnv *env, jclass cls, jint fd, jobject surface,
								  jint width, jint height, jint dpi, jintArray rates,
								  jstring name, jstring identity_dir, jint caps,
								  jint codecs, jint purpose)
{
	(void)cls;
	return start_common(env, NULL, 0, fd, surface, width, height, dpi, rates, name, identity_dir, caps, codecs,
			    purpose, -1);
}

/* Why the session ended on its own: 0 we stopped it, 1 the link failed (the app should try again), 2 it was refused or
 * cannot work (it should not), 3 the pairing step succeeded (no session was meant), 4 this PC and this device are not
 * paired (pair first). */
/* The connection stage, the pairing code and the live numbers (see struct session): int[12] = stage, pair code,
 * info[0..7], then the brightness the PC asked for (-1: none), then the stream's refresh rate in millihertz (0: not set
 * up yet). */
JNIEXPORT jintArray JNICALL Java_dev_pdisp_PdispNative_nativeInfo(JNIEnv *env, jclass cls, jlong handle)
{
	(void)cls;
	struct session *s = (struct session *)(intptr_t)handle;
	jint v[12] = {0};
	v[10] = -1;
	if (s) {
		v[0] = atomic_load(&s->stage);
		v[1] = (jint)atomic_load(&s->pair_code);
		for (int i = 0; i < 8; i++)
			v[2 + i] = (jint)atomic_load(&s->info[i]);
		v[10] = atomic_load(&s->brightness);
		v[11] = (jint)atomic_load(&s->stream_mhz);
	}
	jintArray out = (*env)->NewIntArray(env, 12);
	if (out)
		(*env)->SetIntArrayRegion(env, out, 0, 12, v);
	return out;
}

JNIEXPORT jint JNICALL Java_dev_pdisp_PdispNative_nativeEndKind(JNIEnv *env, jclass cls, jlong handle)
{
	(void)env;
	(void)cls;
	struct session *s = (struct session *)(intptr_t)handle;
	return s ? atomic_load(&s->end_kind) : 0;
}

/* After the PC closed the session: how many seconds to keep trying (0 not at all, -1 as for a lost link). */
JNIEXPORT jint JNICALL Java_dev_pdisp_PdispNative_nativeRetrySecs(JNIEnv *env, jclass cls, jlong handle)
{
	(void)env;
	(void)cls;
	struct session *s = (struct session *)(intptr_t)handle;
	return s ? atomic_load(&s->retry_secs) : PROTO_RETRY_AS_LOST;
}

/* Stops the session and tells the PC why: reason 0 on purpose, 1 the screen locked, 3 error. */
JNIEXPORT void JNICALL Java_dev_pdisp_PdispNative_nativeStop(JNIEnv *env, jclass cls, jlong handle, jint reason)
{
	(void)env;
	(void)cls;
	struct session *s = (struct session *)(intptr_t)handle;
	if (!s)
		return;
	atomic_store(&s->close_reason, reason);
	atomic_store(&s->stop, true);
	/* A handshake or a pairing wait can block for 10 s or more: the UI thread must not wait that long, so the
	 * socket is shut down to wake the thread. Once the stream is being set up the thread polls with short timeouts
	 * and sees the stop flag itself, and it must keep the socket: it says goodbye (CLOSE, with the reason) on it
	 * before it leaves. Shutting it down earlier made the goodbye go nowhere, so the PC took every Disconnect for a
	 * lost link and kept the monitor for the grace period. */
	pthread_mutex_lock(&s->ctl_mu);
	if (s->ctl_fd >= 0 && atomic_load(&s->stage) < STAGE_VIDEO)
		shutdown(s->ctl_fd, SHUT_RDWR);
	pthread_mutex_unlock(&s->ctl_mu);
	pthread_join(s->thread, NULL);
	ANativeWindow_release(s->window);
	free(s);
}

JNIEXPORT jstring JNICALL Java_dev_pdisp_PdispNative_nativeStatus(JNIEnv *env, jclass cls, jlong handle)
{
	(void)cls;
	struct session *s = (struct session *)(intptr_t)handle;
	char copy[256] = "";
	if (s) {
		pthread_mutex_lock(&s->status_mu);
		snprintf(copy, sizeof copy, "%s", s->status);
		pthread_mutex_unlock(&s->status_mu);
	}
	return (*env)->NewStringUTF(env, copy);
}

JNIEXPORT jboolean JNICALL Java_dev_pdisp_PdispNative_nativeFinished(JNIEnv *env, jclass cls, jlong handle)
{
	(void)env;
	(void)cls;
	struct session *s = (struct session *)(intptr_t)handle;
	return !s || atomic_load(&s->finished);
}

JNIEXPORT void JNICALL Java_dev_pdisp_PdispNative_nativeDisplayChanged(JNIEnv *env, jclass cls, jlong handle,
								       jint width, jint height)
{
	(void)env;
	(void)cls;
	struct session *s = (struct session *)(intptr_t)handle;
	if (!s || width <= 0 || height <= 0)
		return;
	atomic_store(&s->pending_h, (unsigned)height);
	atomic_store(&s->pending_w, (unsigned)width);
}

/* Palm rejection settings: on or off, and the contact size (in pixels) above which a contact is a palm. */
JNIEXPORT void JNICALL Java_dev_pdisp_PdispNative_nativeSetPalmRejection(JNIEnv *env, jclass cls, jlong handle,
									 jboolean enabled, jint palm_size_px)
{
	(void)env;
	(void)cls;
	struct session *s = (struct session *)(intptr_t)handle;
	if (!s)
		return;
	pthread_mutex_lock(&s->in_mu);
	s->palm.cfg.enabled = enabled ? 1 : 0;
	s->palm.cfg.palm_size_px = palm_size_px > 0 ? (unsigned)palm_size_px : 0;
	pthread_mutex_unlock(&s->in_mu);
}

/* One contact event from the UI thread. kind: 0 down, 1 move, 2 up, 3 cancel, 4 hover (pen near, `pressure` =
 * distance), 5 button; x and y are fractions of the screen scaled to 0..65535; tool: 0 finger, 1 stylus, 2 eraser;
 * buttons: bit 0 barrel, bit 1 second; tilt in degrees; size_px is the contact's major axis; flags: 1 palm tool, 2
 * cancelled. */
JNIEXPORT void JNICALL Java_dev_pdisp_PdispNative_nativeTouch(JNIEnv *env, jclass cls, jlong handle, jint kind,
							      jint pointer_id, jint x, jint y, jint pressure, jint tool,
							      jint buttons, jint tilt_x, jint tilt_y, jint size_px,
							      jint flags)
{
	(void)env;
	(void)cls;
	struct session *s = (struct session *)(intptr_t)handle;
	if (!s || kind < 0 || kind > 5 || pointer_id < 0 || pointer_id > 255)
		return;
	struct palm_input in;
	memset(&in, 0, sizeof in);
	struct proto_input_event *e = &in.ev;
	e->kind = (uint8_t)kind;
	e->pointer_id = (uint8_t)pointer_id;
	e->tool = (uint8_t)(tool >= 0 && tool <= 2 ? tool : 0);
	e->buttons = (uint8_t)(buttons & 3);
	e->x = (uint16_t)(x < 0 ? 0 : x > 65535 ? 65535 : x);
	e->y = (uint16_t)(y < 0 ? 0 : y > 65535 ? 65535 : y);
	e->pressure = (uint16_t)(pressure < 0 ? 0 : pressure > 65535 ? 65535 : pressure);
	e->tilt_x = (int8_t)(tilt_x < -90 ? -90 : tilt_x > 90 ? 90 : tilt_x);
	e->tilt_y = (int8_t)(tilt_y < -90 ? -90 : tilt_y > 90 ? 90 : tilt_y);
	e->time_us = (uint32_t)net_now_us();
	in.size_px = size_px > 0 ? (unsigned)size_px : 0;
	in.flags = (unsigned)flags;
	in.now_us = net_now_us();
	struct proto_input_event out[PALM_MAX_OUT];
	pthread_mutex_lock(&s->in_mu);
	unsigned n = palm_filter(&s->palm, &in, out);
	for (unsigned i = 0; i < n; i++) {
		input_tx_push(&s->in_tx, out[i]);
		s->touch_pushed++;
	}
	pthread_mutex_unlock(&s->in_mu);
}

/* The per-codec decoder limits (probe_codec_limits) without a session, for checking a device from adb: returns "hevc 90
 * Hz, h264 120 Hz" for the display rates given (millihertz) and the codecs in `codecs` (a PROTO_CODEC_* mask). */
JNIEXPORT jstring JNICALL Java_dev_pdisp_PdispNative_nativeProbeCodecs(JNIEnv *env, jclass cls, jint width, jint height,
								       jintArray rates, jint codecs)
{
	(void)cls;
	struct session *s = calloc(1, sizeof *s);
	if (!s)
		return (*env)->NewStringUTF(env, "error: out of memory");
	s->width = (unsigned)width;
	s->height = (unsigned)height;
	s->codecs = (unsigned)codecs;
	jsize nr = (*env)->GetArrayLength(env, rates);
	if (nr > PROTO_MAX_RATES)
		nr = PROTO_MAX_RATES;
	jint r[PROTO_MAX_RATES];
	(*env)->GetIntArrayRegion(env, rates, 0, nr, r);
	for (jsize i = 0; i < nr; i++)
		s->rates_mhz[s->n_rates++] = (unsigned)r[i];
	probe_codec_limits(s);
	char out[160] = "";
	static const int cs[] = {PROTO_CODEC_HEVC, PROTO_CODEC_H264};
	for (unsigned k = 0; k < sizeof cs / sizeof cs[0]; k++)
		if (s->codecs & (1u << cs[k]))
			snprintf(out + strlen(out), sizeof out - strlen(out), "%s%s %u Hz", out[0] ? ", " : "",
				 codec_label(cs[k]), (s->codec_max_mhz[cs[k]] + 500) / 1000);
	free(s);
	jstring js = (*env)->NewStringUTF(env, out[0] ? out : "no limit probed (fewer than two rates)");
	return js;
}
