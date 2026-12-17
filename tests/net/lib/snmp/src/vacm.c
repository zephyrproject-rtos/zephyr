/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/net/snmp.h>
#include <zephyr/ztest.h>

#include "helpers.h"
#include "snmp_vacm.h"
#include "test_objects.h"

#if defined(CONFIG_SNMP_VACM)

/* Row 3 of ifTable across its columns: one family for all columns of a
 * conceptual row, the case that RFC 3415 section 2.4 gives for families
 */
static const uint32_t if_row3[] = {1, 3, 6, 1, 2, 1, 2, 2, 1, 0, 3};
static const uint8_t if_row_mask[] = {0xFF, 0xA0};

static const uint32_t internet[] = {1, 3, 6, 1};
static const uint32_t mib2[] = {1, 3, 6, 1, 2, 1};
static const uint32_t system_group[] = {1, 3, 6, 1, 2, 1, 1};
static const uint32_t sys_contact[] = {1, 3, 6, 1, 2, 1, 1, 4};

#define FAMILY(_subtree, _excluded)                                                                \
	{.subtree = (_subtree), .subtree_len = ARRAY_SIZE(_subtree), .excluded = (_excluded)}

#define MASKED(_subtree, _mask, _excluded)                                                         \
	{.subtree = (_subtree),                                                                    \
	 .subtree_len = ARRAY_SIZE(_subtree),                                                      \
	 .mask_len = ARRAY_SIZE(_mask),                                                            \
	 .mask = (_mask),                                                                          \
	 .excluded = (_excluded)}

#define VIEW(_name, _families)                                                                     \
	{.name = (_name), .families = (_families), .family_count = ARRAY_SIZE(_families)}

/* internet without mib-2, but with system other than sysContact */
static const struct snmp_view_family nested_families[] = {
	FAMILY(internet, false),
	FAMILY(mib2, true),
	FAMILY(system_group, false),
	FAMILY(sys_contact, true),
};
static const struct snmp_view nested = VIEW("nested", nested_families);

static const struct snmp_view_family row_families[] = {MASKED(if_row3, if_row_mask, false)};
static const struct snmp_view row_view = VIEW("row", row_families);

#define CONTAINS(_view, ...) snmp_view_contains(_view, OID(__VA_ARGS__), OID_LEN(__VA_ARGS__))

ZTEST(snmp_vacm, test_view_families)
{
	static const uint32_t if_col5_row3[] = {1, 3, 6, 1, 2, 1, 2, 2, 1, 5, 3};
	/* Of the same length as if_row3: the greater subtree decides */
	static const struct snmp_view_family tie_families[] = {
		MASKED(if_row3, if_row_mask, false),
		FAMILY(if_col5_row3, true),
	};
	static const uint8_t short_mask[] = {0xFF};
	static const struct snmp_view_family short_mask_families[] = {
		MASKED(if_row3, short_mask, false),
	};
	static const struct snmp_view_family everything[] = {{.excluded = false}};
	static const struct snmp_view tie = VIEW("tie", tie_families);
	static const struct snmp_view short_mask_view = VIEW("short", short_mask_families);
	static const struct snmp_view all = VIEW("all", everything);
	static const struct snmp_view empty = {.name = "empty"};

	/* The longest subtree decides */
	zassert_true(CONTAINS(&nested, 1, 3, 6, 1, 4, 1, 9));
	zassert_true(CONTAINS(&nested, 1, 3, 6, 1), "The subtree itself");
	zassert_false(CONTAINS(&nested, 1, 3, 6), "Shorter than every subtree");
	zassert_false(CONTAINS(&nested, 1, 3, 6, 1, 2, 1, 2, 1, 0));
	zassert_true(CONTAINS(&nested, 1, 3, 6, 1, 2, 1, 1, 5, 0));
	zassert_false(CONTAINS(&nested, 1, 3, 6, 1, 2, 1, 1, 4, 0));

	/* A mask leaves the column out: row 3 in every column */
	zassert_true(CONTAINS(&row_view, 1, 3, 6, 1, 2, 1, 2, 2, 1, 5, 3));
	zassert_true(CONTAINS(&row_view, 1, 3, 6, 1, 2, 1, 2, 2, 1, 2, 3, 7));
	zassert_false(CONTAINS(&row_view, 1, 3, 6, 1, 2, 1, 2, 2, 1, 5, 4));
	zassert_false(CONTAINS(&row_view, 1, 3, 6, 1, 2, 1, 2, 3, 1, 5, 3));

	/* A mask too short for the subtree keeps the rest */
	zassert_true(CONTAINS(&short_mask_view, 1, 3, 6, 1, 2, 1, 2, 2, 1, 0, 3));
	zassert_false(CONTAINS(&short_mask_view, 1, 3, 6, 1, 2, 1, 2, 2, 1, 5, 3));

	zassert_false(CONTAINS(&tie, 1, 3, 6, 1, 2, 1, 2, 2, 1, 5, 3));
	zassert_true(CONTAINS(&tie, 1, 3, 6, 1, 2, 1, 2, 2, 1, 6, 3));

	zassert_true(CONTAINS(&all, 0, 0));
	zassert_false(CONTAINS(&empty, 1, 3, 6, 1));
	zassert_true(CONTAINS(NULL, 1, 3, 6, 1), "No view is every object");
}

