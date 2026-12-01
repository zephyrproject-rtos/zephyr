/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/decision.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "hci_fake.h"
#include "test_common.h"

static void *scan_setup(void)
{
	hci_fake_bt_enable();

	return NULL;
}

static void scan_before(void *fixture)
{
	ARG_UNUSED(fixture);

	hci_fake_reset();
}

ZTEST_SUITE(decision_scan, NULL, scan_setup, scan_before, NULL, NULL);

static const struct bt_hci_cp_le_set_decision_instructions *instructions_last(void)
{
	const struct hci_fake_cmd *cmd = hci_fake_cmd_last(BT_HCI_OP_LE_SET_DECISION_INSTRUCTIONS);
	const struct bt_hci_cp_le_set_decision_instructions *cp;

	zassert_not_null(cmd, "No decision instructions were set");
	cp = (const void *)cmd->param;
	zassert_equal(cmd->len, sizeof(*cp) + cp->num_tests * sizeof(cp->tests[0]),
		      "Command length %u for %u tests", cmd->len, cp->num_tests);

	return cp;
}

/* Test_Flags of the LE Set Decision Instructions command */
#define NEW_GROUP     BT_HCI_LE_DECISION_TEST_FLAG_NEW_GROUP
#define PASS_MATCH    BT_HCI_LE_DECISION_TEST_FLAG_PASS_MATCH
#define PASS_NO_MATCH BT_HCI_LE_DECISION_TEST_FLAG_PASS_NO_MATCH
#define PASS_ABSENT   BT_HCI_LE_DECISION_TEST_FLAG_PASS_ABSENT

/* Set the instructions and check the tests that reach the Controller */
static void instructions_check(const struct bt_le_decision_group *groups, size_t num_groups,
			       const struct bt_hci_le_decision_test *expected, size_t num_expected,
			       const char *name)
{
	const struct bt_hci_cp_le_set_decision_instructions *cp;

	zassert_ok(bt_le_scan_set_decision_instructions(groups, num_groups), "%s", name);

	cp = instructions_last();
	zassert_equal(cp->num_tests, num_expected, "%s: %u tests", name, cp->num_tests);

	for (size_t i = 0U; i < num_expected; i++) {
		zassert_equal(cp->tests[i].flags, expected[i].flags,
			      "%s, test %zu: Test_Flags 0x%02x", name, i, cp->tests[i].flags);
		zassert_equal(cp->tests[i].field, expected[i].field, "%s, test %zu: Test_Field %u",
			      name, i, cp->tests[i].field);
		zassert_mem_equal(cp->tests[i].params, expected[i].params,
				  sizeof(expected[i].params), "%s, test %zu: Test_Parameters", name,
				  i);
	}
}

/* The tests reach the Controller in the layout of the examples in Vol 4, Part E, 7.8.145, and
 * of the fields that the examples do not use
 */
