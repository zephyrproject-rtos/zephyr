/* main.c - Application main entry point */

/*
 * Copyright (c) 2023 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/bluetooth/audio/audio.h>
#include <zephyr/bluetooth/audio/bap.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/data.h>
#include <zephyr/toolchain.h>
#include <zephyr/ztest_assert.h>
#include <zephyr/ztest_test.h>
#include <zephyr/fff.h>

DEFINE_FFF_GLOBALS;

struct bap_base_test_suite_fixture {
	struct bt_data valid_base_ad;
	uint8_t *valid_base_data;
	struct bt_data invalid_base_ad;
	uint8_t *invalid_base_data;
};

static void bap_base_test_suite_fixture_init(struct bap_base_test_suite_fixture *fixture)
{
	uint8_t base_data[] = {
		0x51U, 0x18U,                      /* uuid */
		0x40U, 0x9CU, 0x00U,               /* pd */
		0x02U,                             /* subgroup count */
		0x01U,                             /* Subgroup 1: bis count */
		0x06U, 0x00U, 0x00U, 0x00U, 0x00U, /* LC3 codec_id*/
		0x10U,                             /* cc length */
		0x02U, 0x01U, 0x03U, 0x02U,
		0x02U, 0x01U, 0x05U, 0x03U,
		0x01U, 0x00U, 0x00U, 0x00U,
		0x03U, 0x04U, 0x28U, 0x00U,        /* cc */
		0x04U,                             /* meta length */
		0x03U, 0x02U, 0x01U, 0x00U,        /* meta */
		0x01U,                             /* bis index */
		0x03U,                             /* bis cc length */
		0x02U, 0x03U, 0x03U,               /* bis cc length */
		0x01U,                             /* Subgroup 1: bis count */
		0x06U, 0x00U, 0x00U, 0x00U, 0x00U, /* LC3 codec_id*/
		0x10U,                             /* cc length */
		0x02U, 0x01U, 0x03U, 0x02U,
		0x02U, 0x01U, 0x05U, 0x03U,
		0x01U, 0x00U, 0x00U, 0x00U,
		0x03U, 0x04U, 0x28U, 0x00U,        /* cc */
		0x04U,                             /* meta length */
		0x03U, 0x02U, 0x01U, 0x00U,        /* meta */
		0x02U,                             /* bis index */
		0x03U,                             /* bis cc length */
		0x02U, 0x03U, 0x03U                /* bis cc length */
	};

	fixture->valid_base_data = malloc(sizeof(base_data));
	zassert_not_null(fixture->valid_base_data);
	memcpy(fixture->valid_base_data, base_data, sizeof(base_data));

	fixture->valid_base_ad.type = 0x16U; /* service data */
	fixture->valid_base_ad.data_len = sizeof(base_data);
	fixture->valid_base_ad.data = fixture->valid_base_data;

	/* Modify the CC length to generate an invalid BASE for invalid BASE tests */
	base_data[12] = 0xaa; /* Set invalid CC length*/
	fixture->invalid_base_data = malloc(sizeof(base_data));
	zassert_not_null(fixture->invalid_base_data);
	memcpy(fixture->invalid_base_data, base_data, sizeof(base_data));

	fixture->invalid_base_ad.type = 0x16U; /* service data */
	fixture->invalid_base_ad.data_len = sizeof(base_data);
	fixture->invalid_base_ad.data = fixture->invalid_base_data;
}

static void *bap_base_test_suite_setup(void)
{
	struct bap_base_test_suite_fixture *fixture;

	fixture = malloc(sizeof(*fixture));
	zassert_not_null(fixture);

	return fixture;
}

static void bap_base_test_suite_before(void *f)
{
	memset(f, 0, sizeof(struct bap_base_test_suite_fixture));
	bap_base_test_suite_fixture_init(f);
}

static void bap_base_test_suite_after(void *f)
{
	struct bap_base_test_suite_fixture *fixture = f;

	free(fixture->valid_base_data);
	free(fixture->invalid_base_data);
}

static void bap_base_test_suite_teardown(void *f)
{
	free(f);
}

ZTEST_SUITE(bap_base_test_suite, NULL, bap_base_test_suite_setup, bap_base_test_suite_before,
	    bap_base_test_suite_after, bap_base_test_suite_teardown);

