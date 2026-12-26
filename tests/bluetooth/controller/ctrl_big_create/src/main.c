/*
 * Copyright (c) 2026 Jose M. Requena Plens
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/arch/common/ffs.h>
#include <zephyr/devicetree.h>
#include <zephyr/fff.h>
#include <zephyr/ztest.h>

/* Needs ARCH_STACK_PTR_ALIGN, which <zephyr/ztest.h> defines in a unit test */
#include <zephyr/bluetooth/iso.h>

/* No debug pins in a unit test */
#define DEBUG_RADIO_PREPARE_A(flag)
#define DEBUG_RADIO_START_A(flag)
#define DEBUG_RADIO_CLOSE_A(flag)

/* The unit under test, included to see its stream pool and BIG contexts */
#include "ll_sw/ull_adv_iso.c"

DEFINE_FFF_GLOBALS;

/* Called by LE Create BIG and LE Create BIG Test before checking Num_BIS */
FAKE_VALUE_FUNC(struct ll_adv_set *, ull_adv_is_created_get, uint8_t);

/* The first allocation once Num_BIS is accepted. Failing it ends the command
 * there, with Memory Capacity Exceeded, so that the rest of BIG creation is
 * not needed by this test.
 */
FAKE_VALUE_FUNC(void *, ll_rx_link_alloc);
FAKE_VOID_FUNC(ll_rx_link_release, memq_link_t *);

/* Referenced by the unit under test, never called by this test */
FAKE_VALUE_FUNC(uint32_t, isoal_get_wrapped_time_us, uint32_t, int32_t);
FAKE_VOID_FUNC(isoal_source_destroy, isoal_source_handle_t);
FAKE_VOID_FUNC(lll_adv_iso_create_prepare, void *);
FAKE_VOID_FUNC(lll_adv_iso_prepare, void *);
FAKE_VALUE_FUNC(int, lll_csrand_get, void *, size_t);
FAKE_VOID_FUNC(lll_disable, void *);
FAKE_VALUE_FUNC(uint8_t, ll_remove_iso_path, uint16_t, uint8_t);
FAKE_VOID_FUNC(ll_rx_put_sched, memq_link_t *, void *);
FAKE_VALUE_FUNC(uint32_t, mayfly_enqueue, uint8_t, uint8_t, uint8_t, struct mayfly *);
FAKE_VALUE_FUNC(memq_link_t *, memq_init, memq_link_t *, memq_link_t **, memq_link_t **);
FAKE_VALUE_FUNC(memq_link_t *, memq_deinit, memq_link_t **, memq_link_t **);
FAKE_VALUE_FUNC(memq_link_t *, memq_dequeue, memq_link_t *, memq_link_t **, void **);
FAKE_VOID_FUNC(ticker_job_sched, uint8_t, uint8_t);
FAKE_VALUE_FUNC(uint8_t, ticker_next_slot_get_ext, uint8_t, uint8_t, uint8_t *, uint32_t *,
		uint32_t *, uint32_t *, uint16_t *, ticker_op_match_func, void *, ticker_op_func,
		void *);
FAKE_VALUE_FUNC(uint8_t, ticker_start, uint8_t, uint8_t, uint8_t, uint32_t, uint32_t, uint32_t,
		uint32_t, uint16_t, uint32_t, ticker_timeout_func, void *, ticker_op_func, void *);
FAKE_VALUE_FUNC(uint8_t, ticker_stop, uint8_t, uint8_t, uint8_t, ticker_op_func, void *);
FAKE_VALUE_FUNC(uint32_t, ticker_ticks_now_get);
FAKE_VALUE_FUNC(uint8_t, ull_adv_sync_add_to_acad, struct lll_adv_sync *, struct pdu_adv *,
		struct pdu_adv *, const uint8_t *, uint8_t);
FAKE_VALUE_FUNC(uint8_t, ull_adv_sync_duplicate, const struct pdu_adv *, struct pdu_adv *);
FAKE_VALUE_FUNC(uint8_t *, ull_adv_sync_get_acad, struct pdu_adv *, uint8_t *);
FAKE_VALUE_FUNC(uint8_t, ull_adv_sync_pdu_alloc, struct ll_adv_set *,
		enum ull_adv_pdu_extra_data_flag, struct pdu_adv **, struct pdu_adv **, void **,
		void **, uint8_t *);
