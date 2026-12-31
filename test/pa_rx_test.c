// Part of Dire Wolf. Licensed under GPL version 2 or later.
// Exercise the PortAudio handoff without an audio device or a running TNC.

#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include "audio_pa_queue.h"

#define CHECK(expr) do { if (!(expr)) { \
	fprintf(stderr, "Failed at line %d: %s\n", __LINE__, #expr); \
	exit(1); \
} } while (0)

enum { BLOCK_BYTES = 1024, BLOCKS = 100000 };

static void *produce(void *arg)
{
	struct pa_rx_queue *q = arg;
	unsigned block[BLOCK_BYTES / sizeof(unsigned)];

	for (unsigned n = 0; n < BLOCKS; n++) {
		for (size_t i = 0; i < sizeof(block) / sizeof(block[0]); i++)
			block[i] = n + i;
		// Retry here only so the reader can verify every sequence number.
		while (!pa_rx_push(q, block, BLOCK_BYTES / 2, 2))
			sched_yield();
	}
	return NULL;
}

int main(void)
{
	struct pa_rx_queue q;
	unsigned char src[BLOCK_BYTES], dst[BLOCK_BYTES];
	CHECK(pa_rx_init(&q, BLOCK_BYTES) == 0);
	q.written = UINT_MAX - PA_RX_SLOTS / 2;
	atomic_store(&q.read, q.written);

	// Hold the consumer off for a whole burst, including counter wrap.
	// No notification may be lost before the first wait.
	for (unsigned i = 0; i < PA_RX_SLOTS; i++) {
		memset(src, i, sizeof(src));
		CHECK(pa_rx_push(&q, src, 512, 2));
	}
	memset(src, 0xff, sizeof(src));
	CHECK(!pa_rx_push(&q, src, 512, 2));
	CHECK(atomic_load(&q.dropped) == 1);
	for (unsigned i = 0; i < PA_RX_SLOTS; i++) {
		CHECK(pa_rx_pop(&q, dst) == BLOCK_BYTES);
		memset(src, i, sizeof(src));
		CHECK(memcmp(src, dst, sizeof(src)) == 0);
	}

	// Recovery, partial stereo input, missing input and oversized callbacks.
	CHECK(!pa_rx_push(&q, src, 0, 2));
	CHECK(!pa_rx_push(&q, src, 257, 4));
	CHECK(atomic_load(&q.dropped) == 2);
	CHECK(pa_rx_push(&q, src, 7, 4));
	CHECK(pa_rx_push(&q, NULL, 8, 1));
	CHECK(pa_rx_pop(&q, dst) == 28 && memcmp(src, dst, 28) == 0);
	memset(src, 0, sizeof(src));
	CHECK(pa_rx_pop(&q, dst) == 8 && memcmp(src, dst, 8) == 0);
	pa_rx_destroy(&q);

	CHECK(pa_rx_init(&q, BLOCK_BYTES) == 0);
	pthread_t thread;
	CHECK(pthread_create(&thread, NULL, produce, &q) == 0);
	for (unsigned n = 0; n < BLOCKS; n++) {
		unsigned block[BLOCK_BYTES / sizeof(unsigned)];
		CHECK(pa_rx_pop(&q, (unsigned char *)block) == BLOCK_BYTES);
		for (size_t i = 0; i < sizeof(block) / sizeof(block[0]); i++)
			CHECK(block[i] == n + i);
	}
	CHECK(pthread_join(thread, NULL) == 0);
	pa_rx_destroy(&q);
	printf("PortAudio RX queue passed burst, overrun, wrap and %d threaded blocks.\n", BLOCKS);
	return 0;
}