ZTEST_F(bap_base_test_suite, test_base_get_base_from_ad)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);

	zassert_not_null(base);
}

ZTEST_F(bap_base_test_suite, test_base_get_base_from_ad_inval_base)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->invalid_base_ad);

	zassert_is_null(base);
}

ZTEST_F(bap_base_test_suite, test_base_get_base_from_ad_inval_param_null)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(NULL);

	zassert_is_null(base);
}

ZTEST_F(bap_base_test_suite, test_base_get_base_from_ad_inval_param_type)
{
	const struct bt_bap_base *base;

	fixture->valid_base_ad.type = 0x03U; /* BT_DATA_UUID16_ALL */

	base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);

	zassert_is_null(base);
}

ZTEST_F(bap_base_test_suite, test_base_get_base_from_ad_inval_param_len)
{
	const struct bt_bap_base *base;

	fixture->valid_base_ad.data_len = 0x03U; /* Minimum len is BASE_MIN_SIZE (16) */

	base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);

	zassert_is_null(base);
}

ZTEST_F(bap_base_test_suite, test_base_get_base_from_ad_inval_param_uuid)
{
	const struct bt_bap_base *base;

	/* Modify the BASE data to have invalid UUID */
	fixture->valid_base_data[0] = 0x01;
	fixture->valid_base_data[1] = 0x02;

	base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);

	zassert_is_null(base);
}

/* Test that the same BIS index in a subgroup returns invalid BASE */
static ZTEST_F(bap_base_test_suite, test_base_get_base_from_ad_inval_dup_bis_index_in_subgroup)
{
	const uint8_t inval_base_data[] = {
		0x51U, 0x18U,                      /* uuid */
		0x40U, 0x9CU, 0x00U,               /* pd */
		0x01U,                             /* subgroup count */
		0x02U,                             /* Subgroup 1: bis count */
		0x06U, 0x00U, 0x00U, 0x00U, 0x00U, /* LC3 codec_id */
		0x00U,                             /* cc length */
		0x00U,                             /* meta length */
		0x01U,                             /* bis index */
		0x00U,                             /* bis cc length */
		0x01U,                             /* duplicated bis index */
		0x00U,                             /* bis cc length */
	};
	const struct bt_data ad = {
		.type = 0x16U, /* service data */
		.data_len = sizeof(inval_base_data),
		.data = inval_base_data,
	};

	zassert_is_null(bt_bap_base_get_base_from_ad(&ad));
}

/* Test that the same BIS index in multiple subgroups returns invalid BASE */
static ZTEST_F(bap_base_test_suite, test_base_get_base_from_ad_inval_dup_bis_index_in_base)
{
	const uint8_t inval_base_data[] = {
		0x51U, 0x18U,                      /* uuid */
		0x40U, 0x9CU, 0x00U,               /* pd */
		0x02U,                             /* subgroup count */
		0x01U,                             /* Subgroup 1: bis count */
		0x06U, 0x00U, 0x00U, 0x00U, 0x00U, /* LC3 codec_id */
		0x00U,                             /* cc length */
		0x00U,                             /* meta length */
		0x01U,                             /* bis index */
		0x00U,                             /* bis cc length */
		0x01U,                             /* Subgroup 2: bis count */
		0x06U, 0x00U, 0x00U, 0x00U, 0x00U, /* LC3 codec_id */
		0x00U,                             /* cc length */
		0x00U,                             /* meta length */
		0x01U,                             /* bis index */
		0x00U,                             /* bis cc length */
	};
	const struct bt_data ad = {
		.type = 0x16U, /* service data */
		.data_len = sizeof(inval_base_data),
		.data = inval_base_data,
	};

	zassert_is_null(bt_bap_base_get_base_from_ad(&ad));
}

ZTEST_F(bap_base_test_suite, test_base_get_size)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_get_size(base);
	zassert_equal(ret, 70, "Unexpected BASE size: %d", ret);
}

ZTEST_F(bap_base_test_suite, test_base_get_size_inval_param_null)
{
	int ret;

	ret = bt_bap_base_get_size(NULL);
	zassert_equal(ret, -EINVAL, "Unexpected return value: %d", ret);
}

ZTEST_F(bap_base_test_suite, test_base_get_pres_delay)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_get_pres_delay(base);
	zassert_equal(ret, 40000, "Unexpected presentation delay: %d", ret);
}

