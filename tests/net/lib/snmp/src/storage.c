/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/net/snmp.h>
#include <zephyr/ztest.h>

static int fake_load(enum snmp_storage_item item, void *buf, size_t size)
{
	ARG_UNUSED(item);
	ARG_UNUSED(buf);
	ARG_UNUSED(size);

	return -ENOENT;
}

static int fake_store(enum snmp_storage_item item, const void *data, size_t len)
{
	ARG_UNUSED(item);
	ARG_UNUSED(data);
	ARG_UNUSED(len);

	return 0;
}

static const struct snmp_storage fake = {.load = fake_load, .store = fake_store};

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	(void)snmp_agent_stop();
	zassert_ok(snmp_agent_set_storage(NULL));
}

ZTEST(snmp_storage, test_registration)
{
	const struct snmp_storage no_load = {.store = fake_store};
	const struct snmp_storage no_store = {.load = fake_load};

	zassert_equal(snmp_agent_set_storage(&no_load), -EINVAL);
	zassert_equal(snmp_agent_set_storage(&no_store), -EINVAL);
	zassert_ok(snmp_agent_set_storage(&fake));
	zassert_ok(snmp_agent_set_storage(NULL));
}

/* The storage cannot be changed while the agent runs. */
ZTEST(snmp_storage, test_registration_while_running)
{
	static const struct snmp_storage other = {.load = fake_load, .store = fake_store};

	zassert_ok(snmp_agent_set_storage(&fake));
	zassert_ok(snmp_agent_start());

	zassert_equal(snmp_agent_set_storage(NULL), -EBUSY);
	zassert_equal(snmp_agent_set_storage(&other), -EBUSY);

	zassert_ok(snmp_agent_stop());
	zassert_ok(snmp_agent_set_storage(NULL));
}

ZTEST_SUITE(snmp_storage, NULL, NULL, NULL, after, NULL);