/* What snmp_view_subtree() reports agrees with snmp_view_contains() for the
 * identifiers below the prefix, up to two sub-identifiers of 0 to 6 more.
 */
static void check_coverage(const struct snmp_view *view, const uint32_t *prefix, size_t len,
			   enum snmp_view_coverage expected)
{
	enum snmp_view_coverage coverage = snmp_view_subtree(view, prefix, len);
	uint32_t oid[CONFIG_SNMP_OID_MAX_LEN];
	bool some_in = false;
	bool some_out = false;

	zassert_equal(coverage, expected, "Coverage %d, expected %d", coverage, expected);

	memcpy(oid, prefix, len * sizeof(uint32_t));
	for (uint32_t a = 0; a <= 6; a++) {
		oid[len] = a;
		for (uint32_t b = 0; b <= 6; b++) {
			oid[len + 1] = b;

			for (size_t n = len + 1; n <= len + 2; n++) {
				if (snmp_view_contains(view, oid, n)) {
					some_in = true;
				} else {
					some_out = true;
				}
			}
		}
	}

	if (coverage == SNMP_VIEW_ALL) {
		zassert_false(some_out, "An identifier below is not in the view");
	} else if (coverage == SNMP_VIEW_NONE) {
		zassert_false(some_in, "An identifier below is in the view");
	} else {
		zassert_true(some_in && some_out, "SOME where the view has all or nothing");
	}
}

#define EXPECT_COVERAGE(_view, _expected, ...)                                                     \
	check_coverage(_view, OID(__VA_ARGS__), OID_LEN(__VA_ARGS__), _expected)

ZTEST(snmp_vacm, test_view_subtree)
{
	static const uint32_t if_col5_any[] = {1, 3, 6, 1, 2, 1, 2, 2, 1, 5, 2};
	static const uint32_t if_col5_row1[] = {1, 3, 6, 1, 2, 1, 2, 2, 1, 5, 1};
	static const uint32_t if_col5_row4[] = {1, 3, 6, 1, 2, 1, 2, 2, 1, 5, 4};
	/* Without the sub-identifier below the column */
	static const uint8_t column_mask[] = {0xFF, 0xC0};
	static const struct snmp_view_family no_rows_families[] = {
		FAMILY(mib2, false),
		MASKED(if_col5_any, column_mask, true),
	};
	static const struct snmp_view_family row4_families[] = {
		FAMILY(mib2, false),
		MASKED(if_col5_any, column_mask, true),
		FAMILY(if_col5_row4, false),
	};
	static const struct snmp_view_family row1_families[] = {
		FAMILY(mib2, false),
		MASKED(if_col5_any, column_mask, true),
		FAMILY(if_col5_row1, false),
	};
	static const struct snmp_view_family all_rows_families[] = {
		FAMILY(mib2, true),
		MASKED(if_col5_any, column_mask, false),
		FAMILY(if_col5_row1, true),
	};
	static const struct snmp_view no_rows = VIEW("none", no_rows_families);
	static const struct snmp_view row4 = VIEW("row4", row4_families);
	static const struct snmp_view row1 = VIEW("row1", row1_families);
	static const struct snmp_view all_rows = VIEW("all", all_rows_families);

	EXPECT_COVERAGE(&nested, SNMP_VIEW_ALL, 1, 3, 6, 1, 4);
	EXPECT_COVERAGE(&nested, SNMP_VIEW_SOME, 1, 3, 6, 1, 2);
	EXPECT_COVERAGE(&nested, SNMP_VIEW_NONE, 1, 3, 6, 1, 2, 1, 2);
	EXPECT_COVERAGE(&nested, SNMP_VIEW_SOME, 1, 3, 6, 1, 2, 1, 1);
	EXPECT_COVERAGE(&nested, SNMP_VIEW_NONE, 1, 3, 6, 1, 2, 1, 1, 4);
	EXPECT_COVERAGE(&nested, SNMP_VIEW_ALL, 1, 3, 6, 1, 2, 1, 1, 5);
	EXPECT_COVERAGE(&nested, SNMP_VIEW_SOME, 1, 3, 6);

	/* Column 5 of ifTable has row 3 in the view, column 6 of ifXTable none */
	EXPECT_COVERAGE(&row_view, SNMP_VIEW_SOME, 1, 3, 6, 1, 2, 1, 2, 2, 1, 5);
	EXPECT_COVERAGE(&row_view, SNMP_VIEW_ALL, 1, 3, 6, 1, 2, 1, 2, 2, 1, 5, 3);
	EXPECT_COVERAGE(&row_view, SNMP_VIEW_NONE, 1, 3, 6, 1, 2, 1, 31, 1, 1, 6);

	/* A family that leaves the sub-identifier below a column out of its
	 * mask has every instance of the column, unless one of the same
	 * length with a greater subtree decides about some of them.
	 */
	EXPECT_COVERAGE(&no_rows, SNMP_VIEW_NONE, 1, 3, 6, 1, 2, 1, 2, 2, 1, 5);
	EXPECT_COVERAGE(&no_rows, SNMP_VIEW_ALL, 1, 3, 6, 1, 2, 1, 2, 2, 1, 6);
	EXPECT_COVERAGE(&no_rows, SNMP_VIEW_SOME, 1, 3, 6, 1, 2, 1, 2, 2, 1);
	EXPECT_COVERAGE(&row4, SNMP_VIEW_SOME, 1, 3, 6, 1, 2, 1, 2, 2, 1, 5);
	EXPECT_COVERAGE(&row1, SNMP_VIEW_NONE, 1, 3, 6, 1, 2, 1, 2, 2, 1, 5);
	EXPECT_COVERAGE(&all_rows, SNMP_VIEW_ALL, 1, 3, 6, 1, 2, 1, 2, 2, 1, 5);

	zassert_equal(snmp_view_subtree(NULL, OID(1, 3), 2), SNMP_VIEW_ALL);
}