ZTEST_F(bap_base_test_suite, test_base_get_pres_delay_inval_param_null)
{
	int ret;

	ret = bt_bap_base_get_pres_delay(NULL);
	zassert_equal(ret, -EINVAL, "Unexpected return value: %d", ret);
}

ZTEST_F(bap_base_test_suite, test_base_get_subgroup_count)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_get_subgroup_count(base);
	zassert_equal(ret, 2, "Unexpected presentation delay: %d", ret);
}

ZTEST_F(bap_base_test_suite, test_base_get_subgroup_count_inval_param_null)
{
	int ret;

	ret = bt_bap_base_get_subgroup_count(NULL);
	zassert_equal(ret, -EINVAL, "Unexpected return value: %d", ret);
}

ZTEST_F(bap_base_test_suite, test_base_get_bis_indexes)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	uint32_t bis_indexes;
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_get_bis_indexes(base, &bis_indexes);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
	zassert_equal(bis_indexes, 0x00000003U /* Bit 1 and 2 */,
		      "Unexpected BIS index value: 0x%08X", bis_indexes);
}

ZTEST_F(bap_base_test_suite, test_base_get_bis_indexes_inval_param_null_base)
{
	uint32_t bis_indexes;
	int ret;

	ret = bt_bap_base_get_bis_indexes(NULL, &bis_indexes);
	zassert_equal(ret, -EINVAL, "Unexpected return value: %d", ret);
}

ZTEST_F(bap_base_test_suite, test_base_get_bis_indexes_inval_param_null_index)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_get_bis_indexes(base, NULL);
	zassert_equal(ret, -EINVAL, "Unexpected return value: %d", ret);
}

static bool test_base_foreach_subgroup_cb(const struct bt_bap_base_subgroup *subgroup,
					  void *user_data)
{
	size_t *count = user_data;

	ARG_UNUSED(subgroup);

	(*count)++;

	return true;
}

ZTEST_F(bap_base_test_suite, test_base_foreach_subgroup)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	size_t count = 0U;
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_foreach_subgroup(base, test_base_foreach_subgroup_cb, &count);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
	zassert_equal(count, 0x02U, "Unexpected subgroup count value: %u", count);
}

ZTEST_F(bap_base_test_suite, test_base_foreach_subgroup_inval_param_null_base)
{
	size_t count;
	int ret;

	ret = bt_bap_base_foreach_subgroup(NULL, test_base_foreach_subgroup_cb, &count);
	zassert_equal(ret, -EINVAL, "Unexpected return value: %d", ret);
}

ZTEST_F(bap_base_test_suite, test_base_foreach_subgroup_inval_param_null_cb)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_foreach_subgroup(base, NULL, NULL);
	zassert_equal(ret, -EINVAL, "Unexpected return value: %d", ret);
}

/* Verify that a subgroup with multiple non-unique BIS indexes are rejected by
 * bt_bap_base_foreach_subgroup
 */
static ZTEST_F(bap_base_test_suite, test_base_foreach_subgroup_inval_dup_bis_index_in_subgroup)
{
	const uint8_t inval_base_data[] = {
		0x51U, 0x18U,                      /* uuid */
		0x40U, 0x9CU, 0x00U,               /* pd */
		0x01U,                             /* subgroup count */
		0x02U,                             /* Subgroup 1: bis count */
		0x06U, 0x00U, 0x00U, 0x00U, 0x00U, /* LC3 codec_id */
		0x00U,                             /* cc length */
		0x00U,                             /* meta length */
		0x01U,                             /* bis index */
		0x00U,                             /* bis cc length */
		0x01U,                             /* duplicated bis index */
		0x00U,                             /* bis cc length */
	};
	const struct bt_bap_base *base =
		(struct bt_bap_base *)&inval_base_data[2]; /* data after the UUID */
	size_t count = 0U;
	int ret;

	ret = bt_bap_base_foreach_subgroup(base, test_base_foreach_subgroup_cb, &count);
	zassert_equal(ret, -EINVAL, "Unexpected return value: %d", ret);
	zassert_equal(count, 0x00U, "Unexpected subgroup count value: %u", count);
}

/* Verify that a base with multiple subgroup with non-unique BIS indexes are rejected by
 * bt_bap_base_foreach_subgroup
 */
