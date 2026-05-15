/*
 * Copyright (c) 2018-2019 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <errno.h>

#include <zephyr/toolchain.h>

#include "hal/ccm.h"
#include "hal/radio.h"
#include "hal/ticker.h"

#include "util/memq.h"

#include "ticker/ticker.h"

#include "pdu_df.h"
#include "pdu_vendor.h"
#include "pdu.h"

#include "lll/lll_prof_internal.h"

#include "lll.h"

#include "hal/debug.h"

/* Below profiling measurements using a sample with:
 * 1 connectable legacy advertising or 1 peripheral ACL,
 * plus
 * 3 extended advertising sets, scanning on 2M PHY, scanning on Coded PHY, and
 * 2 auxiliary scan set.
 */
#if defined(CONFIG_SOC_SERIES_NRF54H)
#define LLL_PROF_RADIO_MAX_US    153  /* Max. Radio Rx/Tx ISR, O(1)*/
#define LLL_PROF_LLL_MAX_US      275  /* Max. LLL prepare, O(1) */
#define LLL_PROF_ULL_HIGH_MAX_US 611  /* Max. Radio + LLL + ULL High, O(1) */
#define LLL_PROF_ULL_LOW_MAX_US  733  /* Max. ULL Low, O(n) n is ticker nodes */
#elif defined(CONFIG_SOC_COMPATIBLE_NRF54LX) && !defined(CONFIG_RISCV)
#define LLL_PROF_RADIO_MAX_US    92   /* Max. Radio Rx/Tx ISR, O(1)*/
#define LLL_PROF_LLL_MAX_US      92   /* Max. LLL prepare, O(1) */
#define LLL_PROF_ULL_HIGH_MAX_US 428  /* Max. Radio + LLL + ULL High, O(1) */
#define LLL_PROF_ULL_LOW_MAX_US  763  /* Max. ULL Low, O(n) n is ticker nodes */
#else /* !CONFIG_SOC_COMPATIBLE_NRF54LX */
#define LLL_PROF_RADIO_MAX_US    123  /* Max. Radio Rx/Tx ISR, O(1)*/
#define LLL_PROF_LLL_MAX_US      123  /* Max. LLL prepare, O(1) */
#define LLL_PROF_ULL_HIGH_MAX_US 733  /* Max. Radio + LLL + ULL High, O(1) */
#define LLL_PROF_ULL_LOW_MAX_US  1730 /* Max. ULL Low, O(n) n is ticker nodes */
#endif /* !CONFIG_SOC_COMPATIBLE_NRF54LX */

#define LLL_PROF_ASSERT(_val, _max) \
	{ \
		LL_ASSERT_MSG(((_val) <= (_max)), \
			      "%s: %u (%u), %u (%u), %u (%u), %u (%u)\n", __func__, \
			      HAL_TICKER_TICKS_TO_US(cputime_ticks_radio), \
			      LLL_PROF_RADIO_MAX_US, \
			      HAL_TICKER_TICKS_TO_US(cputime_ticks_lll), \
			      LLL_PROF_LLL_MAX_US, \
			      HAL_TICKER_TICKS_TO_US(cputime_ticks_ull_high), \
			      LLL_PROF_ULL_HIGH_MAX_US, \
			      HAL_TICKER_TICKS_TO_US(cputime_ticks_ull_low), \
			      LLL_PROF_ULL_LOW_MAX_US); \
	}

static int send(struct node_rx_pdu *rx);
static uint16_t latency_get(void);
static inline void sample(uint32_t *timestamp);
static inline void sample_ticks(uint32_t *timestamp_ticks);
static inline void delta(uint32_t timestamp, uint16_t *cputime);
static inline void delta_ticks(uint32_t timestamp_ticks, uint16_t *cputime_ticks);

