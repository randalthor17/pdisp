#include "ratestep.h"

#include <string.h>

void ratestep_reset(struct ratestep *r)
{
	memset(r, 0, sizeof *r);
	for (int i = 0; i < RATESTEP_WINDOW; i++)
		r->bad[i] = 2;
}

enum ratestep_action ratestep_tick(struct ratestep *r, const struct ratestep_sample *s)
{
	if (!s->active)
		return RATESTEP_NONE; /* idle: neither evidence for nor against */
	bool bad = s->idr_unresolved > 0 || s->frames_lost > 0 || s->phone_slow || s->low_rate ||
		   (s->heavy_repair && s->queue_high); /* repairs alone are the error correction doing its job: trouble
							  only when the delay shows */
	bool severe = s->idr_unresolved >= RATESTEP_SEVERE_IDR || s->frames_lost >= RATESTEP_SEVERE_LOST;
	memmove(r->bad, r->bad + 1, RATESTEP_WINDOW - 1);
	r->bad[RATESTEP_WINDOW - 1] = bad ? 1 : 0;
	r->good_run = bad ? 0 : r->good_run + 1;
	r->severe_run = severe ? r->severe_run + 1 : 0;
	unsigned seen = 0, nbad = 0;
	for (int i = 0; i < RATESTEP_WINDOW; i++) {
		if (r->bad[i] != 2)
			seen++;
		if (r->bad[i] == 1)
			nbad++;
	}
	if (r->severe_run >= RATESTEP_SEVERE_RUN || (seen >= RATESTEP_MIN_SEEN && nbad * 4 >= seen * 3)) {
		ratestep_reset(r);
		return RATESTEP_DOWN;
	}
	if (!r->stable_reported && r->good_run >= RATESTEP_STABLE_TICKS) {
		r->stable_reported = true;
		return RATESTEP_STABLE;
	}
	return RATESTEP_NONE;
}

unsigned ratestep_next_lower(const uint32_t *offered_mhz, int n, unsigned current_mhz, unsigned floor_mhz)
{
	unsigned best = 0;
	for (int i = 0; i < n; i++)
		if (offered_mhz[i] < current_mhz && offered_mhz[i] >= floor_mhz && offered_mhz[i] > best)
			best = offered_mhz[i];
	return best;
}

unsigned ratestep_next_higher(const uint32_t *offered_mhz, int n, unsigned current_mhz, unsigned ceiling_mhz)
{
	unsigned best = 0;
	for (int i = 0; i < n; i++)
		if (offered_mhz[i] > current_mhz && (!ceiling_mhz || offered_mhz[i] <= ceiling_mhz) &&
		    (!best || offered_mhz[i] < best))
			best = offered_mhz[i];
	return best;
}

bool ratestep_cap_covers(unsigned learned_cap_hz, unsigned cap_hz)
{
	if (!learned_cap_hz)
		return true; /* learned with no cap: nothing is higher */
	return cap_hz && cap_hz <= learned_cap_hz;
}
