/* Video receiver: reassembly, frame gating, loss reporting (docs/protocol.md sections 3.3, 3.5, 3.6).
 *
 * Gating rule: a completed frame goes to the decoder only if it is an IDR or the frame it predicts from was decoded. A
 * frame whose reference is still in flight waits briefly; a frame whose reference was given up is given up too. The
 * last good picture stays on screen meanwhile (a freeze, never garbage). Every frame ends up resolved, either decoded
 * or given up, and the sender learns which from the feedback.
 */
#ifndef PDISP_VRECV_H
#define PDISP_VRECV_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "proto.h"

struct vrecv_config {
	uint32_t session_id;
	unsigned shard_size;	  /* default 1200 */
	uint64_t giveup_us;	  /* give up on a frame this long after its last packet (or ten times as long after its
				     first), default 100 ms */
	uint64_t nack_min_age_us; /* ask for repairs once a frame has been idle this long (no packet), default 4 ms */
	uint64_t nack_retry_us;	  /* ask again after this long, default 15 ms */
	unsigned max_pending; /* completed frames kept waiting for their reference or for a busy decoder, default 32 */
};

struct vrecv_frame {
	uint32_t frame_id, ref_frame_id;
	uint64_t capture_us;
	uint8_t vflags;
	const uint8_t *data; /* valid only during the decode callback */
	size_t size;
	uint32_t first_send_us; /* the sender's stamp (low 32 bits of its microsecond clock) in the first packet of the
				   frame */
	uint64_t first_seen_us,
		complete_us; /* this side's clock: when that packet arrived, and when the frame was complete */
};

#define VRECV_DECODE_BUSY 1

struct vrecv_callbacks {
	/* Decode and present this frame. Return 0 on success; VRECV_DECODE_BUSY when the decoder cannot take it right
	 * now (the receiver keeps the frame, offers it again on the next ticks, and holds every later frame behind it,
	 * so the decoder always sees them in order and the caller never has to wait); a negative value when the decoder
	 * failed and an IDR is needed. */
	int (*decode)(const struct vrecv_frame *frame, void *user);
	void *user;
};

struct vrecv_stats {
	uint64_t packets, frames_decoded, frames_given_up, idr_decoded, decoder_errors;
};

struct vrecv;

struct vrecv *vrecv_create(const struct vrecv_config *cfg, const struct vrecv_callbacks *cb);
void vrecv_destroy(struct vrecv *vr);
void vrecv_set_epoch(struct vrecv *vr, uint8_t epoch);

/* Processes a datagram from the PC (VIDEO and KEEPALIVE are used). May invoke the decode callback.
 * Pass EVERY datagram that arrives, whatever its type, even ones you also handle yourself (INPUT_ACK, TIME_RESP): the
 * PC numbers all of them in one sequence, so a datagram left out reads as a lost packet in the feedback and makes the
 * PC cut the bitrate. */
int vrecv_on_packet(struct vrecv *vr, const uint8_t *pkt, size_t len, uint64_t now_us);

/* Gives up on frames that waited too long. Call regularly (at least every few milliseconds). */
void vrecv_tick(struct vrecv *vr, uint64_t now_us);

/* Builds a complete FEEDBACK datagram (common header + payload). Returns its length, or 0 if there is nothing to report
 * yet. Call about every 10 ms and after anything notable. */
int vrecv_feedback_packet(struct vrecv *vr, uint64_t now_us, uint8_t *out, size_t cap);

/* Builds a datagram of any other type (header with the next sequence number, then `payload`). Returns the length, or a
 * negative errno. */
int vrecv_make_packet(struct vrecv *vr, uint8_t type, const uint8_t *payload, size_t len, uint8_t *out, size_t cap);

/* The platform decoder reported an error outside the decode callback: ask for an IDR. */
void vrecv_decoder_error(struct vrecv *vr);

/* The phone's decoder latency in 0.1 ms (input queued until the picture is out), reported to the PC in every feedback
 * packet. */
void vrecv_set_decode_x10(struct vrecv *vr, unsigned ms_x10);
void vrecv_set_presented(struct vrecv *vr, uint32_t presented,
			 uint32_t dropped); /* what the phone has shown and skipped so far */

const struct vrecv_stats *vrecv_stats(const struct vrecv *vr);

#endif