static uint32_t timestamp_radio;
static uint32_t timestamp_lll;
static uint32_t timestamp_ull_high;
static uint32_t timestamp_ull_low;
static uint16_t cputime_radio;
static uint16_t cputime_lll;
static uint16_t cputime_ull_high;
static uint16_t cputime_ull_low;
static uint16_t latency_min = UINT16_MAX;
static uint16_t latency_max;
static uint16_t latency_prev;
static uint16_t cputime_min = UINT16_MAX;
static uint16_t cputime_max;
static uint16_t cputime_prev;
static uint32_t timestamp_latency;
static bool latency_valid;

static uint32_t timestamp_ticks_radio;
static uint32_t timestamp_ticks_lll;
static uint32_t timestamp_ticks_ull_high;
static uint32_t timestamp_ticks_ull_low;
static uint16_t cputime_ticks_radio;
static uint16_t cputime_ticks_lll;
static uint16_t cputime_ticks_ull_high;
static uint16_t cputime_ticks_ull_low;
static uint16_t cputime_ticks_overhead;
static uint16_t cputime_ticks_overhead_max;

void lll_prof_enter_radio(void)
{
	sample(&timestamp_radio);
	sample_ticks(&timestamp_ticks_radio);
}

void lll_prof_exit_radio(void)
{
	delta(timestamp_radio, &cputime_radio);
	delta_ticks(timestamp_ticks_radio, &cputime_ticks_radio);
	LLL_PROF_ASSERT(cputime_ticks_radio, HAL_TICKER_US_TO_TICKS(LLL_PROF_RADIO_MAX_US));
}

uint16_t lll_prof_radio_get(void)
{
	return HAL_TICKER_TICKS_TO_US(cputime_ticks_radio);
}

void lll_prof_enter_lll(void)
{
	sample(&timestamp_lll);
	sample_ticks(&timestamp_ticks_lll);
}

void lll_prof_exit_lll(void)
{
	delta(timestamp_lll, &cputime_lll);
	delta_ticks(timestamp_ticks_lll, &cputime_ticks_lll);
	LLL_PROF_ASSERT(cputime_ticks_lll, HAL_TICKER_US_TO_TICKS(LLL_PROF_LLL_MAX_US));
}

uint16_t lll_prof_lll_get(void)
{
	return HAL_TICKER_TICKS_TO_US(cputime_ticks_lll);
}

void lll_prof_enter_ull_high(void)
{
	sample(&timestamp_ull_high);
	sample_ticks(&timestamp_ticks_ull_high);
}

void lll_prof_exit_ull_high(void)
{
	delta(timestamp_ull_high, &cputime_ull_high);
	delta_ticks(timestamp_ticks_ull_high, &cputime_ticks_ull_high);
	LLL_PROF_ASSERT(cputime_ticks_ull_high, HAL_TICKER_US_TO_TICKS(LLL_PROF_ULL_HIGH_MAX_US));
}

uint16_t lll_prof_ull_high_get(void)
{
	return HAL_TICKER_TICKS_TO_US(cputime_ticks_ull_high);
}

void lll_prof_enter_ull_low(void)
{
	sample(&timestamp_ull_low);
	sample_ticks(&timestamp_ticks_ull_low);
}

void lll_prof_exit_ull_low(void)
{
	delta(timestamp_ull_low, &cputime_ull_low);
	delta_ticks(timestamp_ticks_ull_low, &cputime_ticks_ull_low);
	LLL_PROF_ASSERT(cputime_ticks_ull_low, HAL_TICKER_US_TO_TICKS(LLL_PROF_ULL_LOW_MAX_US));
}

uint16_t lll_prof_ull_low_get(void)
{
	return HAL_TICKER_TICKS_TO_US(cputime_ticks_ull_low);
}

void lll_prof_overhead(uint16_t overhead_ticks)
{
	cputime_ticks_overhead = overhead_ticks;
	if (overhead_ticks > cputime_ticks_overhead_max) {
		cputime_ticks_overhead_max = overhead_ticks;
	}
}