FAKE_VALUE_FUNC(uint8_t, ull_adv_sync_remove_from_acad, struct lll_adv_sync *, struct pdu_adv *,
		struct pdu_adv *, uint8_t);
FAKE_VALUE_FUNC(uint8_t, ull_chan_map_get, uint8_t *const);
FAKE_VALUE_FUNC(int, ull_disable, void *);
FAKE_VALUE_FUNC(void *, ull_disable_mark, void *);
FAKE_VALUE_FUNC(void *, ull_disable_unmark, void *);
FAKE_VOID_FUNC(ull_iso_datapath_release, struct ll_iso_datapath *);
FAKE_VOID_FUNC(ull_iso_lll_ack_enqueue, uint16_t, struct node_tx_iso *);
FAKE_VOID_FUNC(ull_iso_lll_event_prepare, uint16_t, uint64_t);
FAKE_VOID_FUNC(ull_rx_put_sched, memq_link_t *, void *);
FAKE_VALUE_FUNC(int, ull_sched_adv_aux_sync_free_anchor_get, uint32_t, uint32_t *);
FAKE_VOID_FUNC(ull_ticker_status_give, uint32_t, void *);
FAKE_VALUE_FUNC(uint32_t, ull_ticker_status_take, uint32_t, uint32_t volatile *);
FAKE_VALUE_FUNC(int, util_saa_le32, uint8_t *, uint8_t);
FAKE_VOID_FUNC(util_set_bits, uint8_t *, uint8_t, uint8_t, uint32_t);

/* Plain functions, not FFF fakes: bt_crypto.h declares array parameters. With
 * -Werror, GCC rejects a fake with pointer parameters (-Warray-parameter), and
 * one with array types, as FFF takes the size of each (-Wsizeof-array-argument).
 */
int bt_crypto_h6(const uint8_t w[16], const uint8_t key_id[4], uint8_t res[16])
{
	ARGS_UNUSED(w, key_id, res);

	zassert_unreachable("No encrypted BIG in this test");

	return -EIO;
}

int bt_crypto_h7(const uint8_t salt[16], const uint8_t w[16], uint8_t res[16])
{
	ARGS_UNUSED(salt, w, res);

	zassert_unreachable("No encrypted BIG in this test");

	return -EIO;
}

int bt_crypto_h8(const uint8_t k[16], const uint8_t s[16], const uint8_t key_id[4], uint8_t res[16])
{
	ARGS_UNUSED(k, s, key_id, res);

	zassert_unreachable("No encrypted BIG in this test");

	return -EIO;
}

void bt_ctlr_assert_handle(char *file, uint32_t line)
{
	zassert_unreachable("Controller assertion at %s:%u", file, line);
}

#define BIG_HANDLE 0U
#define ADV_HANDLE 0U

static struct ll_adv_sync_set adv_sync;
static struct ll_adv_set adv;

/* Parameters shared by both commands, valid with or without parameter checks */
static const uint32_t sdu_interval_us = 10000U;
static const uint16_t max_sdu = 40U;
static const uint8_t phy = BT_HCI_LE_EXT_SCAN_PHY_1M;
static const uint8_t packing = BT_ISO_PACKING_SEQUENTIAL;
static const uint8_t framing = BT_ISO_FRAMING_UNFRAMED;
static uint8_t bcode[BT_ISO_BROADCAST_CODE_SIZE];

static uint8_t create_big(uint8_t num_bis)
{
	return ll_big_create(BIG_HANDLE, ADV_HANDLE, num_bis, sdu_interval_us, max_sdu,
			     10U /* max_latency */, 2U /* rtn */, phy, packing, framing,
			     0U /* encryption */, bcode);
}

static uint8_t create_big_test(uint8_t num_bis)
{
	return ll_big_test_create(
		BIG_HANDLE, ADV_HANDLE, num_bis, sdu_interval_us, 8U /* iso_interval */,
		1U /* nse */, max_sdu, LL_BIS_OCTETS_TX_MAX /* max_pdu */, phy, packing, framing,
		1U /* bn */, 1U /* irc */, 0U /* pto */, 0U /* encryption */, bcode);
}

static const struct {
	const char *name;
	uint8_t (*create)(uint8_t num_bis);
} cmds[] = {
	{"LE Create BIG", create_big},
	{"LE Create BIG Test", create_big_test},
};