static ZTEST_F(bap_base_test_suite, test_base_foreach_subgroup_inval_dup_bis_index_in_base)
{
	const uint8_t inval_base_data[] = {
		0x51U, 0x18U,                      /* uuid */
		0x40U, 0x9CU, 0x00U,               /* pd */
		0x02U,                             /* subgroup count */
		0x01U,                             /* Subgroup 1: bis count */
		0x06U, 0x00U, 0x00U, 0x00U, 0x00U, /* LC3 codec_id */
		0x00U,                             /* cc length */
		0x00U,                             /* meta length */
		0x01U,                             /* bis index */
		0x00U,                             /* bis cc length */
		0x01U,                             /* Subgroup 2: bis count */
		0x06U, 0x00U, 0x00U, 0x00U, 0x00U, /* LC3 codec_id */
		0x00U,                             /* cc length */
		0x00U,                             /* meta length */
		0x01U,                             /* bis index */
		0x00U,                             /* bis cc length */
	};
	const struct bt_bap_base *base =
		(struct bt_bap_base *)&inval_base_data[2]; /* data after the UUID */
	size_t count = 0U;
	int ret;

	ret = bt_bap_base_foreach_subgroup(base, test_base_foreach_subgroup_cb, &count);
	zassert_equal(ret, -EINVAL, "Unexpected return value: %d", ret);
	zassert_equal(count, 0x01U, "Unexpected subgroup count value: %u", count);
}

static bool test_base_get_subgroup_codec_id_cb(const struct bt_bap_base_subgroup *subgroup,
					       void *user_data)
{
	struct bt_bap_base_codec_id codec_id;
	int ret;

	ARG_UNUSED(user_data);

	ret = bt_bap_base_get_subgroup_codec_id(subgroup, &codec_id);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
	zassert_equal(codec_id.id, 0x06U, "Unexpected codec.id value: %u", codec_id.id);
	zassert_equal(codec_id.cid, 0x0000U, "Unexpected codec.cid value: %u", codec_id.cid);
	zassert_equal(codec_id.vid, 0x0000U, "Unexpected codec.vid value: %u", codec_id.vid);

	return true;
}

ZTEST_F(bap_base_test_suite, test_base_get_subgroup_codec_id)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_foreach_subgroup(base, test_base_get_subgroup_codec_id_cb, NULL);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
}

static bool test_base_get_subgroup_codec_id_inval_param_null_subgroup_cb(
	const struct bt_bap_base_subgroup *subgroup, void *user_data)
{
	struct bt_bap_base_codec_id codec_id;
	int ret;

	ARG_UNUSED(subgroup);
	ARG_UNUSED(user_data);

	ret = bt_bap_base_get_subgroup_codec_id(NULL, &codec_id);
	zassert_equal(ret, -EINVAL, "Unexpected return value: %d", ret);

	return true;
}

ZTEST_F(bap_base_test_suite, test_base_get_subgroup_codec_id_inval_param_null_subgroup)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_foreach_subgroup(
		base, test_base_get_subgroup_codec_id_inval_param_null_subgroup_cb, NULL);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
}

static bool
test_base_get_subgroup_codec_id_inval_param_null_cb(const struct bt_bap_base_subgroup *subgroup,
						    void *user_data)
{
	int ret;

	ARG_UNUSED(user_data);

	ret = bt_bap_base_get_subgroup_codec_id(subgroup, NULL);
	zassert_equal(ret, -EINVAL, "Unexpected return value: %d", ret);

	return true;
}

ZTEST_F(bap_base_test_suite, test_base_get_subgroup_codec_id_inval_param_null)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_foreach_subgroup(
		base, test_base_get_subgroup_codec_id_inval_param_null_cb, NULL);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
}

static bool test_base_get_subgroup_codec_data_cb(const struct bt_bap_base_subgroup *subgroup,
						 void *user_data)
{
	const uint8_t expected_data[] = {
		0x02U, 0x01U, 0x03U, 0x02U, 0x02U, 0x01U, 0x05U, 0x03U,
		0x01U, 0x00U, 0x00U, 0x00U, 0x03U, 0x04U, 0x28U, 0x00U,
	};
	uint8_t *data;
	int ret;

	ARG_UNUSED(user_data);

	ret = bt_bap_base_get_subgroup_codec_data(subgroup, &data);
	zassert_equal(ret, sizeof(expected_data), "Unexpected return value: %d", ret);
	zassert_mem_equal(data, expected_data, sizeof(expected_data));

	return true;
}

