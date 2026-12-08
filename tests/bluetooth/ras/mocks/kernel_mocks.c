/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Kernel functions used by the RAS sources, for the unit_testing platform that has no kernel.
 * Work items run only when mock_kernel_advance_ms() moves the clock past their due time.
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "kernel_mocks.h"

#define MOCK_MAX_WORK 8

struct mock_work {
	struct k_work_delayable *dwork;
	k_ticks_t due;
};

static struct mock_work works[MOCK_MAX_WORK];
static k_ticks_t now;

static struct mock_work *work_find(const struct k_work_delayable *dwork)
{
	struct mock_work *found = NULL;

	for (size_t i = 0; i < ARRAY_SIZE(works) && found == NULL; i++) {
		if (works[i].dwork == dwork) {
			found = &works[i];
		}
	}

	return found;
}

void mock_kernel_reset(void)
{
	memset(works, 0, sizeof(works));
	now = 0;
}

void mock_kernel_advance_ms(uint32_t ms)
{
	struct mock_work *next;
	k_ticks_t end = now + k_ms_to_ticks_ceil64(ms);

	do {
		next = NULL;

		for (size_t i = 0; i < ARRAY_SIZE(works); i++) {
			if (works[i].dwork != NULL && works[i].due <= end &&
			    (next == NULL || works[i].due < next->due)) {
				next = &works[i];
			}
		}

		if (next != NULL) {
			struct k_work_delayable *dwork = next->dwork;

			now = MAX(now, next->due);
			next->dwork = NULL;
			dwork->work.handler(&dwork->work);
		}
	} while (next != NULL);

	now = end;
}

void k_work_init_delayable(struct k_work_delayable *dwork, k_work_handler_t handler)
{
	memset(dwork, 0, sizeof(*dwork));
	dwork->work.handler = handler;
}

int k_work_reschedule(struct k_work_delayable *dwork, k_timeout_t delay)
{
	struct mock_work *w = work_find(dwork);

	if (w == NULL) {
		w = work_find(NULL);
		zassert_not_null(w, "work table full");
		w->dwork = dwork;
	}

	w->due = now + delay.ticks;

	return 1;
}

int k_work_cancel_delayable(struct k_work_delayable *dwork)
{
	struct mock_work *w = work_find(dwork);

	if (w != NULL) {
		w->dwork = NULL;
	}

	return 0;
}

int k_mutex_lock(struct k_mutex *mutex, k_timeout_t timeout)
{
	ARG_UNUSED(mutex);
	ARG_UNUSED(timeout);

	return 0;
}

int k_mutex_unlock(struct k_mutex *mutex)
{
	ARG_UNUSED(mutex);

	return 0;
}
