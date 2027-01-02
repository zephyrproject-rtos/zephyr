/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* The SNMP engine: its identifier, snmpEngineBoots and snmpEngineTime. */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/net/snmp.h>
#include <zephyr/net/socket.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>

#include "helpers.h"
#include "snmp_engine.h"

#if defined(CONFIG_SNMP_FRAMEWORK_MIB)

/* The agent derives its identifier for the tests that do not set one */
BUILD_ASSERT(CONFIG_SNMP_ENTERPRISE_NUMBER > 0, "The tests need CONFIG_SNMP_ENTERPRISE_NUMBER");

#define ENGINE_MAX   INT32_MAX
#define TIME_WRAP_MS (((int64_t)ENGINE_MAX + 1) * MSEC_PER_SEC)

/* An identifier the application sets: enterprise 32473, text "test". */
static const uint8_t app_engine_id[] = {0x80, 0x00, 0x7e, 0xd9, 0x04, 't', 'e', 's', 't'};

/* A storage of the boots with failure injection; it discards other items. */
static uint8_t boots_data[8];
static size_t boots_len;
static bool boots_present;
static int load_error;
static int store_error;
static int boots_stores;

static int fake_load(enum snmp_storage_item item, void *buf, size_t size)
{
	if (item != SNMP_STORAGE_ENGINE_BOOTS) {
		return -ENOENT;
	}

	if (load_error != 0) {
		return load_error;
	}

	if (!boots_present) {
		return -ENOENT;
	}

	if (boots_len > size) {
		return -EMSGSIZE;
	}

	memcpy(buf, boots_data, boots_len);

	return (int)boots_len;
}

static int fake_store(enum snmp_storage_item item, const void *data, size_t len)
{
	if (item != SNMP_STORAGE_ENGINE_BOOTS) {
		return 0;
	}

	boots_stores++;

	if (store_error != 0) {
		return store_error;
	}

	/* Refused rather than asserted: an assertion in a callback of the agent
	 * ends the thread where it is, and the agent may then wait for ever for
	 * the end of the request it was in.
	 */
	if (len > sizeof(boots_data)) {
		return -EMSGSIZE;
	}

	memcpy(boots_data, data, len);
	boots_len = len;
	boots_present = true;

	return 0;
}

static const struct snmp_storage fake = {.load = fake_load, .store = fake_store};

static void preset_boots(uint32_t boots)
{
	sys_put_be32(boots, boots_data);
	boots_len = sizeof(uint32_t);
	boots_present = true;
}

static uint32_t stored_boots(void)
{
	zassert_true(boots_present, "Nothing stored");
	zassert_equal(boots_len, sizeof(uint32_t));

	return sys_get_be32(boots_data);
}

static int32_t current_boots(void)
{
	int32_t boots;
	int32_t secs;

	zassert_ok(snmp_engine_clock(k_uptime_get(), &boots, &secs));

	return boots;
}

/* Start the agent and stop it again, returning the boots of that start. */
static int32_t start_stop(void)
{
	int32_t boots;

	zassert_ok(snmp_agent_start());
	boots = current_boots();
	zassert_ok(snmp_agent_stop());

	return boots;
}

static void expect_refused(int err)
{
	zassert_equal(snmp_agent_start(), err);
	zassert_equal(snmp_agent_stop(), -EALREADY, "A refused start left the agent running");
}

static void expect_id(const uint8_t *id, size_t len)
{
	uint8_t buf[SNMP_ENGINE_ID_MAX_LEN];
	int ret;

	ret = snmp_engine_get_id(buf);
	zassert_equal(ret, (int)len, "Identifier of %d bytes", ret);
	zassert_mem_equal(buf, id, len);
}

static void reset(void)
{
	memset(boots_data, 0, sizeof(boots_data));
	boots_len = 0U;
	boots_present = false;
	load_error = 0;
	store_error = 0;
	boots_stores = 0;
	test_set_device_id(test_default_device_id, sizeof(test_default_device_id));
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	(void)snmp_agent_stop();
	reset();
	zassert_ok(snmp_agent_set_storage(&fake));
	zassert_ok(snmp_agent_set_engine_id(NULL, 0));
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	(void)snmp_agent_stop();
	zassert_ok(snmp_agent_set_storage(NULL));
	zassert_ok(snmp_agent_set_engine_id(NULL, 0));
	reset();
}