ZTEST_F(bap_base_test_suite, test_base_get_subgroup_codec_data)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_foreach_subgroup(base, test_base_get_subgroup_codec_data_cb, NULL);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
}

static bool test_base_get_subgroup_codec_data_inval_param_null_subgroup_cb(
	const struct bt_bap_base_subgroup *subgroup, void *user_data)
{
	uint8_t *data;
	int ret;

	ARG_UNUSED(subgroup);
	ARG_UNUSED(user_data);

	ret = bt_bap_base_get_subgroup_codec_data(NULL, &data);
	zassert_equal(ret, -EINVAL, "Unexpected return value: %d", ret);

	return true;
}

ZTEST_F(bap_base_test_suite, test_base_get_subgroup_codec_data_inval_param_null_subgroup)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_foreach_subgroup(
		base, test_base_get_subgroup_codec_data_inval_param_null_subgroup_cb, NULL);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
}

static bool
test_base_get_subgroup_codec_data_inval_param_null_cb(const struct bt_bap_base_subgroup *subgroup,
						      void *user_data)
{
	int ret;

	ARG_UNUSED(user_data);

	ret = bt_bap_base_get_subgroup_codec_data(subgroup, NULL);
	zassert_equal(ret, -EINVAL, "Unexpected return value: %d", ret);

	return true;
}

ZTEST_F(bap_base_test_suite, test_base_get_subgroup_codec_data_inval_param_null)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_foreach_subgroup(
		base, test_base_get_subgroup_codec_data_inval_param_null_cb, NULL);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
}

static bool test_base_get_subgroup_codec_meta_cb(const struct bt_bap_base_subgroup *subgroup,
						 void *user_data)
{
	const uint8_t expected_data[] = {0x03U, 0x02U, 0x01U, 0x00U};
	uint8_t *data;
	int ret;

	ARG_UNUSED(user_data);

	ret = bt_bap_base_get_subgroup_codec_meta(subgroup, &data);
	zassert_equal(ret, sizeof(expected_data), "Unexpected return value: %d", ret);
	zassert_mem_equal(data, expected_data, sizeof(expected_data));

	return true;
}

ZTEST_F(bap_base_test_suite, test_base_get_subgroup_codec_meta)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_foreach_subgroup(base, test_base_get_subgroup_codec_meta_cb, NULL);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
}

static bool test_base_get_subgroup_codec_meta_inval_param_null_subgroup_cb(
	const struct bt_bap_base_subgroup *subgroup, void *user_data)
{
	uint8_t *data;
	int ret;

	ARG_UNUSED(subgroup);
	ARG_UNUSED(user_data);

	ret = bt_bap_base_get_subgroup_codec_meta(NULL, &data);
	zassert_equal(ret, -EINVAL, "Unexpected return value: %d", ret);

	return true;
}

ZTEST_F(bap_base_test_suite, test_base_get_subgroup_codec_meta_inval_param_null_subgroup)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_foreach_subgroup(
		base, test_base_get_subgroup_codec_meta_inval_param_null_subgroup_cb, NULL);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
}

static bool
test_base_get_subgroup_codec_meta_inval_param_null_cb(const struct bt_bap_base_subgroup *subgroup,
						      void *user_data)
{
	int ret;

	ARG_UNUSED(user_data);

	ret = bt_bap_base_get_subgroup_codec_meta(subgroup, NULL);
	zassert_equal(ret, -EINVAL, "Unexpected return value: %d", ret);

	return true;
}

ZTEST_F(bap_base_test_suite, test_base_get_subgroup_codec_meta_inval_param_null)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_foreach_subgroup(
		base, test_base_get_subgroup_codec_meta_inval_param_null_cb, NULL);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
}