/* Steps 2 to 4 of isAccessAllowed */
ZTEST(snmp_vacm, test_access)
{
	static const struct snmp_vacm_group groups[] = {
		{"monitoring", SNMP_SECURITY_MODEL_V1, "monitor"},
		{"monitoring", SNMP_SECURITY_MODEL_V2C, "monitor"},
		{"nobody", SNMP_SECURITY_MODEL_V2C, "orphan"},
		{"admins", SNMP_SECURITY_MODEL_V2C, "admin"},
	};
	static const struct snmp_vacm_access access[] = {
		{.group_name = "monitoring", .read_view = "nested"},
		/* Of the security model, before the one for any */
		{.group_name = "monitoring",
		 .security_model = SNMP_SECURITY_MODEL_V1,
		 .read_view = "row"},
		{.group_name = "admins",
		 .read_view = "nested",
		 .write_view = "undefined",
		 .notify_view = "row"},
	};
	static const struct snmp_view views[] = {
		VIEW("nested", nested_families),
		VIEW("row", row_families),
	};
	static const struct snmp_vacm_config config = {
		.groups = groups,
		.group_count = ARRAY_SIZE(groups),
		.access = access,
		.access_count = ARRAY_SIZE(access),
		.views = views,
		.view_count = ARRAY_SIZE(views),
	};
	struct snmp_principal principal = {SNMP_SECURITY_MODEL_V2C, "monitor"};
	const struct snmp_view *view;

	zassert_ok(snmp_agent_set_vacm(&config));
	zassert_equal_ptr(snmp_vacm_policy(), &config);

	zassert_true(snmp_access_view(&config, &principal, SNMP_VIEW_READ, &view));
	zassert_equal_ptr(view, &views[0]);
	zassert_false(snmp_access_view(&config, &principal, SNMP_VIEW_WRITE, &view),
		      "No write view");

	principal.security_model = SNMP_SECURITY_MODEL_V1;
	zassert_true(snmp_access_view(&config, &principal, SNMP_VIEW_READ, &view));
	zassert_equal_ptr(view, &views[1]);

	/* No group, no access entry */
	principal = (struct snmp_principal){SNMP_SECURITY_MODEL_V1, "admin"};
	zassert_false(snmp_access_view(&config, &principal, SNMP_VIEW_READ, &view));
	principal = (struct snmp_principal){SNMP_SECURITY_MODEL_V2C, "orphan"};
	zassert_false(snmp_access_view(&config, &principal, SNMP_VIEW_READ, &view));

	principal = (struct snmp_principal){SNMP_SECURITY_MODEL_V2C, "admin"};
	zassert_true(snmp_access_view(&config, &principal, SNMP_VIEW_NOTIFY, &view));
	zassert_equal_ptr(view, &views[1]);
	principal = (struct snmp_principal){SNMP_SECURITY_MODEL_V2C, "monitor"};
	zassert_false(snmp_access_view(&config, &principal, SNMP_VIEW_NOTIFY, &view));

	/* A view name the policy has no view of is a view without objects */
	principal = (struct snmp_principal){SNMP_SECURITY_MODEL_V2C, "admin"};
	zassert_true(snmp_access_view(&config, &principal, SNMP_VIEW_WRITE, &view));
	zassert_not_null(view);
	zassert_false(CONTAINS(view, 1, 3, 6, 1));
}

