#include "codedsize.h"

static unsigned scaled(unsigned v, unsigned percent)
{
	unsigned s = (unsigned)(((unsigned long long)v * percent + 50) / 100); /* rounded */
	s = (s + 4) / 8 * 8;						       /* nearest multiple of 8 */
	if (s < 64)
		s = 64;
	return s > v ? v : s;
}

void coded_size_for(unsigned w, unsigned h, unsigned percent, unsigned *cw, unsigned *ch)
{
	if (percent < CODED_PERCENT_MIN)
		percent = CODED_PERCENT_MIN;
	if (percent >= CODED_PERCENT_MAX) {
		*cw = w;
		*ch = h;
		return;
	}
	*cw = scaled(w, percent);
	*ch = scaled(h, percent);
}
