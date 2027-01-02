/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stddef.h>

#include <zephyr/autoconf.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/util_macro.h>
#include <zephyr/toolchain.h>
#include <zephyr/ztest.h>
#include <zephyr/ztest_assert.h>
#include <zephyr/ztest_test.h>

#include <fake_hci.h>

#include <host/adv.h>

#define ADV_SET_COUNT                                                                              \
	COND_CODE_1(IS_ENABLED(CONFIG_BT_EXT_ADV), (CONFIG_BT_EXT_ADV_MAX_ADV_SET), (1U))

struct foreach_cb_data {
	/* Number of calls after which the callback returns false, or 0 to never stop */
	size_t stop_after;
	size_t count;
	struct bt_le_ext_adv *visited[ADV_SET_COUNT];
};

static bool foreach_cb(struct bt_le_ext_adv *adv, void *data)
{
	struct foreach_cb_data *foreach_data = data;

	zassert_not_null(adv, "Callback called with NULL advertising set");
	zassert_true(foreach_data->count < ARRAY_SIZE(foreach_data->visited),
		     "Callback called more than %zu times", ARRAY_SIZE(foreach_data->visited));

	foreach_data->visited[foreach_data->count] = adv;
	foreach_data->count++;

	return foreach_data->count != foreach_data->stop_after;
}

static struct bt_le_ext_adv *advs[ADV_SET_COUNT];

static void adv_foreach_before(void *f)
{
	int err;

	ARG_UNUSED(f);

	/* Only report support for LE Extended Advertising */
	fake_hci.le_features[BT_LE_FEAT_BIT_EXT_ADV / 8] = BIT(BT_LE_FEAT_BIT_EXT_ADV % 8);

	err = bt_enable(NULL);
	zassert_ok(err, "Bluetooth enable failed: %d", err);

	if (IS_ENABLED(CONFIG_BT_EXT_ADV)) {
		ARRAY_FOR_EACH(advs, i) {
			err = bt_le_ext_adv_create(BT_LE_EXT_ADV_NCONN, NULL, &advs[i]);
			zassert_ok(err, "Failed to create advertising set %zu: %d", i, err);
		}
	}
}

static void adv_foreach_after(void *f)
{
	int err;

	ARG_UNUSED(f);

	if (IS_ENABLED(CONFIG_BT_EXT_ADV)) {
		ARRAY_FOR_EACH(advs, i) {
			if (advs[i] != NULL) {
				err = bt_le_ext_adv_delete(advs[i]);
				zassert_ok(err, "Failed to delete advertising set %zu: %d", i, err);
				advs[i] = NULL;
			}
		}
	}

	err = bt_disable();
	zassert_ok(err, "Bluetooth disable failed: %d", err);
}

ZTEST_SUITE(bt_adv_foreach, NULL, NULL, adv_foreach_before, adv_foreach_after, NULL);

#if defined(CONFIG_BT_EXT_ADV)
static ZTEST(bt_adv_foreach, test_adv_ext_visits_all_created_sets)
{
	struct foreach_cb_data data = {0};

	bt_adv_foreach(foreach_cb, &data);

	zassert_equal(data.count, ARRAY_SIZE(advs), "Callback called %zu times, expected %zu",
		      data.count, ARRAY_SIZE(advs));
	ARRAY_FOR_EACH(advs, i) {
		zassert_equal_ptr(data.visited[i], advs[i], "Set %zu visited out of order", i);
	}
}

static ZTEST(bt_adv_foreach, test_adv_ext_skips_deleted_sets)
{
	struct foreach_cb_data data = {0};
	int err;

	err = bt_le_ext_adv_delete(advs[1]);
	zassert_ok(err, "Failed to delete advertising set: %d", err);
	advs[1] = NULL;

	bt_adv_foreach(foreach_cb, &data);

	zassert_equal(data.count, ARRAY_SIZE(advs) - 1U, "Callback called %zu times", data.count);
	zassert_equal_ptr(data.visited[0], advs[0], "First set not visited");
	zassert_equal_ptr(data.visited[1], advs[2], "Last set not visited");
}

static ZTEST(bt_adv_foreach, test_adv_ext_no_created_sets)
{
	struct foreach_cb_data data = {0};

	ARRAY_FOR_EACH(advs, i) {
		if (advs[i] != NULL) {
			int err;

			err = bt_le_ext_adv_delete(advs[i]);
			zassert_ok(err, "Failed to delete advertising set %zu: %d", i, err);
			advs[i] = NULL;
		}
	}

	bt_adv_foreach(foreach_cb, &data);

	zassert_equal(data.count, 0U, "Callback called %zu times without any set", data.count);
}

static ZTEST(bt_adv_foreach, test_adv_ext_stops_when_callback_returns_false)
{
	for (size_t stop_after = 1U; stop_after <= ARRAY_SIZE(advs); stop_after++) {
		struct foreach_cb_data data = {
			.stop_after = stop_after,
		};

		bt_adv_foreach(foreach_cb, &data);

		zassert_equal(data.count, stop_after,
			      "Callback called %zu times, expected to stop after %zu", data.count,
			      stop_after);
		for (size_t i = 0U; i < stop_after; i++) {
			zassert_equal_ptr(data.visited[i], advs[i], "Set %zu visited out of order",
					  i);
		}
	}
}
#else

static ZTEST(bt_adv_foreach, test_adv_legacy_visits)
{
	struct foreach_cb_data data = {0};

	bt_adv_foreach(foreach_cb, &data);

	zassert_equal(data.count, 1U, "Callback called %zu times, expected 1", data.count);
	zassert_equal_ptr(data.visited[0], bt_le_adv_lookup_legacy(), "Legacy set not visited");
}
#endif /* CONFIG_BT_EXT_ADV */
