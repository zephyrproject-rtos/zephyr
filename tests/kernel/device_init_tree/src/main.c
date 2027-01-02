/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/device.h>

#define PARENT DEVICE_DT_GET(DT_NODELABEL(dtree_parent))
#define CHILD  DEVICE_DT_GET(DT_NODELABEL(dtree_child))

static bool parent_ready_when_child_inited;
static int child_init_count;

static int dtree_parent_init(const struct device *dev)
{
	ARG_UNUSED(dev);
	return 0;
}

static int dtree_child_init(const struct device *dev)
{
	ARG_UNUSED(dev);
	parent_ready_when_child_inited = device_is_ready(PARENT);
	child_init_count++;
	return 0;
}

DEVICE_DT_DEFINE(DT_NODELABEL(dtree_parent), dtree_parent_init, NULL, NULL, NULL,
		 POST_KERNEL, 50, NULL);
DEVICE_DT_DEFINE(DT_NODELABEL(dtree_child), dtree_child_init, NULL, NULL, NULL,
		 POST_KERNEL, 50, NULL);

/**
 * @brief device_init_deferred_tree() brings up a deferred subtree in order.
 *
 * Both devices are deferred, so neither is ready at boot. Initializing the
 * root must initialize the root and then its supported child, parent first,
 * and must be idempotent on a second call.
 */
ZTEST(device_init_tree, test_tree_brings_up_subtree)
{
	int ret;

	zassert_false(device_is_ready(PARENT), "parent must be deferred");
	zassert_false(device_is_ready(CHILD), "child must be deferred");

	ret = device_init_deferred_tree(PARENT);
	zassert_ok(ret, "tree init failed: %d", ret);

	zassert_true(device_is_ready(PARENT), "parent not ready after tree init");
	zassert_true(device_is_ready(CHILD), "child not ready after tree init");
	zassert_true(parent_ready_when_child_inited,
		     "child was initialized before its parent");
	zassert_equal(child_init_count, 1, "child initialized %d times",
		      child_init_count);

	/* Idempotent: a second call is a no-op and does not re-init. */
	ret = device_init_deferred_tree(PARENT);
	zassert_ok(ret, "second tree init failed: %d", ret);
	zassert_equal(child_init_count, 1, "child re-initialized");
}

/**
 * @brief A null root is rejected.
 */
ZTEST(device_init_tree, test_null_root)
{
	zassert_equal(device_init_deferred_tree(NULL), -ENODEV);
}

ZTEST_SUITE(device_init_tree, NULL, NULL, NULL, NULL, NULL);