ZTEST(decision_scan, test_instructions)
{
	static const bt_addr_le_t addr_1 = {
		.type = BT_ADDR_LE_PUBLIC,
		.a.val = {0x22, 0x33, 0x44, 0x55, 0x66, 0x77},
	};
	static const bt_addr_le_t addr_2 = {
		.type = BT_ADDR_LE_RANDOM,
		.a.val = {0x01, 0x00, 0x00, 0x00, 0x00, 0xc0},
	};

	/* Example 1 (Table 7.8): a tag test and an advertising mode test */
	static const struct bt_le_decision_test example_1[] = {
		BT_LE_DECISION_TEST_TAG(test_key),
		BT_LE_DECISION_TEST_ADV_MODE(BT_LE_DECISION_ADV_MODE_NON_CONN_NON_SCAN |
					     BT_LE_DECISION_ADV_MODE_SCAN),
	};
	static const struct bt_le_decision_group example_1_one_group[] = {
		BT_LE_DECISION_GROUP(example_1),
	};
	static const struct bt_le_decision_group example_1_two_groups[] = {
		{.tests = &example_1[0], .num_tests = 1U},
		{.tests = &example_1[1], .num_tests = 1U},
	};
	static const struct bt_hci_le_decision_test example_1_one_group_hci[] = {
		{.flags = NEW_GROUP | PASS_MATCH, .field = 0U, .params = TEST_KEY_INIT},
		{.flags = PASS_MATCH, .field = 6U, .params = {0x05}},
	};
	static const struct bt_hci_le_decision_test example_1_two_groups_hci[] = {
		{.flags = NEW_GROUP | PASS_MATCH, .field = 0U, .params = TEST_KEY_INIT},
		{.flags = NEW_GROUP | PASS_MATCH, .field = 6U, .params = {0x05}},
	};

	/* Example 2 (Table 7.9): three groups, each with one arbitrary data test */
	static const struct bt_le_decision_test example_2_exact[] = {
		BT_LE_DECISION_TEST_DATA_EQUALS('A', 'B', 'C', 'D'),
	};
	static const struct bt_le_decision_test example_2_at_least[] = {
		BT_LE_DECISION_TEST_DATA_STARTS_WITH('E', 'F', 'G', 'H'),
	};
	static const struct bt_le_decision_test example_2_at_most[] = {
		{
			.field = BT_LE_DECISION_FIELD_DATA_AT_MOST(4),
			.data = {.mask = {0xff}, .target = {'J'}},
		},
	};
	static const struct bt_le_decision_group example_2[] = {
		BT_LE_DECISION_GROUP(example_2_exact),
		BT_LE_DECISION_GROUP(example_2_at_least),
		BT_LE_DECISION_GROUP(example_2_at_most),
	};
	static const struct bt_hci_le_decision_test example_2_hci[] = {
		{
			.flags = NEW_GROUP | PASS_MATCH,
			.field = 20U,
			.params = {0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00,
				   'A', 'B', 'C', 'D'},
		},
		{
			.flags = NEW_GROUP | PASS_MATCH,
			.field = 36U,
			.params = {0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00,
				   'E', 'F', 'G', 'H'},
		},
		{
			.flags = NEW_GROUP | PASS_MATCH,
			.field = 52U,
			.params = {0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 'J'},
		},
	};

	/* Example 3 (Table 7.10): two groups that combine the pass conditions */
	static const struct bt_le_decision_test example_3_no_tag[] = {
		BT_LE_DECISION_TEST_NO_TAG(),
		{
			.field = BT_LE_DECISION_FIELD_PATH_LOSS,
			.flags = BT_LE_DECISION_PASS_IF_MATCH | BT_LE_DECISION_PASS_IF_ABSENT,
			.path_loss = {.min = 80U, .max = 100U},
		},
		BT_LE_DECISION_TEST_DATA_STARTS_WITH('C', 'D', 'W', 'F'),
	};
	static const struct bt_le_decision_test example_3_tag[] = {
		BT_LE_DECISION_TEST_TAG(test_key),
		{
			.field = BT_LE_DECISION_FIELD_DATA_EXACT(2),
			.data = {.mask = {0xdf, 0xdf}, .target = {'B', 'T'}},
		},
	};
	static const struct bt_le_decision_group example_3[] = {
		BT_LE_DECISION_GROUP(example_3_no_tag),
		BT_LE_DECISION_GROUP(example_3_tag),
	};
	static const struct bt_hci_le_decision_test example_3_hci[] = {
		{.flags = NEW_GROUP | PASS_ABSENT, .field = 0U},
		{.flags = PASS_MATCH | PASS_ABSENT, .field = 8U, .params = {80U, 100U}},
		{
			.flags = PASS_MATCH,
			.field = 36U,
			.params = {0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00,
				   'C', 'D', 'W', 'F'},
		},
		{.flags = NEW_GROUP | PASS_MATCH, .field = 0U, .params = TEST_KEY_INIT},
		{
			.flags = PASS_MATCH,
			.field = 18U,
			.params = {0xdf, 0xdf, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 'B', 'T'},
		},
	};

	/* RSSI, advertiser address and vendor-specific fields */
	static const struct bt_le_decision_test fields[] = {
		BT_LE_DECISION_TEST_RSSI(-70, 20),
		BT_LE_DECISION_TEST_ADVA_FAL(),
		BT_LE_DECISION_TEST_ADVA(&addr_1),
		{
			.field = BT_LE_DECISION_FIELD_ADVA,
			.adva = {.check = BT_LE_DECISION_ADVA_CHECK_ADDR_ANY,
				 .addr = {&addr_1, &addr_2}},
		},
		{
			.field = BT_LE_DECISION_FIELD_VS(3),
			.raw = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
				0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10},
		},
	};
	static const struct bt_le_decision_group fields_group[] = {
		BT_LE_DECISION_GROUP(fields),
	};
	static const struct bt_hci_le_decision_test fields_hci[] = {
		{.flags = NEW_GROUP | PASS_MATCH, .field = 7U, .params = {0xba, 0x14}},
		{.flags = PASS_MATCH, .field = 9U, .params = {0x00}},
		{
			.flags = PASS_MATCH,
			.field = 9U,
			.params = {0x01, 0x00, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77},
		},
		{
			.flags = PASS_MATCH,
			.field = 9U,
			.params = {0x02, 0x00, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x01, 0x01, 0x00,
				   0x00, 0x00, 0x00, 0xc0},
		},
		{
			.flags = PASS_MATCH,
			.field = 0xf3,
			.params = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b,
				   0x0c, 0x0d, 0x0e, 0x0f, 0x10},
		},
	};

	/* Tests that can only pass on an absent field need no parameters to compare with */
	static const struct bt_le_decision_test absent_only[] = {
		BT_LE_DECISION_TEST_NO_TAG(),
		{
			.field = BT_LE_DECISION_FIELD_ADVA,
			.flags = BT_LE_DECISION_PASS_IF_ABSENT,
			.adva = {.check = BT_LE_DECISION_ADVA_CHECK_ADDR_ANY},
		},
	};
	static const struct bt_le_decision_group absent_only_group[] = {
		BT_LE_DECISION_GROUP(absent_only),
	};
	static const struct bt_hci_le_decision_test absent_only_hci[] = {
		{.flags = NEW_GROUP | PASS_ABSENT, .field = 0U},
		{.flags = PASS_ABSENT, .field = 9U, .params = {0x02}},
	};

	/* Flags without a BT_LE_DECISION_PASS_IF_* name reach Test_Flags bits 4 to 7 unchanged */
	static const struct bt_le_decision_test unnamed_flags[] = {
		{
			.field = BT_LE_DECISION_FIELD_ADV_MODE,
			.flags = BT_LE_DECISION_PASS_IF_MATCH | BIT(3) | BIT(6),
		},
	};
	static const struct bt_le_decision_group unnamed_flags_group[] = {
		BT_LE_DECISION_GROUP(unnamed_flags),
	};
	static const struct bt_hci_le_decision_test unnamed_flags_hci[] = {
		{.flags = NEW_GROUP | PASS_MATCH | BIT(4) | BIT(7), .field = 6U},
	};

	static const struct {
		const char *name;
		const struct bt_le_decision_group *groups;
		size_t num_groups;
		const struct bt_hci_le_decision_test *expected;
		size_t num_expected;
	} cases[] = {
#define INSTRUCTIONS_CASE(_groups, _expected)                                                      \
	{#_groups, _groups, ARRAY_SIZE(_groups), _expected, ARRAY_SIZE(_expected)}
		INSTRUCTIONS_CASE(example_1_one_group, example_1_one_group_hci),
		INSTRUCTIONS_CASE(example_1_two_groups, example_1_two_groups_hci),
		INSTRUCTIONS_CASE(example_2, example_2_hci),
		INSTRUCTIONS_CASE(example_3, example_3_hci),
		INSTRUCTIONS_CASE(fields_group, fields_hci),
		INSTRUCTIONS_CASE(absent_only_group, absent_only_hci),
		INSTRUCTIONS_CASE(unnamed_flags_group, unnamed_flags_hci),
#undef INSTRUCTIONS_CASE
	};

	for (size_t i = 0U; i < ARRAY_SIZE(cases); i++) {
		instructions_check(cases[i].groups, cases[i].num_groups, cases[i].expected,
				   cases[i].num_expected, cases[i].name);
	}
}