ZTEST(snmp_vacm, test_invalid_policies)
{
	static const uint32_t too_long[CONFIG_SNMP_OID_MAX_LEN + 1] = {1, 3};
	static const uint8_t mask17[17];
	static const struct snmp_view_family twice[] = {FAMILY(mib2, false), FAMILY(mib2, true)};
	static const struct snmp_view_family no_subtree[] = {{.subtree_len = 2}};
	static const struct snmp_view_family long_subtree[] = {FAMILY(too_long, false)};
	static const struct snmp_view_family long_mask[] = {
		{.subtree = mib2,
		 .subtree_len = ARRAY_SIZE(mib2),
		 .mask = mask17,
		 .mask_len = ARRAY_SIZE(mask17)},
	};
	static const struct snmp_view_family no_mask[] = {
		{.subtree = mib2, .subtree_len = ARRAY_SIZE(mib2), .mask_len = 1},
	};
	static const struct snmp_vacm_group bad_groups[][1] = {
		{{"g", SNMP_SECURITY_MODEL_ANY, "a"}},
		{{"g", (enum snmp_security_model)7, "a"}},
		{{"g", SNMP_SECURITY_MODEL_V2C, ""}},
		{{NULL, SNMP_SECURITY_MODEL_V2C, "a"}},
		{{"123456789012345678901234567890123", SNMP_SECURITY_MODEL_V2C, "a"}},
	};
	static const struct snmp_vacm_group same_groups[] = {
		{"g", SNMP_SECURITY_MODEL_V2C, "a"},
		{"h", SNMP_SECURITY_MODEL_V2C, "a"},
	};
	static const struct snmp_vacm_access bad_access[][1] = {
		{{.group_name = NULL}},
		{{.group_name = "g", .security_model = (enum snmp_security_model)7}},
		{{.group_name = "g", .read_view = ""}},
		{{.group_name = "g", .notify_view = "123456789012345678901234567890123"}},
	};
	static const struct snmp_vacm_access same_access[] = {
		{.group_name = "g", .read_view = "v"},
		{.group_name = "g", .write_view = "v"},
	};
	static const struct snmp_view bad_views[][1] = {
		{{.name = NULL}},
		{VIEW("v", twice)},
		{VIEW("v", no_subtree)},
		{VIEW("v", long_subtree)},
		{VIEW("v", long_mask)},
		{VIEW("v", no_mask)},
		{{.name = "v", .family_count = 1}},
	};
	static const struct snmp_view same_views[] = {
		VIEW("nested", nested_families),
		VIEW("nested", row_families),
	};
	/* An access entry of a group without principals, naming a view the
	 * policy does not have, is no error.
	 */
	static const struct snmp_vacm_access dangling[] = {
		{.group_name = "nobody", .read_view = "undefined"},
	};

	zassert_equal(snmp_agent_set_vacm(&(struct snmp_vacm_config){.group_count = 1}), -EINVAL);
	zassert_equal(snmp_agent_set_vacm(&(struct snmp_vacm_config){.access_count = 1}), -EINVAL);
	zassert_equal(snmp_agent_set_vacm(&(struct snmp_vacm_config){.view_count = 1}), -EINVAL);

	for (size_t i = 0; i < ARRAY_SIZE(bad_groups); i++) {
		zassert_equal(snmp_agent_set_vacm(&(struct snmp_vacm_config){
				      .groups = bad_groups[i], .group_count = 1}),
			      -EINVAL, "Group %zu", i);
	}

	zassert_equal(snmp_agent_set_vacm(
			      &(struct snmp_vacm_config){.groups = same_groups, .group_count = 2}),
		      -EINVAL);

	for (size_t i = 0; i < ARRAY_SIZE(bad_access); i++) {
		zassert_equal(snmp_agent_set_vacm(&(struct snmp_vacm_config){
				      .access = bad_access[i], .access_count = 1}),
			      -EINVAL, "Access entry %zu", i);
	}

	zassert_equal(snmp_agent_set_vacm(
			      &(struct snmp_vacm_config){.access = same_access, .access_count = 2}),
		      -EINVAL);

	for (size_t i = 0; i < ARRAY_SIZE(bad_views); i++) {
		zassert_equal(snmp_agent_set_vacm(&(struct snmp_vacm_config){.views = bad_views[i],
									     .view_count = 1}),
			      -EINVAL, "View %zu", i);
	}

	zassert_equal(snmp_agent_set_vacm(
			      &(struct snmp_vacm_config){.views = same_views, .view_count = 2}),
		      -EINVAL);

	zassert_ok(snmp_agent_set_vacm(
		&(struct snmp_vacm_config){.access = dangling, .access_count = 1}));
	zassert_ok(snmp_agent_set_vacm(NULL));
}

/*
 * The policy of the request tests: readers see the test subtree without b,
 * table u and row 2 of table t; writers see the same and may set c, and d
 * when they are of SNMPv2c.
 */
static const uint32_t base_subtree[] = {TEST_BASE};
static const uint32_t b_subtree[] = {TEST_OID_B};
static const uint32_t u_subtree[] = {TEST_OID_U_ENTRY};
static const uint32_t t_row2_subtree[] = {TEST_OID_T_ENTRY, 0, 2};
static const uint8_t any_column[] = {0xFF, 0x40};
static const uint32_t c_subtree[] = {TEST_OID_C};
static const uint32_t d_subtree[] = {TEST_OID_D};