static bool test_base_subgroup_codec_to_codec_cfg_cb(const struct bt_bap_base_subgroup *subgroup,
						     void *user_data)
{
	const uint8_t expected_meta[] = {0x03U, 0x02U, 0x01U, 0x00U};
	const uint8_t expected_data[] = {
		0x02U, 0x01U, 0x03U, 0x02U, 0x02U, 0x01U, 0x05U, 0x03U,
		0x01U, 0x00U, 0x00U, 0x00U, 0x03U, 0x04U, 0x28U, 0x00U,
	};
	struct bt_audio_codec_cfg codec_cfg;
	int ret;

	ARG_UNUSED(user_data);

	ret = bt_bap_base_subgroup_codec_to_codec_cfg(subgroup, &codec_cfg);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
	zassert_equal(codec_cfg.data_len, sizeof(expected_data), "Unexpected data length: %d", ret);
	zassert_equal(codec_cfg.meta_len, sizeof(expected_meta), "Unexpected meta length: %d", ret);
	zassert_mem_equal(codec_cfg.data, expected_data, sizeof(expected_data));
	zassert_mem_equal(codec_cfg.meta, expected_meta, sizeof(expected_meta));

	return true;
}

ZTEST_F(bap_base_test_suite, test_base_subgroup_codec_to_codec_cfg)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_foreach_subgroup(base, test_base_subgroup_codec_to_codec_cfg_cb, NULL);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
}

static bool test_base_subgroup_codec_to_codec_cfg_inval_param_null_subgroup_cb(
	const struct bt_bap_base_subgroup *subgroup, void *user_data)
{
	struct bt_audio_codec_cfg codec_cfg;
	int ret;

	ARG_UNUSED(subgroup);
	ARG_UNUSED(user_data);

	ret = bt_bap_base_subgroup_codec_to_codec_cfg(NULL, &codec_cfg);
	zassert_equal(ret, -EINVAL, "Unexpected return value: %d", ret);

	return true;
}

ZTEST_F(bap_base_test_suite, test_base_subgroup_codec_to_codec_cfg_inval_param_null_subgroup)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_foreach_subgroup(
		base, test_base_subgroup_codec_to_codec_cfg_inval_param_null_subgroup_cb, NULL);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
}

static bool test_base_subgroup_codec_to_codec_cfg_inval_param_null_cb(
	const struct bt_bap_base_subgroup *subgroup, void *user_data)
{
	int ret;

	ARG_UNUSED(user_data);

	ret = bt_bap_base_subgroup_codec_to_codec_cfg(subgroup, NULL);
	zassert_equal(ret, -EINVAL, "Unexpected return value: %d", ret);

	return true;
}

ZTEST_F(bap_base_test_suite, test_base_subgroup_codec_to_codec_cfg_inval_param_null)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_foreach_subgroup(
		base, test_base_subgroup_codec_to_codec_cfg_inval_param_null_cb, NULL);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
}

static bool test_base_get_subgroup_bis_count_cb(const struct bt_bap_base_subgroup *subgroup,
						void *user_data)
{
	int ret;

	ARG_UNUSED(user_data);

	ret = bt_bap_base_get_subgroup_bis_count(subgroup);
	zassert_equal(ret, 0x01, "Unexpected return value: %d", ret);

	return true;
}

ZTEST_F(bap_base_test_suite, test_base_get_subgroup_bis_count)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_foreach_subgroup(base, test_base_get_subgroup_bis_count_cb, NULL);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
}

static bool test_base_get_subgroup_bis_count_inval_param_null_subgroup_cb(
	const struct bt_bap_base_subgroup *subgroup, void *user_data)
{
	int ret;

	ARG_UNUSED(subgroup);
	ARG_UNUSED(user_data);

	ret = bt_bap_base_get_subgroup_bis_count(NULL);
	zassert_equal(ret, -EINVAL, "Unexpected return value: %d", ret);

	return true;
}

ZTEST_F(bap_base_test_suite, test_base_get_subgroup_bis_count_inval_param_null_subgroup)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_foreach_subgroup(
		base, test_base_get_subgroup_bis_count_inval_param_null_subgroup_cb, NULL);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
}

static bool
test_bt_bap_base_subgroup_get_bis_indexes_cb(const struct bt_bap_base_subgroup *subgroup,
					     void *user_data)
{
	uint32_t bis_indexes;
	int ret;

	ARG_UNUSED(user_data);

	ret = bt_bap_base_subgroup_get_bis_indexes(subgroup, &bis_indexes);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
	zassert_not_equal(bis_indexes, 0U /* May be Bit 1 or 2 */,
			  "Unexpected BIS index value: 0x%08X", bis_indexes);

	return true;
}

