/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <cbs_accounting.h>
#include <limits.h>

bool z_cbs_init(struct z_cbs_account *s, uint32_t budget, uint32_t period)
{
	if (budget == 0U || period == 0U || budget > period) {
		return false;
	}

	*s = (struct z_cbs_account){ .budget = budget, .period = period };
	return true;
}

bool z_cbs_activate(struct z_cbs_account *s, uint64_t now)
{
	if (s->active || now < s->last_event) {
		return false;
	}

	bool reset = s->deadline <= now;

	if (!reset) {
		uint64_t until = s->deadline - now;

		/* If until exceeds period, the remaining bandwidth is already
		 * smaller than the reservation. Otherwise both products fit.
		 */
		reset = until <= s->period &&
			(uint64_t)s->remaining * s->period >= until * s->budget;
	}

	if (reset) {
		if (now > UINT64_MAX - s->period) {
			return false;
		}
		s->remaining = s->budget;
		s->deadline = now + s->period;
	}

	s->active = true;
	s->last_event = now;
	return true;
}

bool z_cbs_dispatch(struct z_cbs_account *s, uint64_t now)
{
	if (!s->active || s->running || now < s->last_event) {
		return false;
	}

	s->started = now;
	s->last_event = now;
	s->running = true;
	return true;
}

bool z_cbs_account_until(struct z_cbs_account *s, uint64_t now)
{
	if (!s->running || now < s->started) {
		return false;
	}

	uint64_t elapsed = now - s->started;

	if (elapsed < s->remaining) {
		s->remaining -= (uint32_t)elapsed;
	} else {
		uint64_t excess = elapsed - s->remaining;
		uint64_t periods = 1U + excess / s->budget;

		/* Check before mutating state; remaining is always positive. */
		if (periods > (UINT64_MAX - s->deadline) / s->period) {
			return false;
		}

		s->deadline += periods * s->period;
		s->remaining = s->budget - (uint32_t)(excess % s->budget);
	}

	s->started = now;
	s->last_event = now;
	return true;
}

bool z_cbs_preempt(struct z_cbs_account *s, uint64_t now)
{
	if (!z_cbs_account_until(s, now)) {
		return false;
	}

	s->running = false;
	return true;
}

bool z_cbs_block(struct z_cbs_account *s, uint64_t now)
{
	if (!s->active || now < s->last_event) {
		return false;
	}

	if (s->running) {
		if (!z_cbs_preempt(s, now)) {
			return false;
		}
	}

	s->active = false;
	s->last_event = now;
	return true;
}

bool z_cbs_deadline_delta(const struct z_cbs_account *s, uint64_t now, uint32_t *delta)
{
	if (!s->active || now < s->last_event) {
		return false;
	}

	uint64_t distance = s->deadline > now ? s->deadline - now : 0U;

	if (distance > (uint64_t)INT32_MAX / 2U) {
		return false;
	}

	*delta = (uint32_t)distance;
	return true;
}