static const struct snmp_view_family partial_families[] = {
	FAMILY(base_subtree, false),
	FAMILY(b_subtree, true),
	FAMILY(u_subtree, true),
	MASKED(t_row2_subtree, any_column, true),
};
static const struct snmp_view_family c_families[] = {FAMILY(c_subtree, false)};
static const struct snmp_view_family cd_families[] = {
	FAMILY(c_subtree, false),
	FAMILY(d_subtree, false),
};
static const struct snmp_view request_views[] = {
	VIEW("partial", partial_families),
	VIEW("c", c_families),
	VIEW("cd", cd_families),
};
static const struct snmp_vacm_group request_groups[] = {
	{"readers", SNMP_SECURITY_MODEL_V1, SNMP_SECURITY_NAME_READ},
	{"readers", SNMP_SECURITY_MODEL_V2C, SNMP_SECURITY_NAME_READ},
	{"writers", SNMP_SECURITY_MODEL_V1, SNMP_SECURITY_NAME_WRITE},
	{"writers", SNMP_SECURITY_MODEL_V2C, SNMP_SECURITY_NAME_WRITE},
};
static const struct snmp_vacm_access request_access[] = {
	{.group_name = "readers", .read_view = "partial"},
	{.group_name = "writers", .read_view = "partial", .write_view = "c"},
	{.group_name = "writers",
	 .security_model = SNMP_SECURITY_MODEL_V2C,
	 .read_view = "partial",
	 .write_view = "cd"},
};
static const struct snmp_vacm_config request_policy = {
	.groups = request_groups,
	.group_count = ARRAY_SIZE(request_groups),
	.access = request_access,
	.access_count = ARRAY_SIZE(request_access),
	.views = request_views,
	.view_count = ARRAY_SIZE(request_views),
};

ZTEST(snmp_vacm, test_get)
{
	const struct req_vb vbs[] = {
		VB_NULL(TEST_OID_A, 0),         VB_NULL(TEST_OID_B, 0),
		VB_NULL(TEST_OID_U_COL1, 1, 9), VB_NULL(TEST_OID_T_COL1, 2),
		VB_NULL(TEST_OID_T_COL2, 5),
	};
	size_t u_calls = test_u_get_calls();
	const struct response *rsp;

	zassert_ok(snmp_agent_set_vacm(&request_policy));

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, vbs, ARRAY_SIZE(vbs));
	zassert_not_null(rsp);
	expect_ok(rsp, ARRAY_SIZE(vbs));
	zassert_equal(rsp->vb[0].tag, SNMP_BER_TAG_INTEGER);
	zassert_equal(rsp->vb[1].tag, SNMP_BER_TAG_NO_SUCH_OBJECT);
	zassert_equal(rsp->vb[2].tag, SNMP_BER_TAG_NO_SUCH_OBJECT);
	/* Rows 5 and 10 of the column are in the view */
	zassert_equal(rsp->vb[3].tag, SNMP_BER_TAG_NO_SUCH_INSTANCE);
	zassert_equal(rsp->vb[4].tag, SNMP_BER_TAG_GAUGE32);
	zassert_equal(test_u_get_calls(), u_calls, "Getter outside the view called");

	rsp = exchange(V1, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, vbs, ARRAY_SIZE(vbs));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NO_SUCH_NAME, 2);
}

/* RFC 3416 4.2.1: a scalar whose instance the view excludes names no object,
 * so that its answer is that of a name no object has.
 */
ZTEST(snmp_vacm, test_get_scalar_excluded_by_instance)
{
	static const uint32_t a_instance[] = {TEST_OID_A, 0};
	static const struct snmp_view_family families[] = {
		FAMILY(base_subtree, false),
		FAMILY(a_instance, true),
	};
	static const struct snmp_view views[] = {VIEW("v", families)};
	static const struct snmp_vacm_access access[] = {
		{.group_name = "readers", .read_view = "v"},
	};
	static const struct snmp_vacm_config policy = {
		.groups = request_groups,
		.group_count = ARRAY_SIZE(request_groups),
		.access = access,
		.access_count = ARRAY_SIZE(access),
		.views = views,
		.view_count = ARRAY_SIZE(views),
	};
	const struct req_vb vbs[] = {
		VB_NULL(TEST_OID_A, 0),
		VB_NULL(TEST_OID_A, 1),
		VB_NULL(TEST_OID_A, 0, 1),
		VB_NULL(TEST_OID_C, 0),
	};
	const struct response *rsp;

	zassert_ok(snmp_agent_set_vacm(&policy));

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, vbs, ARRAY_SIZE(vbs));
	zassert_not_null(rsp);
	expect_ok(rsp, ARRAY_SIZE(vbs));
	zassert_equal(rsp->vb[0].tag, SNMP_BER_TAG_NO_SUCH_OBJECT);
	zassert_equal(rsp->vb[1].tag, SNMP_BER_TAG_NO_SUCH_OBJECT);
	zassert_equal(rsp->vb[2].tag, SNMP_BER_TAG_NO_SUCH_OBJECT);
	zassert_equal(rsp->vb[3].tag, SNMP_BER_TAG_INTEGER, "Another scalar in the view");
}