/* The pass conditions map to Test_Flags bits 1 to 3, and a test without them passes on a match */
ZTEST(decision_scan, test_instructions_pass_conditions)
{
	static const struct {
		uint8_t flags;
		uint8_t test_flags;
	} cases[] = {
		{0U, PASS_MATCH},
		{BT_LE_DECISION_PASS_IF_MATCH, PASS_MATCH},
		{BT_LE_DECISION_PASS_IF_NO_MATCH, PASS_NO_MATCH},
		{BT_LE_DECISION_PASS_IF_ABSENT, PASS_ABSENT},
		{BT_LE_DECISION_PASS_IF_MATCH | BT_LE_DECISION_PASS_IF_NO_MATCH,
		 PASS_MATCH | PASS_NO_MATCH},
		{BT_LE_DECISION_PASS_IF_MATCH | BT_LE_DECISION_PASS_IF_ABSENT,
		 PASS_MATCH | PASS_ABSENT},
		{BT_LE_DECISION_PASS_IF_NO_MATCH | BT_LE_DECISION_PASS_IF_ABSENT,
		 PASS_NO_MATCH | PASS_ABSENT},
		{BT_LE_DECISION_PASS_IF_MATCH | BT_LE_DECISION_PASS_IF_NO_MATCH |
			 BT_LE_DECISION_PASS_IF_ABSENT,
		 PASS_MATCH | PASS_NO_MATCH | PASS_ABSENT},
	};

	for (size_t i = 0U; i < ARRAY_SIZE(cases); i++) {
		struct bt_le_decision_test test = BT_LE_DECISION_TEST_RSSI(-10, 10);
		const struct bt_le_decision_group group = {.tests = &test, .num_tests = 1U};

		test.flags = cases[i].flags;

		zassert_ok(bt_le_scan_set_decision_instructions(&group, 1U));
		zassert_equal(instructions_last()->tests[0].flags, NEW_GROUP | cases[i].test_flags,
			      "Flags 0x%02x: Test_Flags 0x%02x", cases[i].flags,
			      instructions_last()->tests[0].flags);
	}
}

