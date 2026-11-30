#include "codedsize.h"

#include <stdio.h>

static int failures;
#define CHECK(c)                                                                                                       \
	do {                                                                                                           \
		if (!(c)) {                                                                                            \
			fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c);                                        \
			failures++;                                                                                    \
		}                                                                                                      \
	} while (0)

static void expect(unsigned w, unsigned h, unsigned pct, unsigned ew, unsigned eh)
{
	unsigned cw, ch;
	coded_size_for(w, h, pct, &cw, &ch);
	if (cw != ew || ch != eh)
		fprintf(stderr, "%ux%u at %u%%: got %ux%u, want %ux%u\n", w, h, pct, cw, ch, ew, eh);
	CHECK(cw == ew && ch == eh);
}

int main(void)
{
	expect(2304, 1440, 100, 2304, 1440); /* native: untouched, even if not a multiple of 8 */
	expect(2400, 1080, 100, 2400, 1080);
	expect(2304, 1440, 83, 1912, 1192); /* roughly 1920x1200 */
	expect(2304, 1440, 50, 1152, 720);
	expect(1440, 2304, 50, 720, 1152);   /* portrait */
	expect(2400, 1080, 75, 1800, 808);   /* each side rounded to a multiple of 8 */
	expect(2304, 1440, 150, 2304, 1440); /* never larger than the output */
	expect(2304, 1440, 0, 576, 360);     /* below the minimum: clamped to 25% */
	expect(128, 96, 25, 64, 64);	     /* at least 64 */
	expect(64, 64, 50, 64, 64);
	for (unsigned pct = 25; pct <= 100; pct++) { /* always a multiple of 8, within the output, aspect close */
		unsigned cw, ch;
		coded_size_for(2304, 1440, pct, &cw, &ch);
		CHECK(cw % 8 == 0 && ch % 8 == 0 && cw <= 2304 && ch <= 1440 && cw >= 64 && ch >= 64);
		CHECK((double)cw / ch > 1.6 * 0.97 && (double)cw / ch < 1.6 * 1.03);
	}
	if (failures) {
		fprintf(stderr, "%d check(s) failed\n", failures);
		return 1;
	}
	puts("coded size: all checks passed");
	return 0;
}
