/* main.c - Application main entry point */

/*
 * Copyright (c) 2019 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <stddef.h>
#include <zephyr/ztest.h>

#include <zephyr/bluetooth/buf.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/settings/settings.h>

#include "common/long_wq.h"
#include "conn_internal.h"
#include "gatt_internal.h"
#include "settings.h"

/* Custom Service Variables */
static const struct bt_uuid_128 test_uuid = BT_UUID_INIT_128(
	0xf0, 0xde, 0xbc, 0x9a, 0x78, 0x56, 0x34, 0x12,
	0x78, 0x56, 0x34, 0x12, 0x78, 0x56, 0x34, 0x12);
static const struct bt_uuid_128 test_chrc_uuid = BT_UUID_INIT_128(
	0xf2, 0xde, 0xbc, 0x9a, 0x78, 0x56, 0x34, 0x12,
	0x78, 0x56, 0x34, 0x12, 0x78, 0x56, 0x34, 0x12);

static uint8_t test_value[] = { 'T', 'e', 's', 't', '\0' };

static const struct bt_uuid_128 test1_uuid = BT_UUID_INIT_128(
	0xf4, 0xde, 0xbc, 0x9a, 0x78, 0x56, 0x34, 0x12,
	0x78, 0x56, 0x34, 0x12, 0x78, 0x56, 0x34, 0x12);

static const struct bt_uuid_128 test1_nfy_uuid = BT_UUID_INIT_128(
	0xf5, 0xde, 0xbc, 0x9a, 0x78, 0x56, 0x34, 0x12,
	0x78, 0x56, 0x34, 0x12, 0x78, 0x56, 0x34, 0x12);

static uint8_t nfy_enabled;

static void test1_ccc_cfg_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
	nfy_enabled = (value == BT_GATT_CCC_NOTIFY) ? 1 : 0;
}

static ssize_t test1_ccc_cfg_write_cb(struct bt_conn *conn, const struct bt_gatt_attr *attr,
				      uint16_t value)
{
	return sizeof(value);
}

static ssize_t read_test(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			void *buf, uint16_t len, uint16_t offset)
{
	const char *value = attr->user_data;

	return bt_gatt_attr_read(conn, attr, buf, len, offset, value,
				 strlen(value));
}

static ssize_t write_test(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			 const void *buf, uint16_t len, uint16_t offset,
			 uint8_t flags)
{
	uint8_t *value = attr->user_data;

	if (offset + len > sizeof(test_value)) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}

	memcpy(value + offset, buf, len);

	return len;
}

static struct bt_gatt_attr test_attrs[] = {
	/* Vendor Primary Service Declaration */
	BT_GATT_PRIMARY_SERVICE(&test_uuid),

	BT_GATT_CHARACTERISTIC(&test_chrc_uuid.uuid,
			       BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE,
			       BT_GATT_PERM_READ_AUTHEN |
			       BT_GATT_PERM_WRITE_AUTHEN,
			       read_test, write_test, test_value),
};

static struct bt_gatt_service test_svc = BT_GATT_SERVICE(test_attrs);

static struct bt_gatt_attr test1_attrs[] = {
	/* Vendor Primary Service Declaration */
	BT_GATT_PRIMARY_SERVICE(&test1_uuid),

