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

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/net/stun.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/util.h>

/* RFC 8489 section 6.2.1: the initial RTO, Rc and Rm. */
#define RTO_MS         ((uint32_t)CONFIG_STUN_RTO_MS)
#define MAX_TRANSMITS  ((uint32_t)CONFIG_STUN_MAX_TRANSMITS)
#define FINAL_WAIT_RTO ((uint32_t)CONFIG_STUN_FINAL_WAIT_RTO)

/* The values a caller may give, which are the ranges of the Kconfig options. */
#define RTO_MIN_MS        500U
#define RTO_MAX_MS        60000U
#define MAX_TRANSMITS_MAX 16U

/* No interval, the RTO doubled up to Rc - 1 times or Rm times the RTO, exceeds
 * the signed difference deadline_reached() takes.
 */
BUILD_ASSERT(((uint64_t)RTO_MS << (MAX_TRANSMITS - 1U)) <= INT32_MAX);
BUILD_ASSERT((uint64_t)RTO_MS * FINAL_WAIT_RTO <= INT32_MAX);
BUILD_ASSERT(((uint64_t)RTO_MAX_MS << (MAX_TRANSMITS_MAX - 1U)) <= INT32_MAX);
BUILD_ASSERT((uint64_t)RTO_MAX_MS * UINT8_MAX <= INT32_MAX);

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
	if (timer->attempt >= timer->max_transmits) {
		return timer->rto_ms * timer->final_wait_rto;
	}
	return timer->rto_ms << (timer->attempt - 1U);
}

int stun_txn_timer_start(struct stun_txn_timer *timer, uint32_t now_ms,
			 const struct stun_txn_timer_params *params)
{
	__ASSERT_NO_MSG(timer != NULL);

	if (params == NULL) {
		timer->rto_ms = RTO_MS;
		timer->max_transmits = (uint8_t)MAX_TRANSMITS;
		timer->final_wait_rto = (uint8_t)FINAL_WAIT_RTO;
	} else {
		if (params->rto_ms < RTO_MIN_MS || params->rto_ms > RTO_MAX_MS ||
		    params->max_transmits == 0U || params->max_transmits > MAX_TRANSMITS_MAX ||
		    params->final_wait_rto == 0U) {
			return -EINVAL;
		}
		timer->rto_ms = params->rto_ms;
		timer->max_transmits = params->max_transmits;
		timer->final_wait_rto = params->final_wait_rto;
	}
	timer->attempt = 1U;
	timer->deadline_ms = now_ms + retransmit_interval_ms(timer);
	return 0;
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
	if (timer->attempt >= timer->max_transmits) {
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
