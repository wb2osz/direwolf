// Part of Dire Wolf. Licensed under GPL version 2 or later.
//
// One PortAudio callback writes complete PCM blocks. One audio_get thread
// reads them. The callback must never wait for the demodulator or allocate.
// A counting semaphore preserves notifications even if the reader is busy.

#ifndef AUDIO_PA_QUEUE_H
#define AUDIO_PA_QUEUE_H

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#ifdef __APPLE__
#include <dispatch/dispatch.h>
#else
#include <errno.h>
#include <semaphore.h>
#endif

// At 48 kHz and 512 frames per callback this covers a 171 ms scheduling
// gap. The reader can take the very first block without waiting for a batch.
#define PA_RX_SLOTS 16
_Static_assert((PA_RX_SLOTS & (PA_RX_SLOTS - 1)) == 0, "slot index must wrap with unsigned counters");
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "PortAudio callback requires lock-free counters");

struct pa_rx_queue {
	unsigned char *data;
	size_t capacity;
	size_t length[PA_RX_SLOTS];
	unsigned written;	// owned by the callback
	atomic_uint read;
	atomic_uint dropped;
#ifdef __APPLE__
	dispatch_semaphore_t ready;
#else
	sem_t ready;
#endif
};

static inline int pa_rx_init(struct pa_rx_queue *q, size_t capacity)
{
	q->data = calloc(PA_RX_SLOTS, capacity);
	if (!q->data)
		return -1;
	q->capacity = capacity;
	q->written = 0;
	atomic_init(&q->read, 0);
	atomic_init(&q->dropped, 0);
#ifdef __APPLE__
	// macOS does not implement unnamed POSIX semaphores.
	q->ready = dispatch_semaphore_create(0);
	if (!q->ready) {
#else
	if (sem_init(&q->ready, 0, 0) != 0) {
#endif
		free(q->data);
		q->data = NULL;
		return -1;
	}
	return 0;
}

static inline void pa_rx_destroy(struct pa_rx_queue *q)
{
	if (!q->data)
		return;
#ifdef __APPLE__
	dispatch_release(q->ready);
#else
	sem_destroy(&q->ready);
#endif
	free(q->data);
	q->data = NULL;
}

// Keep queued blocks intact on overrun. A NULL input represents silence
// in both signed PortAudio formats. Check the limit before multiplying.
static inline int pa_rx_push(struct pa_rx_queue *q, const void *input, size_t frames, size_t frame_size)
{
	if (!frames)
		return 0;
	if (frames > q->capacity / frame_size ||
	    q->written - atomic_load_explicit(&q->read, memory_order_acquire) >= PA_RX_SLOTS) {
		atomic_fetch_add_explicit(&q->dropped, 1, memory_order_relaxed);
		return 0;
	}

	unsigned slot = q->written % PA_RX_SLOTS;
	unsigned char *dst = q->data + slot * q->capacity;
	size_t bytes = frames * frame_size;
	if (input)
		memcpy(dst, input, bytes);
	else
		memset(dst, 0, bytes);
	q->length[slot] = bytes;
	q->written++;

	// Publish the bytes and length together. At most PA_RX_SLOTS tokens
	// can be outstanding.
#ifdef __APPLE__
	dispatch_semaphore_signal(q->ready);
#else
	sem_post(&q->ready);
#endif
	return 1;
}

// The caller supplies a private buffer of at least capacity bytes.
static inline int pa_rx_pop(struct pa_rx_queue *q, unsigned char *dst)
{
#ifdef __APPLE__
	dispatch_semaphore_wait(q->ready, DISPATCH_TIME_FOREVER);
#else
	while (sem_wait(&q->ready) != 0) {
		if (errno != EINTR)
			return -1;
	}
#endif
	unsigned read = atomic_load_explicit(&q->read, memory_order_relaxed);
	unsigned slot = read % PA_RX_SLOTS;
	size_t bytes = q->length[slot];
	memcpy(dst, q->data + slot * q->capacity, bytes);
	// Only now can the callback reuse this slot.
	atomic_store_explicit(&q->read, read + 1, memory_order_release);
	return (int)bytes;
}

#endif
