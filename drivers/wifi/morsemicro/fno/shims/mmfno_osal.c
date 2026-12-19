/*
 * Copyright 2024-2026 Morse Micro
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdarg.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/random/random.h>
#include <zephyr/sys/printk.h>

#include <mmfno_osal.h>

#include "morsemicro.h"

LOG_MODULE_DECLARE(wifi_morsemicro_fno, CONFIG_WIFI_LOG_LEVEL);

#define MMOSAL_PRINTF_MAX_LEN    128
#define MORSEMICRO_COMMAND_MUTEX "mmfno"

void mmosal_impl_assert(void)
{
	LOG_ERR("Controller library assertion failed");
	k_oops();
}

void mmosal_task_sleep(uint32_t duration_ms)
{
	if (duration_ms > INT32_MAX) {
		k_msleep(INT32_MAX);
		duration_ms -= INT32_MAX;
	}

	k_msleep(duration_ms);
}

uint32_t mmosal_random_u32(uint32_t min, uint32_t max)
{
	uint32_t rndm = sys_rand32_get();

	if (min == 0 && max == UINT32_MAX) {
		return rndm;
	}

	return rndm % (max - min + 1) + min;
}

struct mmosal_mutex {
	struct k_mutex mutex;
	k_tid_t owner;
	const char *name;
	bool holds_datalink;
};

struct mmosal_mutex *mmosal_mutex_create(const char *name)
{
	struct mmosal_mutex *mutex = k_malloc(sizeof(struct mmosal_mutex));

	if (mutex == NULL) {
		return NULL;
	}

	mutex->owner = NULL;
	mutex->name = name;
	mutex->holds_datalink = strcmp(name, MORSEMICRO_COMMAND_MUTEX) == 0;
	if (k_mutex_init(&mutex->mutex) != 0) {
		goto free_mutex;
	}

	return mutex;

free_mutex:
	k_free(mutex);
	return NULL;
}

void mmosal_mutex_delete(struct mmosal_mutex *mutex)
{
	k_free(mutex);
}

bool mmosal_mutex_get(struct mmosal_mutex *mutex, uint32_t timeout_ms)
{
	if (mutex == NULL) {
		return false;
	}

	if (k_mutex_lock(&mutex->mutex, K_MSEC(timeout_ms)) < 0) {
		return false;
	}

	mutex->owner = k_current_get();
	if (mutex->holds_datalink && mutex->mutex.lock_count == 1U) {
		morse_datalink_hold();
	}

	return true;
}

bool mmosal_mutex_release(struct mmosal_mutex *mutex)
{
	if (mutex == NULL) {
		return false;
	}

	if (mutex->holds_datalink && mutex->mutex.owner == k_current_get() &&
	    mutex->mutex.lock_count == 1U) {
		morse_datalink_release();
	}

	if (k_mutex_unlock(&mutex->mutex) < 0) {
		return false;
	}

	mutex->owner = NULL;

	return true;
}

struct mmosal_queue {
	struct k_msgq queue;
	char *buffer;
};

struct mmosal_queue *mmosal_queue_create(size_t num_items, size_t item_size, const char *name)
{
	struct mmosal_queue *queue = k_malloc(sizeof(struct mmosal_queue));

	ARG_UNUSED(name);

	if (queue == NULL) {
		return NULL;
	}

	queue->buffer = k_malloc(num_items * item_size);
	if (queue->buffer == NULL) {
		goto free_q;
	}

	k_msgq_init(&queue->queue, queue->buffer, item_size, num_items);

	return queue;

free_q:
	k_free(queue);
	return NULL;
}

void mmosal_queue_delete(struct mmosal_queue *queue)
{
	if (queue == NULL) {
		return;
	}

	k_free(queue->buffer);
	queue->buffer = NULL;
	k_free(queue);
}

static bool mmosal_queue_pop_impl(struct mmosal_queue *queue, void *item, k_timeout_t timeout)
{
	if (queue == NULL) {
		return false;
	}

	if (k_msgq_get(&queue->queue, item, timeout) < 0) {
		return false;
	}

	return true;
}

static bool mmosal_queue_push_impl(struct mmosal_queue *queue, const void *item,
				   k_timeout_t timeout)
{
	if (queue == NULL) {
		return false;
	}

	/*
	 * Zephyr asserts if k_msgq_put() is called from an ISR with anything
	 * other than K_NO_WAIT
	 */
	if (k_is_in_isr()) {
		timeout = K_NO_WAIT;
	}

	if (k_msgq_put(&queue->queue, item, timeout) < 0) {
		return false;
	}

	return true;
}

bool mmosal_queue_pop(struct mmosal_queue *queue, void *item, uint32_t timeout_ms)
{
	return mmosal_queue_pop_impl(queue, item, K_MSEC(timeout_ms));
}

bool mmosal_queue_push(struct mmosal_queue *queue, const void *item, uint32_t timeout_ms)
{
	return mmosal_queue_push_impl(queue, item, K_MSEC(timeout_ms));
}

uint32_t mmosal_get_time_ms(void)
{
	return k_uptime_get_32();
}

int mmosal_printf(const char *format, ...)
{
	char buf[MMOSAL_PRINTF_MAX_LEN];
	va_list args;
	int ret;
	size_t len;

	va_start(args, format);
	ret = vsnprintk(buf, sizeof(buf), format, args);
	va_end(args);

	if (ret < 0) {
		return ret;
	}

	/* LOG_* adds its own newline */
	len = strnlen(buf, sizeof(buf));
	if (len > 0 && buf[len - 1] == '\n') {
		buf[len - 1] = '\0';
	}

	LOG_WRN("%s", buf);
	return ret;
}
