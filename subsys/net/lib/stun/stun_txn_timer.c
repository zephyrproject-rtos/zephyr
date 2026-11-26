/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-FileCopyrightText: Copyright (c) 2026 Kirill Shypachov
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Retransmission timer of a STUN request over UDP, RFC 8489 section 6.2.1. It
 * has no clock and sends nothing: the caller tells the time and acts on what
 * the timer returns.
 */

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/net/stun.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/util.h>

/* RFC 8489 section 6.2.1: the initial RTO, Rc and Rm. */
#define RTO_MS         ((uint32_t)CONFIG_STUN_RTO_MS)
#define MAX_TRANSMITS  ((uint32_t)CONFIG_STUN_MAX_TRANSMITS)
#define FINAL_WAIT_RTO ((uint32_t)CONFIG_STUN_FINAL_WAIT_RTO)

/* No interval, the RTO doubled up to Rc - 1 times or Rm times the RTO, exceeds
 * the signed difference deadline_reached() takes.
 */
BUILD_ASSERT(((uint64_t)RTO_MS << (MAX_TRANSMITS - 1U)) <= INT32_MAX);
BUILD_ASSERT((uint64_t)RTO_MS * FINAL_WAIT_RTO <= INT32_MAX);

/* Has the clock reached the deadline? Both wrap around together. */
static bool deadline_reached(uint32_t now_ms, uint32_t deadline_ms)
{
	return (int32_t)(now_ms - deadline_ms) >= 0;
}

/* How long to wait, in milliseconds, after transmission number timer->attempt
 * (RFC 8489 section 6.2.1): the RTO doubled for every transmission before it, or
 * Rm times the RTO after the last one.
 */
static uint32_t retransmit_interval_ms(const struct stun_txn_timer *timer)
{
	if (timer->attempt >= MAX_TRANSMITS) {
		return RTO_MS * FINAL_WAIT_RTO;
	}
	return RTO_MS << (timer->attempt - 1U);
}

void stun_txn_timer_start(struct stun_txn_timer *timer, uint32_t now_ms)
{
	__ASSERT_NO_MSG(timer != NULL);

	timer->attempt = 1U;
	timer->deadline_ms = now_ms + retransmit_interval_ms(timer);
}

enum stun_txn_timer_event stun_txn_timer_refresh(struct stun_txn_timer *timer, uint32_t now_ms)
{
	__ASSERT_NO_MSG(timer != NULL);

	/* A timer that was not started has nothing to send again. */
	if (timer->attempt == 0U) {
		return STUN_TXN_TIMER_TIMEOUT;
	}
	if (!deadline_reached(now_ms, timer->deadline_ms)) {
		return STUN_TXN_TIMER_WAIT;
	}
	if (timer->attempt >= MAX_TRANSMITS) {
		return STUN_TXN_TIMER_TIMEOUT;
	}

	/* The interval is counted from this transmission (RFC 8489 section 6.2.1: the
	 * intervals are between transmissions, and the final wait follows the
	 * last one). A caller that comes late moves the rest of the schedule
	 * with it; it does not get to send several times in a row to catch up.
	 */
	timer->attempt++;
	timer->deadline_ms = now_ms + retransmit_interval_ms(timer);
	return STUN_TXN_TIMER_RETRANSMIT;
}