ZTEST(snmp_engine, test_set_id_validation)
{
	static const uint8_t zeros[8];
	static const uint8_t local[] = {0x80, 0x00, 0x00, 0x00, 0x06};
	static const uint8_t local_longer[] = {0x80, 0x00, 0x00, 0x00, 0x06, 0x01};
	uint8_t ones[8];
	uint8_t longest[SNMP_ENGINE_ID_MAX_LEN + 1];

	memset(ones, 0xff, sizeof(ones));
	memset(longest, 0x42, sizeof(longest));

	zassert_equal(snmp_agent_set_engine_id(app_engine_id, SNMP_ENGINE_ID_MIN_LEN - 1), -EINVAL);
	zassert_equal(snmp_agent_set_engine_id(longest, SNMP_ENGINE_ID_MAX_LEN + 1), -EINVAL);
	zassert_equal(snmp_agent_set_engine_id(zeros, sizeof(zeros)), -EINVAL);
	zassert_equal(snmp_agent_set_engine_id(ones, sizeof(ones)), -EINVAL);
	zassert_equal(snmp_agent_set_engine_id(local, sizeof(local)), -EINVAL,
		      "The localEngineID of RFC 5343 names no engine");

	zassert_ok(snmp_agent_set_engine_id(local_longer, sizeof(local_longer)));
	zassert_ok(snmp_agent_set_engine_id(app_engine_id, SNMP_ENGINE_ID_MIN_LEN));
	zassert_ok(snmp_agent_set_engine_id(longest, SNMP_ENGINE_ID_MAX_LEN));
	zassert_ok(snmp_agent_set_engine_id(NULL, 0));

	/* Only while the agent is stopped */
	zassert_ok(snmp_agent_set_engine_id(app_engine_id, sizeof(app_engine_id)));
	zassert_ok(snmp_agent_start());
	zassert_equal(snmp_agent_set_engine_id(local_longer, sizeof(local_longer)), -EBUSY);
	zassert_equal(snmp_agent_set_engine_id(NULL, 0), -EBUSY);
	expect_id(app_engine_id, sizeof(app_engine_id));
}

/* The identifier the application sets wins over the derived one, and takes
 * effect at the next start.
 */
ZTEST(snmp_engine, test_set_id)
{
	static const uint8_t other[] = {0x80, 0x00, 0x7e, 0xd9, 0x04, 'o', 't', 'h', 'e', 'r'};

	zassert_ok(snmp_agent_set_engine_id(app_engine_id, sizeof(app_engine_id)));
	zassert_ok(snmp_agent_start());
	expect_id(app_engine_id, sizeof(app_engine_id));
	zassert_ok(snmp_agent_stop());

	zassert_ok(snmp_agent_set_engine_id(other, sizeof(other)));
	expect_id(app_engine_id, sizeof(app_engine_id));
	zassert_ok(snmp_agent_start());
	expect_id(other, sizeof(other));
}

/* The identifier derived from the enterprise number and the device ID. */
static size_t derived_id(uint8_t *id, const uint8_t *dev, size_t dev_len)
{
	sys_put_be32(0x80000000U | (uint32_t)CONFIG_SNMP_ENTERPRISE_NUMBER, id);
	id[4] = 5;
	memcpy(&id[5], dev, dev_len);

	return 5U + dev_len;
}

/* Without an identifier of the application, the enterprise number and the
 * device ID make one, of format 5.
 */