	BT_GATT_CHARACTERISTIC(&test1_nfy_uuid.uuid,
			       BT_GATT_CHRC_NOTIFY, BT_GATT_PERM_NONE,
			       NULL, NULL, &nfy_enabled),
	BT_GATT_CCC(test1_ccc_cfg_changed,
		    BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
};

static struct bt_gatt_service test1_svc = BT_GATT_SERVICE(test1_attrs);

static const struct bt_uuid_128 iter_a_uuid = BT_UUID_INIT_128(
	0xf6, 0xde, 0xbc, 0x9a, 0x78, 0x56, 0x34, 0x12,
	0x78, 0x56, 0x34, 0x12, 0x78, 0x56, 0x34, 0x12);
static const struct bt_uuid_128 iter_b_uuid = BT_UUID_INIT_128(
	0xf7, 0xde, 0xbc, 0x9a, 0x78, 0x56, 0x34, 0x12,
	0x78, 0x56, 0x34, 0x12, 0x78, 0x56, 0x34, 0x12);

static struct bt_gatt_attr iter_a_attrs[] = {
	BT_GATT_PRIMARY_SERVICE(&iter_a_uuid),
};

static struct bt_gatt_service iter_a_svc = BT_GATT_SERVICE(iter_a_attrs);

static struct bt_gatt_attr iter_b_attrs[] = {
	BT_GATT_PRIMARY_SERVICE(&iter_b_uuid),
};

static struct bt_gatt_service iter_b_svc = BT_GATT_SERVICE(iter_b_attrs);

static const struct bt_uuid_128 unreg_uuid = BT_UUID_INIT_128(
	0xf8, 0xde, 0xbc, 0x9a, 0x78, 0x56, 0x34, 0x12,
	0x78, 0x56, 0x34, 0x12, 0x78, 0x56, 0x34, 0x12);
static const struct bt_uuid_128 unreg_chrc_uuid = BT_UUID_INIT_128(
	0xf9, 0xde, 0xbc, 0x9a, 0x78, 0x56, 0x34, 0x12,
	0x78, 0x56, 0x34, 0x12, 0x78, 0x56, 0x34, 0x12);

static struct bt_gatt_attr unreg_attrs[] = {
	BT_GATT_PRIMARY_SERVICE(&unreg_uuid),
	BT_GATT_CHARACTERISTIC(&unreg_chrc_uuid.uuid, BT_GATT_CHRC_NOTIFY, BT_GATT_PERM_NONE, NULL,
			       NULL, NULL),
	BT_GATT_CCC(NULL, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
};

static struct bt_gatt_service unreg_svc = BT_GATT_SERVICE(unreg_attrs);

static K_THREAD_STACK_DEFINE(iter_stack, CONFIG_ZTEST_STACK_SIZE + CONFIG_TEST_EXTRA_STACK_SIZE);
static K_THREAD_STACK_DEFINE(unregister_stack,
			     CONFIG_ZTEST_STACK_SIZE + CONFIG_TEST_EXTRA_STACK_SIZE);
static struct k_thread iter_thread;
static struct k_thread unregister_thread;
static bool iter_thread_started;
static bool unregister_thread_started;
static K_SEM_DEFINE(unregister_sem, 0, 1);

/* The threads of an iteration test end within milliseconds: this only bounds a hang */
#define ITER_THREAD_TIMEOUT K_SECONDS(1)

/* A test that fails can leave its threads running and its services registered:
 * clean up, so that the next test starts from the same state
 */
static void test_gatt_after(void *fixture)
{
	ARG_UNUSED(fixture);

	if (iter_thread_started) {
		k_thread_abort(&iter_thread);
		iter_thread_started = false;
	}

	if (unregister_thread_started) {
		k_thread_abort(&unregister_thread);
		unregister_thread_started = false;
	}

	k_sem_reset(&unregister_sem);

	if (bt_gatt_service_is_registered(&iter_a_svc)) {
		zassert_ok(bt_gatt_service_unregister(&iter_a_svc), "Cleanup unregister failed");
	}

	if (bt_gatt_service_is_registered(&iter_b_svc)) {
		zassert_ok(bt_gatt_service_unregister(&iter_b_svc), "Cleanup unregister failed");
	}

	if (bt_gatt_service_is_registered(&unreg_svc)) {
		zassert_ok(bt_gatt_service_unregister(&unreg_svc), "Cleanup unregister failed");
	}
}

static void *test_gatt_setup(void)
{
	/* Registrations after GATT is initialized need the settings loaded */
	if (IS_ENABLED(CONFIG_BT_SETTINGS)) {
		int err;

		bt_gatt_init();

		err = settings_subsys_init();
		zassert_equal(err, 0, "settings init failed: %d", err);

		err = settings_load();
		zassert_equal(err, 0, "settings load failed: %d", err);
	}

	return NULL;
}

ZTEST_SUITE(test_gatt, NULL, test_gatt_setup, NULL, test_gatt_after, NULL);

ZTEST(test_gatt, test_gatt_register)
{
	/* Ensure our test services are not already registered */
	bt_gatt_service_unregister(&test_svc);
	bt_gatt_service_unregister(&test1_svc);

	/* Attempt to register services */
	zassert_false(bt_gatt_service_register(&test_svc),
		     "Test service registration failed");
	zassert_false(bt_gatt_service_register(&test1_svc),
		     "Test service1 registration failed");

	/* Attempt to register already registered services */
	zassert_true(bt_gatt_service_register(&test_svc),
		     "Test service duplicate succeeded");
	zassert_true(bt_gatt_service_register(&test1_svc),
		     "Test service1 duplicate succeeded");
}

ZTEST(test_gatt, test_gatt_unregister)
{
	/* Attempt to unregister last */
	zassert_false(bt_gatt_service_unregister(&test1_svc),
		     "Test service1 unregister failed");
	zassert_false(bt_gatt_service_register(&test1_svc),
		     "Test service1 re-registration failed");

	/* Attempt to unregister first/middle */
	zassert_false(bt_gatt_service_unregister(&test_svc),
		     "Test service unregister failed");
	zassert_false(bt_gatt_service_register(&test_svc),
		     "Test service re-registration failed");

	/* Attempt to unregister all reverse order */
	zassert_false(bt_gatt_service_unregister(&test1_svc),
		     "Test service1 unregister failed");
	zassert_false(bt_gatt_service_unregister(&test_svc),
		     "Test service unregister failed");

	zassert_false(bt_gatt_service_register(&test_svc),
		     "Test service registration failed");
	zassert_false(bt_gatt_service_register(&test1_svc),
		     "Test service1 registration failed");

	/* Attempt to unregister all same order */
	zassert_false(bt_gatt_service_unregister(&test_svc),
		     "Test service1 unregister failed");
	zassert_false(bt_gatt_service_unregister(&test1_svc),
		     "Test service unregister failed");
}

/* Test that a service A can be re-registered after registering it once, unregistering it, and then
 * registering another service B.
 * No pre-allocated handles. Repeat the process multiple times.
 */
ZTEST(test_gatt, test_gatt_reregister)
{
	struct bt_gatt_attr local_test_attrs[] = {
		/* Vendor Primary Service Declaration */
		BT_GATT_PRIMARY_SERVICE(&test_uuid),

		BT_GATT_CHARACTERISTIC(&test_chrc_uuid.uuid, BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE,
				       BT_GATT_PERM_READ_AUTHEN | BT_GATT_PERM_WRITE_AUTHEN,
				       read_test, write_test, test_value),
	};

	struct bt_gatt_attr local_test1_attrs[] = {
		/* Vendor Primary Service Declaration */
		BT_GATT_PRIMARY_SERVICE(&test1_uuid),

		BT_GATT_CHARACTERISTIC(&test1_nfy_uuid.uuid, BT_GATT_CHRC_NOTIFY, BT_GATT_PERM_NONE,
				       NULL, NULL, &nfy_enabled),
		BT_GATT_CCC(test1_ccc_cfg_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
	};
	struct bt_gatt_service local_test_svc = BT_GATT_SERVICE(local_test_attrs);
	struct bt_gatt_service local_test1_svc = BT_GATT_SERVICE(local_test1_attrs);

	/* Check that the procedure is successful for a few iterations to verify stability and
	 * detect residual state or memory issues.
	 */
	for (int i = 0; i < 10; i++) {

		/* Check that the handles are initially 0x0000 before registering the service */
		for (int j = 0; j < local_test_svc.attr_count; j++) {
			zassert_equal(local_test_svc.attrs[j].handle, 0x0000,
				      "Test service A handle not initially reset");
		}

		zassert_false(bt_gatt_service_register(&local_test_svc),
			      "Test service A registration failed");

		zassert_false(bt_gatt_service_unregister(&local_test_svc),
			      "Test service A unregister failed");

		/* Check that the handles are the same as before registering the service */
		for (int j = 0; j < local_test_svc.attr_count; j++) {
			zassert_equal(local_test_svc.attrs[j].handle, 0x0000,
				      "Test service A handle not reset");
		}

		zassert_false(bt_gatt_service_register(&local_test1_svc),
			      "Test service B registration failed");

		zassert_false(bt_gatt_service_register(&local_test_svc),
			      "Test service A re-registering failed...");

		/* Clean up */
		zassert_false(bt_gatt_service_unregister(&local_test_svc),
			      "Test service A unregister failed");
		zassert_false(bt_gatt_service_unregister(&local_test1_svc),
			      "Test service B unregister failed");
	}
}

/* Test that a service A can be re-registered after registering it once, unregistering it, and then
 * registering another service B.
 * Service A and B both have pre-allocated handles for their attributes.
 * Check that pre-allocated handles are the same after unregistering as they were before
 * registering the service.
 */
ZTEST(test_gatt, test_gatt_reregister_pre_allocated_handles)
{
	struct bt_gatt_attr local_test_attrs[] = {
		/* Vendor Primary Service Declaration */
		BT_GATT_PRIMARY_SERVICE(&test_uuid),

		BT_GATT_CHARACTERISTIC(&test_chrc_uuid.uuid, BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE,
				       BT_GATT_PERM_READ_AUTHEN | BT_GATT_PERM_WRITE_AUTHEN,
				       read_test, write_test, test_value),
	};

	struct bt_gatt_attr local_test1_attrs[] = {
		/* Vendor Primary Service Declaration */
		BT_GATT_PRIMARY_SERVICE(&test1_uuid),

		BT_GATT_CHARACTERISTIC(&test1_nfy_uuid.uuid, BT_GATT_CHRC_NOTIFY, BT_GATT_PERM_NONE,
				       NULL, NULL, &nfy_enabled),
		BT_GATT_CCC(test1_ccc_cfg_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
	};

	struct bt_gatt_service prealloc_test_svc = BT_GATT_SERVICE(local_test_attrs);
	struct bt_gatt_service prealloc_test1_svc = BT_GATT_SERVICE(local_test1_attrs);

	/* Pre-allocate handles for both services */
	for (int i = 0; i < prealloc_test_svc.attr_count; i++) {
		prealloc_test_svc.attrs[i].handle = 0x0100 + i;
	}
	for (int i = 0; i < prealloc_test1_svc.attr_count; i++) {
		prealloc_test1_svc.attrs[i].handle = 0x0200 + i;
	}

	zassert_false(bt_gatt_service_register(&prealloc_test_svc),
		      "Test service A registration failed");

	zassert_false(bt_gatt_service_unregister(&prealloc_test_svc),
		      "Test service A unregister failed");

	/* Check that the handles are the same as before registering the service */
	for (int i = 0; i < prealloc_test_svc.attr_count; i++) {
		zassert_equal(prealloc_test_svc.attrs[i].handle, 0x0100 + i,
			      "Test service A handle not reset");
	}

	zassert_false(bt_gatt_service_register(&prealloc_test1_svc),
		      "Test service B registration failed");

	zassert_false(bt_gatt_service_register(&prealloc_test_svc),
		      "Test service A re-registering failed...");

	/* Clean up */
	zassert_false(bt_gatt_service_unregister(&prealloc_test_svc),
		      "Test service A unregister failed");
	zassert_false(bt_gatt_service_unregister(&prealloc_test1_svc),
		      "Test service B unregister failed");
}

/* Test that a service A can be re-registered after registering it once, unregistering it, and then
 * registering another service B.
 * Service A has pre-allocated handles for its attributes, while Service B has handles assigned by
 * the stack when registered.
 * Check that pre-allocated handles are the same after unregistering as they were before
 * registering the service.
 */
ZTEST(test_gatt, test_gatt_reregister_pre_allocated_handle_single)
{
	struct bt_gatt_attr local_test_attrs[] = {
		/* Vendor Primary Service Declaration */
		BT_GATT_PRIMARY_SERVICE(&test_uuid),

		BT_GATT_CHARACTERISTIC(&test_chrc_uuid.uuid, BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE,
				       BT_GATT_PERM_READ_AUTHEN | BT_GATT_PERM_WRITE_AUTHEN,
				       read_test, write_test, test_value),
	};

	struct bt_gatt_attr local_test1_attrs[] = {
		/* Vendor Primary Service Declaration */
		BT_GATT_PRIMARY_SERVICE(&test1_uuid),

		BT_GATT_CHARACTERISTIC(&test1_nfy_uuid.uuid, BT_GATT_CHRC_NOTIFY, BT_GATT_PERM_NONE,
				       NULL, NULL, &nfy_enabled),
		BT_GATT_CCC(test1_ccc_cfg_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
	};

	struct bt_gatt_service prealloc_test_svc = BT_GATT_SERVICE(local_test_attrs);
	struct bt_gatt_service auto_test_svc = BT_GATT_SERVICE(local_test1_attrs);

	/* Pre-allocate handles for one service only */
	for (int j = 0; j < prealloc_test_svc.attr_count; j++) {
		prealloc_test_svc.attrs[j].handle = 0x0100 + j;
	}

	zassert_false(bt_gatt_service_register(&prealloc_test_svc),
		      "Test service A registration failed");

	zassert_false(bt_gatt_service_unregister(&prealloc_test_svc),
		      "Test service A unregister failed");

	/* Check that the handles are the same as before registering the service */
	for (int i = 0; i < prealloc_test_svc.attr_count; i++) {
		zassert_equal(prealloc_test_svc.attrs[i].handle, 0x0100 + i,
			      "Test service A handle not reset");
	}

	zassert_false(bt_gatt_service_register(&auto_test_svc),
		      "Test service B registration failed");

	zassert_false(bt_gatt_service_register(&prealloc_test_svc),
		      "Test service A re-registering failed...");

	/* Clean up */
	zassert_false(bt_gatt_service_unregister(&prealloc_test_svc),
		      "Test service A unregister failed");
	zassert_false(bt_gatt_service_unregister(&auto_test_svc),
		      "Test service B unregister failed");
}

static uint8_t count_attr(const struct bt_gatt_attr *attr, uint16_t handle,
			  void *user_data)
{
	uint16_t *count = user_data;

	(*count)++;

	return BT_GATT_ITER_CONTINUE;
}

static uint8_t find_attr(const struct bt_gatt_attr *attr, uint16_t handle,
			 void *user_data)
{
	const struct bt_gatt_attr **tmp = user_data;

	*tmp = attr;

	return BT_GATT_ITER_CONTINUE;
}

ZTEST(test_gatt, test_gatt_foreach)
{
	const struct bt_gatt_attr *attr;
	uint16_t num = 0;

	/* Attempt to register services */
	zassert_false(bt_gatt_service_register(&test_svc),
		     "Test service registration failed");
	zassert_false(bt_gatt_service_register(&test1_svc),
		     "Test service1 registration failed");

	/* Iterate attributes */
	bt_gatt_foreach_attr(test_attrs[0].handle, 0xffff, count_attr, &num);
	zassert_equal(num, 7, "Number of attributes don't match");

	/* Iterate 1 attribute */
	num = 0;
	bt_gatt_foreach_attr_type(test_attrs[0].handle, 0xffff, NULL, NULL, 1,
				  count_attr, &num);
	zassert_equal(num, 1, "Number of attributes don't match");

	/* Find attribute by UUID */
	attr = NULL;
	bt_gatt_foreach_attr_type(test_attrs[0].handle, 0xffff,
				  &test_chrc_uuid.uuid, NULL, 0, find_attr,
				  &attr);
	zassert_not_null(attr, "Attribute don't match");
	if (attr) {
		zassert_equal(attr->uuid, &test_chrc_uuid.uuid,
			      "Attribute UUID don't match");
	}

	/* Find attribute by DATA */
	attr = NULL;
	bt_gatt_foreach_attr_type(test_attrs[0].handle, 0xffff, NULL,
				  test_value, 0, find_attr, &attr);
	zassert_not_null(attr, "Attribute don't match");
	if (attr) {
		zassert_equal(attr->user_data, test_value,
			      "Attribute value don't match");
	}

	/* Find all characteristics */
	num = 0;
	bt_gatt_foreach_attr_type(test_attrs[0].handle, 0xffff,
				  BT_UUID_GATT_CHRC, NULL, 0, count_attr, &num);
	zassert_equal(num, 2, "Number of attributes don't match");

	/* Find 1 characteristic */
	attr = NULL;
	bt_gatt_foreach_attr_type(test_attrs[0].handle, 0xffff,
				  BT_UUID_GATT_CHRC, NULL, 1, find_attr, &attr);
	zassert_not_null(attr, "Attribute don't match");

	/* Find attribute by UUID and DATA */
	attr = NULL;
	bt_gatt_foreach_attr_type(test_attrs[0].handle, 0xffff,
				  &test1_nfy_uuid.uuid, &nfy_enabled, 1,
				  find_attr, &attr);
	zassert_not_null(attr, "Attribute don't match");
	if (attr) {
		zassert_equal(attr->uuid, &test1_nfy_uuid.uuid,
			      "Attribute UUID don't match");
		zassert_equal(attr->user_data, &nfy_enabled,
			      "Attribute value don't match");
	}
}

/* What the iteration does when it calls back into service A */
enum iter_mode {
	/* Wake the thread that unregisters service A */
	ITER_WAKE,
	/* The same, and then block for a while */
	ITER_WAKE_AND_BLOCK,
	/* Wake that thread, which unregisters service A from an iteration of its own */
	ITER_WAKE_OTHER_ITER,
	/* Unregister service A */
	ITER_UNREGISTER_SELF,
	/* Unregister and register service A, and then wake the unregistering thread */
	ITER_REREGISTER_AND_WAKE,
	/* Unregister service B */
	ITER_UNREGISTER_OTHER,
};

static enum iter_mode cur_iter_mode;
static int unregister_err;
static int reregister_err;
static size_t iter_b_visits;

static uint8_t unregister_attr(const struct bt_gatt_attr *attr, uint16_t handle, void *user_data)
{
	ARGS_UNUSED(attr, handle, user_data);

	unregister_err = bt_gatt_service_unregister(&iter_a_svc);

	return BT_GATT_ITER_STOP;
}

static void unregister_entry(void *p1, void *p2, void *p3)
{
	ARGS_UNUSED(p1, p2, p3);

	if (k_sem_take(&unregister_sem, K_FOREVER) != 0) {
		/* Reset by the after() of a failed test */
		return;
	}

	if (cur_iter_mode == ITER_WAKE_OTHER_ITER) {
		bt_gatt_foreach_attr(iter_a_attrs[0].handle, iter_a_attrs[0].handle,
				     unregister_attr, NULL);
	} else {
		unregister_err = bt_gatt_service_unregister(&iter_a_svc);
	}
}

static uint8_t iter_attr(const struct bt_gatt_attr *attr, uint16_t handle, void *user_data)
{
	ARGS_UNUSED(handle, user_data);

	if (attr == &iter_a_attrs[0]) {
		switch (cur_iter_mode) {
		case ITER_WAKE:
		case ITER_WAKE_OTHER_ITER:
			/* Wakes the unregistering thread without blocking
			 * this one
			 */
			k_sem_give(&unregister_sem);
			break;
		case ITER_WAKE_AND_BLOCK:
			k_sem_give(&unregister_sem);
			/* Block in the callback, as one that waits for a buffer
			 * would. The unregistering thread has the higher priority
			 * and runs at once, so any duration does.
			 */
			(void)k_sleep(K_MSEC(10));
			break;
		case ITER_UNREGISTER_SELF:
			unregister_err = bt_gatt_service_unregister(&iter_a_svc);
			break;
		case ITER_REREGISTER_AND_WAKE:
			reregister_err = bt_gatt_service_unregister(&iter_a_svc);
			if (reregister_err == 0) {
				reregister_err = bt_gatt_service_register(&iter_a_svc);
			}

			k_sem_give(&unregister_sem);
			break;
		case ITER_UNREGISTER_OTHER:
			unregister_err = bt_gatt_service_unregister(&iter_b_svc);
			break;
		default:
			/* Every mode is handled above */
			break;
		}
	} else if (IS_ARRAY_ELEMENT(iter_b_attrs, attr)) {
		iter_b_visits++;
	}

	return BT_GATT_ITER_CONTINUE;
}

static void iter_entry(void *p1, void *p2, void *p3)
{
	ARGS_UNUSED(p1, p2, p3);

	bt_gatt_foreach_attr(iter_a_attrs[0].handle,
			     iter_b_attrs[ARRAY_SIZE(iter_b_attrs) - 1].handle, iter_attr, NULL);
}

/* Iterate services A and B in a preemptible thread, with a service unregistered
 * while the iteration calls back into service A.
 */
static void iterate_and_unregister(enum iter_mode mode)
{
	bool uses_other_thread = mode != ITER_UNREGISTER_SELF && mode != ITER_UNREGISTER_OTHER;

	zassert_ok(bt_gatt_service_register(&iter_a_svc), "Service A registration failed");
	zassert_ok(bt_gatt_service_register(&iter_b_svc), "Service B registration failed");

	cur_iter_mode = mode;
	unregister_err = -EINPROGRESS;
	reregister_err = 0;
	iter_b_visits = 0U;

	/* The unregistering thread waits for the iteration before it starts:
	 * both start once this cooperative test thread waits for them, the
	 * higher-priority one first.
	 */
	if (uses_other_thread) {
		(void)k_thread_create(&unregister_thread, unregister_stack,
				      K_THREAD_STACK_SIZEOF(unregister_stack), unregister_entry,
				      NULL, NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
		unregister_thread_started = true;
	}

	(void)k_thread_create(&iter_thread, iter_stack, K_THREAD_STACK_SIZEOF(iter_stack),
			      iter_entry, NULL, NULL, NULL, K_PRIO_PREEMPT(2), 0, K_NO_WAIT);
	iter_thread_started = true;

	zassert_ok(k_thread_join(&iter_thread, ITER_THREAD_TIMEOUT), "The iteration did not end");
	if (uses_other_thread) {
		zassert_ok(k_thread_join(&unregister_thread, ITER_THREAD_TIMEOUT),
			   "The unregister did not end");
	}

	if (mode == ITER_UNREGISTER_OTHER) {
		zassert_ok(unregister_err, "Service B unregister failed (%d)", unregister_err);
		zassert_equal(iter_b_visits, 0U, "The iteration visited an unregistered service");
		zassert_ok(bt_gatt_service_unregister(&iter_a_svc), "Service A unregister failed");
		return;
	}

	zassert_equal(iter_b_visits, ARRAY_SIZE(iter_b_attrs),
		      "The iteration visited %zu of %zu attributes of service B", iter_b_visits,
		      ARRAY_SIZE(iter_b_attrs));
	zassert_ok(bt_gatt_service_unregister(&iter_b_svc), "Service B unregister failed");

	if (mode == ITER_UNREGISTER_SELF) {
		zassert_ok(unregister_err, "Service A unregister failed (%d)", unregister_err);
		zassert_false(bt_gatt_service_is_registered(&iter_a_svc),
			      "Service A still registered");
		return;
	}

	zassert_ok(reregister_err, "Service A registered again failed (%d)", reregister_err);
	zassert_equal(unregister_err, -EBUSY, "Service A unregister not refused (%d)",
		      unregister_err);
	zassert_true(bt_gatt_service_is_registered(&iter_a_svc), "Service A not registered");
	zassert_ok(bt_gatt_service_unregister(&iter_a_svc), "Service A unregister failed");
}

/* A preemptible thread that iterates the database can be woken from, and so be
 * preempted by, a thread that unregisters the service the iteration is in. That
 * is refused, and the iteration reaches the services after it.
 */
static ZTEST(test_gatt, test_gatt_foreach_unregister)
{
	iterate_and_unregister(ITER_WAKE);
}

/* The same when the callback blocks, which lets the unregistering thread run
 * also with the scheduler locked.
 */
static ZTEST(test_gatt, test_gatt_foreach_unregister_blocked)
{
	iterate_and_unregister(ITER_WAKE_AND_BLOCK);
}

/* The same when the unregistering thread is in a callback for the service too */
static ZTEST(test_gatt, test_gatt_foreach_unregister_both_in_callback)
{
	iterate_and_unregister(ITER_WAKE_OTHER_ITER);
}

/* A callback that unregisters and registers the service of its own attribute
 * keeps other threads from unregistering it while the callback runs.
 */
static ZTEST(test_gatt, test_gatt_foreach_unregister_reregister)
{
	iterate_and_unregister(ITER_REREGISTER_AND_WAKE);
}

/* A callback can unregister the service of its own attribute, and the iteration
 * still reaches the services after it.
 */
static ZTEST(test_gatt, test_gatt_foreach_unregister_self)
{
	iterate_and_unregister(ITER_UNREGISTER_SELF);
}

/* A callback can unregister another service, which the iteration then skips */
static ZTEST(test_gatt, test_gatt_foreach_unregister_other)
{
	iterate_and_unregister(ITER_UNREGISTER_OTHER);
}

/* Another thread can unregister the service while bt_gatt_is_subscribed()
 * looks for the CCC. With handles set by the application, which unregistration
 * keeps, it then finds no attribute after the characteristic declaration.
 */
static ZTEST(test_gatt, test_gatt_is_subscribed_unregistered)
{
	static struct bt_conn conn = {
		.state = BT_CONN_CONNECTED,
	};

	/* After the handles of all other services */
	for (size_t i = 0; i < ARRAY_SIZE(unreg_attrs); i++) {
		unreg_attrs[i].handle = (uint16_t)(0xfff0U + i);
	}

	zassert_ok(bt_gatt_service_register(&unreg_svc), "Service registration failed");
	zassert_ok(bt_gatt_service_unregister(&unreg_svc), "Service unregister failed");

	zassert_false(bt_gatt_is_subscribed(&conn, &unreg_attrs[1], BT_GATT_CCC_NOTIFY),
		      "Subscribed to a characteristic of an unregistered service");
}

ZTEST(test_gatt, test_gatt_read)
{
	const struct bt_gatt_attr *attr;
	uint8_t buf[256];
	ssize_t ret;

	/* Find attribute by UUID */
	attr = NULL;
	bt_gatt_foreach_attr_type(test_attrs[0].handle, 0xffff,
				  &test_chrc_uuid.uuid, NULL, 0, find_attr,
				  &attr);
	zassert_not_null(attr, "Attribute don't match");
	zassert_equal(attr->uuid, &test_chrc_uuid.uuid,
			      "Attribute UUID don't match");

	ret = attr->read(NULL, attr, (void *)buf, sizeof(buf), 0);
	zassert_equal(ret, strlen(test_value),
		      "Attribute read unexpected return");
	zassert_mem_equal(buf, test_value, ret,
			  "Attribute read value don't match");
}

ZTEST(test_gatt, test_gatt_write)
{
	const struct bt_gatt_attr *attr;
	char *value = "    ";
	ssize_t ret;

	/* Need our service to be registered */
	zassert_false(bt_gatt_service_register(&test_svc),
		     "Test service registration failed");

	/* Find attribute by UUID */
	attr = NULL;
	bt_gatt_foreach_attr_type(test_attrs[0].handle, 0xffff,
				  &test_chrc_uuid.uuid, NULL, 0, find_attr,
				  &attr);
	zassert_not_null(attr, "Attribute don't match");

	ret = attr->write(NULL, attr, (void *)value, strlen(value), 0, 0);
	zassert_equal(ret, strlen(value), "Attribute write unexpected return");
	zassert_mem_equal(value, test_value, ret,
			  "Attribute write value don't match");
}

ZTEST(test_gatt, test_bt_att_err_to_str)
{
	/* Test a couple of entries */
	zassert_str_equal(bt_att_err_to_str(BT_ATT_ERR_SUCCESS),
			  "BT_ATT_ERR_SUCCESS");
	zassert_str_equal(bt_att_err_to_str(BT_ATT_ERR_INSUFFICIENT_ENCRYPTION),
			  "BT_ATT_ERR_INSUFFICIENT_ENCRYPTION");
	zassert_str_equal(bt_att_err_to_str(BT_ATT_ERR_MIC_LEN_TOO_SHORT),
			  "BT_ATT_ERR_MIC_LEN_TOO_SHORT");
	zassert_str_equal(bt_att_err_to_str(BT_ATT_ERR_OUT_OF_RANGE),
			  "BT_ATT_ERR_OUT_OF_RANGE");

	/* Test a entries that is not used */
	zassert_mem_equal(bt_att_err_to_str(0x15), "(unknown)", strlen("(unknown)"));
	zassert_mem_equal(bt_att_err_to_str(0xFB),
			  "(unknown)", strlen("(unknown)"));

	for (uint16_t i = 0; i <= UINT8_MAX; i++) {
		zassert_not_null(bt_att_err_to_str(i), ": %d", i);
	}
}

ZTEST(test_gatt, test_bt_gatt_err_to_str)
{
	/* Test a couple of entries */
	zassert_str_equal(bt_gatt_err_to_str(BT_GATT_ERR(BT_ATT_ERR_SUCCESS)),
			  "BT_ATT_ERR_SUCCESS");
	zassert_str_equal(bt_gatt_err_to_str(BT_GATT_ERR(BT_ATT_ERR_INSUFFICIENT_ENCRYPTION)),
			  "BT_ATT_ERR_INSUFFICIENT_ENCRYPTION");
	zassert_str_equal(bt_gatt_err_to_str(BT_GATT_ERR(BT_ATT_ERR_MIC_LEN_TOO_SHORT)),
			  "BT_ATT_ERR_MIC_LEN_TOO_SHORT");
	zassert_str_equal(bt_gatt_err_to_str(BT_GATT_ERR(BT_ATT_ERR_OUT_OF_RANGE)),
			  "BT_ATT_ERR_OUT_OF_RANGE");

	/* Test entries that are not used */
	zassert_mem_equal(bt_gatt_err_to_str(BT_GATT_ERR(0x15)), "(unknown)", strlen("(unknown)"));
	zassert_mem_equal(bt_gatt_err_to_str(BT_GATT_ERR(0xFB)),
			  "(unknown)", strlen("(unknown)"));

	/* Test positive values */
	for (uint16_t i = 0; i <= UINT8_MAX; i++) {
		zassert_not_null(bt_gatt_err_to_str(i), ": %d", i);
	}

	/* Test negative values */
	for (uint16_t i = 0; i <= UINT8_MAX; i++) {
		zassert_not_null(bt_gatt_err_to_str(-i), ": %d", i);
	}
}

ZTEST(test_gatt, test_gatt_ccc_write_cb)
{
	struct bt_gatt_attr test_write_cb_attrs[] = {
		/* Vendor Primary Service Declaration */
		BT_GATT_PRIMARY_SERVICE(&test1_uuid),

		BT_GATT_CHARACTERISTIC(&test1_nfy_uuid.uuid,
				       BT_GATT_CHRC_NOTIFY, BT_GATT_PERM_NONE,
				       NULL, NULL, &nfy_enabled),
		BT_GATT_CCC_WITH_WRITE_CB(test1_ccc_cfg_changed,
			test1_ccc_cfg_write_cb,
			BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT),
	};

	struct bt_gatt_service test_write_cb_svc = BT_GATT_SERVICE(test_write_cb_attrs);

	zassert_false(bt_gatt_service_register(&test_write_cb_svc),
		     "Test service registration failed");
	zassert_false(bt_gatt_service_unregister(&test_write_cb_svc),
		     "Test service1 unregister failed");
}

/*
 * Only Mbed TLS exposes the PSA key slot count. With TF-M providing the PSA
 * core the count is not visible to the non-secure image.
 */
#if defined(CONFIG_MBEDTLS_PSA_KEY_SLOT_COUNT)
#define TEST_PSA_KEY_SLOT_COUNT CONFIG_MBEDTLS_PSA_KEY_SLOT_COUNT
#else
#define TEST_PSA_KEY_SLOT_COUNT 0
#endif

/*
 * Test for PSA key memory leak
 *
 * Using dynamic registration/deregistration to test for PSA key memory leak.
 * Each dynamic registration/deregistration clears DB_HASH_VALID and causes the db_hash work to be
 * rescheduled; if db_hash_gen fails, the flag stays clear; otherwise the flag is set. If PSA
 * memory is not released, either dynamic registration/deregistration fails or the flag check
 * asserts.
 * k_sleep(K_MSEC(settle_ms)) is used to wait for the db_hash work to complete
 * The presence of memory leak does not depend on the PSA memory type (heap or static slot).
 * CONFIG_MBEDTLS_PSA_STATIC_KEY_SLOTS=y is used to fail quickly with fewer iterations in case of a
 * memory leak. The iteration count is set to CONFIG_MBEDTLS_PSA_KEY_SLOT_COUNT + 1: slightly
 * larger than slot_count, assuming each iteration leaks at least one key.
 */
ZTEST(test_gatt, test_gatt_db_hash_psa_dynamic_register_no_leak)
{

	if (!IS_ENABLED(CONFIG_BT_GATT_CACHING) || TEST_PSA_KEY_SLOT_COUNT == 0) {
		ztest_test_skip();
	}

	/*
	 * Using only SLOT_COUNT+1 iterations to test for a memory leak, assuming each iteration
	 * leaks at least one key, which guarantees that we will hit PSA_ERROR_INSUFFICIENT_MEMORY
	 * with +1 after all slots are occupied by leakages.
	 */
	int iterations = TEST_PSA_KEY_SLOT_COUNT + 1;

	/*
	 * Wait for the db_hash work to complete; DB_HASH_TIMEOUT is 10ms so 30ms should be enough
	 * as a very conservative wait time.
	 */
	int settle_ms = 30;

	/* Same layout as test_attrs / test_svc (reuse UUIDs and callbacks). */
	struct bt_gatt_attr dyn_attrs[] = {
		BT_GATT_PRIMARY_SERVICE(&test_uuid),
		BT_GATT_CHARACTERISTIC(&test_chrc_uuid.uuid, BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE,
				       BT_GATT_PERM_READ_AUTHEN | BT_GATT_PERM_WRITE_AUTHEN,
				       read_test, write_test, test_value),
	};
	struct bt_gatt_service dyn_svc = BT_GATT_SERVICE(dyn_attrs);

	/* We need to call bt_gatt_init() to set GATT_INITIALIZED which locks DB hash behaviour */
	bt_gatt_init();

	/* Ensure our test services are not already registered */
	int err = bt_gatt_service_unregister(&dyn_svc);

	zassert_true(err == 0 || err == -ENOENT, "unexpected pre-test unregister failed: %d", err);

	for (int i = 0; i < iterations; i++) {
		err = bt_gatt_service_register(&dyn_svc);
		zassert_true(err == 0,
			"registration failed at iteration %d, db_hash_gen failed: %d:", i, err);
		k_sleep(K_MSEC(settle_ms));
		zassert_true(bt_gatt_is_db_hash_valid(),
			     "DB hash is still invalid %dms after registration (iteration %d);"
			     "db_hash_gen failed",
			     settle_ms, i);

		err = bt_gatt_service_unregister(&dyn_svc);
		zassert_true(err == 0,
			"deregistration failed at iteration %d, db_hash_gen failed: %d", i, err);
		k_sleep(K_MSEC(settle_ms));
		zassert_true(bt_gatt_is_db_hash_valid(),
			     "DB hash is still invalid %dms after deregistration (iteration %d);"
			     "db_hash_gen failed",
			     settle_ms, i);
	}
}

static const struct bt_uuid_128 hash_before_uuid = BT_UUID_INIT_128(
	0xf6, 0xde, 0xbc, 0x9a, 0x78, 0x56, 0x34, 0x12,
	0x78, 0x56, 0x34, 0x12, 0x78, 0x56, 0x34, 0x12);

static const struct bt_uuid_128 hash_hold_uuid = BT_UUID_INIT_128(
	0xf7, 0xde, 0xbc, 0x9a, 0x78, 0x56, 0x34, 0x12,
	0x78, 0x56, 0x34, 0x12, 0x78, 0x56, 0x34, 0x12);

static K_SEM_DEFINE(hash_held, 0, 1);
static K_SEM_DEFINE(hash_resume, 0, 1);

/* Hold the current thread until hash_resume is given */
static void hash_hold(void)
{
	__maybe_unused int err;

	k_sem_give(&hash_held);

	err = k_sem_take(&hash_resume, K_FOREVER);
	__ASSERT_NO_MSG(err == 0);
}

/* Set to hold the next read of hash_hold_attrs' declaration, which the
 * database hash computation does.
 */
static atomic_t hash_walk_armed;

static ssize_t read_hash_hold_svc(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
				  uint16_t len, uint16_t offset)
{
	if (atomic_cas(&hash_walk_armed, 1, 0)) {
		hash_hold();
	}

	return bt_gatt_attr_read_service(conn, attr, buf, len, offset);
}

static struct bt_gatt_attr hash_before_attrs[] = {
	BT_GATT_PRIMARY_SERVICE(&hash_before_uuid),
};

static struct bt_gatt_service hash_before_svc = BT_GATT_SERVICE(hash_before_attrs);

static struct bt_gatt_attr hash_hold_attrs[] = {
	BT_GATT_ATTRIBUTE(BT_UUID_GATT_PRIMARY, BT_GATT_PERM_READ, read_hash_hold_svc, NULL,
			  (void *)&hash_hold_uuid),
};

static struct bt_gatt_service hash_hold_svc = BT_GATT_SERVICE(hash_hold_attrs);

static ssize_t read_db_hash_conn(struct bt_conn *conn, uint8_t hash[BT_GATT_DB_HASH_SIZE])
{
	const struct bt_gatt_attr *attr;

	attr = bt_gatt_find_by_uuid(NULL, 0, BT_UUID_GATT_DB_HASH);
	if (attr == NULL) {
		return -ENOENT;
	}

	return attr->read(conn, attr, hash, BT_GATT_DB_HASH_SIZE, 0U);
}

static ssize_t read_db_hash(uint8_t hash[BT_GATT_DB_HASH_SIZE])
{
	return read_db_hash_conn(NULL, hash);
}

static struct bt_conn *hash_read_conn;
static uint8_t hash_read_value[BT_GATT_DB_HASH_SIZE];
static ssize_t hash_read_len;
static K_SEM_DEFINE(hash_read_done, 0, 1);

static void hash_read_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	hash_read_len = read_db_hash_conn(hash_read_conn, hash_read_value);
	k_sem_give(&hash_read_done);
}

static K_WORK_DEFINE(hash_read_work, hash_read_handler);

static void long_wq_noop_handler(struct k_work *work)
{
	ARG_UNUSED(work);
}

/* Wait for the hash work if it is running */
static void long_wq_flush(void)
{
	struct k_work_sync sync;
	struct k_work work;
	int err;

	/* Without it the tests are skipped: there is no work to wait for */
	if (!IS_ENABLED(CONFIG_BT_LONG_WQ)) {
		return;
	}

	k_work_init(&work, long_wq_noop_handler);

	err = bt_long_wq_submit(&work);
	zassert_true(err >= 0, "long workqueue submit failed: %d", err);

	(void)k_work_flush(&work, &sync);
}

/* Register hash_before_svc and hash_hold_svc, in this order, so that the
 * hash computation has walked past hash_before_svc when it is held.
 */
static void hash_svcs_register(void)
{
	int err;

	err = bt_gatt_service_register(&hash_before_svc);
	zassert_equal(err, 0, "registration failed: %d", err);
	err = bt_gatt_service_register(&hash_hold_svc);
	zassert_equal(err, 0, "registration failed: %d", err);
}

/* Check the hash against one computed for the database as it is */
static void hash_check(const uint8_t hash[BT_GATT_DB_HASH_SIZE])
{
	uint8_t expected[BT_GATT_DB_HASH_SIZE];
	ssize_t len;
	int err;

	/* A change and its revert make the next read compute the hash */
	err = bt_gatt_service_register(&hash_before_svc);
	zassert_equal(err, 0, "registration failed: %d", err);
	err = bt_gatt_service_unregister(&hash_before_svc);
	zassert_equal(err, 0, "unregistration failed: %d", err);

	len = read_db_hash(expected);
	zassert_equal(len, sizeof(expected), "hash read failed: %d", (int)len);
	zassert_mem_equal(hash, expected, sizeof(expected),
			  "hash is not the one of the database after the change");
}

static void test_gatt_db_hash_before(void *fixture)
{
	ARG_UNUSED(fixture);

	/* Without the long workqueue the hash work needs bt_enable() */
	if (!IS_ENABLED(CONFIG_BT_GATT_CACHING) || !IS_ENABLED(CONFIG_BT_LONG_WQ)) {
		ztest_test_skip();
	}
}

static void *test_gatt_db_hash_setup(void)
{
	bt_gatt_init();

	return test_gatt_setup();
}

static void hash_svc_cleanup(struct bt_gatt_service *svc)
{
	if (bt_gatt_service_is_registered(svc)) {
		int err = bt_gatt_service_unregister(svc);

		zassert_equal(err, 0, "unregistration failed: %d", err);
	}
}

/* A peer that uses Robust Caching. The connection is not established, which
 * the attribute handlers and the change-aware check do not need.
 */
static struct bt_conn hash_peer_conn = {
	.type = BT_CONN_TYPE_LE,
	.le.dst = {
		.type = BT_ADDR_LE_RANDOM,
		.a.val = { 0x01, 0x02, 0x03, 0x04, 0x05, 0xc6 },
	},
};

/* Set to hold the next store of the hash, before it is written */
static atomic_t hash_store_armed;

#if defined(CONFIG_SETTINGS_CUSTOM)
void bt_testing_settings_store_hook(const char *key, const void *value, size_t val_len)
{
	if (strcmp(key, "bt/hash") == 0 && atomic_cas(&hash_store_armed, 1, 0)) {
		hash_hold();
	}
}
#endif /* CONFIG_SETTINGS_CUSTOM */

static void test_gatt_db_hash_after(void *fixture)
{
	struct k_work_sync sync;
	int err;

	ARG_UNUSED(fixture);

	/* Let go of whatever a failed test left held */
	(void)atomic_clear(&hash_walk_armed);
	(void)atomic_clear(&hash_store_armed);
	k_sem_give(&hash_resume);
	(void)k_work_flush(&hash_read_work, &sync);
	long_wq_flush();

	k_sem_reset(&hash_held);
	k_sem_reset(&hash_resume);
	k_sem_reset(&hash_read_done);
	hash_read_conn = NULL;

	err = bt_gatt_clear(hash_peer_conn.id, &hash_peer_conn.le.dst);
	zassert_equal(err, 0, "clearing the peer failed: %d", err);

	hash_svc_cleanup(&hash_before_svc);
	hash_svc_cleanup(&hash_hold_svc);
}

ZTEST_SUITE(test_gatt_db_hash, NULL, test_gatt_db_hash_setup, test_gatt_db_hash_before,
	    test_gatt_db_hash_after, NULL);

/* A database change while the hash work walks the database: the work is
 * held in hash_hold_svc, past hash_before_svc, which is unregistered.
 */
static ZTEST(test_gatt_db_hash, test_change_during_work)
{
	uint8_t hash[BT_GATT_DB_HASH_SIZE];
	ssize_t len;
	int err;

	/* The registrations schedule the hash work */
	hash_svcs_register();
	(void)atomic_set(&hash_walk_armed, 1);

	err = k_sem_take(&hash_held, K_SECONDS(1));
	zassert_equal(err, 0, "hash work not held");

	err = bt_gatt_service_unregister(&hash_before_svc);
	zassert_equal(err, 0, "unregistration failed: %d", err);

	k_sem_give(&hash_resume);
	long_wq_flush();
	zassert_true(bt_gatt_is_db_hash_valid(), "hash not computed after the change");

	len = read_db_hash(hash);
	zassert_equal(len, sizeof(hash), "hash read failed: %d", (int)len);

	hash_check(hash);
}

/* A database change while a Database Hash read computes the hash: the
 * read is held in hash_hold_svc, past hash_before_svc, which is
 * unregistered.
 */
static ZTEST(test_gatt_db_hash, test_change_during_read)
{
	int err;

	/* The registrations leave the hash to compute: the read does it */
	hash_svcs_register();
	(void)atomic_set(&hash_walk_armed, 1);

	err = k_work_submit(&hash_read_work);
	zassert_true(err >= 0, "work submit failed: %d", err);

	err = k_sem_take(&hash_held, K_SECONDS(1));
	zassert_equal(err, 0, "hash read not held");

	err = bt_gatt_service_unregister(&hash_before_svc);
	zassert_equal(err, 0, "unregistration failed: %d", err);

	k_sem_give(&hash_resume);

	err = k_sem_take(&hash_read_done, K_SECONDS(1));
	zassert_equal(err, 0, "hash read not done");
	zassert_equal(hash_read_len, sizeof(hash_read_value), "hash read failed: %d",
		      (int)hash_read_len);

	hash_check(hash_read_value);
}

#if defined(CONFIG_SETTINGS_CUSTOM)
/* The settings backend of the test, which keeps the last stored hash */
static uint8_t test_stored_hash[BT_GATT_DB_HASH_SIZE];
static K_SEM_DEFINE(hash_stored, 0, 1);

static int test_settings_load(struct settings_store *cs, const struct settings_load_arg *arg)
{
	ARG_UNUSED(cs);
	ARG_UNUSED(arg);

	return 0;
}

static int test_settings_save(struct settings_store *cs, const char *name, const char *value,
			      size_t val_len)
{
	ARG_UNUSED(cs);

	if (strcmp(name, "bt/hash") == 0 && val_len == sizeof(test_stored_hash)) {
		(void)memcpy(test_stored_hash, value, sizeof(test_stored_hash));
		k_sem_give(&hash_stored);
	}

	return 0;
}

static struct settings_store_itf test_settings_itf = {
	.csi_load = test_settings_load,
	.csi_save = test_settings_save,
};

static struct settings_store test_settings_store = {
	.cs_itf = &test_settings_itf,
};

int settings_backend_init(void);

int settings_backend_init(void)
{
	settings_dst_register(&test_settings_store);
	settings_src_register(&test_settings_store);

	return 0;
}

/* Two stores of the hash that complete out of order: a Database Hash read's
 * store of the hash of an older database is held until the hash work has
 * computed and stored that of a newer one.
 */
static ZTEST(test_gatt_db_hash, test_store_order)
{
	uint8_t expected[BT_GATT_DB_HASH_SIZE];
	ssize_t len;
	int err;

	/* A change leaves the hash to compute and store: the read does it */
	err = bt_gatt_service_register(&hash_before_svc);
	zassert_equal(err, 0, "registration failed: %d", err);

	(void)atomic_set(&hash_store_armed, 1);
	err = k_work_submit(&hash_read_work);
	zassert_true(err >= 0, "work submit failed: %d", err);

	err = k_sem_take(&hash_held, K_SECONDS(1));
	zassert_equal(err, 0, "hash store not held");

	/* The hash work computes and stores the hash after another change */
	k_sem_reset(&hash_stored);
	err = bt_gatt_service_register(&hash_hold_svc);
	zassert_equal(err, 0, "registration failed: %d", err);

	err = k_sem_take(&hash_stored, K_SECONDS(1));
	zassert_equal(err, 0, "newer hash not stored");

	k_sem_give(&hash_resume);
	err = k_sem_take(&hash_read_done, K_SECONDS(1));
	zassert_equal(err, 0, "hash read not done");

	/* The hash is valid: this read does not store it */
	len = read_db_hash(expected);
	zassert_equal(len, sizeof(expected), "hash read failed: %d", (int)len);
	zassert_mem_equal(test_stored_hash, expected, sizeof(expected),
			  "stored hash is not the current one");
}

/* A database change while a Database Hash read stores the hash, before it
 * answers: the peer gets the hash of the database before the change and must
 * stay change-unaware.
 */
static ZTEST(test_gatt_db_hash, test_change_during_read_store)
{
	const uint8_t robust_caching = BIT(0);
	uint8_t hash[BT_GATT_DB_HASH_SIZE];
	const struct bt_gatt_attr *attr;
	ssize_t len;
	int err;

	attr = bt_gatt_find_by_uuid(NULL, 0, BT_UUID_GATT_CLIENT_FEATURES);
	zassert_not_null(attr, "no Client Supported Features");

	len = attr->write(&hash_peer_conn, attr, &robust_caching, sizeof(robust_caching), 0U, 0U);
	zassert_equal(len, sizeof(robust_caching), "write failed: %d", (int)len);

	/* A change makes the peer change-unaware, and leaves the hash to
	 * compute and store: the read does it.
	 */
	err = bt_gatt_service_register(&hash_before_svc);
	zassert_equal(err, 0, "registration failed: %d", err);

	(void)atomic_set(&hash_store_armed, 1);
	hash_read_conn = &hash_peer_conn;

	err = k_work_submit(&hash_read_work);
	zassert_true(err >= 0, "work submit failed: %d", err);

	err = k_sem_take(&hash_held, K_SECONDS(1));
	zassert_equal(err, 0, "hash store not held");

	err = bt_gatt_service_register(&hash_hold_svc);
	zassert_equal(err, 0, "registration failed: %d", err);

	k_sem_give(&hash_resume);

	err = k_sem_take(&hash_read_done, K_SECONDS(1));
	zassert_equal(err, 0, "hash read not done");
	zassert_equal(hash_read_len, sizeof(hash_read_value), "hash read failed: %d",
		      (int)hash_read_len);

	zassert_false(bt_gatt_change_aware(&hash_peer_conn, true),
		      "peer change-aware after reading the hash of an older database");

	/* A read of the current hash does make it change-aware */
	len = read_db_hash_conn(&hash_peer_conn, hash);
	zassert_equal(len, sizeof(hash), "hash read failed: %d", (int)len);
	zassert_true(bt_gatt_change_aware(&hash_peer_conn, true),
		     "peer change-unaware after reading the current hash");
}
#endif /* CONFIG_SETTINGS_CUSTOM */