static void big_create_before(void *f)
{
	ARG_UNUSED(f);

	RESET_FAKE(ull_adv_is_created_get);
	RESET_FAKE(ll_rx_link_alloc);
	RESET_FAKE(ll_rx_link_release);
	FFF_RESET_HISTORY();

	/* A periodic advertising train without a BIG */
	(void)memset(&adv_sync, 0, sizeof(adv_sync));
	(void)memset(&adv, 0, sizeof(adv));
	adv.lll.sync = &adv_sync.lll;
	ull_adv_is_created_get_fake.return_val = &adv;

	ll_rx_link_alloc_fake.return_val = NULL;

	(void)memset(ll_adv_iso, 0, sizeof(ll_adv_iso));
	zassert_ok(ull_adv_iso_init());
}

static void assert_no_big(const char *name, uint8_t num_bis, uint16_t free_streams)
{
	zassert_equal(ll_rx_link_alloc_fake.call_count, 0U, "%s with %u BISes allocated a link",
		      name, num_bis);
	zassert_equal(mem_free_count_get(stream_free), free_streams,
		      "%s with %u BISes acquired streams", name, num_bis);
	zassert_is_null(ll_adv_iso[BIG_HANDLE].lll.adv, "%s with %u BISes created a BIG", name,
			num_bis);
	zassert_is_null(adv_sync.lll.iso, "%s with %u BISes created a BIG", name, num_bis);
}

ZTEST_SUITE(big_create, NULL, NULL, big_create_before, NULL, NULL);

static ZTEST(big_create, test_num_bis_above_max_rejected)
{
	ARRAY_FOR_EACH(cmds, i) {
		for (uint8_t num_bis = CONFIG_BT_CTLR_ADV_ISO_STREAM_MAX + 1U;
		     num_bis <= BT_ISO_MAX_GROUP_ISO_COUNT; num_bis++) {
			uint8_t err;

			err = cmds[i].create(num_bis);
			zassert_equal(err, BT_HCI_ERR_INSUFFICIENT_RESOURCES,
				      "%s with %u BISes: 0x%02x", cmds[i].name, num_bis, err);
			assert_no_big(cmds[i].name, num_bis, CONFIG_BT_CTLR_ADV_ISO_STREAM_COUNT);
		}
	}
}

static ZTEST(big_create, test_num_bis_within_max_accepted)
{
	uint8_t allocs = 0U;

	ARRAY_FOR_EACH(cmds, i) {
		for (uint8_t num_bis = 1U; num_bis <= CONFIG_BT_CTLR_ADV_ISO_STREAM_MAX;
		     num_bis++) {
			uint8_t err;

			err = cmds[i].create(num_bis);
			allocs++;
			zassert_equal(err, BT_HCI_ERR_MEM_CAPACITY_EXCEEDED,
				      "%s with %u BISes: 0x%02x", cmds[i].name, num_bis, err);
			zassert_equal(ll_rx_link_alloc_fake.call_count, allocs,
				      "%s with %u BISes did not reach its allocations",
				      cmds[i].name, num_bis);
		}
	}
}

static ZTEST(big_create, test_num_bis_above_free_streams_rejected)
{
	const uint8_t num_bis = CONFIG_BT_CTLR_ADV_ISO_STREAM_MAX;

	/* Leave one stream fewer than the BISes to create, as other BIGs would */
	while (mem_free_count_get(stream_free) >= num_bis) {
		zassert_not_null(mem_acquire(&stream_free));
	}

	ARRAY_FOR_EACH(cmds, i) {
		uint8_t err;

		err = cmds[i].create(num_bis);
		zassert_equal(err, BT_HCI_ERR_INSUFFICIENT_RESOURCES, "%s with %u BISes: 0x%02x",
			      cmds[i].name, num_bis, err);
		assert_no_big(cmds[i].name, num_bis, num_bis - 1U);

		/* The free streams are enough for one BIS fewer */
		err = cmds[i].create(num_bis - 1U);
		zassert_equal(err, BT_HCI_ERR_MEM_CAPACITY_EXCEEDED, "%s with %u BISes: 0x%02x",
			      cmds[i].name, num_bis - 1U, err);
		zassert_equal(ll_rx_link_alloc_fake.call_count, 1U,
			      "%s with %u BISes did not reach its allocations", cmds[i].name,
			      num_bis - 1U);
		RESET_FAKE(ll_rx_link_alloc);
	}
}