void lll_prof_latency_capture(void)
{
	/* sample the packet timer, use it to calculate ISR latency
	 * and generate the profiling event at the end of the ISR.
	 */
	radio_tmr_sample();

	/* Initialize so that if we call lll_prof_latency_get before it is
	 * set, we can set it.
	 */
	timestamp_latency = UINT16_MAX;

	/* Latency is valid unless invalidated, i.e. on-air packet END
	 * timestamp has been captured.
	 */
	latency_valid = true;
}

void lll_prof_latency_invalidate(void)
{
	/* No on-air packet END timestamp captured, the ISR entry sample is
	 * used only to measure the ISR CPU time.
	 */
	latency_valid = false;
}

uint16_t lll_prof_latency_get(void)
{
	uint16_t latency;

	/* No on-air packet END timestamp captured, latency not measured */
	if (!latency_valid) {
		return 0U;
	}

	/* We are here before latency timestamp was fetched */
	if (timestamp_latency == UINT16_MAX) {
		/* get the ISR latency sample */
		timestamp_latency = radio_tmr_sample_get();
	}

	/* Get the elapsed time in us since on-air radio packet end to ISR
	 * entry.
	 */
	latency = latency_get();

	return latency;
}

#if defined(HAL_RADIO_GPIO_HAVE_PA_PIN)
static uint32_t timestamp_radio_end;

void lll_prof_radio_end_backup(void)
{
	/* PA enable is overwriting packet end used in ISR profiling, hence
	 * back it up for later use.
	 */
	timestamp_radio_end = radio_tmr_end_get();
}
#endif /* !HAL_RADIO_GPIO_HAVE_PA_PIN */

void lll_prof_cputime_capture(void)
{
	/* We are here before latency timestamp was fetched */
	if (latency_valid) {
		if (timestamp_latency == UINT16_MAX) {
			/* get the ISR latency sample */
			timestamp_latency = radio_tmr_sample_get();
		}
	} else {
		sample(&timestamp_latency);
	}

	/* sample the packet timer again, use it to calculate ISR execution time
	 * and use it in profiling event
	 */
	radio_tmr_sample();
}

uint16_t lll_prof_cputime_get(void)
{
	uint16_t cputime;

	/* calculate the elapsed time in us since ISR entry */
	cputime = radio_tmr_sample_get() - timestamp_latency;

	return cputime;
}

void lll_prof_send(void)
{
	struct node_rx_pdu *rx;

	rx = lll_prof_reserve();
	lll_prof_reserve_send(rx);
}

struct node_rx_pdu *lll_prof_reserve(void)
{
	struct node_rx_pdu *rx;

	rx = ull_pdu_rx_alloc_peek(3);
	if (rx != NULL) {
		(void)ull_pdu_rx_alloc();
	}

	return rx;
}

void lll_prof_reserve_send(struct node_rx_pdu *rx)
{
	int err;

	err = send(rx);
	if ((err != 0) && (rx != NULL)) {
		rx->hdr.type = NODE_RX_TYPE_RELEASE;

		ull_rx_put_sched(rx->hdr.link, rx);
	}
}

