/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include <zephyr/types.h>
#include <zephyr/ztest.h>

#include <zephyr/bluetooth/hci_types.h>

#include "hal/ccm.h"

#include "util/util.h"
#include "util/mem.h"
#include "util/memq.h"

#include "pdu_df.h"
#include "pdu_vendor.h"
#include "pdu.h"

#include "lll.h"
#include "lll_adv_types.h"
#include "lll_adv.h"
#include "lll_adv_pdu.h"
#include "lll_adv_internal.h"

/* Tests of the advertising PDU double buffer, struct lll_adv_pdu, used to
 * update advertising PDUs from ULL (thread context) while LLL (radio ISR
 * context) is transmitting them.
 *
 * ULL updates a PDU with lll_adv_pdu_alloc(), writes the PDU and commits it
 * with lll_adv_pdu_enqueue(). LLL picks the latest committed PDU with
 * lll_adv_pdu_latest_get() at the start of each radio event, and on each
 * primary advertising channel within a radio event.
 *
 * LLL preempts ULL at any instruction. The test hooks cpu_dmb() which in
 * lll_adv_pdu_alloc() separates the store reverting pdu->last from the
 * re-read of pdu->first, and runs LLL there:
 *
 *   ULL lll_adv_pdu_alloc()            LLL lll_adv_pdu_latest_get()
 *
 *   (1) first = pdu->first;            <-- LLL before (2)
 *       last = pdu->last;
 *   (2) pdu->last = first;
 *       cpu_dmb();                     <-- LLL after (2)
 *   (3) first_latest = pdu->first;
 *       if (first_latest != first) {
 *   (4)         pdu->last = last;
 *       }
 *
 * ULL stores constant values in (2) and (4), hence LLL running between (1)
 * and (2) leaves the same memory state as running LLL in the hook with
 * pdu->last temporarily set back to the value ULL is about to overwrite.
 */

#define PDU_LEN_INIT 0U
#define PDU_LEN_U1   1U
#define PDU_LEN_U2   2U

#define LLL_EVENT_MAX 4U

static struct lll_adv_pdu adv_pdu;

/* PDUs returned to LLL by each call to lll_adv_pdu_latest_get() */
static struct pdu_adv *lll_tx_pdu[LLL_EVENT_MAX];
static uint8_t lll_tx_count;

enum lll_preempt {
	LLL_PREEMPT_NONE,
	LLL_PREEMPT_BEFORE_REVERT,
	LLL_PREEMPT_AFTER_REVERT,
	LLL_PREEMPT_BEFORE_AND_AFTER_REVERT,
};

static enum lll_preempt lll_preempt;

static struct pdu_adv *lll_event(void)
{
	struct pdu_adv *pdu;
	uint8_t is_modified = 0U;

	zassert_true(lll_tx_count < LLL_EVENT_MAX);

	pdu = lll_adv_pdu_latest_get(&adv_pdu, &is_modified);
	lll_tx_pdu[lll_tx_count++] = pdu;

	return pdu;
}

void test_cpu_dmb_hook(void)
{
	enum lll_preempt preempt = lll_preempt;
	uint8_t last_ull;

	lll_preempt = LLL_PREEMPT_NONE;

	if ((preempt == LLL_PREEMPT_BEFORE_REVERT) ||
	    (preempt == LLL_PREEMPT_BEFORE_AND_AFTER_REVERT)) {
		/* LLL ran between (1) and (2): undo the ULL store (2), run
		 * LLL, then redo the ULL store (2).
		 */
		last_ull = adv_pdu.last;
		adv_pdu.last = (adv_pdu.first == 0U) ? 1U : 0U;
		(void)lll_event();
		adv_pdu.last = last_ull;
	}

	if ((preempt == LLL_PREEMPT_AFTER_REVERT) ||
	    (preempt == LLL_PREEMPT_BEFORE_AND_AFTER_REVERT)) {
		/* LLL ran between (2) and (3) */
		(void)lll_event();
	}
}

static struct pdu_adv *ull_update(uint8_t len)
{
	struct pdu_adv *pdu;
	uint8_t idx;

	pdu = lll_adv_pdu_alloc(&adv_pdu, &idx);
	zassert_not_null(pdu);

	pdu->len = len;
	lll_adv_pdu_enqueue(&adv_pdu, idx);

	return pdu;
}

static void adv_pdu_setup(void *data)
{
	int err;

	ARG_UNUSED(data);

	err = lll_adv_init();
	zassert_equal(err, 0);

	err = lll_adv_data_reset(&adv_pdu);
	zassert_equal(err, 0);

	err = lll_adv_data_init(&adv_pdu);
	zassert_equal(err, 0);

	lll_preempt = LLL_PREEMPT_NONE;
	lll_tx_count = 0U;
}

