/* How far behind its display time a decoded picture may be before the oldest pictures are dropped to catch up.
 *
 * Pictures leave the decoder unevenly: a stall of the link or the decoder, then several at once. Each gets the next free slot on the
 * presentation grid, one frame interval apart, so a burst of n pictures ends up n-1 intervals behind. Showing them all keeps the motion
 * smooth, dropping some keeps the picture current. The limit is a time, not a number of frames: 1.5 intervals is 12.5 ms at 120 Hz, less
 * than the spread in arrival times on Wi-Fi, so a fixed count would drop pictures at the fast rates for ordinary jitter.
 *
 * Steady state never waits for this budget (a picture that is ready on an idle grid is shown at once); it only decides how large a
 * backlog is kept after a burst. So a generous budget costs no latency in normal running.
 */
#pragma once
#include <stdint.h>

#define JITTER_MAX_NS 40000000ull /* a backlog of more than this is stale whatever the rate */

struct jitter {
	uint64_t last_ready_ns; /* when the previous picture came out of the decoder (0 = none yet) */
	uint64_t spread_ns;	/* running mean of how far the gaps between pictures were from one interval */
};

/* Call once per picture coming out of the decoder, with the monotonic time and the frame interval. */
static inline void jitter_note(struct jitter *j, uint64_t now_ns, uint64_t step_ns)
{
	if (j->last_ready_ns && now_ns > j->last_ready_ns) {
		uint64_t gap = now_ns - j->last_ready_ns, dev = gap > step_ns ? gap - step_ns : step_ns - gap;
		if (gap > 10 * step_ns) /* a pause in the content, not jitter */
			dev = 0;
		j->spread_ns += (dev > j->spread_ns ? dev - j->spread_ns : 0) / 4; /* quickly up ... */
		j->spread_ns -= (dev < j->spread_ns ? j->spread_ns - dev : 0) / 16; /* ... slowly down */
	}
	j->last_ready_ns = now_ns;
}

/* The backlog, in nanoseconds, up to which pictures are kept: 1.5 intervals plus twice the measured spread, at most JITTER_MAX_NS (and
 * never less than the 1.5 intervals, so a very slow rate is not cut short). */
static inline uint64_t jitter_budget_ns(const struct jitter *j, uint64_t step_ns)
{
	uint64_t base = step_ns + step_ns / 2, b = base + 2 * j->spread_ns;
	if (b > JITTER_MAX_NS)
		b = JITTER_MAX_NS;
	return b > base ? b : base;
}
