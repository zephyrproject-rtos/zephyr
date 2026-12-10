/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(npf_rate_limit, CONFIG_NET_PKT_FILTER_LOG_LEVEL);

#include <zephyr/kernel.h>
#include <zephyr/net/net_log.h>
#include <zephyr/net/net_pkt_filter.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/math_extras.h>

/* Conditions that limit the rate of the packets they are evaluated for, with
 * a token bucket: a packet needs credit, which is given back as time passes.
 */

/* Take the credit for one packet. Returns false and takes nothing if there
 * is not enough of it, which means that the packet is over the limit.
 */
static bool rate_limit_take(struct npf_test *test)
{
	struct npf_test_rate_limit *limit = CONTAINER_OF(test, struct npf_test_rate_limit, test);
	bool within = false;

	/* The rule list has a lock of its own, but the condition may be used
	 * in the rules of more than one list.
	 */
	K_SPINLOCK(&limit->lock) {
		/* Read the time with the lock held, so that it never goes
		 * backwards from one update of the credit to the next.
		 */
		uint64_t now = (uint64_t)k_uptime_ticks();
		uint64_t credit = limit->credit;
		uint64_t gain;

		/* Each tick since the last update adds as much credit as the
		 * rate is. The credit is never above its maximum, so the
		 * subtraction does not wrap and the addition does not
		 * overflow.
		 */
		if (u64_mul_overflow(now - limit->last, limit->rate, &gain) ||
		    gain >= limit->credit_max - credit) {
			credit = limit->credit_max;
		} else {
			credit += gain;
		}

		within = credit >= limit->cost;
		if (within) {
			credit -= limit->cost;
		}

		limit->credit = credit;
		limit->last = now;
	}

	NET_DBG("limit %p within %d", limit, within);

	return within;
}

bool npf_rate_limit_match(struct npf_test *test, struct net_pkt *pkt)
{
	ARG_UNUSED(pkt);

	return rate_limit_take(test);
}

bool npf_rate_limit_over(struct npf_test *test, struct net_pkt *pkt)
{
	ARG_UNUSED(pkt);

	return !rate_limit_take(test);
}
