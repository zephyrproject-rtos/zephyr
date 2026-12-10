/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Toby Dickenson
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Name id allocation of the Settings NVS backend with the name cache enabled.
 */

#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/settings/settings.h>
#include <zephyr/kvss/nvs.h>
#include <zephyr/storage/flash_map.h>
#include <settings/settings_nvs.h>
#include <settings_priv.h>

static struct nvs_fs *store;

static uint16_t last_name_id(void)
{
	uint16_t id = NVS_NAMECNT_ID;

	/* Absent on an empty store, in which case it stays at NVS_NAMECNT_ID */
	(void)nvs_read(store, NVS_NAMECNT_ID, &id, sizeof(id));
	return id;
}

static bool name_id_is_free(uint16_t id)
{
	char c;

	return nvs_read(store, id, &c, sizeof(c)) == -ENOENT;
}

/* The lowest name id that holds no name, as a save of a new name should choose it */
static uint16_t lowest_free_name_id(void)
{
	uint16_t id;

	for (id = NVS_NAMECNT_ID + 1U; id <= last_name_id(); id++) {
		if (name_id_is_free(id)) {
			return id;
		}
	}
	return id;
}

static uint16_t name_id_of(const char *name)
{
	char buf[32];
	uint16_t id;

	for (id = NVS_NAMECNT_ID + 1U; id <= last_name_id(); id++) {
		ssize_t rc = nvs_read(store, id, buf, sizeof(buf) - 1U);

		/* nvs_read() returns the stored length, which may be more than it read */
		if ((rc > 0) && ((size_t)rc < sizeof(buf))) {
			buf[rc] = '\0';
			if (strcmp(buf, name) == 0) {
				return id;
			}
		}
	}
	return 0;
}

static void save(const char *name)
{
	static const uint8_t value[] = {1, 2, 3, 4};

	zassert_ok(settings_save_one(name, value, sizeof(value)), "cannot store %s", name);
}

static void delete(const char *name)
{
	zassert_ok(settings_delete(name), "cannot remove %s", name);
}

/* Save a name that is not yet stored, and check it took the lowest free id */
static uint16_t save_new_expect_lowest(const char *name)
{
	uint16_t expect = lowest_free_name_id();

	zassert_equal(0, name_id_of(name), "%s already stored", name);
	save(name);
	zassert_equal(expect, name_id_of(name), "%s: expected name id 0x%x, got 0x%x", name, expect,
		      name_id_of(name));
	return expect;
}

/* Calls to nvs_read() are counted by wrapping it at link time (see CMakeLists.txt) */
ssize_t __real_nvs_read(struct nvs_fs *fs, uint16_t id, void *data, size_t len);

static uint32_t nvs_read_calls;

ssize_t __wrap_nvs_read(struct nvs_fs *fs, uint16_t id, void *data, size_t len)
{
	nvs_read_calls++;
	return __real_nvs_read(fs, id, data, len);
}

/* A fresh backend on an erased partition, so that every test starts from the same state.
 * It is a second instance of the Settings NVS backend, set up as settings_backend_init() does it,
 * with its own name cache; it replaces the default one as the source and destination of settings.
 */
static struct settings_nvs fresh;

static void wipe_sources(void)
{
	sys_slist_init(&settings_load_srcs);
	settings_save_dst = NULL;
}

static void *suite_setup(void)
{
	/* Initialises the Settings subsystem, and mounts its default backend, which is not used */
	zassert_ok(settings_subsys_init());
	return NULL;
}

static void before(void *fixture)
{
	const struct flash_area *fa;
	struct flash_sector sector;
	uint32_t sector_count = 1;
	int rc;

	ARG_UNUSED(fixture);

	wipe_sources();

	zassert_ok(flash_area_open(PARTITION_ID(storage_partition), &fa));
	zassert_ok(flash_area_erase(fa, 0, fa->fa_size));
	/* -ENOMEM means the partition has more sectors than fit in the one-entry array; the first
	 * sector's size is all that is needed
	 */
	rc = flash_area_get_sectors(PARTITION_ID(storage_partition), &sector_count, &sector);
	zassert_true(rc == 0 || rc == -ENOMEM, "flash_area_get_sectors: %d", rc);

	memset(&fresh, 0, sizeof(fresh));
	fresh.flash_dev = fa->fa_dev;
	fresh.cf_nvs.offset = fa->fa_off;
	fresh.cf_nvs.sector_size = sector.fs_size;
	fresh.cf_nvs.sector_count = fa->fa_size / sector.fs_size;
	flash_area_close(fa);

	zassert_ok(settings_nvs_backend_init(&fresh));
	zassert_ok(settings_nvs_src(&fresh));
	zassert_ok(settings_nvs_dst(&fresh));
	store = &fresh.cf_nvs;

	/* The name cache is only used once settings_load() has filled it */
	zassert_ok(settings_load());
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);
	wipe_sources();
}