/* +-----+                 +-------------+               +-------------+
 * | UT  |                 | ULL         |               | LLL         |
 * +-----+                 +-------------+               +-------------+
 *    |                           |                             |
 *    | Update ADV PDU (U1)       |                             |
 *    |-------------------------->|                             |
 *    |                           | lll_adv_pdu_alloc()         |
 *    |                           | lll_adv_pdu_enqueue()       |
 *    |                           |                             |
 *    | Radio event               |                             |
 *    |-------------------------------------------------------->|
 *    |                           |    lll_adv_pdu_latest_get() |
 *    |                           |                     Tx (U1) |
 *    |                           |                             |
 *    | Radio event               |                             |
 *    |-------------------------------------------------------->|
 *    |                           |    lll_adv_pdu_latest_get() |
 *    |                           |                     Tx (U1) |
 *    |                           |                             |
 */
ZTEST(adv_pdu, test_adv_pdu_update)
{
	struct pdu_adv *pdu_init;
	struct pdu_adv *pdu_u1;

	pdu_init = (void *)adv_pdu.pdu[adv_pdu.first];

	pdu_u1 = ull_update(PDU_LEN_U1);
	zassert_not_equal(pdu_u1, pdu_init);

	zassert_equal_ptr(lll_event(), pdu_u1);
	zassert_equal_ptr(lll_event(), pdu_u1);

	/* Initial PDU returned to ULL, U1 in use by LLL */
	zassert_equal(lll_adv_free_pdu_fifo_count_get(), 1U);
	zassert_equal(pdu_u1->len, PDU_LEN_U1);
}

/* LLL consumes U1 before ULL reverts the pending U1 in lll_adv_pdu_alloc(),
 * ULL writes U2 into the other buffer.
 *
 * +-----+                 +-------------+               +-------------+
 * | UT  |                 | ULL         |               | LLL         |
 * +-----+                 +-------------+               +-------------+
 *    |                           |                             |
 *    | Update ADV PDU (U1)       |                             |
 *    |-------------------------->|                             |
 *    |                           | lll_adv_pdu_alloc()         |
 *    |                           | lll_adv_pdu_enqueue()       |
 *    |                           |                             |
 *    | Update ADV PDU (U2)       |                             |
 *    |-------------------------->|                             |
 *    |                           | lll_adv_pdu_alloc()         |
 *    |                           | (1) read first, last        |
 *    |                           |                             |
 *    |                           |     Radio event (preempt)   |
 *    |                           |<----------------------------|
 *    |                           |    lll_adv_pdu_latest_get() |
 *    |                           |                     Tx (U1) |
 *    |                           |                             |
 *    |                           | (2) revert last             |
 *    |                           | (3) first changed           |
 *    |                           | (4) restore last            |
 *    |                           | lll_adv_pdu_enqueue()       |
 *    |                           |                             |
 *    | Radio event               |                             |
 *    |-------------------------------------------------------->|
 *    |                           |    lll_adv_pdu_latest_get() |
 *    |                           |                     Tx (U2) |
 *    |                           |                             |
 */
ZTEST(adv_pdu, test_adv_pdu_update_pending_lll_before_revert)
{
	struct pdu_adv *pdu_u1;
	struct pdu_adv *pdu_u2;

	pdu_u1 = ull_update(PDU_LEN_U1);

	lll_preempt = LLL_PREEMPT_BEFORE_REVERT;
	pdu_u2 = ull_update(PDU_LEN_U2);
	zassert_not_equal(pdu_u2, pdu_u1, "ULL modified the PDU in use by LLL");

	zassert_equal(lll_tx_count, 1U);
	zassert_equal_ptr(lll_tx_pdu[0], pdu_u1);
	zassert_equal(pdu_u1->len, PDU_LEN_U1);

	zassert_equal_ptr(lll_event(), pdu_u2);
	zassert_equal(pdu_u2->len, PDU_LEN_U2);
}

/* LLL runs after ULL reverts the pending U1 in lll_adv_pdu_alloc(), LLL
 * keeps the initial PDU and ULL overwrites U1 with U2 in place.
 *
 * +-----+                 +-------------+               +-------------+
 * | UT  |                 | ULL         |               | LLL         |
 * +-----+                 +-------------+               +-------------+
 *    |                           |                             |
 *    | Update ADV PDU (U1)       |                             |
 *    |-------------------------->|                             |
 *    |                           | lll_adv_pdu_alloc()         |
 *    |                           | lll_adv_pdu_enqueue()       |
 *    |                           |                             |
 *    | Update ADV PDU (U2)       |                             |
 *    |-------------------------->|                             |
 *    |                           | lll_adv_pdu_alloc()         |
 *    |                           | (1) read first, last        |
 *    |                           | (2) revert last             |
 *    |                           |                             |
 *    |                           |     Radio event (preempt)   |
 *    |                           |<----------------------------|
 *    |                           |    lll_adv_pdu_latest_get() |
 *    |                           |                   Tx (init) |
 *    |                           |                             |
 *    |                           | (3) first unchanged         |
 *    |                           | lll_adv_pdu_enqueue()       |
 *    |                           |                             |
 *    | Radio event               |                             |
 *    |-------------------------------------------------------->|
 *    |                           |    lll_adv_pdu_latest_get() |
 *    |                           |                     Tx (U2) |
 *    |                           |                             |
 */
