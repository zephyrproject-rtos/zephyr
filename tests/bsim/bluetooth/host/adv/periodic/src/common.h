/**
 * Common functions and helpers
 *
 * Copyright (c) 2023 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_TEST_BSIM_BT_AUDIO_TEST_
#define ZEPHYR_TEST_BSIM_BT_AUDIO_TEST_

#include <stdint.h>

#include <zephyr/bluetooth/gap.h>

extern uint8_t mfg_data[254];

/* per_adv_long_data_aux_ptr: the AUX_SYNC_IND gets longer when the ADI is added at the start of
 * periodic advertising and, for six periodic advertising events, when a channel map update adds
 * an indication to the ACAD. The AUX_CHAIN_IND that its AuxPtr refers to then starts later. Both
 * devices act at fixed uptimes, because the advertiser gets no event when the scanner has
 * synchronized. The advertiser stops extended advertising at AUX_PTR_START_MS, because its events
 * make the scanner miss parts of the periodic advertising train. From then to AUX_PTR_END_MS the
 * scanner expects a report with all of the data at least every AUX_PTR_REPORT_TIMEOUT_MS, which
 * allows one periodic advertising event without a report.
 */
#define AUX_PTR_INTERVAL_MS       BT_GAP_PER_ADV_INTERVAL_TO_MS(BT_GAP_PER_ADV_SLOW_INT_MAX)
#define AUX_PTR_REPORT_TIMEOUT_MS (5U * AUX_PTR_INTERVAL_MS / 2U)
/* The scanner gets the SyncInfo in the first interval and the AUX_SYNC_IND at the end of it */
#define AUX_PTR_START_MS          (2U * AUX_PTR_INTERVAL_MS)
/* More than the report timeout after the start: the ADI is checked before the channel map is set */
#define AUX_PTR_CHAN_MAP_MS       (AUX_PTR_START_MS + 3U * AUX_PTR_INTERVAL_MS)
/* Six periodic advertising events with the indication and one without it */
#define AUX_PTR_END_MS            (AUX_PTR_CHAN_MAP_MS + 7U * AUX_PTR_INTERVAL_MS)
/* What set_per_adv_data() sets: two AD structures with mfg_data, which needs two AUX_CHAIN_IND */
#define AUX_PTR_DATA_LEN          (2U * (2U + sizeof(mfg_data)))

/* per_adv_sync_term_leak: a terminate while the sync's chain is still being received strands the
 * auxiliary context. On nrf52_bsim the chain (two AUX_CHAIN_IND on 2M) ends 1.7 ms after the
 * synced callback, and terminates from the callback to then strand it. The scanner terminates
 * 0 to TERM_LEAK_SPAN_US after the callback, one step later on each sync, and syncs once per
 * periodic interval (BT_LE_PER_ADV_DEFAULT: at most BT_GAP_PER_ADV_SLOW_INT_MAX).
 */
#define TERM_LEAK_SPAN_US     2000U
#define TERM_LEAK_STEP_US     100U
#define TERM_LEAK_ITERATIONS  (TERM_LEAK_SPAN_US / TERM_LEAK_STEP_US + 1U)
#define TERM_LEAK_INTERVAL_MS BT_GAP_PER_ADV_INTERVAL_TO_MS(BT_GAP_PER_ADV_SLOW_INT_MAX)
/* A sync establishes at the next AUX_SYNC_IND; two intervals allow one missed */
#define TERM_LEAK_TIMEOUT_MS  (2U * TERM_LEAK_INTERVAL_MS)
/* The advertiser outlives the sweep: one interval for the scan that finds it, one per iteration */
#define TERM_LEAK_ADV_MS      ((TERM_LEAK_ITERATIONS + 1U) * TERM_LEAK_INTERVAL_MS)

#endif /* ZEPHYR_TEST_BSIM_BT_AUDIO_TEST_ */
