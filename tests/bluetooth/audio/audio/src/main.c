/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/bluetooth/assigned_numbers.h>
#include <zephyr/bluetooth/audio/audio.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest_test.h>
#include <zephyr/ztest_assert.h>

ZTEST_SUITE(audio_test_suite, NULL, NULL, NULL, NULL, NULL);

static bool count_ltv_cb(struct bt_data *data, void *user_data)
{
	size_t *count = user_data;

	ARG_UNUSED(data);

	(*count)++;

	return true;
}

static ZTEST(audio_test_suite, test_bt_audio_data_parse_truncated_ltv)
{
	/* The buffer is one byte larger than the size passed to the parser, so the
	 * last byte is outside the parsed range.
	 */
	const uint8_t no_type[] = {0x01U, BT_AUDIO_METADATA_TYPE_PREF_CONTEXT};
	const uint8_t short_value[] = {0x03U, BT_AUDIO_METADATA_TYPE_PREF_CONTEXT, 0x01U, 0x00U};
	const uint8_t short_second[] = {
		BT_AUDIO_CODEC_DATA(BT_AUDIO_METADATA_TYPE_PARENTAL_RATING, 0x00U), 0x03U,
		BT_AUDIO_METADATA_TYPE_PREF_CONTEXT, 0x01U, 0x00U};
	const uint8_t *data;
	size_t count;
	int ret;

	count = 0U;
	ret = bt_audio_data_parse(no_type, sizeof(no_type) - 1U, count_ltv_cb, &count);
	zassert_equal(ret, -EINVAL, "Unexpected return value %d", ret);
	zassert_equal(count, 0U, "Unexpected callback count %zu", count);

	count = 0U;
	ret = bt_audio_data_parse(short_value, sizeof(short_value) - 1U, count_ltv_cb, &count);
	zassert_equal(ret, -EINVAL, "Unexpected return value %d", ret);
	zassert_equal(count, 0U, "Unexpected callback count %zu", count);

	count = 0U;
	ret = bt_audio_data_parse(short_second, sizeof(short_second) - 1U, count_ltv_cb, &count);
	zassert_equal(ret, -EINVAL, "Unexpected return value %d", ret);
	zassert_equal(count, 1U, "Unexpected callback count %zu", count);

	ret = bt_audio_data_get_val(short_value, sizeof(short_value) - 1U,
				    BT_AUDIO_METADATA_TYPE_PREF_CONTEXT, &data);
	zassert_equal(ret, -EINVAL, "Unexpected return value %d", ret);

	/* The complete LTV structures are still accepted */
	count = 0U;
	ret = bt_audio_data_parse(short_value, sizeof(short_value), count_ltv_cb, &count);
	zassert_equal(ret, 0, "Unexpected return value %d", ret);
	zassert_equal(count, 1U, "Unexpected callback count %zu", count);

	count = 0U;
	ret = bt_audio_data_parse(short_second, sizeof(short_second), count_ltv_cb, &count);
	zassert_equal(ret, 0, "Unexpected return value %d", ret);
	zassert_equal(count, 2U, "Unexpected callback count %zu", count);
}