/* No groups sends one test that never passes, so that every decision PDU fails */
ZTEST(decision_scan, test_instructions_no_groups)
{
	static const struct bt_le_decision_test test = BT_LE_DECISION_TEST_ADVA_FAL();
	static const struct bt_le_decision_group group = {.tests = &test, .num_tests = 1U};
	static const struct bt_hci_le_decision_test expected[] = {
		{.flags = NEW_GROUP, .field = 6U},
	};

	instructions_check(NULL, 0U, expected, ARRAY_SIZE(expected), "NULL groups");
	instructions_check(&group, 0U, expected, ARRAY_SIZE(expected), "zero groups");
}

/* The command holds at most BT_LE_DECISION_TESTS_MAX tests, in one group or several */
ZTEST(decision_scan, test_instructions_max)
{
	struct bt_le_decision_test tests[BT_LE_DECISION_TESTS_MAX + 1U];
	struct bt_le_decision_group group = {.tests = tests, .num_tests = BT_LE_DECISION_TESTS_MAX};
	const struct bt_le_decision_group split[] = {
		{.tests = &tests[0], .num_tests = BT_LE_DECISION_TESTS_MAX / 2U},
		{.tests = &tests[BT_LE_DECISION_TESTS_MAX / 2U],
		 .num_tests = BT_LE_DECISION_TESTS_MAX / 2U + 1U},
	};

	for (size_t i = 0U; i < ARRAY_SIZE(tests); i++) {
		tests[i] = (struct bt_le_decision_test)BT_LE_DECISION_TEST_RSSI(-60, 0);
	}

	zassert_ok(bt_le_scan_set_decision_instructions(&group, 1U));
	zassert_equal(instructions_last()->num_tests, BT_LE_DECISION_TESTS_MAX);

	hci_fake_reset();
	group.num_tests = ARRAY_SIZE(tests);
	zassert_equal(bt_le_scan_set_decision_instructions(&group, 1U), -EINVAL);
	zassert_equal(bt_le_scan_set_decision_instructions(split, ARRAY_SIZE(split)), -EINVAL);
	zassert_equal(hci_fake_cmd_count_opcode(BT_HCI_OP_LE_SET_DECISION_INSTRUCTIONS), 0U);
}

/* Empty groups and tests without the parameters they compare with are rejected without a
 * command
 */
ZTEST(decision_scan, test_instructions_invalid)
{
	static const bt_addr_le_t public_addr = {.type = BT_ADDR_LE_PUBLIC};
	static const bt_addr_le_t public_id_addr = {.type = BT_ADDR_LE_PUBLIC_ID};
	static const bt_addr_le_t random_id_addr = {.type = BT_ADDR_LE_RANDOM_ID};
	static const struct bt_le_decision_test valid = BT_LE_DECISION_TEST_ADVA_FAL();
	static const struct bt_le_decision_test invalid[] = {
		/* A tag test without a key */
		BT_LE_DECISION_TEST_TAG(NULL),
		/* Fewer addresses than the check compares */
		BT_LE_DECISION_TEST_ADVA(NULL),
		{
			.field = BT_LE_DECISION_FIELD_ADVA,
			.adva = {.check = BT_LE_DECISION_ADVA_CHECK_ADDR_ANY,
				 .addr = {&public_addr}},
		},
		/* Identity address types, which the HCI parameters cannot hold */
		BT_LE_DECISION_TEST_ADVA(&public_id_addr),
		BT_LE_DECISION_TEST_ADVA(&random_id_addr),
	};
	static const struct bt_le_decision_group empty_second_group[] = {
		{.tests = &valid, .num_tests = 1U},
		{.tests = &valid, .num_tests = 0U},
	};
	static const struct bt_le_decision_group no_test_array = {.tests = NULL, .num_tests = 1U};

	zassert_equal(bt_le_scan_set_decision_instructions(NULL, 1U), -EINVAL);
	zassert_equal(bt_le_scan_set_decision_instructions(empty_second_group,
							   ARRAY_SIZE(empty_second_group)),
		      -EINVAL);
	zassert_equal(bt_le_scan_set_decision_instructions(&no_test_array, 1U), -EINVAL);

	for (size_t i = 0U; i < ARRAY_SIZE(invalid); i++) {
		const struct bt_le_decision_group group = {.tests = &invalid[i], .num_tests = 1U};

		zassert_equal(bt_le_scan_set_decision_instructions(&group, 1U), -EINVAL,
			      "Test %zu was accepted", i);
	}

	zassert_equal(hci_fake_cmd_count_opcode(BT_HCI_OP_LE_SET_DECISION_INSTRUCTIONS), 0U);
}