ZTEST(adv_pdu, test_adv_pdu_update_pending_lll_after_revert)
{
	struct pdu_adv *pdu_init;
	struct pdu_adv *pdu_u1;
	struct pdu_adv *pdu_u2;

	pdu_init = (void *)adv_pdu.pdu[adv_pdu.first];

	pdu_u1 = ull_update(PDU_LEN_U1);

	lll_preempt = LLL_PREEMPT_AFTER_REVERT;
	pdu_u2 = ull_update(PDU_LEN_U2);
	zassert_equal_ptr(pdu_u2, pdu_u1);

	zassert_equal(lll_tx_count, 1U);
	zassert_equal_ptr(lll_tx_pdu[0], pdu_init);
	zassert_equal(pdu_init->len, PDU_LEN_INIT);

	zassert_equal_ptr(lll_event(), pdu_u2);
	zassert_equal(pdu_u2->len, PDU_LEN_U2);
}

/* LLL consumes U1 before ULL reverts the pending U1 in lll_adv_pdu_alloc(),
 * and LLL runs again, e.g. on the next primary advertising channel, after ULL
 * reverted pdu->last.
 *
 * The second LLL execution sees first != last, releases U1 that it is
 * transmitting into the PDU free FIFO, and switches to the buffer index whose
 * PDU it released on the first execution, i.e. it gets a NULL PDU.
 *
 * +-----+                 +-------------+               +-------------+
 * | UT  |                 | ULL         |               | LLL         |
 * +-----+                 +-------------+               +-------------+
 *    |                           |                             |
 *    | Update ADV PDU (U1)       |                             |
 *    |-------------------------->|                             |
 *    |                           | lll_adv_pdu_alloc()         |
 *    |                           | lll_adv_pdu_enqueue()       |
 *    |                           |                             |
 *    | Update ADV PDU (U2)       |                             |
 *    |-------------------------->|                             |
 *    |                           | lll_adv_pdu_alloc()         |
 *    |                           | (1) read first, last        |
 *    |                           |                             |
 *    |                           |     Radio event (preempt)   |
 *    |                           |<----------------------------|
 *    |                           |    lll_adv_pdu_latest_get() |
 *    |                           |                     Tx (U1) |
 *    |                           |                             |
 *    |                           | (2) revert last             |
 *    |                           |                             |
 *    |                           |        Next chan. (preempt) |
 *    |                           |<----------------------------|
 *    |                           |    lll_adv_pdu_latest_get() |
 *    |                           |       first != last,        |
 *    |                           |       U1 released to FIFO   |
 *    |                           |        Tx (NULL), expected  |
 *    |                           |                     Tx (U1) |
 *    |                           |                             |
 *    |                           | (3) first unchanged         |
 *    |                           | lll_adv_pdu_enqueue()       |
 *    |                           |                             |
 *    | Radio event               |                             |
 *    |-------------------------------------------------------->|
 *    |                           |    lll_adv_pdu_latest_get() |
 *    |                           |                     Tx (U2) |
 *    |                           |                             |
 */
ZTEST(adv_pdu, test_adv_pdu_update_pending_lll_before_and_after_revert)
{
	struct pdu_adv *pdu_u1;
	struct pdu_adv *pdu_u2;
	uint32_t free_count;

	pdu_u1 = ull_update(PDU_LEN_U1);

	lll_preempt = LLL_PREEMPT_BEFORE_AND_AFTER_REVERT;
	pdu_u2 = ull_update(PDU_LEN_U2);

	zassert_equal(lll_tx_count, 2U);
	zassert_equal_ptr(lll_tx_pdu[0], pdu_u1);
	zassert_not_null(lll_tx_pdu[1], "LLL switched to a buffer index without PDU");
	zassert_equal_ptr(lll_tx_pdu[1], pdu_u1,
			  "LLL switched away from the PDU it is transmitting");

	/* Only the initial PDU is released, U1 is in use by LLL */
	free_count = lll_adv_free_pdu_fifo_count_get();
	zassert_equal(free_count, 1U, "PDU in use by LLL released (%u)", free_count);

	zassert_not_equal(pdu_u2, pdu_u1, "ULL modified the PDU in use by LLL");
	zassert_equal(pdu_u1->len, PDU_LEN_U1);

	zassert_equal_ptr(lll_event(), pdu_u2);
	zassert_equal(pdu_u2->len, PDU_LEN_U2);
}

ZTEST_SUITE(adv_pdu, NULL, NULL, adv_pdu_setup, NULL, NULL);