/* RFC 3416 4.2.1: a name outside the view whose object has an instance in
 * the view names no instance; one whose object has none names no object.
 */
ZTEST(snmp_vacm, test_get_instances)
{
	static const uint32_t t_row5[] = {TEST_OID_T_COL1, 5};
	static const uint32_t u_row[] = {TEST_OID_U_COL1, 1, 10};
	static const struct snmp_view_family instance_families[] = {
		FAMILY(t_row5, false),
		FAMILY(u_row, false),
	};
	static const struct snmp_view instance_view = VIEW("instances", instance_families);
	static const struct snmp_vacm_access instance_access[] = {
		{.group_name = "readers", .read_view = "instances"},
	};
	static const struct snmp_vacm_config instance_policy = {
		.groups = request_groups,
		.group_count = ARRAY_SIZE(request_groups),
		.access = instance_access,
		.access_count = ARRAY_SIZE(instance_access),
		.views = &instance_view,
		.view_count = 1,
	};
	const struct req_vb vbs[] = {
		VB_NULL(TEST_OID_T_COL1, 5), VB_NULL(TEST_OID_T_COL1, 10),
		VB_NULL(TEST_OID_T_COL1),    VB_NULL(TEST_OID_U_COL1, 2, 0),
		VB_NULL(TEST_OID_T_COL2, 5), VB_NULL(TEST_OID_A, 0),
		VB_NULL(TEST_BASE, 9, 0),
	};
	const uint8_t expected[] = {
		SNMP_BER_TAG_INTEGER,          SNMP_BER_TAG_NO_SUCH_INSTANCE,
		SNMP_BER_TAG_NO_SUCH_INSTANCE, SNMP_BER_TAG_NO_SUCH_INSTANCE,
		SNMP_BER_TAG_NO_SUCH_OBJECT,   SNMP_BER_TAG_NO_SUCH_OBJECT,
		SNMP_BER_TAG_NO_SUCH_OBJECT,
	};
	size_t u_calls = test_u_get_calls();
	const struct response *rsp;

	zassert_ok(snmp_agent_set_vacm(&instance_policy));

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, vbs, ARRAY_SIZE(vbs));
	zassert_not_null(rsp);
	expect_ok(rsp, ARRAY_SIZE(vbs));
	for (size_t i = 0; i < ARRAY_SIZE(vbs); i++) {
		zassert_equal(rsp->vb[i].tag, expected[i], "Binding %zu tag 0x%02x", i,
			      rsp->vb[i].tag);
	}

	zassert_equal(test_u_get_calls(), u_calls, "Getter outside the view called");

	/* Version 1 names the first binding outside the view */
	for (size_t i = 1; i < ARRAY_SIZE(vbs); i++) {
		rsp = exchange(V1, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, &vbs[i], 1);
		zassert_not_null(rsp);
		expect_error(rsp, SNMP_ERR_NO_SUCH_NAME, 1);
	}
}

ZTEST(snmp_vacm, test_getnext_and_getbulk)
{
	const struct req_vb from_a[] = {VB_NULL(TEST_OID_A, 0)};
	const struct req_vb from_t[] = {VB_NULL(TEST_OID_T_COL2, 10)};
	const uint32_t *expected[] = {
		OID(TEST_OID_T_COL1, 5),  OID(TEST_OID_T_COL1, 10), OID(TEST_OID_T_COL2, 5),
		OID(TEST_OID_T_COL2, 10), OID(TEST_OID_D, 0),
	};
	const size_t expected_len[] = {
		OID_LEN(TEST_OID_T_COL1, 5), OID_LEN(TEST_OID_T_COL1, 10),
		OID_LEN(TEST_OID_T_COL2, 5), OID_LEN(TEST_OID_T_COL2, 10),
		OID_LEN(TEST_OID_D, 0),
	};
	size_t u_calls = test_u_get_calls();
	const struct response *rsp;

	zassert_ok(snmp_agent_set_vacm(&request_policy));

	/* Past b and row 2 of table t */
	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_NEXT_REQUEST, 0, 0, from_a,
		       ARRAY_SIZE(from_a));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	expect_oid(&rsp->vb[0], expected[0], expected_len[0]);

	/* Past table u, whose getter is not called */
	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_NEXT_REQUEST, 0, 0, from_t,
		       ARRAY_SIZE(from_t));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	expect_oid(&rsp->vb[0], OID(TEST_OID_D, 0), OID_LEN(TEST_OID_D, 0));

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_BULK_REQUEST, 0, ARRAY_SIZE(expected),
		       from_a, ARRAY_SIZE(from_a));
	zassert_not_null(rsp);
	expect_ok(rsp, ARRAY_SIZE(expected));
	for (size_t i = 0; i < ARRAY_SIZE(expected); i++) {
		expect_oid(&rsp->vb[i], expected[i], expected_len[i]);
	}

	zassert_equal(test_u_get_calls(), u_calls, "Getter outside the view called");
}