ZTEST_F(bap_base_test_suite, test_bt_bap_base_subgroup_get_bis_indexes)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_foreach_subgroup(base, test_bt_bap_base_subgroup_get_bis_indexes_cb,
					   NULL);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
}

static bool test_bt_bap_base_subgroup_get_bis_indexes_inval_param_null_subgroup_cb(
	const struct bt_bap_base_subgroup *subgroup, void *user_data)
{
	uint32_t bis_indexes;
	int ret;

	ARG_UNUSED(subgroup);
	ARG_UNUSED(user_data);

	ret = bt_bap_base_subgroup_get_bis_indexes(NULL, &bis_indexes);
	zassert_equal(ret, -EINVAL, "Unexpected return value: %d", ret);

	return true;
}

ZTEST_F(bap_base_test_suite, test_bt_bap_base_subgroup_get_bis_indexes_inval_param_null_subgroup)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_foreach_subgroup(
		base, test_bt_bap_base_subgroup_get_bis_indexes_inval_param_null_subgroup_cb, NULL);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
}

static bool test_bt_bap_base_subgroup_get_bis_indexes_inval_param_null_index_cb(
	const struct bt_bap_base_subgroup *subgroup, void *user_data)
{
	int ret;

	ARG_UNUSED(user_data);

	ret = bt_bap_base_subgroup_get_bis_indexes(subgroup, NULL);
	zassert_equal(ret, -EINVAL, "Unexpected return value: %d", ret);

	return true;
}

ZTEST_F(bap_base_test_suite, test_bt_bap_base_subgroup_get_bis_indexes_inval_param_null_index)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_foreach_subgroup(
		base, test_bt_bap_base_subgroup_get_bis_indexes_inval_param_null_index_cb, NULL);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
}

static bool
test_base_subgroup_foreach_bis_subgroup_bis_cb(const struct bt_bap_base_subgroup_bis *bis,
					       void *user_data)
{
	size_t *count = user_data;

	ARG_UNUSED(bis);

	(*count)++;

	return true;
}

static bool test_base_subgroup_foreach_bis_subgroup_cb(const struct bt_bap_base_subgroup *subgroup,
						       void *user_data)
{
	size_t *total_count = user_data;
	size_t count = 0U;
	int ret;

	ret = bt_bap_base_subgroup_foreach_bis(
		subgroup, test_base_subgroup_foreach_bis_subgroup_bis_cb, &count);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
	zassert_equal(count, 0x01U, "Unexpected subgroup count value: %u", count);

	*total_count += count;

	return true;
}

ZTEST_F(bap_base_test_suite, test_base_subgroup_foreach_bis)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	size_t count = 0U;
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_foreach_subgroup(base, test_base_subgroup_foreach_bis_subgroup_cb,
					   &count);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
	zassert_equal(count, 0x02U, "Unexpected subgroup count value: %u", count);
}

static bool test_base_subgroup_foreach_bis_inval_param_null_subgroup_cb(
	const struct bt_bap_base_subgroup *subgroup, void *user_data)
{
	size_t count;
	int ret;

	ARG_UNUSED(subgroup);
	ARG_UNUSED(user_data);

	ret = bt_bap_base_subgroup_foreach_bis(NULL, test_base_subgroup_foreach_bis_subgroup_bis_cb,
					       &count);
	zassert_equal(ret, -EINVAL, "Unexpected return value: %d", ret);

	return true;
}

ZTEST_F(bap_base_test_suite, test_base_subgroup_foreach_bis_inval_param_null_subgroup)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_foreach_subgroup(
		base, test_base_subgroup_foreach_bis_inval_param_null_subgroup_cb, NULL);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
}

static bool
test_base_subgroup_foreach_bis_inval_param_null_cb_cb(const struct bt_bap_base_subgroup *subgroup,
						      void *user_data)
{
	int ret;

	ARG_UNUSED(user_data);

	ret = bt_bap_base_subgroup_foreach_bis(subgroup, NULL, NULL);
	zassert_equal(ret, -EINVAL, "Unexpected return value: %d", ret);

	return true;
}

ZTEST_F(bap_base_test_suite, test_base_subgroup_foreach_bis_inval_param_null_cb)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_foreach_subgroup(
		base, test_base_subgroup_foreach_bis_inval_param_null_cb_cb, NULL);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
}