ZTEST_SUITE(settings_nvs_name_cache, NULL, suite_setup, before, after, NULL);

/* A name saved after a delete takes the freed id, not last_name_id + 1 */
ZTEST(settings_nvs_name_cache, test_reuse_after_delete)
{
	uint16_t id1;
	uint16_t last;

	save("a/1");
	save("a/2");
	save("a/3");
	id1 = name_id_of("a/1");
	last = last_name_id();
	zassert_true(id1 != 0 && id1 < name_id_of("a/3"));

	delete("a/1");
	save("a/4");

	zassert_equal(id1, name_id_of("a/4"), "a/4 at 0x%x, not the freed 0x%x", name_id_of("a/4"),
		      id1);
	zassert_equal(last, last_name_id(), "name id counter moved from 0x%x to 0x%x", last,
		      last_name_id());
}

/* Gaps are used lowest first, and then the id above the highest */
ZTEST(settings_nvs_name_cache, test_gaps_lowest_first)
{
	uint16_t last;

	save("b/1");
	save("b/2");
	save("b/3");
	save("b/4");
	last = last_name_id();

	delete("b/1");
	delete("b/3");

	save_new_expect_lowest("b/5");
	save_new_expect_lowest("b/6");
	zassert_equal(last, last_name_id(), "range grew while gaps were free");

	save("b/7");
	zassert_equal(last + 1U, name_id_of("b/7"), "no gap left, so the next id");
}

/* The same after settings_load(), which is where the search bound is set */
ZTEST(settings_nvs_name_cache, test_gaps_after_reload)
{
	save("c/1");
	save("c/2");
	save("c/3");
	delete("c/1");
	delete("c/2");

	zassert_ok(settings_load());

	save_new_expect_lowest("c/4");
	save_new_expect_lowest("c/5");
	save_new_expect_lowest("c/6");
}

/* A window of two names in use that slides along a sequence of names: each cycle saves a new name,
 * then deletes the older of the two.
 * The ids freed by the deletes must be reused, so the range of name ids must stay bounded.
 */
ZTEST(settings_nvs_name_cache, test_range_bounded)
{
	char name[16];
	uint16_t last;

	save("d/0");
	save("d/1");
	last = last_name_id();

	/* A reload every few cycles, as a device reboots */
	for (int i = 2; i < 200; i++) {
		snprintf(name, sizeof(name), "d/%d", i);
		save(name);
		snprintf(name, sizeof(name), "d/%d", i - 2);
		delete(name);
		if ((i % 10) == 9) {
			zassert_ok(settings_load());
		}
	}

	zassert_true(last_name_id() <= last + 2U, "name id range grew from 0x%x to 0x%x", last,
		     last_name_id());
}

/* The same few names added and deleted again and again, until the ids would have run out.
 * Every save must succeed and ids must be reused.
 * Any failure to reuse freed ids might cause last_name_id to reach the top of the
 * range triggering -ENOMEM which would be wrong when at most three names are stored.
 */
ZTEST(settings_nvs_name_cache, test_names_cycled_do_not_exhaust_ids)
{
	static const char *const names[3] = {"e/0", "e/1", "e/2"};
	static const uint8_t value[] = {1, 2, 3, 4};
	const int cycles = 2 * (0x4000 + 100);
	int rc;

	save(names[0]);
	save(names[1]);

	for (int i = 0; i < cycles; i++) {
		rc = settings_save_one(names[(i + 2) % 3], value, sizeof(value));
		zassert_ok(rc, "save at cycle %d, last name id 0x%x: %d", i, last_name_id(), rc);
		delete(names[i % 3]);
		if ((i % 500) == 499) {
			zassert_ok(settings_load());
		}
	}
}

/* Saving many new names with no gaps in the ids must not read the ids already in use again for
 * each one.
 * A search from the first id would call nvs_read() N - 1 times for the Nth name, 1225 times for
 * 50 names, where the backend needs none: the ids are all in use, and it knows that.
 */
ZTEST(settings_nvs_name_cache, test_new_names_without_gaps_cost_few_reads)
{
	const uint32_t count = 50;
	const uint32_t max_reads_per_save = 2;
	char name[16];
	uint32_t reads;

	reads = nvs_read_calls;
	for (uint32_t i = 0; i < count; i++) {
		snprintf(name, sizeof(name), "f/%u", i);
		save(name);
	}
	reads = nvs_read_calls - reads;
	TC_PRINT("%u nvs_read calls to save %u new names\n", reads, count);

	zassert_true(reads <= count * max_reads_per_save,
		     "%u nvs_read calls to save %u new names, at most %u allowed", reads, count,
		     count * max_reads_per_save);
}
