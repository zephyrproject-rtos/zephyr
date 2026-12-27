/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-FileCopyrightText: Copyright (c) 2026 WEI Qinggang
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/kvss/zms.h>
#include <zephyr/settings/settings.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/hash_function.h>
#include <zephyr/ztest.h>

#include <settings/settings_zms.h>
#include "settings_priv.h"

#if DT_HAS_CHOSEN(zephyr_settings_partition)
#define RECOVERY_FLASH_AREA_ID DT_PARTITION_ID(DT_CHOSEN(zephyr_settings_partition))
#else
#define RECOVERY_FLASH_AREA_ID PARTITION_ID(storage_partition)
#endif

extern int settings_backend_init(void);

static uint32_t loaded_count;
static uint32_t loaded_keep_val;
static uint32_t loaded_middle_val;
static uint32_t loaded_target_val;
static uint32_t loaded_other_val;
static bool loaded_keep;
static bool loaded_middle;
static bool loaded_target;
static bool loaded_other;

static int recovery_set(const char *key, size_t len, settings_read_cb read_cb, void *cb_arg)
{
	uint32_t val = 0U;
	ssize_t rc;

	loaded_count++;

	if (len == sizeof(val)) {
		rc = read_cb(cb_arg, &val, sizeof(val));
		zassert_equal(rc, (ssize_t)sizeof(val), "read_cb failed: %zd", rc);
	}

	if (strcmp(key, "keep") == 0) {
		loaded_keep = true;
		loaded_keep_val = val;
	} else if (strcmp(key, "middle") == 0) {
		loaded_middle = true;
		loaded_middle_val = val;
	} else if (strcmp(key, "target") == 0) {
		loaded_target = true;
		loaded_target_val = val;
	} else if (strcmp(key, "other") == 0) {
		loaded_other = true;
		loaded_other_val = val;
	}

	return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(zms_rec, "zms_rec", NULL, recovery_set, NULL, NULL);

static void reset_load_state(void)
{
	loaded_count = 0U;
	loaded_keep_val = 0U;
	loaded_middle_val = 0U;
	loaded_target_val = 0U;
	loaded_other_val = 0U;
	loaded_keep = false;
	loaded_middle = false;
	loaded_target = false;
	loaded_other = false;
}

static void reinit_zms_backend(bool erase_flash)
{
	int rc;

	if (erase_flash) {
		const struct flash_area *fap;

		rc = flash_area_open(RECOVERY_FLASH_AREA_ID, &fap);
		zassert_ok(rc, "flash_area_open failed: %d", rc);
		rc = flash_area_flatten(fap, 0, fap->fa_size);
		flash_area_close(fap);
		zassert_ok(rc, "flash_area_flatten failed: %d", rc);
	}

	sys_slist_init(&settings_load_srcs);
	settings_save_dst = NULL;

	rc = settings_backend_init();
	zassert_ok(rc, "settings_backend_init failed: %d", rc);
}

static void recovery_before(void *fixture)
{
	ARG_UNUSED(fixture);

	reset_load_state();
	reinit_zms_backend(true);
}

static void recovery_after(void *fixture)
{
	ARG_UNUSED(fixture);

	reinit_zms_backend(true);
}

static int save_long_name(uint32_t i)
{
	char name[SETTINGS_MAX_NAME_LEN + 1];

	snprintf(name, sizeof(name), "zms_rec/a_long_name_so_that_the_name_does_not_fit/%u", i);
	return settings_save_one(name, &i, sizeof(i));
}

static int delete_long_name(uint32_t i)
{
	char name[SETTINGS_MAX_NAME_LEN + 1];

	snprintf(name, sizeof(name), "zms_rec/a_long_name_so_that_the_name_does_not_fit/%u", i);
	return settings_delete(name);
}

static uint32_t zms_name_id_for_key(const char *name)
{
	uint32_t name_hash;

	name_hash = sys_hash32(name, strlen(name)) & ZMS_HASH_MASK;
	name_hash |= BIT(31);

	return name_hash;
}

ZTEST(settings_zms_recovery, test_save_again_after_enospc)
{
	uint32_t count = 0U;
	uint32_t deleted = 0U;
	int rc;

	/* Fill storage until saving a new setting fails with -ENOSPC. */
	do {
		rc = save_long_name(count++);
	} while (rc == 0);
	zassert_equal(rc, -ENOSPC, "Expected -ENOSPC, got %d", rc);

	/* Make room and retry saving the failed setting. */
	do {
		zassert_ok(delete_long_name(deleted++));
		rc = save_long_name(count - 1U);
	} while (rc == -ENOSPC);
	zassert_ok(rc, "Retrying save failed: %d", rc);

	/* Loading must terminate and return all surviving settings. */
	reset_load_state();
	zassert_ok(settings_load_subtree("zms_rec"));
	zassert_equal(loaded_count, count - deleted, "%u of %u loaded", loaded_count,
		      count - deleted);

	/* Re-initializing (simulating reboot) and loading must also succeed cleanly. */
	reinit_zms_backend(false);
	reset_load_state();
	zassert_ok(settings_load_subtree("zms_rec"));
	zassert_equal(loaded_count, count - deleted, "%u of %u loaded after reboot", loaded_count,
		      count - deleted);
}

ZTEST(settings_zms_recovery, test_save_other_between_failed_and_retry)
{
	uint32_t count = 0U;
	uint32_t deleted = 0U;
	uint32_t other_val = 0x55aa55aaU;
	int rc;

	do {
		rc = save_long_name(count++);
	} while (rc == 0);
	zassert_equal(rc, -ENOSPC, "Expected -ENOSPC, got %d", rc);

	/* Free enough space for two settings. */
	zassert_ok(delete_long_name(deleted++));
	zassert_ok(delete_long_name(deleted++));

	/* Save a different setting before retrying the one that failed. */
	zassert_ok(settings_save_one("zms_rec/other", &other_val, sizeof(other_val)));

	do {
		rc = save_long_name(count - 1U);
		if (rc == -ENOSPC) {
			zassert_ok(delete_long_name(deleted++));
		}
	} while (rc == -ENOSPC);
	zassert_ok(rc, "Retrying save failed: %d", rc);

	reset_load_state();
	zassert_ok(settings_load_subtree("zms_rec"));
	zassert_true(loaded_other, "Setting saved between failed save and retry was lost");
	zassert_equal(loaded_count, (count - deleted) + 1U, "%u of %u loaded", loaded_count,
		      (count - deleted) + 1U);
}

ZTEST(settings_zms_recovery, test_reboot_after_partial_save_before_load)
{
	const char *keep_name = "zms_rec/keep";
	const char *target_name = "zms_rec/target";
	uint32_t keep_val = 0x11112222U;
	uint32_t target_val = 0x33334444U;
	uint32_t target_val2 = 0x55556666U;
	void *storage = NULL;
	uint32_t target_name_id;
	int rc;

	zassert_ok(settings_save_one(keep_name, &keep_val, sizeof(keep_val)));
	zassert_ok(settings_save_one(target_name, &target_val, sizeof(target_val)));

	/* Simulate a reset right before the name write of target_name:
	 * its value and linked list node exist, while its name does not.
	 */
	zassert_ok(settings_storage_get(&storage));
	zassert_not_null(storage);
	target_name_id = zms_name_id_for_key(target_name);
	rc = zms_delete((struct zms_fs *)storage, target_name_id);
	zassert_ok(rc, "zms_delete failed: %d", rc);

	/* Reboot and save target_name again BEFORE calling settings_load(). */
	reinit_zms_backend(false);
	zassert_ok(settings_save_one(target_name, &target_val2, sizeof(target_val2)));

	/* Reboot again and verify init and load terminate and preserve both settings. */
	reinit_zms_backend(false);
	reset_load_state();
	zassert_ok(settings_load_subtree("zms_rec"));
	zassert_true(loaded_keep, "Previous setting was lost");
	zassert_true(loaded_target, "Retried setting was lost");
	zassert_equal(loaded_keep_val, keep_val);
	zassert_equal(loaded_target_val, target_val2);
}

ZTEST(settings_zms_recovery, test_recover_preexisting_self_loop)
{
	const char *keep_name = "zms_rec/keep";
	const char *target_name = "zms_rec/target";
	uint32_t keep_val = 0x12345678U;
	uint32_t target_val = 0x87654321U;
	void *storage = NULL;
	uint32_t target_ll_id;
	struct settings_hash_linked_list corrupted;
	ssize_t rc;

	zassert_ok(settings_save_one(keep_name, &keep_val, sizeof(keep_val)));
	zassert_ok(settings_save_one(target_name, &target_val, sizeof(target_val)));

	/* Corrupt the last linked list node into a self-loop, matching storage
	 * written by an unpatched build.
	 */
	zassert_ok(settings_storage_get(&storage));
	zassert_not_null(storage);
	target_ll_id = ZMS_LL_NODE_FROM_NAME_ID(zms_name_id_for_key(target_name));
	corrupted.previous_hash = target_ll_id;
	corrupted.next_hash = target_ll_id;
	rc = zms_write((struct zms_fs *)storage, target_ll_id, &corrupted, sizeof(corrupted));
	zassert_true(rc >= 0, "zms_write failed: %zd", rc);

	/* Re-init must break the self-loop without deleting keep_name. */
	reinit_zms_backend(false);
	reset_load_state();
	zassert_ok(settings_load_subtree("zms_rec"));
	zassert_true(loaded_keep, "Preceding setting was erroneously deleted");
	zassert_true(loaded_target, "Self-looped setting was lost");
	zassert_equal(loaded_keep_val, keep_val);
	zassert_equal(loaded_target_val, target_val);
}

ZTEST(settings_zms_recovery, test_recover_after_failed_delete_unlink)
{
	const char *keep_name = "zms_rec/keep";
	const char *middle_name = "zms_rec/middle";
	const char *target_name = "zms_rec/target";
	const char *other_name = "zms_rec/other";
	uint32_t keep_val = 0x10203040U;
	uint32_t middle_val = 0x50607080U;
	uint32_t target_val = 0x90a0b0c0U;
	uint32_t other_val = 0xdeadbeefU;
	void *storage = NULL;
	uint32_t middle_ll_id;
	uint32_t target_ll_id;
	struct settings_hash_linked_list middle_ll;
	ssize_t zrc;
	int rc;

	if (IS_ENABLED(CONFIG_SETTINGS_ZMS_NO_LL_DELETE)) {
		ztest_test_skip();
	}

	zassert_ok(settings_save_one(keep_name, &keep_val, sizeof(keep_val)));
	zassert_ok(settings_save_one(middle_name, &middle_val, sizeof(middle_val)));
	zassert_ok(settings_save_one(target_name, &target_val, sizeof(target_val)));

	/* Inject a partial unlink state for the tail node (target_name):
	 * middle_name's next_hash is cleared to 0 and target_name's linked list
	 * node is removed on flash, while settings_zms still holds the stale
	 * cached tail pointer for target_name. Calling settings_delete() on
	 * target_name deletes its name and value and then fails during unlink.
	 */
	zassert_ok(settings_storage_get(&storage));
	zassert_not_null(storage);
	middle_ll_id = ZMS_LL_NODE_FROM_NAME_ID(zms_name_id_for_key(middle_name));
	target_ll_id = ZMS_LL_NODE_FROM_NAME_ID(zms_name_id_for_key(target_name));

	zrc = zms_read((struct zms_fs *)storage, middle_ll_id, &middle_ll, sizeof(middle_ll));
	zassert_equal(zrc, (ssize_t)sizeof(middle_ll), "zms_read failed: %zd", zrc);
	middle_ll.next_hash = 0U;
	zrc = zms_write((struct zms_fs *)storage, middle_ll_id, &middle_ll, sizeof(middle_ll));
	zassert_true(zrc >= 0, "zms_write failed: %zd", zrc);

	rc = zms_delete((struct zms_fs *)storage, target_ll_id);
	zassert_ok(rc, "zms_delete failed: %d", rc);

	rc = settings_delete(target_name);
	zassert_equal(rc, -ENOENT, "Expected -ENOENT from failed unlink, got %d", rc);

	/* Saving another setting must trigger recovery of the stale tail so
	 * other_name is linked after middle_name instead of the removed node.
	 */
	zassert_ok(settings_save_one(other_name, &other_val, sizeof(other_val)));

	reset_load_state();
	zassert_ok(settings_load_subtree("zms_rec"));
	zassert_true(loaded_keep, "keep setting was lost");
	zassert_true(loaded_middle, "middle setting was lost");
	zassert_false(loaded_target, "deleted target setting should not load");
	zassert_true(loaded_other, "setting saved after failed delete was lost");
	zassert_equal(loaded_keep_val, keep_val);
	zassert_equal(loaded_middle_val, middle_val);
	zassert_equal(loaded_other_val, other_val);
	zassert_equal(loaded_count, 3U, "Expected 3 loaded settings, got %u", loaded_count);

	/* Re-initialize (simulating reboot) and verify all remaining settings persist. */
	reinit_zms_backend(false);
	reset_load_state();
	zassert_ok(settings_load_subtree("zms_rec"));
	zassert_true(loaded_keep, "keep setting was lost after reinit");
	zassert_true(loaded_middle, "middle setting was lost after reinit");
	zassert_false(loaded_target, "deleted target setting loaded after reinit");
	zassert_true(loaded_other, "other setting was lost after reinit");
	zassert_equal(loaded_keep_val, keep_val);
	zassert_equal(loaded_middle_val, middle_val);
	zassert_equal(loaded_other_val, other_val);
	zassert_equal(loaded_count, 3U, "Expected 3 loaded settings after reinit, got %u",
		      loaded_count);
}

ZTEST_SUITE(settings_zms_recovery, NULL, NULL, recovery_before, recovery_after, NULL);