ZTEST(snmp_vacm, test_end_of_view)
{
	static const uint32_t t_subtree[] = {TEST_OID_T_ENTRY};
	static const struct snmp_view_family t_families[] = {FAMILY(t_subtree, false)};
	static const struct snmp_view t_view = VIEW("t", t_families);
	static const struct snmp_vacm_access t_access[] = {
		{.group_name = "readers", .read_view = "t"},
	};
	static const struct snmp_vacm_config t_policy = {
		.groups = request_groups,
		.group_count = ARRAY_SIZE(request_groups),
		.access = t_access,
		.access_count = ARRAY_SIZE(t_access),
		.views = &t_view,
		.view_count = 1,
	};
	const struct req_vb from_last[] = {VB_NULL(TEST_OID_T_COL2, 10)};
	const struct response *rsp;

	zassert_ok(snmp_agent_set_vacm(&t_policy));

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_NEXT_REQUEST, 0, 0, from_last,
		       ARRAY_SIZE(from_last));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	zassert_equal(rsp->vb[0].tag, SNMP_BER_TAG_END_OF_MIB_VIEW);

	rsp = exchange(V1, "public", SNMP_BER_TAG_GET_NEXT_REQUEST, 0, 0, from_last,
		       ARRAY_SIZE(from_last));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NO_SUCH_NAME, 1);
}

ZTEST(snmp_vacm, test_set)
{
	const struct req_vb set_c[] = {VB_INT(9, TEST_OID_C, 0)};
	/* a is read-only: noAccess comes before notWritable */
	const struct req_vb set_a[] = {VB_INT(9, TEST_OID_A, 0)};
	const struct req_vb set_c_e[] = {VB_INT(8, TEST_OID_C, 0), VB_INT(8, TEST_OID_E, 0)};
	const struct req_vb set_c_d[] = {VB_INT(8, TEST_OID_C, 0), VB_INT(8, TEST_OID_D, 0)};
	const struct req_vb set_c_d_v1[] = {VB_INT(7, TEST_OID_C, 0), VB_INT(7, TEST_OID_D, 0)};
	uint32_t uses = snmp_stats.in_bad_community_uses;
	const struct response *rsp;

	zassert_ok(snmp_agent_set_vacm(&request_policy));

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, set_c, ARRAY_SIZE(set_c));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	zassert_equal(test_c_value(), 9);

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, set_a, ARRAY_SIZE(set_a));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NO_ACCESS, 1);

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, set_c_e,
		       ARRAY_SIZE(set_c_e));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NO_ACCESS, 2);
	expect_echo(rsp, set_c_e, ARRAY_SIZE(set_c_e));
	zassert_equal(test_c_value(), 9, "Changed although another binding was refused");
	zassert_equal(test_e_value(), 42);

	/* The access entry of SNMPv2c comes before the one for any model */
	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, set_c_d,
		       ARRAY_SIZE(set_c_d));
	zassert_not_null(rsp);
	expect_ok(rsp, ARRAY_SIZE(set_c_d));
	zassert_equal(test_d_value(), 8);

	rsp = exchange(V1, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, set_c_d_v1,
		       ARRAY_SIZE(set_c_d_v1));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NO_SUCH_NAME, 2);
	zassert_equal(test_c_value(), 8);
	zassert_equal(test_d_value(), 8);

	/* Readers have no write view */
	rsp = exchange(V2C, "public", SNMP_BER_TAG_SET_REQUEST, 0, 0, set_c, ARRAY_SIZE(set_c));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_AUTHORIZATION_ERROR, 0);

	/* Once per message */
	zassert_equal(snmp_stats.in_bad_community_uses, uses + 4U);
}

ZTEST(snmp_vacm, test_no_group)
{
	static const struct snmp_community other[] = {
		{.name = "other", .security_name = "other"},
	};
	const struct req_vb get_a[] = {VB_NULL(TEST_OID_A, 0)};
	const struct response *rsp;

	zassert_ok(snmp_agent_set_vacm(&request_policy));
	zassert_ok(snmp_agent_set_communities(other, ARRAY_SIZE(other)));

	rsp = exchange(V2C, "other", SNMP_BER_TAG_GET_REQUEST, 0, 0, get_a, ARRAY_SIZE(get_a));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_AUTHORIZATION_ERROR, 0);

	/* Without a policy, the read security name may read everything again */
	zassert_ok(snmp_agent_set_communities(NULL, 0));
	zassert_ok(snmp_agent_set_vacm(NULL));
	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, get_a, ARRAY_SIZE(get_a));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
}

static int hook_ret;