ZTEST(snmp_engine, test_derived_id)
{
	static const uint8_t longest[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
	static const uint8_t shortest[1] = {0x5a};
	uint8_t expected[SNMP_ENGINE_ID_MAX_LEN];

	zassert_ok(snmp_agent_start());
	expect_id(expected,
		  derived_id(expected, test_default_device_id, sizeof(test_default_device_id)));
	zassert_ok(snmp_agent_stop());

	test_set_device_id(longest, sizeof(longest));
	zassert_ok(snmp_agent_start());
	expect_id(expected, derived_id(expected, longest, sizeof(longest)));
	zassert_ok(snmp_agent_stop());

	test_set_device_id(shortest, sizeof(shortest));
	zassert_ok(snmp_agent_start());
	expect_id(expected, derived_id(expected, shortest, sizeof(shortest)));
	zassert_ok(snmp_agent_stop());

	/* Clearing the application's identifier derives one again */
	zassert_ok(snmp_agent_set_engine_id(app_engine_id, sizeof(app_engine_id)));
	zassert_ok(snmp_agent_start());
	zassert_ok(snmp_agent_stop());
	zassert_ok(snmp_agent_set_engine_id(NULL, 0));
	zassert_ok(snmp_agent_start());
	expect_id(expected, derived_id(expected, shortest, sizeof(shortest)));
}

/* A start without an identifier is refused, and counts no boot. */
ZTEST(snmp_engine, test_no_device_id)
{
	static const uint8_t zeros[8];
	uint8_t ones[8];

	memset(ones, 0xff, sizeof(ones));

	test_set_device_id(NULL, -ENOSYS);
	expect_refused(-ENODATA);
	test_set_device_id(NULL, -EIO);
	expect_refused(-ENODATA);
	test_set_device_id(NULL, 0);
	expect_refused(-ENODATA);
	test_set_device_id(zeros, sizeof(zeros));
	expect_refused(-ENODATA);
	test_set_device_id(ones, sizeof(ones));
	expect_refused(-ENODATA);
	zassert_equal(boots_stores, 0, "A refused start stored the boots");

	/* The application's identifier needs no device ID */
	zassert_ok(snmp_agent_set_engine_id(app_engine_id, sizeof(app_engine_id)));
	zassert_ok(snmp_agent_start());
	expect_id(app_engine_id, sizeof(app_engine_id));
}

/* Every start counts, also after the identifier changed. */
ZTEST(snmp_engine, test_boots)
{
	static const uint8_t other[] = {0x80, 0x00, 0x7e, 0xd9, 0x04, 'o', 't', 'h', 'e', 'r'};

	zassert_ok(snmp_agent_set_engine_id(app_engine_id, sizeof(app_engine_id)));

	zassert_equal(start_stop(), 1, "The first start");
	zassert_equal(stored_boots(), 1);
	zassert_equal(start_stop(), 2);
	zassert_equal(stored_boots(), 2);

	zassert_ok(snmp_agent_set_engine_id(other, sizeof(other)));
	zassert_equal(start_stop(), 3, "A new identifier keeps the count");
	zassert_equal(stored_boots(), 3);

	/* The stored value is where the count continues */
	preset_boots(41);
	zassert_equal(start_stop(), 42);
	zassert_equal(stored_boots(), 42);

	/* Erasing it starts the count afresh */
	boots_present = false;
	zassert_equal(start_stop(), 1);
	zassert_equal(stored_boots(), 1);
}

/* RFC 3414: the boots latch at their maximum and never wrap. */
ZTEST(snmp_engine, test_boots_saturate)
{
	preset_boots(ENGINE_MAX - 1);
	zassert_equal(start_stop(), ENGINE_MAX);
	zassert_equal(stored_boots(), ENGINE_MAX);
	zassert_equal(start_stop(), ENGINE_MAX);
	zassert_equal(stored_boots(), ENGINE_MAX);
}

/* RFC 3414: a start that cannot determine its boots latches them at the
 * maximum and leaves the stored value alone.
 */
ZTEST(snmp_engine, test_boots_storage_failure)
{
	static const uint8_t three[] = {0, 0, 1};

	load_error = -EIO;
	zassert_equal(start_stop(), ENGINE_MAX);
	load_error = 0;

	memcpy(boots_data, three, sizeof(three));
	boots_len = sizeof(three);
	boots_present = true;
	zassert_equal(start_stop(), ENGINE_MAX);

	preset_boots(0);
	zassert_equal(start_stop(), ENGINE_MAX);
	preset_boots(0x80000000U);
	zassert_equal(start_stop(), ENGINE_MAX);
	preset_boots(UINT32_MAX);
	zassert_equal(start_stop(), ENGINE_MAX);
	zassert_equal(stored_boots(), UINT32_MAX);
	zassert_equal(boots_stores, 0, "Boots that could not be loaded were stored");

	preset_boots(41);
	store_error = -EIO;
	zassert_equal(start_stop(), ENGINE_MAX);
	zassert_equal(stored_boots(), 41);

	/* No storage at all: nothing is stored and nothing can be */
	boots_present = false;
	store_error = -ENOENT;
	zassert_equal(start_stop(), ENGINE_MAX);
	store_error = 0;

	/* The next start that can store its boots counts again */
	preset_boots(41);
	zassert_equal(start_stop(), 42);
	zassert_equal(stored_boots(), 42);
}

/* A start that fails at its sockets counts no boot. */
ZTEST(snmp_engine, test_boots_socket_failure)
{
	struct net_sockaddr_in addr = {
		.sin_family = NET_AF_INET,
		.sin_addr = NET_INADDR_ANY_INIT,
		.sin_port = net_htons(CONFIG_SNMP_PORT),
	};
	int sock;
	int ret;

	if (!IS_ENABLED(CONFIG_NET_IPV4)) {
		ztest_test_skip();
	}

	preset_boots(41);

	/* Another socket holds the agent's port */
	sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "Cannot create socket (%d)", -errno);
	zassert_ok(zsock_bind(sock, (struct net_sockaddr *)&addr, sizeof(addr)),
		   "Cannot bind the agent's port (%d)", -errno);
	ret = snmp_agent_start();
	(void)zsock_close(sock);

	zassert_true(ret < 0 && ret != -EIO && ret != -ENODATA,
		     "A start with the port taken returned %d", ret);
	zassert_equal(snmp_agent_stop(), -EALREADY, "The failed start left the agent running");
	zassert_equal(boots_stores, 0, "The failed start stored the boots");
	zassert_equal(stored_boots(), 41);

	/* The next start continues from the stored value */
	zassert_equal(start_stop(), 42);
	zassert_equal(stored_boots(), 42);
}

