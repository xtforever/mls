/* Debug instrumentation smoke/benchmark test.
 *
 * Runs ITERS iterations of: create a 1-element array, resize it to 64
 * elements, free it. In a debug build the counters must show exactly
 * ITERS allocations, ITERS resizes and ITERS frees while live handles and
 * live bytes return to their starting values.
 *
 * Build/run:
 *   gcc -g -O2 -DMLS_DEBUG -DMLS_THREAD_SAFE=1 -D_GNU_SOURCE -Ilib \
 *       tests/test_stats_bench.c lib/mls_base.c lib/mls_ext.c lib/m_tool.c \
 *       lib/list.c lib/table.c -lpthread -lm -ldl -o /tmp/stats_bench
 *   /tmp/stats_bench
 *
 * Or through the test makefile: make test_stats_bench.exed
 */
#include "mls.h"

#include <assert.h>
#include <stdio.h>
#include <time.h>

#define ITERS 100000

static double now_ms (void)
{
	struct timespec ts;

	clock_gettime (CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1.0e6;
}

int main (void)
{
#ifdef MLS_DEBUG
	struct mls_stats_st start, end;
	double t0, t1, elapsed;
	int i;

	m_init ();

	/* Warm up the debug ownership list and the handle table so the measured
	   loop does not include one-time internal growth. */
	int warm = m_create (1, sizeof (int));
	m_resize (warm, 64);
	m_free (warm);

	m_stats_reset ();
	m_stats (&start);

	t0 = now_ms ();
	for (i = 0; i < ITERS; i++) {
		int h = m_create (1, sizeof (int));
		m_resize (h, 64);
		m_free (h);
	}
	t1 = now_ms ();
	elapsed = t1 - t0;

	m_stats (&end);

	printf ("iterations: %d (create(1) + resize(64) + free)\n", ITERS);
	printf ("elapsed:    %.3f ms (%.1f ns per iteration)\n", elapsed,
		elapsed * 1.0e6 / ITERS);
	printf ("delta:      alloc=%zu free=%zu realloc=%zu\n",
		end.alloc_count - start.alloc_count,
		end.free_count - start.free_count,
		end.realloc_count - start.realloc_count);
	printf ("bytes:      alloc=%zu free=%zu\n",
		end.alloc_bytes - start.alloc_bytes,
		end.free_bytes - start.free_bytes);
	printf ("live:       handles %zu -> %zu, bytes %zu -> %zu\n",
		start.live_handles, end.live_handles, start.live_bytes,
		end.live_bytes);
	printf ("peak:       handles=%zu bytes=%zu\n", end.peak_handles,
		end.peak_bytes);
	m_stats_print (stdout);

	assert (end.alloc_count - start.alloc_count == ITERS);
	assert (end.free_count - start.free_count == ITERS);
	assert (end.realloc_count - start.realloc_count == ITERS);
	assert (end.alloc_bytes - start.alloc_bytes ==
		(size_t)ITERS * sizeof (int));
	assert (end.free_bytes - start.free_bytes ==
		(size_t)ITERS * 64 * sizeof (int));
	assert (end.live_handles == start.live_handles);
	assert (end.live_bytes == start.live_bytes);
	assert (end.peak_handles > start.live_handles);
	assert (end.peak_bytes > start.live_bytes);

	m_destruct ();
	puts ("OK");
	return 0;
#else
	puts ("skipped: build with -DMLS_DEBUG to enable instrumentation");
	return 0;
#endif
}
