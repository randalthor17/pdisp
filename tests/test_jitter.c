/* The presentation backlog budget (android/app/src/main/cpp/jitter.h): in milliseconds, growing with the measured jitter. */
#include "../android/app/src/main/cpp/jitter.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(c)                                                                                                       \
	do {                                                                                                           \
		if (!(c)) {                                                                                            \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c);                          \
			return 1;                                                                                      \
		}                                                                                                      \
	} while (0)

static uint64_t run(struct jitter *j, uint64_t step, int pictures, uint64_t jitter_amp, unsigned seed)
{
	srand(seed);
	uint64_t t = 1000000000ull;
	for (int i = 0; i < pictures; i++) {
		t += step + (jitter_amp ? (uint64_t)rand() % jitter_amp : 0);
		jitter_note(j, t, step);
	}
	return jitter_budget_ns(j, step);
}

int main(void)
{
	const uint64_t step90 = 11111111, step120 = 8333333, step60 = 16666667;
	struct jitter j = {0};
	/* no data yet: one and a half intervals */
	CHECK(jitter_budget_ns(&j, step120) == step120 + step120 / 2);
	/* an even stream: the budget stays near the base */
	CHECK(run(&j, step90, 500, 0, 1) == step90 + step90 / 2);
	/* arrival times spread over 20 ms (Wi-Fi): the budget grows beyond the base, by about twice the mean deviation, and stays under the cap */
	struct jitter w = {0};
	uint64_t b = run(&w, step120, 600, 20000000, 2);
	CHECK(b > step120 + step120 / 2 + 8000000);
	CHECK(b <= JITTER_MAX_NS);
	/* wild jitter never goes above the cap */
	struct jitter x = {0};
	CHECK(run(&x, step60, 600, 150000000, 3) <= JITTER_MAX_NS);
	/* once the link settles the budget comes back down */
	for (int i = 0; i < 400; i++)
		jitter_note(&w, w.last_ready_ns + step120, step120);
	CHECK(jitter_budget_ns(&w, step120) < step120 + step120 / 2 + 2000000);
	/* a pause in the content (a still screen) is not jitter */
	struct jitter p = {0};
	jitter_note(&p, 1000000000ull, step90);
	jitter_note(&p, 4000000000ull, step90);
	CHECK(jitter_budget_ns(&p, step90) == step90 + step90 / 2);
	printf("jitter budget: ok\n");
	return 0;
}