static bool
test_base_subgroup_bis_codec_to_codec_cfg_bis_cb(const struct bt_bap_base_subgroup_bis *bis,
						 void *user_data)
{
	const uint8_t expected_data[] = {0x02U, 0x03U, 0x03U};
	struct bt_audio_codec_cfg codec_cfg;
	int ret;

	ARG_UNUSED(user_data);

	ret = bt_bap_base_subgroup_bis_codec_to_codec_cfg(bis, &codec_cfg);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
	zassert_equal(codec_cfg.data_len, sizeof(expected_data), "Unexpected data length: %d", ret);
	zassert_mem_equal(codec_cfg.data, expected_data, sizeof(expected_data));

	return true;
}

static bool
test_base_subgroup_bis_codec_to_codec_cfg_subgroup_cb(const struct bt_bap_base_subgroup *subgroup,
						      void *user_data)
{
	int ret;

	ARG_UNUSED(user_data);

	ret = bt_bap_base_subgroup_foreach_bis(
		subgroup, test_base_subgroup_bis_codec_to_codec_cfg_bis_cb, NULL);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);

	return true;
}

ZTEST_F(bap_base_test_suite, test_base_subgroup_bis_codec_to_codec_cfg)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_foreach_subgroup(
		base, test_base_subgroup_bis_codec_to_codec_cfg_subgroup_cb, NULL);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
}

static bool test_base_subgroup_bis_codec_to_codec_cfg_inval_param_null_bis_bis_cb(
	const struct bt_bap_base_subgroup_bis *bis, void *user_data)
{
	struct bt_audio_codec_cfg codec_cfg;
	int ret;

	ARG_UNUSED(bis);
	ARG_UNUSED(user_data);

	ret = bt_bap_base_subgroup_bis_codec_to_codec_cfg(NULL, &codec_cfg);
	zassert_equal(ret, -EINVAL, "Unexpected return value: %d", ret);

	return true;
}

static bool test_base_subgroup_bis_codec_to_codec_cfg_inval_param_null_bis_subgroup_cb(
	const struct bt_bap_base_subgroup *subgroup, void *user_data)
{
	int ret;

	ARG_UNUSED(subgroup);
	ARG_UNUSED(user_data);

	ret = bt_bap_base_subgroup_foreach_bis(
		NULL, test_base_subgroup_bis_codec_to_codec_cfg_inval_param_null_bis_bis_cb, NULL);
	zassert_equal(ret, -EINVAL, "Unexpected return value: %d", ret);

	return true;
}

ZTEST_F(bap_base_test_suite, test_base_subgroup_foreach_bis_inval_param_null_bis)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_foreach_subgroup(
		base, test_base_subgroup_bis_codec_to_codec_cfg_inval_param_null_bis_subgroup_cb,
		NULL);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
}

static bool test_base_subgroup_bis_codec_to_codec_cfg_inval_param_null_codec_cfg_bis_cb(
	const struct bt_bap_base_subgroup_bis *bis, void *user_data)
{
	int ret;

	ARG_UNUSED(user_data);

	ret = bt_bap_base_subgroup_bis_codec_to_codec_cfg(bis, NULL);
	zassert_equal(ret, -EINVAL, "Unexpected return value: %d", ret);

	return true;
}

static bool test_base_subgroup_bis_codec_to_codec_cfg_inval_param_null_codec_cfg_subgroup_cb(
	const struct bt_bap_base_subgroup *subgroup, void *user_data)
{
	int ret;

	ARG_UNUSED(subgroup);
	ARG_UNUSED(user_data);

	ret = bt_bap_base_subgroup_foreach_bis(
		NULL, test_base_subgroup_bis_codec_to_codec_cfg_inval_param_null_codec_cfg_bis_cb,
		NULL);
	zassert_equal(ret, -EINVAL, "Unexpected return value: %d", ret);

	return true;
}

ZTEST_F(bap_base_test_suite, test_base_subgroup_foreach_bis_inval_param_null_codec_cfg)
{
	const struct bt_bap_base *base = bt_bap_base_get_base_from_ad(&fixture->valid_base_ad);
	int ret;

	zassert_not_null(base);

	ret = bt_bap_base_foreach_subgroup(
		base,
		test_base_subgroup_bis_codec_to_codec_cfg_inval_param_null_codec_cfg_subgroup_cb,
		NULL);
	zassert_equal(ret, 0, "Unexpected return value: %d", ret);
}