static void set_vacm_hook(void)
{
	hook_ret = snmp_agent_set_vacm(NULL);
}

ZTEST(snmp_vacm, test_set_in_request)
{
	const struct req_vb get_c[] = {VB_NULL(TEST_OID_C, 0)};
	const struct response *rsp;

	zassert_ok(snmp_agent_set_vacm(&request_policy));

	hook_ret = 0;
	test_set_get_hook(set_vacm_hook);
	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, get_c, ARRAY_SIZE(get_c));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	zassert_equal(hook_ret, -EDEADLK);
}

static K_THREAD_STACK_DEFINE(replace_stack, 1024 + CONFIG_TEST_EXTRA_STACK_SIZE);
static struct k_thread replace_thread;
static K_SEM_DEFINE(replaced, 0, 1);
static int replace_ret;

static void replace_policy(void *p1, void *p2, void *p3)
{
	/* No principal has a group */
	static const struct snmp_vacm_config nobody;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* Checked by the test: an assertion that fails here would end the
	 * test in the middle of its request, which the agent would wait for
	 * for ever.
	 */
	replace_ret = snmp_agent_set_vacm(&nobody);
	k_sem_give(&replaced);
}

/* Let another thread replace the policy, which then waits for this request */
static void replace_policy_hook(void)
{
	k_thread_create(&replace_thread, replace_stack, K_THREAD_STACK_SIZEOF(replace_stack),
			replace_policy, NULL, NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	hook_ret = k_sem_take(&replaced, K_MSEC(100));
}

/* A request is answered by the policy it began with, whatever replaces it */
ZTEST(snmp_vacm, test_replace_during_request)
{
	const struct req_vb get_c_a[] = {VB_NULL(TEST_OID_C, 0), VB_NULL(TEST_OID_A, 0)};
	const struct req_vb get_a[] = {VB_NULL(TEST_OID_A, 0)};
	const struct response *rsp;

	zassert_ok(snmp_agent_set_vacm(&request_policy));

	hook_ret = 0;
	test_set_get_hook(replace_policy_hook);
	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, get_c_a, ARRAY_SIZE(get_c_a));
	test_set_get_hook(NULL);
	zassert_ok(k_sem_take(&replaced, K_MSEC(500)), "Not replaced after the request");
	zassert_ok(k_thread_join(&replace_thread, K_FOREVER));
	zassert_ok(replace_ret);

	zassert_equal(hook_ret, -EAGAIN, "Replaced while a request uses the policy");
	zassert_not_null(rsp);
	expect_ok(rsp, ARRAY_SIZE(get_c_a));

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, get_a, ARRAY_SIZE(get_a));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_AUTHORIZATION_ERROR, 0);
}

/* A column whose instances a family with a mask leaves out of the view as a
 * whole has no potential instance in it: its names are those of no object.
 */
ZTEST(snmp_vacm, test_get_column_without_instances)
{
	static const uint32_t t_col2_any[] = {TEST_OID_T_COL2, 0};
	static const uint8_t column_mask[] = {0xFF, 0x80};
	static const struct snmp_view_family families[] = {
		FAMILY(base_subtree, false),
		MASKED(t_col2_any, column_mask, true),
	};
	static const struct snmp_view views[] = {VIEW("v", families)};
	static const struct snmp_vacm_access access[] = {
		{.group_name = "readers", .read_view = "v"},
	};
	static const struct snmp_vacm_config policy = {
		.groups = request_groups,
		.group_count = ARRAY_SIZE(request_groups),
		.access = access,
		.access_count = ARRAY_SIZE(access),
		.views = views,
		.view_count = ARRAY_SIZE(views),
	};
	const struct req_vb vbs[] = {
		VB_NULL(TEST_OID_T_COL2, 5),
		VB_NULL(TEST_OID_T_COL2, 5, 1),
		VB_NULL(TEST_OID_T_COL1, 5),
	};
	const struct response *rsp;

	zassert_ok(snmp_agent_set_vacm(&policy));

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, vbs, ARRAY_SIZE(vbs));
	zassert_not_null(rsp);
	expect_ok(rsp, ARRAY_SIZE(vbs));
	zassert_equal(rsp->vb[0].tag, SNMP_BER_TAG_NO_SUCH_OBJECT);
	zassert_equal(rsp->vb[1].tag, SNMP_BER_TAG_NO_SUCH_OBJECT);
	zassert_equal(rsp->vb[2].tag, SNMP_BER_TAG_INTEGER, "Another column in the view");
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	test_c_reset();
	zassert_ok(snmp_agent_set_communities(NULL, 0));
	zassert_ok(snmp_agent_set_vacm(NULL));
	/* Given by a thread that a test which failed did not wait for */
	k_sem_reset(&replaced);
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	test_c_reset();
	zassert_ok(snmp_agent_set_vacm(NULL));
}

ZTEST_SUITE(snmp_vacm, NULL, NULL, before, after, NULL);

#endif /* CONFIG_SNMP_VACM */