/* A Controller that supports fewer tests than given reports Limit Reached */
ZTEST(decision_scan, test_instructions_limit_reached)
{
	const struct bt_le_decision_test tests[] = {BT_LE_DECISION_TEST_RSSI(-60, 0)};
	const struct bt_le_decision_group group = BT_LE_DECISION_GROUP(tests);

	hci_fake_fail_next(BT_HCI_OP_LE_SET_DECISION_INSTRUCTIONS, BT_HCI_ERR_LIMIT_REACHED);
	zassert_equal(bt_le_scan_set_decision_instructions(&group, 1U), -ENOSPC);

	hci_fake_fail_next(BT_HCI_OP_LE_SET_DECISION_INSTRUCTIONS, BT_HCI_ERR_UNSPECIFIED);
	zassert_equal(bt_le_scan_set_decision_instructions(&group, 1U), -EIO);
}

/* Each combination of scan options gives its Scanning_Filter_Policy */
ZTEST(decision_scan, test_scan_filter_policy)
{
	static const struct {
		uint32_t options;
		uint8_t policy;
	} cases[] = {
		{0U, BT_HCI_LE_SCAN_FP_BASIC_NO_FILTER},
		{BT_LE_SCAN_OPT_DECISIONS, BT_HCI_LE_SCAN_FP_DECISION_ALL_PDUS},
		{BT_LE_SCAN_OPT_DECISIONS_ONLY, BT_HCI_LE_SCAN_FP_DECISION_ONLY},
		{BT_LE_SCAN_OPT_DECISIONS | BT_LE_SCAN_OPT_FILTER_ACCEPT_LIST,
		 BT_HCI_LE_SCAN_FP_DECISION_ALL_PDUS | BT_HCI_LE_SCAN_FP_BASIC_FILTER},
		{BT_LE_SCAN_OPT_DECISIONS_ONLY | BT_LE_SCAN_OPT_FILTER_ACCEPT_LIST,
		 BT_HCI_LE_SCAN_FP_DECISION_ONLY | BT_HCI_LE_SCAN_FP_BASIC_FILTER},
	};

	for (size_t i = 0U; i < ARRAY_SIZE(cases); i++) {
		const struct bt_le_scan_param param = {
			.type = BT_LE_SCAN_TYPE_PASSIVE,
			.options = cases[i].options,
			.interval = BT_GAP_SCAN_FAST_INTERVAL,
			.window = BT_GAP_SCAN_FAST_WINDOW,
		};
		const struct hci_fake_cmd *cmd;
		const struct bt_hci_cp_le_set_ext_scan_param *cp;

		hci_fake_reset();
		zassert_ok(bt_le_scan_start(&param, NULL), "Case %zu", i);

		cmd = hci_fake_cmd_last(BT_HCI_OP_LE_SET_EXT_SCAN_PARAM);
		zassert_not_null(cmd, "Case %zu: no scan parameters", i);
		cp = (const void *)cmd->param;
		zassert_equal(cp->filter_policy, cases[i].policy, "Case %zu: policy 0x%02x", i,
			      cp->filter_policy);

		zassert_ok(bt_le_scan_stop());
	}
}

/* Each option selects a different decision filter policy, so only one of them can be set */
ZTEST(decision_scan, test_scan_options_exclusive)
{
	const struct bt_le_scan_param param = {
		.type = BT_LE_SCAN_TYPE_PASSIVE,
		.options = BT_LE_SCAN_OPT_DECISIONS | BT_LE_SCAN_OPT_DECISIONS_ONLY,
		.interval = BT_GAP_SCAN_FAST_INTERVAL,
		.window = BT_GAP_SCAN_FAST_WINDOW,
	};

	zassert_equal(bt_le_scan_start(&param, NULL), -EINVAL);
	zassert_equal(hci_fake_cmd_count_opcode(BT_HCI_OP_LE_SET_EXT_SCAN_PARAM), 0U);
}