ZTEST(snmp_engine, test_time)
{
	int64_t now;
	int32_t boots;
	int32_t secs;

	zassert_ok(snmp_agent_start());
	now = k_uptime_get();

	zassert_ok(snmp_engine_clock(now, &boots, &secs));
	zassert_equal(boots, 1);
	zassert_true(secs <= 1, "snmpEngineTime %d just after the start", secs);

	zassert_ok(snmp_engine_clock(now + 5500, &boots, &secs));
	zassert_equal(boots, 1);
	zassert_true(secs == 5 || secs == 6, "snmpEngineTime %d after 5.5 s", secs);

	/* A restart sets the time back */
	zassert_ok(snmp_agent_stop());
	zassert_ok(snmp_agent_start());
	zassert_ok(snmp_engine_clock(k_uptime_get(), &boots, &secs));
	zassert_equal(boots, 2);
	zassert_true(secs <= 1, "snmpEngineTime %d after a restart", secs);
}

/* RFC 3411: the time restarts at its maximum, with the boots advanced and
 * stored as on a re-initialization.
 */
ZTEST(snmp_engine, test_time_wrap)
{
	int64_t now;
	int32_t boots;
	int32_t secs;

	zassert_ok(snmp_agent_start());
	now = k_uptime_get();

	zassert_ok(snmp_engine_clock(now + TIME_WRAP_MS - MSEC_PER_SEC * 2, &boots, &secs));
	zassert_equal(boots, 1);
	zassert_true(secs >= ENGINE_MAX - 2, "snmpEngineTime %d before the wrap", secs);

	zassert_ok(snmp_engine_clock(now + TIME_WRAP_MS + MSEC_PER_SEC * 3, &boots, &secs));
	zassert_equal(boots, 2);
	zassert_true(secs >= 2 && secs <= 3, "snmpEngineTime %d after the wrap", secs);
	zassert_equal(stored_boots(), 2);

	zassert_ok(snmp_engine_clock(now + TIME_WRAP_MS + MSEC_PER_SEC * 10, &boots, &secs));
	zassert_equal(boots, 2, "One wrap counts once");
	zassert_equal(stored_boots(), 2);
}

/* At the maximum the wrap leaves the boots where they are. */
ZTEST(snmp_engine, test_time_wrap_saturated)
{
	int32_t boots;
	int32_t secs;

	preset_boots(ENGINE_MAX);
	zassert_ok(snmp_agent_start());

	zassert_ok(snmp_engine_clock(k_uptime_get() + TIME_WRAP_MS, &boots, &secs));
	zassert_equal(boots, ENGINE_MAX);
	zassert_equal(stored_boots(), ENGINE_MAX);
}

/* RFC 3414: boots that cannot be stored at the wrap latch at the maximum for
 * the rest of the run; the next start continues from the stored value.
 */
ZTEST(snmp_engine, test_time_wrap_store_failure)
{
	int64_t now;
	int32_t boots;
	int32_t secs;

	zassert_ok(snmp_agent_start());
	now = k_uptime_get();

	store_error = -EIO;
	zassert_ok(snmp_engine_clock(now + TIME_WRAP_MS, &boots, &secs));
	zassert_equal(boots, ENGINE_MAX);
	zassert_ok(snmp_engine_clock(now + TIME_WRAP_MS * 2, &boots, &secs));
	zassert_equal(boots, ENGINE_MAX);
	zassert_equal(stored_boots(), 1);

	store_error = 0;
	zassert_ok(snmp_agent_stop());
	zassert_equal(start_stop(), 2);
}

ZTEST_SUITE(snmp_engine, NULL, NULL, before, after, NULL);

#endif /* CONFIG_SNMP_FRAMEWORK_MIB */