static int send(struct node_rx_pdu *rx)
{
	uint16_t latency, cputime, prev;
	struct pdu_data *pdu;
	struct profile *p;
	uint8_t chg = 0U;

	if (latency_valid) {
		/* Latency consumed, require a new capture before it is measured again */
		latency_valid = false;

		/* We are here before latency timestamp was fetched */
		if (timestamp_latency == UINT16_MAX) {
			/* get the ISR latency sample */
			timestamp_latency = radio_tmr_sample_get();
		}

		/* Get the elapsed time in us since on-air radio packet end to
		 * ISR entry.
		 */
		latency = latency_get();

		/* check changes in min, avg and max of latency */
		if (latency > latency_max) {
			latency_max = latency;
			chg = 1U;
		}
		if (latency < latency_min) {
			latency_min = latency;
			chg = 1U;
		}

		/* check for +/- 1us change */
		prev = ((uint16_t)latency_prev + latency) >> 1;
		if (prev != latency_prev) {
			latency_prev = latency;
			chg = 1U;
		}
	} else {
		/* Latency not measured, no on-air packet END timestamp */
		latency = 0U;
	}

	/* ISR entry sample not fetched yet, as neither latency nor CPU time was
	 * captured in this ISR, capture them now.
	 */
	if (timestamp_latency == UINT16_MAX) {
		lll_prof_cputime_capture();
	}

	/* calculate the elapsed time in us since ISR entry */
	cputime = lll_prof_cputime_get();

	/* check changes in min, avg and max */
	if (cputime > cputime_max) {
		cputime_max = cputime;
		chg = 1U;
	}

	if (cputime < cputime_min) {
		cputime_min = cputime;
		chg = 1U;
	}

	/* check for +/- 1us change */
	prev = ((uint16_t)cputime_prev + cputime) >> 1;
	if (prev != cputime_prev) {
		cputime_prev = cputime;
		chg = 1U;
	}

	/* generate event if any change */
	if (!chg) {
		return -ENODATA;
	}

	/* Do not encode profile if no node rx allocated */
	if (rx == NULL) {
		return -ENOMEM;
	}

	/* Generate event with the allocated node rx */
	rx->hdr.type = NODE_RX_TYPE_PROFILE;
	rx->hdr.handle = NODE_RX_HANDLE_INVALID;

	pdu = (void *)rx->pdu;
	p = &pdu->profile;
	p->lcur = latency;
	p->lmin = latency_min;
	p->lmax = latency_max;
	p->cur = cputime;
	p->min = cputime_min;
	p->max = cputime_max;
	p->radio = cputime_radio;
	p->lll = cputime_lll;
	p->ull_high = cputime_ull_high;
	p->ull_low = cputime_ull_low;
	p->overhead = HAL_TICKER_TICKS_TO_US(cputime_ticks_overhead);
	p->overhead_max = HAL_TICKER_TICKS_TO_US(cputime_ticks_overhead_max);
	p->radio_ticks = cputime_ticks_radio;
	p->lll_ticks = cputime_ticks_lll;
	p->ull_high_ticks = cputime_ticks_ull_high;
	p->ull_low_ticks = cputime_ticks_ull_low;

	ull_rx_put_sched(rx->hdr.link, rx);

	return 0;
}

static uint16_t latency_get(void)
{
	uint16_t latency;

	/* calculate the elapsed time in us since on-air radio packet end
	 * to ISR entry
	 */
	if (!IS_ENABLED(CONFIG_BT_CTLR_SW_SWITCH_SINGLE_TIMER)) {
#if defined(HAL_RADIO_GPIO_HAVE_PA_PIN)
		latency = timestamp_latency - timestamp_radio_end;
#else /* !HAL_RADIO_GPIO_HAVE_PA_PIN */
		latency = timestamp_latency - radio_tmr_end_get();
#endif /* !HAL_RADIO_GPIO_HAVE_PA_PIN */
	} else {
		latency = timestamp_latency;
	}

	return latency;
}

static inline void sample(uint32_t *timestamp)
{
	radio_tmr_sample();
	*timestamp = radio_tmr_sample_get();
}

static inline void sample_ticks(uint32_t *timestamp_ticks)
{
	*timestamp_ticks = ticker_ticks_now_get();
}

static inline void delta(uint32_t timestamp, uint16_t *cputime)
{
	uint32_t delta;

	radio_tmr_sample();
	delta = radio_tmr_sample_get() - timestamp;
	if (delta < UINT16_MAX && delta > *cputime) {
		*cputime = delta;
	}
}

static inline void delta_ticks(uint32_t timestamp_ticks, uint16_t *cputime_ticks)
{
	uint32_t delta;

	delta = ticker_ticks_now_get() - timestamp_ticks;
	if (delta < UINT16_MAX && delta > *cputime_ticks) {
		*cputime_ticks = delta;
	}
}
