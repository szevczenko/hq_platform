/*
 * OSAL test double for the ESP CAN HAL host test
 *
 * The ESP backend uses an OSAL queue (filled from the ISR) and an OSAL mutex.
 * The POSIX OSAL does not implement the *_from_isr calls, so this file
 * provides the few OSAL functions the backend needs, built on pthreads. On
 * the host the "ISR" is an ordinary thread; the queue is the same bounded FIFO
 * FreeRTOS provides.
 */

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "osal_mutex.h"
#include "osal_queue.h"
#include "osal_task.h"

struct osal_queue_internal {
	pthread_mutex_t lock;
	pthread_cond_t cond;
	uint8_t *items;
	uint32_t item_size;
	uint32_t cap;
	uint32_t head;
	uint32_t count;
};

osal_status_t osal_queue_create(osal_queue_id_t *queue_id, const char *name,
				uint32_t max_items, uint32_t item_size)
{
	pthread_condattr_t attr;
	struct osal_queue_internal *q;

	(void)name;
	q = calloc(1, sizeof(*q));
	if (q == NULL || max_items == 0u || item_size == 0u)
		return OSAL_ERROR;
	q->items = calloc(max_items, item_size);
	if (q->items == NULL)
		return OSAL_ERROR;
	q->cap = max_items;
	q->item_size = item_size;
	pthread_mutex_init(&q->lock, NULL);
	pthread_condattr_init(&attr);
	pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
	pthread_cond_init(&q->cond, &attr);
	pthread_condattr_destroy(&attr);
	*queue_id = q;
	return OSAL_SUCCESS;
}

osal_status_t osal_queue_delete(osal_queue_id_t queue_id)
{
	free(queue_id->items);
	free(queue_id);
	return OSAL_SUCCESS;
}

static osal_status_t push(osal_queue_id_t q, const void *item)
{
	osal_status_t status = OSAL_QUEUE_FULL;

	pthread_mutex_lock(&q->lock);
	if (q->count < q->cap) {
		memcpy(q->items + ((q->head + q->count) % q->cap) * q->item_size,
		       item, q->item_size);
		q->count++;
		pthread_cond_signal(&q->cond);
		status = OSAL_SUCCESS;
	}
	pthread_mutex_unlock(&q->lock);
	return status;
}

osal_status_t osal_queue_send(osal_queue_id_t queue_id, const void *item,
			      uint32_t timeout_ms)
{
	(void)timeout_ms;
	return push(queue_id, item);
}

osal_status_t osal_queue_send_from_isr(osal_queue_id_t queue_id, const void *item)
{
	return push(queue_id, item);
}

osal_status_t osal_queue_receive(osal_queue_id_t q, void *buffer,
				 uint32_t timeout_ms)
{
	struct timespec deadline;
	osal_status_t status = OSAL_SUCCESS;

	pthread_mutex_lock(&q->lock);
	if (timeout_ms != OSAL_MAX_DELAY) {
		clock_gettime(CLOCK_MONOTONIC, &deadline);
		deadline.tv_sec += timeout_ms / 1000u;
		deadline.tv_nsec += (long)(timeout_ms % 1000u) * 1000000L;
		if (deadline.tv_nsec >= 1000000000L) {
			deadline.tv_sec++;
			deadline.tv_nsec -= 1000000000L;
		}
	}
	while (q->count == 0) {
		int rc;

		if (timeout_ms == OSAL_MAX_DELAY)
			rc = pthread_cond_wait(&q->cond, &q->lock);
		else
			rc = pthread_cond_timedwait(&q->cond, &q->lock, &deadline);
		if (rc == ETIMEDOUT) {
			status = OSAL_QUEUE_TIMEOUT;
			break;
		}
	}
	if (status == OSAL_SUCCESS) {
		memcpy(buffer, q->items + q->head * q->item_size, q->item_size);
		q->head = (q->head + 1u) % q->cap;
		q->count--;
	}
	pthread_mutex_unlock(&q->lock);
	return status;
}

osal_status_t osal_queue_receive_from_isr(osal_queue_id_t queue_id, void *buffer)
{
	return osal_queue_receive(queue_id, buffer, 0u);
}

uint32_t osal_queue_get_count(osal_queue_id_t queue_id)
{
	return queue_id->count;
}

osal_status_t osal_mutex_create(osal_mutex_id_t *mutex_id, const char *name)
{
	(void)name;
	*mutex_id = malloc(sizeof(**mutex_id));
	if (*mutex_id == NULL)
		return OSAL_ERROR;
	pthread_mutex_init(*mutex_id, NULL);
	return OSAL_SUCCESS;
}

osal_status_t osal_mutex_delete(osal_mutex_id_t mutex_id)
{
	pthread_mutex_destroy(mutex_id);
	free(mutex_id);
	return OSAL_SUCCESS;
}

osal_status_t osal_mutex_take(osal_mutex_id_t mutex_id)
{
	return pthread_mutex_lock(mutex_id) == 0 ? OSAL_SUCCESS : OSAL_SEM_FAILURE;
}

osal_status_t osal_mutex_give(osal_mutex_id_t mutex_id)
{
	return pthread_mutex_unlock(mutex_id) == 0 ? OSAL_SUCCESS : OSAL_SEM_FAILURE;
}

osal_status_t osal_task_delay_ms(uint32_t milliseconds)
{
	struct timespec ts = { .tv_sec = milliseconds / 1000u,
			       .tv_nsec = (long)(milliseconds % 1000u) * 1000000L };

	nanosleep(&ts, NULL);
	return OSAL_SUCCESS;
}

uint32_t osal_task_get_time_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t)((ts.tv_sec * 1000u) + (ts.tv_nsec / 1000000u));
}
