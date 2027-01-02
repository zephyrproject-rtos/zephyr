/*
 * Copyright (c) 2019 Nordic Semiconductor ASA
 * Copyright (c) 2024 BayLibre SAS
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include <zephyr/kernel.h>
#include <string.h>
#include <zephyr/ztest.h>

#include <zephyr/drivers/flash.h>
#include <zephyr/kvss/zms.h>
#include <zephyr/stats/stats.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/crc.h>
#include "zms_priv.h"

#define TEST_ZMS_AREA        storage_partition
#define TEST_ZMS_AREA_OFFSET PARTITION_OFFSET(TEST_ZMS_AREA)
#define TEST_ZMS_AREA_ID     PARTITION_ID(TEST_ZMS_AREA)
#define TEST_ZMS_AREA_DEV    DEVICE_DT_GET(DT_MTD_FROM_PARTITION(DT_NODELABEL(TEST_ZMS_AREA)))
#define TEST_DATA_ID         1
#define TEST_SECTOR_COUNT    5U

/* Free space tests walk a whole sector entry by entry, too slow on large
 * sectors.
 */
#define ZMS_MAX_SECTOR_SIZE_FOR_FREE_SPACE_TEST 8192U

#if defined(CONFIG_ZMS_LOOKUP_CACHE_MANUAL)
#define TEST_ZMS_LOOKUP_CACHE_SIZE 64
#elif defined(CONFIG_ZMS_LOOKUP_CACHE)
#define TEST_ZMS_LOOKUP_CACHE_SIZE CONFIG_ZMS_LOOKUP_CACHE_SIZE
#endif

static const struct device *const flash_dev = TEST_ZMS_AREA_DEV;

struct zms_fixture {
	struct zms_fs fs;
#ifdef CONFIG_TEST_ZMS_SIMULATOR
	struct stats_hdr *sim_stats;
	struct stats_hdr *sim_thresholds;
#endif /* CONFIG_TEST_ZMS_SIMULATOR */
};

static bool flash_erases(const struct zms_fs *fs)
{
	return (flash_params_get_erase_cap(fs->flash_parameters) & FLASH_ERASE_C_EXPLICIT) != 0;
}

/* The number of cycles that a sector gets when it is recycled: with physical delete, the garbage
 * collection overwrites the sector on a device that does not erase, which is one more write of
 * its cells.
 */
static uint32_t cycles_per_recycle(const struct zms_fs *fs)
{
	return (IS_ENABLED(CONFIG_ZMS_PHYSICAL_DELETE) && !flash_erases(fs)) ? 2U : 1U;
}

static void *setup(void)
{
	int err;
	const struct flash_area *fa;
	struct flash_pages_info info;
	static struct zms_fixture fixture;

	__ASSERT_NO_MSG(device_is_ready(flash_dev));

	err = flash_area_open(TEST_ZMS_AREA_ID, &fa);
	zassert_true(err == 0, "flash_area_open() fail: %d", err);

	fixture.fs.offset = TEST_ZMS_AREA_OFFSET;
	err = flash_get_page_info_by_offs(flash_area_get_device(fa), fixture.fs.offset, &info);
	zassert_true(err == 0, "Unable to get page info: %d", err);

	fixture.fs.sector_size = info.size;
	fixture.fs.sector_count = TEST_SECTOR_COUNT;
	fixture.fs.flash_device = flash_area_get_device(fa);

	return &fixture;
}

static void before(void *data)
{
#ifdef CONFIG_TEST_ZMS_SIMULATOR
	struct zms_fixture *fixture = (struct zms_fixture *)data;

	fixture->sim_stats = stats_group_find("flash_sim_stats");
	fixture->sim_thresholds = stats_group_find("flash_sim_thresholds");
#endif /* CONFIG_TEST_ZMS_SIMULATOR */
}

static void after(void *data)
{
	struct zms_fixture *fixture = (struct zms_fixture *)data;

#ifdef CONFIG_TEST_ZMS_SIMULATOR
	if (fixture->sim_stats) {
		stats_reset(fixture->sim_stats);
	}
	if (fixture->sim_thresholds) {
		stats_reset(fixture->sim_thresholds);
	}
#endif /* CONFIG_TEST_ZMS_SIMULATOR */

	/* Clear ZMS */
	if (fixture->fs.ready) {
		int err;

		err = zms_clear(&fixture->fs);
		zassert_true(err == 0, "zms_clear call failure: %d", err);
	}

	fixture->fs.sector_count = TEST_SECTOR_COUNT;
	fixture->fs.mount_flags = 0;
}

ZTEST_SUITE(zms, NULL, setup, before, after, NULL);

ZTEST_F(zms, test_zms_mount)
{
	int err;

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);
}

static void execute_long_pattern_write(uint32_t id, struct zms_fs *fs)
{
	char rd_buf[512];
	char wr_buf[512];
	char pattern[] = {0xDE, 0xAD, 0xBE, 0xEF};
	size_t len;

	len = zms_read(fs, id, rd_buf, sizeof(rd_buf));
	zassert_true(len == -ENOENT, "zms_read unexpected failure: %d", len);

	BUILD_ASSERT((sizeof(wr_buf) % sizeof(pattern)) == 0);
	for (int i = 0; i < sizeof(wr_buf); i += sizeof(pattern)) {
		memcpy(wr_buf + i, pattern, sizeof(pattern));
	}

	len = zms_write(fs, id, wr_buf, sizeof(wr_buf));
	zassert_true(len == sizeof(wr_buf), "zms_write failed: %d", len);

	len = zms_read(fs, id, rd_buf, sizeof(rd_buf));
	zassert_true(len == sizeof(rd_buf), "zms_read unexpected failure: %d", len);
	zassert_mem_equal(wr_buf, rd_buf, sizeof(rd_buf), "RD buff should be equal to the WR buff");
}

static void erase_test_partition(void)
{
	const struct flash_area *fa;
	int err;

	err = flash_area_open(TEST_ZMS_AREA_ID, &fa);
	zassert_true(err == 0, "flash_area_open() fail: %d", err);

	err = flash_area_erase(fa, 0, fa->fa_size);
	zassert_true(err == 0, "flash_area_erase() fail: %d", err);

	flash_area_close(fa);
}

ZTEST_F(zms, test_zms_mount_no_format_on_erased_flash)
{
	int err;

	erase_test_partition();

	fixture->fs.mount_flags = ZMS_MOUNT_FLAG_NO_FORMAT;
	err = zms_mount(&fixture->fs);
	zassert_equal(err, -ENOTSUP, "zms_mount should fail without formatting: %d", err);
}

ZTEST_F(zms, test_zms_mount_auto_format_on_erased_flash)
{
	int err;

	erase_test_partition();

	fixture->fs.mount_flags = 0U;
	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);
}

ZTEST_F(zms, test_zms_write)
{
	int err;

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	execute_long_pattern_write(TEST_DATA_ID, &fixture->fs);
}

/*
 * zms_recover_last_ate() scans allocation table slots downwards from the end
 * of a sector. As it finds external-data ATEs, their offset and aligned data
 * length establish the lower bound of that scan: slots below this boundary
 * belong to the data area and must not be interpreted as ATEs.
 *
 * An inline-data ATE following an external-data ATE must preserve that lower
 * bound. This test creates that sequence, embeds a CRC-valid ATE-shaped
 * pattern in the payload, and verifies that recovery does not scan far enough
 * to let the payload alter the recovered data write address.
 */
ZTEST_F(zms, test_zms_mount_fake_ate)
{
	struct zms_ate fake_ate;
	uint8_t data[64];
	uint32_t inline_data = 0;
	int err;
	ssize_t len;

	err = zms_mount(&fixture->fs);
	zassert_ok(err, "zms_mount failed: %d", err);

	/* Fill the data record with erased bytes, then embed a valid-looking ATE. */
	memset(data, fixture->fs.flash_parameters->erase_value, sizeof(data));
	memset(&fake_ate, 0, sizeof(fake_ate));
	fake_ate.cycle_cnt = fixture->fs.sector_cycle;
	fake_ate.len = 256;
	fake_ate.id = 0x01000100;
	fake_ate.offset = UINT32_MAX;
	fake_ate.crc8 = crc8_ccitt(0xff,
				  (uint8_t *)&fake_ate + SIZEOF_FIELD(struct zms_ate, crc8),
				  sizeof(fake_ate) - SIZEOF_FIELD(struct zms_ate, crc8));
	memcpy(data + sizeof(fake_ate), &fake_ate, sizeof(fake_ate));

	len = zms_write(&fixture->fs, TEST_DATA_ID, data, sizeof(data));
	zassert_equal(len, sizeof(data), "zms_write failed: %zd", len);

	/*
	 * The newer inline-data ATE is visited after the external-data ATE during
	 * the downward scan. It verifies that this inline ATE preserves the data
	 * boundary established by the external-data ATE.
	 */
	len = zms_write(&fixture->fs, TEST_DATA_ID + 1, &inline_data, sizeof(inline_data));
	zassert_equal(len, sizeof(inline_data), "zms_write of inline data failed: %zd", len);

	/* Simulate a reboot so recovery, rather than the live cursors, is used. */
	memset(&fixture->fs, 0, sizeof(fixture->fs));
	(void)setup();
	err = zms_mount(&fixture->fs);
	zassert_ok(err, "zms_mount after reboot failed: %d", err);

	zassert_equal(fixture->fs.data_wra, sizeof(data),
		      "data payload was mistaken for an ATE: data_wra=%llx",
		      fixture->fs.data_wra);
}

ZTEST_F(zms, test_zms_mount_invalid_external_data_ranges)
{
	struct zms_ate fake_ate;
	uint8_t data[64] = {0};
	uint64_t fake_addr;
	off_t fake_offset;
	ssize_t len;
	int err;

	err = zms_mount(&fixture->fs);
	zassert_ok(err, "zms_mount failed: %d", err);

	len = zms_write(&fixture->fs, TEST_DATA_ID, data, sizeof(data));
	zassert_equal(len, sizeof(data), "zms_write failed: %zd", len);

	/* Inject valid-looking ATEs into successive unwritten slots. Their data
	 * ranges respectively move backwards, extend outside the sector, and
	 * overlap the descending ATE area.
	 */
	fake_addr = fixture->fs.ate_wra;
	for (size_t i = 0; i < 3; i++) {
		memset(&fake_ate, 0, sizeof(fake_ate));
		fake_ate.id = TEST_DATA_ID + 1 + i;
		fake_ate.len = ZMS_DATA_IN_ATE_SIZE + 1;
		fake_ate.cycle_cnt = fixture->fs.sector_cycle;

		if (i == 0) {
			fake_ate.offset = 0;
		} else if (i == 1) {
			fake_ate.offset = fixture->fs.sector_size;
		} else {
			fake_ate.offset = SECTOR_OFFSET(fake_addr);
		}

		fake_ate.crc8 =
			crc8_ccitt(0xff, (uint8_t *)&fake_ate + SIZEOF_FIELD(struct zms_ate, crc8),
				   sizeof(fake_ate) - SIZEOF_FIELD(struct zms_ate, crc8));
		fake_offset = fixture->fs.offset +
			      (fixture->fs.sector_size * SECTOR_NUM(fake_addr)) +
			      SECTOR_OFFSET(fake_addr);
		err = flash_write(fixture->fs.flash_device, fake_offset, &fake_ate,
				  sizeof(fake_ate));
		zassert_ok(err, "flash_write of fake ATE %zu failed: %d", i, err);

		fake_addr -= fixture->fs.ate_size;
	}

	memset(&fixture->fs, 0, sizeof(fixture->fs));
	(void)setup();
	err = zms_mount(&fixture->fs);
	zassert_ok(err, "zms_mount after reboot failed: %d", err);
	zassert_equal(fixture->fs.data_wra, sizeof(data), "invalid ATE changed data_wra: %llx",
		      fixture->fs.data_wra);
}

/*
 * Garbage collection writes the first entry that it copies to the first ATE
 * of the new write sector. When no other entry with data follows it, this ATE
 * alone gives the data write address of the sector after a reboot. Verify
 * that recovery reads it, otherwise the next write lands on the data of the
 * entry.
 */
ZTEST_F(zms, test_zms_mount_first_ate_with_data)
{
	uint8_t data[32];
	uint8_t rd_buf[32];
	uint64_t data_wra;
	uint64_t ate_wra;
	ssize_t len;
	int err;

	err = zms_mount(&fixture->fs);
	zassert_ok(err, "zms_mount failed: %d", err);

	memset(data, 0xaa, sizeof(data));
	len = zms_write(&fixture->fs, TEST_DATA_ID, data, sizeof(data));
	zassert_equal(len, sizeof(data), "zms_write failed: %zd", len);

	/* The last sector change garbage collects the sector of the entry. It is
	 * the only entry to copy.
	 */
	for (uint32_t i = 0; i < fixture->fs.sector_count - 1; i++) {
		err = zms_sector_use_next(&fixture->fs);
		zassert_ok(err, "zms_sector_use_next failed: %d", err);
	}
	data_wra = fixture->fs.data_wra;
	ate_wra = fixture->fs.ate_wra;

	/* Simulate a reboot so recovery, rather than the live cursors, is used. */
	memset(&fixture->fs, 0, sizeof(fixture->fs));
	(void)setup();
	err = zms_mount(&fixture->fs);
	zassert_ok(err, "zms_mount after reboot failed: %d", err);
	zassert_equal(fixture->fs.data_wra, data_wra, "wrong data_wra after reboot: %llx",
		      fixture->fs.data_wra);
	zassert_equal(fixture->fs.ate_wra, ate_wra, "wrong ate_wra after reboot: %llx",
		      fixture->fs.ate_wra);

	memset(rd_buf, 0x55, sizeof(rd_buf));
	len = zms_write(&fixture->fs, TEST_DATA_ID + 1, rd_buf, sizeof(rd_buf));
	zassert_equal(len, sizeof(rd_buf), "zms_write after reboot failed: %zd", len);

	len = zms_read(&fixture->fs, TEST_DATA_ID, rd_buf, sizeof(rd_buf));
	zassert_equal(len, sizeof(rd_buf), "zms_read failed: %zd", len);
	zassert_mem_equal(rd_buf, data, sizeof(data), "data of the first ATE was overwritten");
}

#ifdef CONFIG_TEST_ZMS_SIMULATOR
static int flash_sim_write_calls_find(struct stats_hdr *hdr, void *arg, const char *name,
				      uint16_t off)
{
	if (!strcmp(name, "flash_write_calls")) {
		uint32_t **flash_write_stat = (uint32_t **)arg;
		*flash_write_stat = (uint32_t *)((uint8_t *)hdr + off);
	}

	return 0;
}

static int flash_sim_max_write_calls_find(struct stats_hdr *hdr, void *arg, const char *name,
					  uint16_t off)
{
	if (!strcmp(name, "max_write_calls")) {
		uint32_t **max_write_calls = (uint32_t **)arg;
		*max_write_calls = (uint32_t *)((uint8_t *)hdr + off);
	}

	return 0;
}

ZTEST_F(zms, test_zms_corrupted_write)
{
	int err;
	size_t len;
	char rd_buf[512];
	char wr_buf_1[512];
	char wr_buf_2[512];
	char pattern_1[] = {0xDE, 0xAD, 0xBE, 0xEF};
	char pattern_2[] = {0x03, 0xAA, 0x85, 0x6F};
	uint32_t *flash_write_stat;
	uint32_t *flash_max_write_calls;

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	/* Get the address of current write calls and the maximum number of writes and reinitialize
	 * the current number of write calls to 0.
	 */
	stats_walk(fixture->sim_thresholds, flash_sim_max_write_calls_find, &flash_max_write_calls);
	stats_walk(fixture->sim_stats, flash_sim_write_calls_find, &flash_write_stat);
	*flash_write_stat = 0;

	err = zms_read(&fixture->fs, TEST_DATA_ID, rd_buf, sizeof(rd_buf));
	zassert_true(err == -ENOENT, "zms_read unexpected failure: %d", err);

	BUILD_ASSERT((sizeof(wr_buf_1) % sizeof(pattern_1)) == 0);
	for (int i = 0; i < sizeof(wr_buf_1); i += sizeof(pattern_1)) {
		memcpy(wr_buf_1 + i, pattern_1, sizeof(pattern_1));
	}

	len = zms_write(&fixture->fs, TEST_DATA_ID, wr_buf_1, sizeof(wr_buf_1));
	zassert_true(len == sizeof(wr_buf_1), "zms_write failed: %d", len);

	len = zms_read(&fixture->fs, TEST_DATA_ID, rd_buf, sizeof(rd_buf));
	zassert_true(len == sizeof(rd_buf), "zms_read unexpected failure: %d", len);
	zassert_mem_equal(wr_buf_1, rd_buf, sizeof(rd_buf),
			  "RD buff should be equal to the first WR buff");

	BUILD_ASSERT((sizeof(wr_buf_2) % sizeof(pattern_2)) == 0);
	for (int i = 0; i < sizeof(wr_buf_2); i += sizeof(pattern_2)) {
		memcpy(wr_buf_2 + i, pattern_2, sizeof(pattern_2));
	}

	/* Set the maximum number of writes that the flash simulator can
	 * execute.
	 */
	*flash_max_write_calls = *flash_write_stat - 1;
	*flash_write_stat = 0;

	/* Flash simulator will lose part of the data at the end of this write.
	 * This should simulate power down during flash write. The written data
	 * are corrupted at this point and should be discarded by the ZMS.
	 */
	len = zms_write(&fixture->fs, TEST_DATA_ID, wr_buf_2, sizeof(wr_buf_2));
	zassert_true(len == sizeof(wr_buf_2), "zms_write failed: %d", len);

	/* Reinitialize the ZMS. */
	memset(&fixture->fs, 0, sizeof(fixture->fs));
	(void)setup();
	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	len = zms_read(&fixture->fs, TEST_DATA_ID, rd_buf, sizeof(rd_buf));
	zassert_true(len == sizeof(rd_buf), "zms_read unexpected failure: %d", len);
	zassert_true(memcmp(wr_buf_2, rd_buf, sizeof(rd_buf)) != 0,
		     "RD buff should not be equal to the second WR buff because of "
		     "corrupted write operation");
	zassert_mem_equal(wr_buf_1, rd_buf, sizeof(rd_buf),
			  "RD buff should be equal to the first WR buff because subsequent "
			  "write operation has failed");
}

static uint16_t get_max_writes_to_trigger_gc(struct zms_fs *fs, size_t data_size)
{
	const size_t aligned_size_headers = 3 * fs->ate_size;

	return (fs->sector_size - aligned_size_headers) / (data_size + fs->ate_size) + 1;
}

ZTEST_F(zms, test_zms_gc)
{
	int err;
	int len;
	uint8_t buf[32];
	uint8_t rd_buf[32];
	const uint8_t max_id = 10;
	uint16_t max_writes;

	fixture->fs.sector_count = 2;

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	/* Calculate the number of writes to fill a sector and trigger GC.
	 */
	max_writes = get_max_writes_to_trigger_gc(&fixture->fs, sizeof(buf));
	for (int i = 0; i < max_writes; i++) {
		uint8_t id = (i % max_id);
		uint8_t id_data = id + max_id * (i / max_id);

		memset(buf, id_data, sizeof(buf));

		len = zms_write(&fixture->fs, id, buf, sizeof(buf));
		zassert_true(len == sizeof(buf), "zms_write failed: %d", len);
	}

	for (int id = 0; id < max_id; id++) {
		len = zms_read(&fixture->fs, id, rd_buf, sizeof(buf));
		zassert_true(len == sizeof(rd_buf), "zms_read unexpected failure: %d", len);

		for (int i = 0; i < sizeof(rd_buf); i++) {
			rd_buf[i] = rd_buf[i] % max_id;
			buf[i] = id;
		}
		zassert_mem_equal(buf, rd_buf, sizeof(rd_buf),
				  "RD buff should be equal to the WR buff");
	}

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	for (int id = 0; id < max_id; id++) {
		len = zms_read(&fixture->fs, id, rd_buf, sizeof(buf));
		zassert_true(len == sizeof(rd_buf), "zms_read unexpected failure: %d", len);

		for (int i = 0; i < sizeof(rd_buf); i++) {
			rd_buf[i] = rd_buf[i] % max_id;
			buf[i] = id;
		}
		zassert_mem_equal(buf, rd_buf, sizeof(rd_buf),
				  "RD buff should be equal to the WR buff");
	}
}

ZTEST_F(zms, test_zms_cycle_count_input_validation)
{
	int err;
	uint32_t cycles;

	/* NULL fs / NULL out pointer must be rejected. */
	err = zms_get_num_cycles(NULL, &cycles);
	zassert_equal(err, -EINVAL, "expected -EINVAL for NULL fs, got %d", err);

	err = zms_get_num_cycles(&fixture->fs, NULL);
	zassert_equal(err, -EINVAL, "expected -EINVAL for NULL cycles, got %d", err);

	/* Unmounted filesystem must be rejected. */
	err = zms_get_num_cycles(&fixture->fs, &cycles);
	zassert_equal(err, -EACCES, "expected -EACCES on unmounted fs, got %d", err);

	err = zms_get_sector_num_cycles(&fixture->fs, 0, &cycles);
	zassert_equal(err, -EACCES, "expected -EACCES on unmounted fs, got %d", err);

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	/* NULL fs / NULL out pointer. */
	err = zms_get_sector_num_cycles(NULL, 0, &cycles);
	zassert_equal(err, -EINVAL, "expected -EINVAL for NULL fs, got %d", err);

	err = zms_get_sector_num_cycles(&fixture->fs, 0, NULL);
	zassert_equal(err, -EINVAL, "expected -EINVAL for NULL cycles, got %d", err);

	/* Sector index out of range. */
	err = zms_get_sector_num_cycles(&fixture->fs, fixture->fs.sector_count, &cycles);
	zassert_equal(err, -EINVAL, "expected -EINVAL for out-of-range sector, got %d", err);
}

ZTEST_F(zms, test_zms_cycle_count_increments)
{
	int err;
	uint32_t base_cycles;
	uint32_t num_cycles;
	uint32_t sector_cycles;
	const uint32_t advances = 9;

	fixture->fs.sector_count = 3;

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	err = zms_get_num_cycles(&fixture->fs, &base_cycles);
	zassert_true(err == 0, "zms_get_num_cycles failed: %d", err);

	/* Each call to zms_sector_use_next advances the active sector by one;
	 * after sector_count advances every sector has been recycled once and
	 * the maximum cycle count must have grown by exactly 1 (2 when the recycle overwrites
	 * the sector).
	 */
	for (uint32_t i = 0; i < advances; i++) {
		err = zms_sector_use_next(&fixture->fs);
		zassert_true(err == 0, "zms_sector_use_next failed at %u: %d", i, err);
	}

	err = zms_get_num_cycles(&fixture->fs, &num_cycles);
	zassert_true(err == 0, "zms_get_num_cycles failed: %d", err);
	zassert_equal(num_cycles,
		      base_cycles + (advances / fixture->fs.sector_count) *
					    cycles_per_recycle(&fixture->fs),
		      "num_cycles=%u expected=%u (base=%u)", num_cycles,
		      base_cycles + (advances / fixture->fs.sector_count) *
					    cycles_per_recycle(&fixture->fs),
		      base_cycles);

	/* Each individual sector must report a non-zero, in-range cycle count. */
	for (uint32_t s = 0; s < fixture->fs.sector_count; s++) {
		err = zms_get_sector_num_cycles(&fixture->fs, s, &sector_cycles);
		zassert_true(err == 0, "zms_get_sector_num_cycles(%u) failed: %d", s, err);
		zassert_true(sector_cycles <= num_cycles,
			     "sector %u cycles=%u exceeds max=%u", s, sector_cycles,
			     num_cycles);
	}
}

ZTEST_F(zms, test_zms_cycle_count_persistence)
{
	int err;
	uint32_t base_cycles;
	uint32_t num_cycles_before;
	uint32_t num_cycles_after_clear;
	uint32_t num_cycles_after_remount;
	const uint32_t advances = 6;

	fixture->fs.sector_count = 3;

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	err = zms_get_num_cycles(&fixture->fs, &base_cycles);
	zassert_true(err == 0, "zms_get_num_cycles failed: %d", err);

	for (uint32_t i = 0; i < advances; i++) {
		err = zms_sector_use_next(&fixture->fs);
		zassert_true(err == 0, "zms_sector_use_next failed at %u: %d", i, err);
	}

	err = zms_get_num_cycles(&fixture->fs, &num_cycles_before);
	zassert_true(err == 0, "zms_get_num_cycles failed: %d", err);
	zassert_true(num_cycles_before > base_cycles,
		     "cycle count did not advance: before=%u base=%u", num_cycles_before,
		     base_cycles);

	/* zms_clear must not roll the cycle counter back: the per-sector
	 * full_cycle_cnt is preserved (and bumped) by zms_wipe_partition.
	 */
	err = zms_clear(&fixture->fs);
	zassert_true(err == 0, "zms_clear failed: %d", err);

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount (after clear) call failure: %d", err);

	err = zms_get_num_cycles(&fixture->fs, &num_cycles_after_clear);
	zassert_true(err == 0, "zms_get_num_cycles failed: %d", err);
	zassert_true(num_cycles_after_clear >= num_cycles_before,
		     "cycle count regressed across zms_clear: before=%u after=%u",
		     num_cycles_before, num_cycles_after_clear);

	/* Re-mount and ensure the cycle count survives, exercising the
	 * full_cycle_cnt persistence path.
	 */
	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount (remount) call failure: %d", err);

	err = zms_get_num_cycles(&fixture->fs, &num_cycles_after_remount);
	zassert_true(err == 0, "zms_get_num_cycles failed: %d", err);
	zassert_equal(num_cycles_after_remount, num_cycles_after_clear,
		      "cycle count not persisted across remount: after_clear=%u after_remount=%u",
		      num_cycles_after_clear, num_cycles_after_remount);
}

static void write_content(uint32_t max_id, uint32_t begin, uint32_t end, struct zms_fs *fs)
{
	uint8_t buf[32];
	ssize_t len;

	for (int i = begin; i < end; i++) {
		uint8_t id = (i % max_id);
		uint8_t id_data = id + max_id * (i / max_id);

		memset(buf, id_data, sizeof(buf));

		len = zms_write(fs, id, buf, sizeof(buf));
		zassert_true(len == sizeof(buf), "zms_write failed: %d", len);
	}
}

static void check_content(uint32_t max_id, struct zms_fs *fs)
{
	uint8_t rd_buf[32];
	uint8_t buf[32];
	ssize_t len;

	for (int id = 0; id < max_id; id++) {
		len = zms_read(fs, id, rd_buf, sizeof(buf));
		zassert_true(len == sizeof(rd_buf), "zms_read unexpected failure: %d", len);

		for (int i = 0; i < ARRAY_SIZE(rd_buf); i++) {
			rd_buf[i] = rd_buf[i] % max_id;
			buf[i] = id;
		}
		zassert_mem_equal(buf, rd_buf, sizeof(rd_buf),
				  "RD buff should be equal to the WR buff");
	}
}

/**
 * Full round of GC over 3 sectors
 */
ZTEST_F(zms, test_zms_gc_3sectors)
{
	int err;
	const uint16_t max_id = 10;
	/* 41st write will trigger 1st GC. */
	const uint16_t max_writes = 41;
	/* 61st write will trigger 2nd GC. */
	const uint16_t max_writes_2 = 41 + 20;
	/* 81st write will trigger 3rd GC. */
	const uint16_t max_writes_3 = 41 + 20 + 20;
	/* 101st write will trigger 4th GC. */
	const uint16_t max_writes_4 = 41 + 20 + 20 + 20;

	if (fixture->fs.sector_size != 1024) {
		/* this test is designed for 1KB sectors */
		ztest_test_skip();
	}

	fixture->fs.sector_count = 3;

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);
	zassert_equal(fixture->fs.ate_wra >> ADDR_SECT_SHIFT, 0, "unexpected write sector");

	/* Trigger 1st GC */
	write_content(max_id, 0, max_writes, &fixture->fs);

	/* sector sequence: empty,closed, write */
	zassert_equal(fixture->fs.ate_wra >> ADDR_SECT_SHIFT, 2, "unexpected write sector");
	check_content(max_id, &fixture->fs);

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	zassert_equal(fixture->fs.ate_wra >> ADDR_SECT_SHIFT, 2, "unexpected write sector");
	check_content(max_id, &fixture->fs);

	/* Trigger 2nd GC */
	write_content(max_id, max_writes, max_writes_2, &fixture->fs);

	/* sector sequence: write, empty, closed */
	zassert_equal(fixture->fs.ate_wra >> ADDR_SECT_SHIFT, 0, "unexpected write sector");
	check_content(max_id, &fixture->fs);

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	zassert_equal(fixture->fs.ate_wra >> ADDR_SECT_SHIFT, 0, "unexpected write sector");
	check_content(max_id, &fixture->fs);

	/* Trigger 3rd GC */
	write_content(max_id, max_writes_2, max_writes_3, &fixture->fs);

	/* sector sequence: closed, write, empty */
	zassert_equal(fixture->fs.ate_wra >> ADDR_SECT_SHIFT, 1, "unexpected write sector");
	check_content(max_id, &fixture->fs);

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	zassert_equal(fixture->fs.ate_wra >> ADDR_SECT_SHIFT, 1, "unexpected write sector");
	check_content(max_id, &fixture->fs);

	/* Trigger 4th GC */
	write_content(max_id, max_writes_3, max_writes_4, &fixture->fs);

	/* sector sequence: empty,closed, write */
	zassert_equal(fixture->fs.ate_wra >> ADDR_SECT_SHIFT, 2, "unexpected write sector");
	check_content(max_id, &fixture->fs);

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	zassert_equal(fixture->fs.ate_wra >> ADDR_SECT_SHIFT, 2, "unexpected write sector");
	check_content(max_id, &fixture->fs);
}

static int flash_sim_max_len_find(struct stats_hdr *hdr, void *arg, const char *name, uint16_t off)
{
	if (!strcmp(name, "max_len")) {
		uint32_t **max_len = (uint32_t **)arg;
		*max_len = (uint32_t *)((uint8_t *)hdr + off);
	}

	return 0;
}

ZTEST_F(zms, test_zms_corrupted_sector_close_operation)
{
	int err;
	int len;
	uint8_t buf[32];
	uint32_t *flash_write_stat;
	uint32_t *flash_max_write_calls;
	uint32_t *flash_max_len;
	const uint16_t max_id = 10;
	uint16_t max_writes;

	/* Get the address of simulator parameters. */
	stats_walk(fixture->sim_thresholds, flash_sim_max_write_calls_find, &flash_max_write_calls);
	stats_walk(fixture->sim_thresholds, flash_sim_max_len_find, &flash_max_len);
	stats_walk(fixture->sim_stats, flash_sim_write_calls_find, &flash_write_stat);

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	/* Calculate the number of writes to fill a sector and trigger GC.
	 */
	max_writes = get_max_writes_to_trigger_gc(&fixture->fs, sizeof(buf));
	for (int i = 0; i < max_writes; i++) {
		uint8_t id = (i % max_id);
		uint8_t id_data = id + max_id * (i / max_id);

		memset(buf, id_data, sizeof(buf));

		if (i == max_writes - 1) {
			/* Reset stats. */
			*flash_write_stat = 0;

			/* Block write calls and simulate power down during
			 * sector closing operation, so only a part of a ZMS
			 * closing ate will be written.
			 */
			*flash_max_write_calls = 1;
			*flash_max_len = 4;
		}
		len = zms_write(&fixture->fs, id, buf, sizeof(buf));
		zassert_true(len == sizeof(buf), "zms_write failed: %d", len);
	}

	/* Make the flash simulator functional again. */
	*flash_max_write_calls = 0;
	*flash_max_len = 0;

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	check_content(max_id, &fixture->fs);

	/* Ensure that the ZMS is able to store new content. */
	execute_long_pattern_write(max_id, &fixture->fs);
}
#endif /* CONFIG_TEST_ZMS_SIMULATOR */

/**
 * @brief Test case when storage become full, so only deletion is possible.
 */
ZTEST_F(zms, test_zms_full_sector)
{
	int err;
	ssize_t len;
	uint32_t filling_id = 0;
	uint32_t data_read;

	fixture->fs.sector_count = 3;

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	while (1) {
		len = zms_write(&fixture->fs, filling_id, &filling_id, sizeof(filling_id));
		if (len == -ENOSPC) {
			break;
		}
		zassert_true(len == sizeof(filling_id), "zms_write failed: %d", len);
		filling_id++;
	}

	/* check whether can delete whatever from full storage */
	err = zms_delete(&fixture->fs, 1);
	zassert_true(err == 0, "zms_delete call failure: %d", err);

	/* the last sector is full now, test re-initialization */
	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	len = zms_write(&fixture->fs, filling_id, &filling_id, sizeof(filling_id));
	zassert_true(len == sizeof(filling_id), "zms_write failed: %d", len);

	/* coherence check on ZMS content */
	for (int i = 0; i <= filling_id; i++) {
		len = zms_read(&fixture->fs, i, &data_read, sizeof(data_read));
		if (i == 1) {
			zassert_true(len == -ENOENT, "zms_read shouldn't found the entry: %d", len);
		} else {
			zassert_true(len == sizeof(data_read),
				     "zms_read #%d failed: len is %zd instead of %zu", i, len,
				     sizeof(data_read));
			zassert_equal(data_read, i, "read unexpected data: %d instead of %d",
				      data_read, i);
		}
	}
}

ZTEST_F(zms, test_delete)
{
	int err;
	ssize_t len;
	uint32_t filling_id;
	uint32_t data_read;
	uint32_t ate_wra;
	uint32_t data_wra;

	fixture->fs.sector_count = 3;

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	for (filling_id = 0; filling_id < 10; filling_id++) {
		len = zms_write(&fixture->fs, filling_id, &filling_id, sizeof(filling_id));

		zassert_true(len == sizeof(filling_id), "zms_write failed: %d", len);

		if (filling_id != 0) {
			continue;
		}

		/* delete the first entry while it is the most recent one */
		err = zms_delete(&fixture->fs, filling_id);
		zassert_true(err == 0, "zms_delete call failure: %d", err);

		len = zms_read(&fixture->fs, filling_id, &data_read, sizeof(data_read));
		zassert_true(len == -ENOENT, "zms_read shouldn't found the entry: %d", len);
	}

	/* delete existing entry */
	err = zms_delete(&fixture->fs, 1);
	zassert_true(err == 0, "zms_delete call failure: %d", err);

	len = zms_read(&fixture->fs, 1, &data_read, sizeof(data_read));
	zassert_true(len == -ENOENT, "zms_read shouldn't found the entry: %d", len);

	ate_wra = fixture->fs.ate_wra;
	data_wra = fixture->fs.data_wra;

#ifdef CONFIG_ZMS_NO_DOUBLE_WRITE
	/* delete already deleted entry */
	err = zms_delete(&fixture->fs, 1);
	zassert_true(err == 0, "zms_delete call failure: %d", err);
	zassert_true(ate_wra == fixture->fs.ate_wra && data_wra == fixture->fs.data_wra,
		     "delete already deleted entry should not make"
		     " any footprint in the storage");

	/* delete nonexisting entry */
	err = zms_delete(&fixture->fs, filling_id);
	zassert_true(err == 0, "zms_delete call failure: %d", err);
	zassert_true(ate_wra == fixture->fs.ate_wra && data_wra == fixture->fs.data_wra,
		     "delete nonexistent entry should not make"
		     " any footprint in the storage");
#endif
}

#ifdef CONFIG_TEST_ZMS_SIMULATOR
/*
 * Test that garbage-collection can recover all ate's even when the last ate,
 * ie close_ate, is corrupt. In this test the close_ate is set to point to the
 * last ate at -5. A valid ate is however present at -6. Since the close_ate
 * has an invalid crc8, the offset should not be used and a recover of the
 * last ate should be done instead.
 */
ZTEST_F(zms, test_zms_gc_corrupt_close_ate)
{
	struct zms_ate ate;
	struct zms_ate close_ate;
	struct zms_ate empty_ate;
	uint32_t data;
	ssize_t len;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_FLASH_SIMULATOR_DOUBLE_WRITES);
	memset(&close_ate, 0xff, sizeof(struct zms_ate));
	close_ate.id = ZMS_HEAD_ID;
	close_ate.offset = fixture->fs.sector_size - sizeof(struct zms_ate) * 5;
	close_ate.len = 0;
	close_ate.cycle_cnt = 1;
	close_ate.crc8 = 0xff; /* Incorrect crc8 */

	memset(&empty_ate, 0, sizeof(struct zms_ate));
	empty_ate.id = ZMS_HEAD_ID;
	empty_ate.len = 0xffff;
	empty_ate.metadata = FIELD_PREP(ZMS_VERSION_MASK, ZMS_DEFAULT_VERSION) |
			     FIELD_PREP(ZMS_MAGIC_NUMBER_MASK, ZMS_MAGIC_NUMBER) |
			     FIELD_PREP(ZMS_ATE_FORMAT_MASK, ZMS_DEFAULT_ATE_FORMAT);
	empty_ate.cycle_cnt = 1;
	empty_ate.crc8 =
		crc8_ccitt(0xff, (uint8_t *)&empty_ate + SIZEOF_FIELD(struct zms_ate, crc8),
			   sizeof(struct zms_ate) - SIZEOF_FIELD(struct zms_ate, crc8));

	memset(&ate, 0, sizeof(struct zms_ate));
	ate.id = 0x1;
	ate.len = sizeof(data);
	ate.cycle_cnt = 1;
	data = 0xaa55aa55;
	memcpy(&ate.data, &data, sizeof(data));
	ate.crc8 = crc8_ccitt(0xff, (uint8_t *)&ate + SIZEOF_FIELD(struct zms_ate, crc8),
			      sizeof(struct zms_ate) - SIZEOF_FIELD(struct zms_ate, crc8));

	/* Ensure sectors are erased before injecting handcrafted ATEs.
	 * Flash simulator writes are one-way bit transitions and cannot set bits back to 1.
	 */
	fixture->fs.sector_count = 3;
	err = flash_erase(fixture->fs.flash_device, fixture->fs.offset,
			  fixture->fs.sector_count * fixture->fs.sector_size);
	zassert_true(err == 0, "flash_erase sector 1 failed: %d", err);

	/* Add empty ATE */
	err = flash_write(fixture->fs.flash_device,
			  fixture->fs.offset + fixture->fs.sector_size - sizeof(struct zms_ate),
			  &empty_ate, sizeof(empty_ate));
	zassert_true(err == 0, "flash_write failed: %d", err);

	/* Mark sector 0 as closed */
	err = flash_write(fixture->fs.flash_device,
			  fixture->fs.offset + fixture->fs.sector_size - 2 * sizeof(struct zms_ate),
			  &close_ate, sizeof(close_ate));
	zassert_true(err == 0, "flash_write failed: %d", err);

	/* Write valid ate at -6 */
	err = flash_write(fixture->fs.flash_device,
			  fixture->fs.offset + fixture->fs.sector_size - 6 * sizeof(struct zms_ate),
			  &ate, sizeof(ate));
	zassert_true(err == 0, "flash_write failed: %d", err);

	/* Mark sector 1 as closed */
	err = flash_write(fixture->fs.flash_device,
			  fixture->fs.offset + (2 * fixture->fs.sector_size) -
				  2 * sizeof(struct zms_ate),
			  &close_ate, sizeof(close_ate));
	zassert_true(err == 0, "flash_write failed: %d", err);

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	data = 0;
	len = zms_read(&fixture->fs, 1, &data, sizeof(data));
	zassert_true(len == sizeof(data), "zms_read should have read %d bytes", sizeof(data));
	zassert_true(data == 0xaa55aa55, "unexpected value %d", data);
}
#endif /* CONFIG_TEST_ZMS_SIMULATOR */

/*
 * Test that garbage-collection correctly handles corrupt ate's.
 */
ZTEST_F(zms, test_zms_gc_corrupt_ate)
{
	struct zms_ate corrupt_ate;
	struct zms_ate close_ate;
	int err;

	(void)memset(&close_ate, 0xff, sizeof(struct zms_ate));
	close_ate.id = ZMS_HEAD_ID;
	close_ate.offset = fixture->fs.sector_size / 2;
	close_ate.len = 0;
	close_ate.crc8 =
		crc8_ccitt(0xff, (uint8_t *)&close_ate + SIZEOF_FIELD(struct zms_ate, crc8),
			   sizeof(struct zms_ate) - SIZEOF_FIELD(struct zms_ate, crc8));

	(void)memset(&corrupt_ate, 0xff, sizeof(struct zms_ate));
	corrupt_ate.id = 0xdeadbeef;
	corrupt_ate.offset = 0;
	corrupt_ate.len = 20;
	corrupt_ate.crc8 = 0xff; /* Incorrect crc8 */

	/* Mark sector 0 as closed */
	err = flash_write(fixture->fs.flash_device,
			  fixture->fs.offset + fixture->fs.sector_size - 2 * sizeof(struct zms_ate),
			  &close_ate, sizeof(close_ate));
	zassert_true(err == 0, "flash_write failed: %d", err);

	/* Write a corrupt ate */
	err = flash_write(fixture->fs.flash_device,
			  fixture->fs.offset + (fixture->fs.sector_size / 2), &corrupt_ate,
			  sizeof(corrupt_ate));
	zassert_true(err == 0, "flash_write failed: %d", err);

	/* Mark sector 1 as closed */
	err = flash_write(fixture->fs.flash_device,
			  fixture->fs.offset + (2 * fixture->fs.sector_size) -
				  2 * sizeof(struct zms_ate),
			  &close_ate, sizeof(close_ate));
	zassert_true(err == 0, "flash_write failed: %d", err);

	fixture->fs.sector_count = 3;

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);
}

#ifdef CONFIG_ZMS_LOOKUP_CACHE
static size_t num_matching_cache_entries(uint64_t addr, bool compare_sector_only, struct zms_fs *fs)
{
	size_t num = 0;
	uint64_t mask = compare_sector_only ? ADDR_SECT_MASK : UINT64_MAX;
	size_t cache_size;

#if defined(CONFIG_ZMS_LOOKUP_CACHE_MANUAL)
	cache_size = fs->lookup_cache_size;
#else
	cache_size = TEST_ZMS_LOOKUP_CACHE_SIZE;
#endif

	for (size_t i = 0; i < cache_size; i++) {
		if ((fs->lookup_cache[i] & mask) == addr) {
			num++;
		}
	}

	return num;
}

static size_t num_occupied_cache_entries(struct zms_fs *fs)
{
#if defined(CONFIG_ZMS_LOOKUP_CACHE_MANUAL)
	return fs->lookup_cache_size -
	       num_matching_cache_entries(ZMS_LOOKUP_CACHE_NO_ADDR, false, fs);
#else
	return TEST_ZMS_LOOKUP_CACHE_SIZE -
	       num_matching_cache_entries(ZMS_LOOKUP_CACHE_NO_ADDR, false, fs);
#endif
}
#endif

#ifdef CONFIG_ZMS_LOOKUP_CACHE
static int setup_lookup_cache(struct zms_fs *fs)
{
#if defined(CONFIG_ZMS_LOOKUP_CACHE_MANUAL)
	static uint64_t cache_buffer[TEST_ZMS_LOOKUP_CACHE_SIZE];

	return zms_set_lookup_cache(fs, cache_buffer, ARRAY_SIZE(cache_buffer));
#else
	return 0;
#endif
}
#endif

/*
 * Test that manual lookup cache is properly initialized when a buffer is provided,
 * updated after writes, and rebuilt on zms_mount() when the store is non-empty.
 */
ZTEST_F(zms, test_zms_manual_cache)
{
#ifdef CONFIG_ZMS_LOOKUP_CACHE_MANUAL
	int err;
	size_t num;
	uint64_t ate_addr;
	uint8_t data = 0;
	static uint64_t cache_buffer[TEST_ZMS_LOOKUP_CACHE_SIZE];

	/* Test cache initialization when the store is empty */

	fixture->fs.sector_count = 3;

	err = zms_set_lookup_cache(&fixture->fs, cache_buffer, ARRAY_SIZE(cache_buffer));
	zassert_true(err == 0, "zms_set_lookup_cache call failure: %d", err);

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	num = num_occupied_cache_entries(&fixture->fs);
	zassert_equal(num, 0, "uninitialized cache");

	/* Test cache update after zms_write() */

	ate_addr = fixture->fs.ate_wra;
	err = zms_write(&fixture->fs, 1, &data, sizeof(data));
	zassert_equal(err, sizeof(data), "zms_write call failure: %d", err);

	num = num_occupied_cache_entries(&fixture->fs);
	zassert_equal(num, 1, "cache not updated after write");

	num = num_matching_cache_entries(ate_addr, false, &fixture->fs);
	zassert_equal(num, 1, "invalid cache entry after write");

	/* Test cache initialization when the store is non-empty */

	memset(fixture->fs.lookup_cache, 0xAA,
	       TEST_ZMS_LOOKUP_CACHE_SIZE * sizeof(uint64_t));
	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	num = num_occupied_cache_entries(&fixture->fs);
	zassert_equal(num, 1, "uninitialized cache after restart");

	num = num_matching_cache_entries(ate_addr, false, &fixture->fs);
	zassert_equal(num, 1, "invalid cache entry after restart");

	err = zms_set_lookup_cache(&fixture->fs, cache_buffer, ARRAY_SIZE(cache_buffer));
	zassert_equal(err, -EBUSY, "zms_set_lookup_cache should fail after mount: %d", err);
#else
	ztest_test_skip();
#endif
}

/*
 * Test that manual lookup cache is disabled when zms_set_lookup_cache() is not called.
 * The cache pointer should remain NULL and operations should still work correctly.
 */
ZTEST_F(zms, test_zms_manual_cache_disabled)
{
#ifdef CONFIG_ZMS_LOOKUP_CACHE_MANUAL
	int err;
	uint8_t data = 0;

	fixture->fs.sector_count = 3;
	fixture->fs.lookup_cache = NULL;
	fixture->fs.lookup_cache_size = 0;

	/* Do not call zms_set_lookup_cache() - cache should be disabled */

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	err = zms_write(&fixture->fs, 1, &data, sizeof(data));
	zassert_equal(err, sizeof(data), "zms_write call failure: %d", err);

	zassert_true(fixture->fs.lookup_cache == NULL, "cache should be disabled");
#else
	ztest_test_skip();
#endif
}

/*
 * Test that ZMS lookup cache is properly rebuilt on zms_mount(), or initialized
 * to ZMS_LOOKUP_CACHE_NO_ADDR if the store is empty.
 */
ZTEST_F(zms, test_zms_cache_init)
{
#ifdef CONFIG_ZMS_LOOKUP_CACHE
	int err;
	size_t num;
	uint64_t ate_addr;
	uint8_t data = 0;

	/* Test cache initialization when the store is empty */

	fixture->fs.sector_count = 3;
	err = setup_lookup_cache(&fixture->fs);
	zassert_true(err == 0, "setup_lookup_cache call failure: %d", err);
	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	num = num_occupied_cache_entries(&fixture->fs);
	zassert_equal(num, 0, "uninitialized cache");

	/* Test cache update after zms_write() */

	ate_addr = fixture->fs.ate_wra;
	err = zms_write(&fixture->fs, 1, &data, sizeof(data));
	zassert_equal(err, sizeof(data), "zms_write call failure: %d", err);

	num = num_occupied_cache_entries(&fixture->fs);
	zassert_equal(num, 1, "cache not updated after write");

	num = num_matching_cache_entries(ate_addr, false, &fixture->fs);
	zassert_equal(num, 1, "invalid cache entry after write");

	/* Test cache initialization when the store is non-empty */

	memset(fixture->fs.lookup_cache, 0xAA,
	       TEST_ZMS_LOOKUP_CACHE_SIZE * sizeof(uint64_t));
	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	num = num_occupied_cache_entries(&fixture->fs);
	zassert_equal(num, 1, "uninitialized cache after restart");

	num = num_matching_cache_entries(ate_addr, false, &fixture->fs);
	zassert_equal(num, 1, "invalid cache entry after restart");
#else
	ztest_test_skip();
#endif
}

/*
 * Test that even after writing more ZMS IDs than the number of ZMS lookup cache
 * entries they all can be read and deleted correctly.
 */
ZTEST_F(zms, test_zms_cache_collision)
{
#ifdef CONFIG_ZMS_LOOKUP_CACHE
	int err;
	uint16_t data;

	fixture->fs.sector_count = 4;
	err = setup_lookup_cache(&fixture->fs);
	zassert_true(err == 0, "setup_lookup_cache call failure: %d", err);
	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	for (int id = 0; id < TEST_ZMS_LOOKUP_CACHE_SIZE + 1; id++) {
		data = id;
		err = zms_write(&fixture->fs, id, &data, sizeof(data));
		zassert_equal(err, sizeof(data), "zms_write call failure: %d", err);
	}

	for (int id = 0; id < TEST_ZMS_LOOKUP_CACHE_SIZE + 1; id++) {
		err = zms_read(&fixture->fs, id, &data, sizeof(data));
		zassert_equal(err, sizeof(data), "zms_read call failure: %d", err);
		zassert_equal(data, id, "incorrect data read");
	}

	for (int id = 0; id < TEST_ZMS_LOOKUP_CACHE_SIZE + 1; id++) {
		err = zms_delete(&fixture->fs, id);
		zassert_equal(0, err, "zms_delete failed: %d", err);
	}

	for (int id = 0; id < TEST_ZMS_LOOKUP_CACHE_SIZE + 1; id++) {
		err = zms_read(&fixture->fs, id, &data, sizeof(data));
		zassert_equal(-ENOENT, err, "zms_delete failed: %d", err);
	}
#else
	ztest_test_skip();
#endif
}

/*
 * Test that ZMS lookup cache does not contain any address from gc-ed sector
 */
ZTEST_F(zms, test_zms_cache_gc)
{
#ifdef CONFIG_ZMS_LOOKUP_CACHE
	int err;
	size_t num;
	uint16_t data = 0;

	fixture->fs.sector_count = 3;
	err = setup_lookup_cache(&fixture->fs);
	zassert_true(err == 0, "setup_lookup_cache call failure: %d", err);
	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	/* Fill the first sector with writes of ID 1 */

	while (fixture->fs.data_wra + sizeof(data) + sizeof(struct zms_ate) <=
	       fixture->fs.ate_wra) {
		++data;
		err = zms_write(&fixture->fs, 1, &data, sizeof(data));
		zassert_equal(err, sizeof(data), "zms_write call failure: %d", err);
	}

	/* Verify that cache contains a single entry for sector 0 */

	num = num_matching_cache_entries(0ULL << ADDR_SECT_SHIFT, true, &fixture->fs);
	zassert_equal(num, 1, "invalid cache content after filling sector 0");

	/* Fill the second sector with writes of ID 2 */

	while ((fixture->fs.ate_wra >> ADDR_SECT_SHIFT) != 2) {
		++data;
		err = zms_write(&fixture->fs, 2, &data, sizeof(data));
		zassert_equal(err, sizeof(data), "zms_write call failure: %d", err);
	}

	/*
	 * At this point sector 0 should have been gc-ed. Verify that action is
	 * reflected by the cache content.
	 */

	num = num_matching_cache_entries(0ULL << ADDR_SECT_SHIFT, true, &fixture->fs);
	zassert_equal(num, 0, "not invalidated cache entries after gc");

	num = num_matching_cache_entries(2ULL << ADDR_SECT_SHIFT, true, &fixture->fs);
	zassert_equal(num, 2, "invalid cache content after gc");
#else
	ztest_test_skip();
#endif
}

/*
 * Test ZMS lookup cache hash quality.
 */
ZTEST_F(zms, test_zms_cache_hash_quality)
{
#ifdef CONFIG_ZMS_LOOKUP_CACHE
	const size_t MIN_CACHE_OCCUPANCY = TEST_ZMS_LOOKUP_CACHE_SIZE * 6 / 10;
	int err;
	size_t num;
	uint32_t id;
	uint16_t data;

	err = setup_lookup_cache(&fixture->fs);
	zassert_true(err == 0, "setup_lookup_cache call failure: %d", err);
	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	/* Write ZMS IDs from 0 to TEST_ZMS_LOOKUP_CACHE_SIZE - 1 */

	for (int i = 0; i < TEST_ZMS_LOOKUP_CACHE_SIZE; i++) {
		id = i;
		data = 0;

		err = zms_write(&fixture->fs, id, &data, sizeof(data));
		zassert_equal(err, sizeof(data), "zms_write call failure: %d", err);
	}

	/* Verify that at least 60% cache entries are occupied */

	num = num_occupied_cache_entries(&fixture->fs);
	TC_PRINT("Cache occupancy: %u\n", (unsigned int)num);
	zassert_between_inclusive(num, MIN_CACHE_OCCUPANCY, TEST_ZMS_LOOKUP_CACHE_SIZE,
				  "too low cache occupancy - poor hash quality");

	err = zms_clear(&fixture->fs);
	zassert_true(err == 0, "zms_clear call failure: %d", err);

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	/* Write TEST_ZMS_LOOKUP_CACHE_SIZE ZMS IDs that form the following series: 0, 4, 8... */

	for (int i = 0; i < TEST_ZMS_LOOKUP_CACHE_SIZE; i++) {
		id = i * 4;
		data = 0;

		err = zms_write(&fixture->fs, id, &data, sizeof(data));
		zassert_equal(err, sizeof(data), "zms_write call failure: %d", err);
	}

	/* Verify that at least 60% cache entries are occupied */

	num = num_occupied_cache_entries(&fixture->fs);
	TC_PRINT("Cache occupancy: %u\n", (unsigned int)num);
	zassert_between_inclusive(num, MIN_CACHE_OCCUPANCY, TEST_ZMS_LOOKUP_CACHE_SIZE,
				  "too low cache occupancy - poor hash quality");
#else
	ztest_test_skip();
#endif
}

ZTEST_F(zms, test_zms_input_validation)
{
	int err;

	err = zms_mount(NULL);
	zassert_true(err == -EINVAL, "zms_mount call with NULL fs failure: %d", err);

	err = zms_clear(NULL);
	zassert_true(err == -EINVAL, "zms_clear call with NULL fs failure: %d", err);
	err = zms_clear(&fixture->fs);
	zassert_true(err == -EACCES, "zms_clear call before mount fs failure: %d", err);

	err = zms_calc_free_space(NULL);
	zassert_true(err == -EINVAL, "zms_calc_free_space call with NULL fs failure: %d", err);
	err = zms_calc_free_space(&fixture->fs);
	zassert_true(err == -EACCES, "zms_calc_free_space call before mount fs failure: %d", err);

	err = zms_active_sector_free_space(NULL);
	zassert_true(err == -EINVAL, "zms_active_sector_free_space call with NULL fs failure: %d",
		     err);
	err = zms_active_sector_free_space(&fixture->fs);
	zassert_true(err == -EACCES, "zms_calc_free_space call before mount fs failure: %d", err);

	err = zms_sector_use_next(NULL);
	zassert_true(err == -EINVAL, "zms_sector_use_next call with NULL fs failure: %d", err);
	err = zms_sector_use_next(&fixture->fs);
	zassert_true(err == -EACCES, "zms_sector_use_next call before mount fs failure: %d", err);

	/* Read */
	err = zms_read(NULL, 0, NULL, 0);
	zassert_true(err == -EINVAL, "zms_read call with NULL fs failure: %d", err);
	err = zms_read(&fixture->fs, 0, NULL, 0);
	zassert_true(err == -EACCES, "zms_read call before mount fs failure: %d", err);

	/* zms_read() and zms_get_data_length() are currently wrappers around zms_read_hist() but
	 * add test here in case that is ever changed. Same is true for zms_delete() and zms_write()
	 */
	err = zms_read_hist(NULL, 0, NULL, 0, 0);
	zassert_true(err == -EINVAL, "zms_read_hist call with NULL fs failure: %d", err);
	err = zms_read_hist(&fixture->fs, 0, NULL, 0, 0);
	zassert_true(err == -EACCES, "zms_read_hist call before mount fs failure: %d", err);
	err = zms_get_data_length(NULL, 0);
	zassert_true(err == -EINVAL, "zms_get_data_length call with NULL fs failure: %d", err);
	err = zms_get_data_length(&fixture->fs, 0);
	zassert_true(err == -EACCES, "zms_get_data_length call before mount fs failure: %d", err);

	/* Write */
	err = zms_write(NULL, 0, NULL, 0);
	zassert_true(err == -EINVAL, "zms_write call with NULL fs failure: %d", err);
	err = zms_write(&fixture->fs, 0, NULL, 0);
	zassert_true(err == -EACCES, "zms_write call before mount fs failure: %d", err);

	/* Delete */
	err = zms_delete(NULL, 0);
	zassert_true(err == -EINVAL, "zms_delete call with NULL fs failure: %d", err);
	err = zms_delete(&fixture->fs, 0);
	zassert_true(err == -EACCES, "zms_delete call before mount fs failure: %d", err);
}

/*
 * Test 64 bit ZMS ID support.
 */
ZTEST_F(zms, test_zms_id_64bit)
{
	int err;
	ssize_t len;
	uint64_t data_wra;
	uint64_t filling_id_1 = 0xdeadbeefULL;
	uint64_t filling_id_2 = 0xdefacedbULL;
	uint64_t data_1;
	uint32_t data_2;

	Z_TEST_SKIP_IFNDEF(CONFIG_ZMS_ID_64BIT);

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	/* Fill the first sector with writes of different IDs */

	while (fixture->fs.data_wra + sizeof(data_1) + sizeof(struct zms_ate) <=
	       fixture->fs.ate_wra) {
		data_1 = filling_id_1;
		len = zms_write(&fixture->fs, (zms_id_t)filling_id_1, &data_1, sizeof(data_1));
		zassert_true(len == sizeof(data_1), "zms_write failed: %d", len);

		/* Choose the next ID so that its lower 32 bits stay invariant.
		 * The purpose is to test that ZMS doesn't mistakenly cast the
		 * 64 bit ID to a 32 bit one somewhere.
		 */
		filling_id_1 += BIT64(32);
	}

	/* Fill the second sector similarly, except with small data in ATE */

	err = zms_sector_use_next(&fixture->fs);
	zassert_true(err == 0, "zms_sector_use_next call failure: %d", err);

	data_wra = fixture->fs.data_wra;
	while (data_wra + sizeof(data_2) + sizeof(struct zms_ate) <= fixture->fs.ate_wra) {
		/* Again, the lower 32 bits are invariant, so use the upper bits
		 * to get unique data contents.
		 */
		data_2 = (uint32_t)(filling_id_2 >> 32);
		len = zms_write(&fixture->fs, (zms_id_t)filling_id_2, &data_2, sizeof(data_2));
		zassert_true(len == sizeof(data_2), "zms_write failed: %d", len);

		/* Expect no data to be stored outside of the ATE */
		zassert_equal(data_wra, fixture->fs.data_wra, "data_wra should not have changed");

		filling_id_2 += BIT64(32);
	}

	/* Read back the written entries and check that they're all unique */

	for (uint64_t id = 0xdeadbeefULL; id < filling_id_1; id += BIT64(32)) {
		len = zms_read_hist(&fixture->fs, (zms_id_t)id, &data_1, sizeof(data_1), 0);
		zassert_true(len == sizeof(data_1), "zms_read_hist unexpected failure: %d", len);
		zassert_equal(id, data_1, "read unexpected data for id %llx: %llx", id, data_1);

		len = zms_read_hist(&fixture->fs, (zms_id_t)id, &data_1, sizeof(data_1), 1);
		zassert_true(len == -ENOENT, "zms_read_hist unexpected failure: %d", len);
	}

	for (uint64_t id = 0xdefacedbULL; id < filling_id_2; id += BIT64(32)) {
		len = zms_read_hist(&fixture->fs, (zms_id_t)id, &data_2, sizeof(data_2), 0);
		zassert_true(len == sizeof(data_2), "zms_read_hist unexpected failure: %d", len);
		zassert_equal((uint32_t)(id >> 32), data_2, "read unexpected data for id %llx: %x",
			      id, data_2);

		len = zms_read_hist(&fixture->fs, (zms_id_t)id, &data_2, sizeof(data_2), 1);
		zassert_true(len == -ENOENT, "zms_read_hist unexpected failure: %d", len);
	}
}

/*
 * Test zms_active_sector_free_space() and zms_calc_free_space().
 */
ZTEST_F(zms, test_zms_free_space)
{
	const uint32_t delete_check_interval = 16;
	size_t free_space_sector;
	size_t free_space_total;
	size_t write_len;
	ssize_t len;
	ssize_t fs_sector;
	ssize_t fs_total;
	zms_id_t id;
	int err;
	size_t ate_size;
	size_t write_block_size;
	size_t max_space_in_sector;
	char *write_buf;
	bool do_check_delete;

	fixture->fs.sector_count = 2;

	/* Too slow on large sectors. */
	if (fixture->fs.sector_size > ZMS_MAX_SECTOR_SIZE_FOR_FREE_SPACE_TEST) {
		ztest_test_skip();
	}

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	/* Use runtime ate_size (aligned to write_block_size) instead of
	 * compile-time sizeof(struct zms_ate), which may differ due to
	 * flash write alignment.
	 */
	ate_size = fixture->fs.ate_size;
	write_block_size = fixture->fs.flash_parameters->write_block_size;
	max_space_in_sector = fixture->fs.sector_size - ate_size * ZMS_MIN_ATE_NUM;
	write_buf = k_malloc(max_space_in_sector + 1);

	zassert_not_null(write_buf, "failed to allocate write buffer");

	/* Set and verify the initial values of free_space_sector and free_space_total */

	free_space_sector = max_space_in_sector;
	zassert_equal(free_space_sector, zms_active_sector_free_space(&fixture->fs),
		      "unexpected free space in empty sector");
	free_space_total = max_space_in_sector;
	zassert_equal(free_space_total, zms_calc_free_space(&fixture->fs),
		      "unexpected free space in empty filesystem");

	id = 0;

	len = zms_write(&fixture->fs, id, write_buf, max_space_in_sector + 1);
	zassert_true(len == -EINVAL, "zms_write unexpected failure: %d", len);

	do {
		/* fill the filesystem with a single entry */
		write_len = free_space_total;
		len = zms_write(&fixture->fs, id, write_buf, write_len);
		zassert_true(len == write_len, "zms_write failed: %d", len);
		zassert_equal(0, zms_active_sector_free_space(&fixture->fs),
			      "expected sector to appear full");
		zassert_equal(0, zms_calc_free_space(&fixture->fs),
			      "expected filesystem to appear full");

		/* no space in filesystem -> next write must fail */
		len = zms_write(&fixture->fs, id + 1, write_buf, 1);
		zassert_true(len == -ENOSPC, "zms_write unexpected failure: %d", len);

		/* drop the filler entry; expect delete ATE to fit in the active sector */
		err = zms_delete(&fixture->fs, id);
		zassert_true(err == 0, "zms_delete call failure: %d", err);
		zassert_equal(0, zms_active_sector_free_space(&fixture->fs),
			      "expected sector to appear full");
		zassert_equal(free_space_total, zms_calc_free_space(&fixture->fs),
			      "unexpected total free space");

		/* Check cases where the active sector is filled in such a way
		 * that there is only room for one ATE, and there is more space
		 * for data to be stored within that ATE, than outside of it.
		 * The calculated free space shall be ZMS_DATA_IN_ATE_SIZE.
		 */
		write_len -= ate_size;
		while (write_len > ZMS_DATA_IN_ATE_SIZE) {
			len = zms_write(&fixture->fs, id, write_buf, write_len);
			zassert_true(len == write_len, "zms_write failed: %d", len);
			fs_sector = zms_active_sector_free_space(&fixture->fs);
			fs_total = zms_calc_free_space(&fixture->fs);

			zassert_true(fs_sector >= ZMS_DATA_IN_ATE_SIZE &&
					     fs_sector < ZMS_DATA_IN_ATE_SIZE + write_block_size,
				     "unexpected free space in active sector: %zd", fs_sector);
			zassert_true(fs_total >= ZMS_DATA_IN_ATE_SIZE &&
					     fs_total < ZMS_DATA_IN_ATE_SIZE + write_block_size,
				     "unexpected total free space: %zd", fs_total);

			/* no space for data outside of ATE -> next write must fail */
			len = zms_write(&fixture->fs, id + 1, write_buf, ZMS_DATA_IN_ATE_SIZE + 1);
			zassert_true(len == -ENOSPC, "zms_write unexpected failure: %d", len);

			/* add ATE with data inside it */
			len = zms_write(&fixture->fs, id + 1, write_buf, ZMS_DATA_IN_ATE_SIZE);
			zassert_true(len == ZMS_DATA_IN_ATE_SIZE, "zms_write failed: %d", len);
			zassert_equal(0, zms_active_sector_free_space(&fixture->fs),
				      "expected sector to appear full");
			zassert_equal(0, zms_calc_free_space(&fixture->fs),
				      "expected filesystem to appear full");

			/* cleanup; expect delete ATE to fit in the active sector */
			err = zms_delete(&fixture->fs, id + 1);
			zassert_true(err == 0, "zms_delete call failure: %d", err);
			zassert_equal(0, zms_active_sector_free_space(&fixture->fs),
				      "expected sector to appear full");
			fs_total = zms_calc_free_space(&fixture->fs);
			zassert_true(fs_total >= ZMS_DATA_IN_ATE_SIZE &&
					     fs_total < ZMS_DATA_IN_ATE_SIZE + write_block_size,
				     "unexpected total free space: %zd", fs_total);

			err = zms_delete(&fixture->fs, id);
			zassert_true(err == 0, "zms_delete call failure: %d", err);
			zassert_equal(0, zms_active_sector_free_space(&fixture->fs),
				      "expected sector to appear full");
			zassert_equal(free_space_total, zms_calc_free_space(&fixture->fs),
				      "unexpected total free space");

			write_len -= write_block_size;

			if (write_len < (free_space_total - ate_size - ZMS_DATA_IN_ATE_SIZE)) {
				break;
			}
		}

		/* add small data ATE with unique ID; accumulate until the loop ends */
		len = zms_write(&fixture->fs, id, write_buf, 1);
		zassert_true(len == 1, "zms_write failed: %d", len);
		id++;

		free_space_sector -= ate_size;
		zassert_equal(free_space_sector, zms_active_sector_free_space(&fixture->fs),
			      "unexpected free space in active sector");
		free_space_total = free_space_sector;
		zassert_equal(free_space_total, zms_calc_free_space(&fixture->fs),
			      "unexpected total free space");

		/*
		 * Without this inner loop, the outer loop would trigger GC on
		 * every iteration by filling and then deleting a full-sector
		 * entry, resulting in O(N^2) flash I/O (N = sector_size /
		 * ate_size). On hardware with 8KiB sectors this caused a
		 * 20-minute test run.
		 *
		 * Instead, skip straight to writing small ATEs until only
		 * 4 * ate_size of free space remains, letting the outer loop
		 * handle the final iterations normally.
		 */
		while (free_space_total > 4 * ate_size) {
			len = zms_write(&fixture->fs, id, write_buf, 1);
			zassert_true(len == 1, "fast-fwd zms_write failed: %d", len);
			id++;
			free_space_sector -= ate_size;
			free_space_total -= ate_size;
		}
	} while (free_space_total > 0);

	/* Filesystem is filled with small data ATEs, now delete them all */

	for (zms_id_t delete_id = 0; delete_id < id; delete_id++) {
		/*
		 * zms_calc_free_space() is O(N) and called N times, causing O(N^2)
		 * flash reads. To save time, we only check the first 4, last 4,
		 * and every 16th(delete_check_interval) entry, skipping the check for the rest.
		 */
		do_check_delete = (delete_id < 4) || (delete_id >= id - 4) ||
				  (delete_id % delete_check_interval == 0);

		err = zms_delete(&fixture->fs, delete_id);
		zassert_true(err == 0, "zms_delete call failure: %d", err);

		free_space_total += ate_size;

		if (do_check_delete) {
			zassert_equal(free_space_total, zms_calc_free_space(&fixture->fs),
				      "unexpected total free space");
		}

		if (free_space_sector == 0) {
			free_space_sector = free_space_total;
			if (do_check_delete) {
				zassert_equal(0, zms_active_sector_free_space(&fixture->fs),
					      "unexpected free space in active sector");
			}
		} else {
			free_space_sector -= ate_size;
			if (do_check_delete) {
				zassert_equal(free_space_sector,
					      zms_active_sector_free_space(&fixture->fs),
					      "unexpected free space in active sector");
			}
		}
	}

	zassert_equal(free_space_total, max_space_in_sector, "expected file system to be empty");

	/* Trigger garbage-collection */

	err = zms_sector_use_next(&fixture->fs);
	zassert_true(err == 0, "zms_sector_use_next call failure: %d", err);

	free_space_sector = max_space_in_sector;
	zassert_equal(free_space_sector, zms_active_sector_free_space(&fixture->fs),
		      "unexpected free space in empty sector");
	zassert_equal(free_space_total, zms_calc_free_space(&fixture->fs),
		      "total free space should not have changed");

	/* Finally, fill the active sector with redundant entries */

	write_len = 64;
	len = zms_write(&fixture->fs, id, write_buf, write_len);
	zassert_true(len == write_len, "zms_write failed: %d", len);

	free_space_sector -= (write_len + ate_size);
	zassert_equal(free_space_sector, zms_active_sector_free_space(&fixture->fs),
		      "unexpected free space in active sector");
	free_space_total -= (write_len + ate_size);
	zassert_equal(free_space_total, zms_calc_free_space(&fixture->fs),
		      "unexpected total free space");

#ifndef CONFIG_ZMS_NO_DOUBLE_WRITE
	while (free_space_sector >= (write_len + ate_size)) {
		len = zms_write(&fixture->fs, id, write_buf, write_len);
		zassert_true(len == write_len, "zms_write failed: %d", len);

		free_space_sector -= (write_len + ate_size);
		zassert_equal(free_space_sector, zms_active_sector_free_space(&fixture->fs),
			      "unexpected free space in active sector");
		zassert_equal(free_space_total, zms_calc_free_space(&fixture->fs),
			      "total free space should not have changed");
	}
#else
	/* With no double write, the above loop would never terminate */
	len = zms_write(&fixture->fs, id, write_buf, write_len);
	zassert_true(len == 0, "zms_write failed: %d", len);

	zassert_equal(free_space_sector, zms_active_sector_free_space(&fixture->fs),
		      "active sector free space should not have changed");
	zassert_equal(free_space_total, zms_calc_free_space(&fixture->fs),
		      "total free space should not have changed");
#endif

	k_free(write_buf);
}

/*
 * Test zms_calc_free_space() with more than 2 sectors.
 * This is to exercise its handling of closed sectors.
 */
ZTEST_F(zms, test_zms_free_space_5sectors)
{
	size_t free_space_total;
	int err;
	size_t ate_size;
	size_t write_block_size;
	size_t max_space_in_sector;
	char *write_buf;

	fixture->fs.sector_count = 5;

	/* Same reason as in test_zms_free_space. */
	if (fixture->fs.sector_size > ZMS_MAX_SECTOR_SIZE_FOR_FREE_SPACE_TEST) {
		ztest_test_skip();
	}

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	ate_size = fixture->fs.ate_size;
	write_block_size = fixture->fs.flash_parameters->write_block_size;
	max_space_in_sector = fixture->fs.sector_size - ate_size * ZMS_MIN_ATE_NUM;
	write_buf = k_malloc(max_space_in_sector);

	zassert_not_null(write_buf, "failed to allocate write buffer");

	free_space_total = max_space_in_sector * (fixture->fs.sector_count - 1);
	zassert_equal(free_space_total, zms_calc_free_space(&fixture->fs),
		      "unexpected free space in empty filesystem");

	/* Sector 1: add 3 new ATEs */

	zms_write(&fixture->fs, 0, write_buf, 100);
	zms_write(&fixture->fs, 1, write_buf, 200);
	zms_write(&fixture->fs, 2, write_buf, 300);

	free_space_total -= (ROUND_UP(100, write_block_size) + ROUND_UP(200, write_block_size) +
			     ROUND_UP(300, write_block_size) + 3 * ate_size);
	zassert_equal(free_space_total, zms_calc_free_space(&fixture->fs),
		      "unexpected total free space");

	err = zms_sector_use_next(&fixture->fs);
	zassert_true(err == 0, "zms_sector_use_next call failure: %d", err);
	zassert_equal(free_space_total, zms_calc_free_space(&fixture->fs),
		      "total free space should not have changed");

	/* Sector 2: add 1 new ATE and update 1 existing ATE */

	zms_write(&fixture->fs, 3, write_buf, 100);
	zms_write(&fixture->fs, 1, write_buf, 800);

	free_space_total -=
		(ROUND_UP(100, write_block_size) +
		 (ROUND_UP(800, write_block_size) - ROUND_UP(200, write_block_size)) + ate_size);
	zassert_equal(free_space_total, zms_calc_free_space(&fixture->fs),
		      "unexpected total free space");

	err = zms_sector_use_next(&fixture->fs);
	zassert_true(err == 0, "zms_sector_use_next call failure: %d", err);
	zassert_equal(free_space_total, zms_calc_free_space(&fixture->fs),
		      "total free space should not have changed");

	/* Sector 3: add 2 new ATEs */

	zms_write(&fixture->fs, 4, write_buf, max_space_in_sector - ate_size);
	zms_write(&fixture->fs, 5, write_buf, ZMS_DATA_IN_ATE_SIZE);

	free_space_total -= (ROUND_UP(max_space_in_sector - ate_size, write_block_size) + ate_size);
	zassert_equal(free_space_total, zms_calc_free_space(&fixture->fs),
		      "unexpected total free space");

	err = zms_sector_use_next(&fixture->fs);
	zassert_true(err == 0, "zms_sector_use_next call failure: %d", err);
	zassert_equal(free_space_total, zms_calc_free_space(&fixture->fs),
		      "total free space should not have changed");

	/* Sector 4: update 1 existing ATE */

	zms_write(&fixture->fs, 4, write_buf, max_space_in_sector);

	free_space_total -= (ROUND_UP(max_space_in_sector, write_block_size) -
			     ROUND_UP(max_space_in_sector - ate_size, write_block_size));
	zassert_equal(free_space_total, zms_calc_free_space(&fixture->fs),
		      "unexpected total free space");

	err = zms_sector_use_next(&fixture->fs);
	zassert_true(err == 0, "zms_sector_use_next call failure: %d", err);
	zassert_equal(free_space_total, zms_calc_free_space(&fixture->fs),
		      "total free space should not have changed");

	/* GC all sectors and verify relation with zms_active_sector_free_space() */

	free_space_total = 0;
	for (int i = 0; i < fixture->fs.sector_count - 1; i++) {
		free_space_total += zms_active_sector_free_space(&fixture->fs);

		err = zms_sector_use_next(&fixture->fs);
		zassert_true(err == 0, "zms_sector_use_next call failure: %d", err);
	}
	zassert_equal(free_space_total, zms_calc_free_space(&fixture->fs),
		      "total free space did not match sum of gc'd sectors");

	k_free(write_buf);
}

/*
 * Test mounting recovery using zms_mount_force().
 * Verifies that corrupted ZMS partition triggers mount failure when using zms_mount(),
 * but auto-recovery when using zms_mount_force().
 */
ZTEST_F(zms, test_zms_mount_force)
{
	int err;
	struct zms_ate close_ate;
	struct zms_ate empty_ate;
	uint32_t test_data = 0xDEADBEEFU;
	ssize_t len;

	/* Construct valid ZMS ATEs with UNSUPPORTED VERSION (version=2).
	 * This will cause zms_init to detect ZMS magic but fail with -EPROTONOSUPPORT.
	 */

	/* Create close_ate with version=2, magic=0x42, format=0 */
	memset(&close_ate, 0, sizeof(close_ate));
	close_ate.id = ZMS_HEAD_ID;
	close_ate.len = 0;
	close_ate.cycle_cnt = 1;
	close_ate.offset = 2 * sizeof(struct zms_ate); /* Points to close ATE location */
	close_ate.metadata = FIELD_PREP(ZMS_VERSION_MASK, 2) |  /* Unsupported version */
			     FIELD_PREP(ZMS_MAGIC_NUMBER_MASK, ZMS_MAGIC_NUMBER) |
			     FIELD_PREP(ZMS_ATE_FORMAT_MASK, ZMS_DEFAULT_ATE_FORMAT);
	close_ate.crc8 = crc8_ccitt(0xff,
				    (uint8_t *)&close_ate + SIZEOF_FIELD(struct zms_ate, crc8),
				    sizeof(struct zms_ate) - SIZEOF_FIELD(struct zms_ate, crc8));

	/* Create empty_ate with version=2 */
	memset(&empty_ate, 0, sizeof(empty_ate));
	empty_ate.id = ZMS_HEAD_ID;
	empty_ate.len = 0xffff;  /* Empty ATE marker */
	empty_ate.cycle_cnt = 1;
	empty_ate.metadata = FIELD_PREP(ZMS_VERSION_MASK, 2) |  /* Unsupported version */
			     FIELD_PREP(ZMS_MAGIC_NUMBER_MASK, ZMS_MAGIC_NUMBER) |
			     FIELD_PREP(ZMS_ATE_FORMAT_MASK, ZMS_DEFAULT_ATE_FORMAT);
	empty_ate.crc8 = crc8_ccitt(0xff,
				    (uint8_t *)&empty_ate + SIZEOF_FIELD(struct zms_ate, crc8),
				    sizeof(struct zms_ate) - SIZEOF_FIELD(struct zms_ate, crc8));

	/* Erase sector 0 before writing corrupted ATEs */
	err = flash_erase(fixture->fs.flash_device, fixture->fs.offset, fixture->fs.sector_size);
	zassert_true(err == 0, "flash_erase failed: %d", err);

	/* Write corrupted ATEs to sector 0 */
	err = flash_write(fixture->fs.flash_device,
			  fixture->fs.offset + fixture->fs.sector_size - sizeof(struct zms_ate),
			  &empty_ate, sizeof(empty_ate));
	zassert_true(err == 0, "flash_write empty_ate failed: %d", err);

	err = flash_write(fixture->fs.flash_device,
			  fixture->fs.offset + fixture->fs.sector_size - 2 * sizeof(struct zms_ate),
			  &close_ate, sizeof(close_ate));
	zassert_true(err == 0, "flash_write close_ate failed: %d", err);

	/* Test 1: Mount using zms_mount() - should FAIL with -EPROTONOSUPPORT */
	err = zms_mount(&fixture->fs);
	zassert_equal(err, -EPROTONOSUPPORT,
		      "zms_mount should fail with -EPROTONOSUPPORT, got: %d", err);

	/* Test 2: Mount with zms_mount_force - should SUCCEED (auto-wipe and recover) */
	err = zms_mount_force(&fixture->fs);
	zassert_true(err == 0, "zms_mount_force should succeed: %d", err);

	/* Verify that the filesystem is functional after auto-wipe */
	len = zms_write(&fixture->fs, 1, &test_data, sizeof(test_data));
	zassert_equal(len, sizeof(test_data), "zms_write after recovery failed: %d", len);

	len = zms_read(&fixture->fs, 1, &test_data, sizeof(test_data));
	zassert_equal(len, sizeof(test_data), "zms_read after recovery failed: %d", len);
	zassert_equal(test_data, 0xDEADBEEF, "read data mismatch after recovery");
}

ZTEST_F(zms, test_zms_read_evil_ate)
{
	int err;
	ssize_t len;
	off_t ate_wra_off;
	size_t ate_size;
	size_t crc8_off;
	uint8_t buffer[16] = {0};
	uint8_t evil[16] = {
		0x50, 0x01, 0x03, 0x00,
		0x03, 0x00, 0x00, 0x00,
		0x68, 0x65, 0x33, 0x00,
		0x00, 0x00, 0x00, 0x00,
	};
	struct zms_ate fake_ate;

#ifdef CONFIG_ZMS_LOOKUP_CACHE
	ztest_test_skip();
#endif

	/* Start with a clean slate. */
	erase_test_partition();

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	len = zms_write(&fixture->fs, 2, evil, sizeof(evil));
	zassert_equal(len, sizeof(evil), "zms_write(id=2) failed: %zd", len);

	len = zms_write(&fixture->fs, 3, evil, sizeof(evil));
	zassert_equal(len, sizeof(evil), "zms_write(id=3) failed: %zd", len);

	err = zms_delete(&fixture->fs, 3);
	zassert_equal(err, 0, "zms_delete(id=3) failed: %d", err);

	/* Put a valid-looking stale ATE into the unwritten slot at fs->ate_wra. */
	memset(&fake_ate, 0, sizeof(fake_ate));
	fake_ate.id = 3;
	fake_ate.len = 3;
	fake_ate.cycle_cnt = fixture->fs.sector_cycle;
	fake_ate.data[0] = 'h';
	fake_ate.data[1] = 'e';
	fake_ate.data[2] = '3';
	ate_size = sizeof(struct zms_ate);
	crc8_off = SIZEOF_FIELD(struct zms_ate, crc8);
	fake_ate.crc8 = crc8_ccitt(0xff,
				  (uint8_t *)&fake_ate + crc8_off,
				  ate_size - crc8_off);

	ate_wra_off = fixture->fs.offset +
		      (fixture->fs.sector_size * SECTOR_NUM(fixture->fs.ate_wra)) +
		      SECTOR_OFFSET(fixture->fs.ate_wra);
	err = flash_write(fixture->fs.flash_device, ate_wra_off, &fake_ate, sizeof(fake_ate));
	zassert_equal(err, 0, "flash_write(fake_ate) failed: %d", err);

	len = zms_read(&fixture->fs, 3, buffer, sizeof(buffer));
	zassert_equal(len, -ENOENT, "zms_read(id=3) should return -ENOENT, got %zd", len);
}

ZTEST_F(zms, test_zms_iter_empty_partition)
{
	int err;
	struct zms_iter iter;
	zms_id_t id;
	size_t len;

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	/* Initialize iterator on empty partition */
	err = zms_iter_init(&fixture->fs, &iter);
	zassert_equal(err, 0, "zms_iter_init failed: %d", err);

	/* Should immediately return 0 (no entries) */
	err = zms_iter_next(&fixture->fs, &iter, &id, &len, NULL, 0);
	zassert_equal(err, 0, "zms_iter_next should return 0 on empty partition: %d", err);
}

ZTEST_F(zms, test_zms_iter_single_entry)
{
	int err;
	struct zms_iter iter;
	zms_id_t id;
	size_t len;
	uint32_t test_data = 0xDEADBEEFU;
	ssize_t written;

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	/* Write a single entry */
	written = zms_write(&fixture->fs, 100, &test_data, sizeof(test_data));
	zassert_equal(written, sizeof(test_data), "zms_write failed: %zd", written);

	/* Initialize iterator */
	err = zms_iter_init(&fixture->fs, &iter);
	zassert_equal(err, 0, "zms_iter_init failed: %d", err);

	/* Should find the entry */
	err = zms_iter_next(&fixture->fs, &iter, &id, &len, NULL, 0);
	zassert_equal(err, 1, "zms_iter_next should find entry: %d", err);
	zassert_equal(id, 100, "ID mismatch: got %llu", (unsigned long long)id);
	zassert_equal(len, sizeof(test_data), "len mismatch: got %zu", len);

	/* Second call should return 0 (no more entries) */
	err = zms_iter_next(&fixture->fs, &iter, &id, &len, NULL, 0);
	zassert_equal(err, 0, "zms_iter_next should return 0 after last entry: %d", err);
}

ZTEST_F(zms, test_zms_iter_multiple_entries)
{
	int err;
	struct zms_iter iter;
	zms_id_t id;
	size_t len;
	uint32_t data1 = 0x11111111;
	uint32_t data2 = 0x22222222;
	uint32_t data3 = 0x33333333;
	int found_count = 0;
	zms_id_t found_ids[3] = {0};
	ssize_t written;

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	/* Write three distinct entries */
	written = zms_write(&fixture->fs, 200, &data1, sizeof(data1));
	zassert_equal(written, sizeof(data1), "zms_write ID 200 failed: %zd", written);

	written = zms_write(&fixture->fs, 201, &data2, sizeof(data2));
	zassert_equal(written, sizeof(data2), "zms_write ID 201 failed: %zd", written);

	written = zms_write(&fixture->fs, 202, &data3, sizeof(data3));
	zassert_equal(written, sizeof(data3), "zms_write ID 202 failed: %zd", written);

	/* Initialize iterator */
	err = zms_iter_init(&fixture->fs, &iter);
	zassert_equal(err, 0, "zms_iter_init failed: %d", err);

	/* Collect all entries */
	while (1) {
		err = zms_iter_next(&fixture->fs, &iter, &id, &len, NULL, 0);
		if (err == 0) {
			break;
		}
		zassert_equal(err, 1, "zms_iter_next returned error: %d", err);
		zassert_equal(len, sizeof(uint32_t), "len mismatch for ID %llu: got %zu",
			      (unsigned long long)id, len);

		zassert_true(found_count < 3, "Found more than 3 entries");
		found_ids[found_count] = id;
		found_count++;
	}

	/* Verify all three entries were found */
	zassert_equal(found_count, 3, "Expected 3 entries, found: %d", found_count);

	/* Verify all IDs were found (order may vary due to reverse walk) */
	bool found_200 = false, found_201 = false, found_202 = false;

	for (int i = 0; i < found_count; i++) {
		if (found_ids[i] == 200) {
			found_200 = true;
		}
		if (found_ids[i] == 201) {
			found_201 = true;
		}
		if (found_ids[i] == 202) {
			found_202 = true;
		}
	}
	zassert_true(found_200, "ID 200 not found");
	zassert_true(found_201, "ID 201 not found");
	zassert_true(found_202, "ID 202 not found");
}

static bool iter_predicate_id_ge_0x20(zms_id_t id)
{
	return id >= (zms_id_t)0x20;
}

ZTEST_F(zms, test_zms_iter_id_mask)
{
	int err;
	struct zms_iter iter;
	struct zms_iter_config config = {
		.mask_id = (zms_id_t)0xFF,
		.use_mask = true,
	};
	zms_id_t id;
	size_t len;
	uint32_t data1 = 0x11111111;
	uint32_t data2 = 0x22222222;
	uint32_t data3 = 0x33333333;
	int found_count = 0;
	bool found_id_05 = false;
	bool found_id_a0 = false;

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	zassert_equal(zms_write(&fixture->fs, (zms_id_t)0x05, &data1, sizeof(data1)),
		      sizeof(data1), "zms_write ID 0x05 failed");
	zassert_equal(zms_write(&fixture->fs, (zms_id_t)0xA0, &data2, sizeof(data2)),
		      sizeof(data2), "zms_write ID 0xA0 failed");
	zassert_equal(zms_write(&fixture->fs, (zms_id_t)0x1A0, &data3, sizeof(data3)),
		      sizeof(data3), "zms_write ID 0x1A0 failed");

	err = zms_iter_init_with_config(&fixture->fs, &iter, &config);
	zassert_equal(err, 0, "zms_iter_init_with_config failed: %d", err);

	while ((err = zms_iter_next(&fixture->fs, &iter, &id, &len, NULL, 0)) == 1) {
		zassert_equal(len, sizeof(uint32_t), "len mismatch: %zu", len);
		found_count++;

		if (id == (zms_id_t)0x05) {
			found_id_05 = true;
		} else if (id == (zms_id_t)0xA0) {
			found_id_a0 = true;
		} else {
			zassert_unreachable("Unexpected ID returned by masked iterator");
		}
	}

	zassert_equal(err, 0, "zms_iter_next returned unexpected error: %d", err);
	zassert_equal(found_count, 2, "Expected 2 entries with mask, found: %d", found_count);
	zassert_true(found_id_05, "ID 0x05 not found with mask");
	zassert_true(found_id_a0, "ID 0xA0 not found with mask");
}

ZTEST_F(zms, test_zms_iter_config_default_filters)
{
	int err;
	struct zms_iter iter;
	struct zms_iter_config config = {0};
	zms_id_t id;
	size_t len;
	uint32_t data = 0xA5A5A5A5U;
	int found_count = 0;
	bool found_id_0 = false;
	bool found_id_ff = false;
	bool found_id_100 = false;

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	zassert_equal(zms_write(&fixture->fs, (zms_id_t)0x00, &data, sizeof(data)),
		      sizeof(data), "zms_write ID 0x00 failed");
	zassert_equal(zms_write(&fixture->fs, (zms_id_t)0xFF, &data, sizeof(data)),
		      sizeof(data), "zms_write ID 0xFF failed");
	zassert_equal(zms_write(&fixture->fs, (zms_id_t)0x100, &data, sizeof(data)),
		      sizeof(data), "zms_write ID 0x100 failed");

	err = zms_iter_init_with_config(&fixture->fs, &iter, &config);
	zassert_equal(err, 0, "zms_iter_init_with_config failed: %d", err);

	while ((err = zms_iter_next(&fixture->fs, &iter, &id, &len, NULL, 0)) == 1) {
		zassert_equal(len, sizeof(uint32_t), "len mismatch: %zu", len);
		found_count++;

		if (id == (zms_id_t)0x00) {
			found_id_0 = true;
		} else if (id == (zms_id_t)0xFF) {
			found_id_ff = true;
		} else if (id == (zms_id_t)0x100) {
			found_id_100 = true;
		} else {
			zassert_unreachable("Unexpected ID returned by default config iterator");
		}
	}

	zassert_equal(err, 0, "zms_iter_next returned unexpected error: %d", err);
	zassert_equal(found_count, 3, "Expected 3 entries with default config, found: %d",
		      found_count);
	zassert_true(found_id_0, "ID 0x00 not found with default config");
	zassert_true(found_id_ff, "ID 0xFF not found with default config");
	zassert_true(found_id_100, "ID 0x100 not found with default config");
}

ZTEST_F(zms, test_zms_iter_id_range)
{
	int err;
	struct zms_iter iter;
	struct zms_iter_config config = {
		.min_id = (zms_id_t)0x20,
		.max_id = (zms_id_t)0xA0,
		.use_range = true,
	};
	zms_id_t id;
	size_t len;
	uint32_t data = 0x11111111;
	int found_count = 0;
	bool found_id_20 = false;
	bool found_id_a0 = false;

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	zassert_equal(zms_write(&fixture->fs, (zms_id_t)0x05, &data, sizeof(data)),
		      sizeof(data), "zms_write ID 0x05 failed");
	zassert_equal(zms_write(&fixture->fs, (zms_id_t)0x20, &data, sizeof(data)),
		      sizeof(data), "zms_write ID 0x20 failed");
	zassert_equal(zms_write(&fixture->fs, (zms_id_t)0xA0, &data, sizeof(data)),
		      sizeof(data), "zms_write ID 0xA0 failed");
	zassert_equal(zms_write(&fixture->fs, (zms_id_t)0xA1, &data, sizeof(data)),
		      sizeof(data), "zms_write ID 0xA1 failed");

	err = zms_iter_init_with_config(&fixture->fs, &iter, &config);
	zassert_equal(err, 0, "zms_iter_init_with_config failed: %d", err);

	while ((err = zms_iter_next(&fixture->fs, &iter, &id, &len, NULL, 0)) == 1) {
		zassert_equal(len, sizeof(uint32_t), "len mismatch: %zu", len);
		found_count++;

		if (id == (zms_id_t)0x20) {
			found_id_20 = true;
		} else if (id == (zms_id_t)0xA0) {
			found_id_a0 = true;
		} else {
			zassert_unreachable("Unexpected ID returned by range iterator");
		}
	}

	zassert_equal(err, 0, "zms_iter_next returned unexpected error: %d", err);
	zassert_equal(found_count, 2, "Expected 2 entries in range, found: %d", found_count);
	zassert_true(found_id_20, "ID 0x20 not found in range");
	zassert_true(found_id_a0, "ID 0xA0 not found in range");
}

ZTEST_F(zms, test_zms_iter_predicate)
{
	int err;
	struct zms_iter iter;
	struct zms_iter_config config = {
		.use_predicate = true,
		.predicate_func = iter_predicate_id_ge_0x20,
	};
	zms_id_t id;
	size_t len;
	uint32_t data = 0x11111111;
	int found_count = 0;
	bool found_id_20 = false;
	bool found_id_a0 = false;

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	zassert_equal(zms_write(&fixture->fs, (zms_id_t)0x05, &data, sizeof(data)),
		      sizeof(data), "zms_write ID 0x05 failed");
	zassert_equal(zms_write(&fixture->fs, (zms_id_t)0x20, &data, sizeof(data)),
		      sizeof(data), "zms_write ID 0x20 failed");
	zassert_equal(zms_write(&fixture->fs, (zms_id_t)0xA0, &data, sizeof(data)),
		      sizeof(data), "zms_write ID 0xA0 failed");

	err = zms_iter_init_with_config(&fixture->fs, &iter, &config);
	zassert_equal(err, 0, "zms_iter_init_with_config failed: %d", err);

	while ((err = zms_iter_next(&fixture->fs, &iter, &id, &len, NULL, 0)) == 1) {
		zassert_equal(len, sizeof(uint32_t), "len mismatch: %zu", len);
		found_count++;

		if (id == (zms_id_t)0x20) {
			found_id_20 = true;
		} else if (id == (zms_id_t)0xA0) {
			found_id_a0 = true;
		} else {
			zassert_unreachable("Unexpected ID returned by predicate iterator");
		}
	}

	zassert_equal(err, 0, "zms_iter_next returned unexpected error: %d", err);
	zassert_equal(found_count, 2, "Expected 2 entries from predicate, found: %d", found_count);
	zassert_true(found_id_20, "ID 0x20 not found with predicate");
	zassert_true(found_id_a0, "ID 0xA0 not found with predicate");
}

ZTEST_F(zms, test_zms_iter_update_only_latest)
{
	int err;
	struct zms_iter iter;
	zms_id_t id;
	size_t len;
	uint32_t data_v1 = 0x11111111;
	uint32_t data_v2 = 0x22222222;
	ssize_t written;
	uint32_t read_data;
	ssize_t read_len;

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	/* Write same ID twice with different data */
	written = zms_write(&fixture->fs, 300, &data_v1, sizeof(data_v1));
	zassert_equal(written, sizeof(data_v1), "zms_write v1 failed: %zd", written);

	written = zms_write(&fixture->fs, 300, &data_v2, sizeof(data_v2));
	zassert_equal(written, sizeof(data_v2), "zms_write v2 failed: %zd", written);

	/* Initialize iterator */
	err = zms_iter_init(&fixture->fs, &iter);
	zassert_equal(err, 0, "zms_iter_init failed: %d", err);

	/* Should find ID 300 exactly once (the latest version) */
	err = zms_iter_next(&fixture->fs, &iter, &id, &len, NULL, 0);
	zassert_equal(err, 1, "zms_iter_next should find entry: %d", err);
	zassert_equal(id, 300, "ID mismatch: got %llu", (unsigned long long)id);
	zassert_equal(len, sizeof(data_v2), "len mismatch: got %zu", len);

	/* Verify it's the latest data by reading it back */
	read_len = zms_read(&fixture->fs, 300, &read_data, sizeof(read_data));
	zassert_equal(read_len, sizeof(read_data), "zms_read failed: %zd", read_len);
	zassert_equal(read_data, data_v2, "Should read latest version: got 0x%x", read_data);

	/* Second iter_next should return 0 (only one unique ID) */
	err = zms_iter_next(&fixture->fs, &iter, &id, &len, NULL, 0);
	zassert_equal(err, 0, "zms_iter_next should return 0 after last entry: %d", err);
}

ZTEST_F(zms, test_zms_iter_deleted_entries)
{
	int err;
	struct zms_iter iter;
	zms_id_t id;
	size_t len;
	uint32_t data1 = 0x11111111;
	uint32_t data2 = 0x22222222;
	int found_count = 0;
	ssize_t written;

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	/* Write two entries, then delete one */
	written = zms_write(&fixture->fs, 400, &data1, sizeof(data1));
	zassert_equal(written, sizeof(data1), "zms_write ID 400 failed: %zd", written);

	written = zms_write(&fixture->fs, 401, &data2, sizeof(data2));
	zassert_equal(written, sizeof(data2), "zms_write ID 401 failed: %zd", written);

	/* Delete ID 400 */
	err = zms_delete(&fixture->fs, 400);
	zassert_equal(err, 0, "zms_delete failed: %d", err);

	/* Initialize iterator */
	err = zms_iter_init(&fixture->fs, &iter);
	zassert_equal(err, 0, "zms_iter_init failed: %d", err);

	/* Iterator should only find ID 401 (ID 400 is deleted) */
	err = zms_iter_next(&fixture->fs, &iter, &id, &len, NULL, 0);
	zassert_equal(err, 1, "zms_iter_next should find entry: %d", err);
	zassert_equal(id, 401, "Expected ID 401, got %llu", (unsigned long long)id);
	found_count++;

	/* Second call should return 0 */
	err = zms_iter_next(&fixture->fs, &iter, &id, &len, NULL, 0);
	zassert_equal(err, 0, "zms_iter_next should return 0: %d", err);

	zassert_equal(found_count, 1, "Should only find 1 entry (ID 400 is deleted)");
}

ZTEST_F(zms, test_zms_iter_invalid_params)
{
	int err;
	struct zms_iter iter;
	zms_id_t id;
	size_t len;

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	/* Test with NULL fs */
	err = zms_iter_init(NULL, &iter);
	zassert_equal(err, -EINVAL, "zms_iter_init should return -EINVAL for NULL fs");

	/* Test with NULL iter */
	err = zms_iter_init(&fixture->fs, NULL);
	zassert_equal(err, -EINVAL, "zms_iter_init should return -EINVAL for NULL iter");

	/* Test zms_iter_init_with_config with NULL fs */
	{
		struct zms_iter_config config = {
			.mask_id = (zms_id_t)0xFF,
			.use_mask = true,
		};

		err = zms_iter_init_with_config(NULL, &iter, &config);
	}
	zassert_equal(err, -EINVAL,
		      "zms_iter_init_with_config should return -EINVAL for NULL fs");

	/* Test zms_iter_init_with_config with NULL iter */
	{
		struct zms_iter_config config = {
			.mask_id = (zms_id_t)0xFF,
			.use_mask = true,
		};

		err = zms_iter_init_with_config(&fixture->fs, NULL, &config);
	}
	zassert_equal(err, -EINVAL,
		      "zms_iter_init_with_config should return -EINVAL for NULL iter");

	/* Test zms_iter_init_with_config with NULL config */
	err = zms_iter_init_with_config(&fixture->fs, &iter, NULL);
	zassert_equal(err, -EINVAL,
		      "zms_iter_init_with_config should return -EINVAL for NULL config");

	/* Test zms_iter_init_with_config with invalid range */
	{
		struct zms_iter_config config = {
			.min_id = (zms_id_t)10,
			.max_id = (zms_id_t)5,
			.use_range = true,
		};

		err = zms_iter_init_with_config(&fixture->fs, &iter, &config);
	}
	zassert_equal(err, -EINVAL,
		      "zms_iter_init_with_config should return -EINVAL for invalid range");

	/* Test zms_iter_init_with_config with missing predicate function */
	{
		struct zms_iter_config config = {
			.use_predicate = true,
			.predicate_func = NULL,
		};

		err = zms_iter_init_with_config(&fixture->fs, &iter, &config);
	}
	zassert_equal(err, -EINVAL,
		      "zms_iter_init_with_config should return -EINVAL for missing predicate");

	/* Test iter_next with NULL fs */
	zms_iter_init(&fixture->fs, &iter);
	err = zms_iter_next(NULL, &iter, &id, &len, NULL, 0);
	zassert_equal(err, -EINVAL, "zms_iter_next should return -EINVAL for NULL fs");

	/* Test iter_next with NULL iter */
	err = zms_iter_next(&fixture->fs, NULL, &id, &len, NULL, 0);
	zassert_equal(err, -EINVAL, "zms_iter_next should return -EINVAL for NULL iter");

	/* Test iter_next with NULL id */
	zms_iter_init(&fixture->fs, &iter);
	err = zms_iter_next(&fixture->fs, &iter, NULL, &len, NULL, 0);
	zassert_equal(err, -EINVAL, "zms_iter_next should return -EINVAL for NULL id");

	/* Test iter_next with NULL len */
	zms_iter_init(&fixture->fs, &iter);
	err = zms_iter_next(&fixture->fs, &iter, &id, NULL, NULL, 0);
	zassert_equal(err, -EINVAL, "zms_iter_next should return -EINVAL for NULL len");
}

ZTEST_F(zms, test_zms_iter_next_all_empty_partition)
{
	int err;
	struct zms_iter iter;
	zms_id_t id;
	size_t len;

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	err = zms_iter_init(&fixture->fs, &iter);
	zassert_equal(err, 0, "zms_iter_init failed: %d", err);

	/* Should immediately return 0 (no ATEs) */
	err = zms_iter_next_all(&fixture->fs, &iter, &id, &len, NULL, 0);
	zassert_equal(err, 0, "zms_iter_next_all should return 0 on empty partition: %d", err);
}

ZTEST_F(zms, test_zms_iter_next_all_includes_history)
{
	int err;
	struct zms_iter iter;
	zms_id_t id;
	size_t len;
	uint32_t data_v1 = 0x11111111;
	uint32_t data_v2 = 0x22222222;
	uint32_t data_v3 = 0x33333333;
	int count = 0;
	ssize_t written;

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	/* Write same ID three times (creates 3 ATEs for same ID) */
	written = zms_write(&fixture->fs, 500, &data_v1, sizeof(data_v1));
	zassert_equal(written, sizeof(data_v1), "zms_write v1 failed: %zd", written);

	written = zms_write(&fixture->fs, 500, &data_v2, sizeof(data_v2));
	zassert_equal(written, sizeof(data_v2), "zms_write v2 failed: %zd", written);

	written = zms_write(&fixture->fs, 500, &data_v3, sizeof(data_v3));
	zassert_equal(written, sizeof(data_v3), "zms_write v3 failed: %zd", written);

	/* zms_iter_next should find ID 500 exactly once (latest only) */
	err = zms_iter_init(&fixture->fs, &iter);
	zassert_equal(err, 0, "zms_iter_init failed: %d", err);

	while ((err = zms_iter_next(&fixture->fs, &iter, &id, &len, NULL, 0)) == 1) {
		count++;
	}
	zassert_equal(err, 0, "zms_iter_next returned error: %d", err);
	zassert_equal(count, 1, "zms_iter_next should return 1 unique entry, got %d", count);

	/* zms_iter_next_all should find all 3 historical ATEs */
	count = 0;
	err = zms_iter_init(&fixture->fs, &iter);
	zassert_equal(err, 0, "zms_iter_init failed: %d", err);

	while ((err = zms_iter_next_all(&fixture->fs, &iter, &id, &len, NULL, 0)) == 1) {
		zassert_equal(id, 500, "expected ID 500, got %llu", (unsigned long long)id);
		zassert_equal(len, sizeof(uint32_t), "unexpected len: %zu", len);
		count++;
	}
	zassert_equal(err, 0, "zms_iter_next_all returned error: %d", err);
	zassert_equal(count, 3, "zms_iter_next_all should return all 3 revisions, got %d", count);
}

ZTEST_F(zms, test_zms_iter_next_all_includes_deleted)
{
	int err;
	struct zms_iter iter;
	zms_id_t id;
	size_t len;
	uint32_t data1 = 0x11111111;
	uint32_t data2 = 0x22222222;
	int count_all = 0;
	int count_unique = 0;
	int deleted_count = 0;
	ssize_t written;

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	/* Write two entries */
	written = zms_write(&fixture->fs, 600, &data1, sizeof(data1));
	zassert_equal(written, sizeof(data1), "zms_write ID 600 failed: %zd", written);

	written = zms_write(&fixture->fs, 601, &data2, sizeof(data2));
	zassert_equal(written, sizeof(data2), "zms_write ID 601 failed: %zd", written);

	/* Delete ID 600 (writes a delete ATE with len==0) */
	err = zms_delete(&fixture->fs, 600);
	zassert_equal(err, 0, "zms_delete failed: %d", err);

	/* zms_iter_next should only return ID 601 */
	err = zms_iter_init(&fixture->fs, &iter);
	zassert_equal(err, 0, "zms_iter_init failed: %d", err);

	while ((err = zms_iter_next(&fixture->fs, &iter, &id, &len, NULL, 0)) == 1) {
		count_unique++;
		zassert_equal(id, 601, "zms_iter_next returned deleted ID %llu",
			      (unsigned long long)id);
	}
	zassert_equal(err, 0, "zms_iter_next returned error: %d", err);
	zassert_equal(count_unique, 1, "expected 1 live entry, got %d", count_unique);

	/* zms_iter_next_all should return the delete marker (len==0) for ID 600 as well */
	err = zms_iter_init(&fixture->fs, &iter);
	zassert_equal(err, 0, "zms_iter_init failed: %d", err);

	while ((err = zms_iter_next_all(&fixture->fs, &iter, &id, &len, NULL, 0)) == 1) {
		count_all++;
		if (len == 0U) {
			/* This is the delete marker */
			deleted_count++;
			zassert_equal(id, 600, "unexpected delete marker for ID %llu",
				      (unsigned long long)id);
		}
	}
	zassert_equal(err, 0, "zms_iter_next_all returned error: %d", err);

	/* We expect at least: data ATE for 600, delete ATE for 600, data ATE for 601 */
	zassert_true(count_all >= 3, "expected at least 3 ATEs from _all, got %d", count_all);
	zassert_equal(deleted_count, 1, "expected 1 delete marker, got %d", deleted_count);
}

ZTEST_F(zms, test_zms_iter_next_all_mask)
{
	int err;
	struct zms_iter iter;
	struct zms_iter_config config = {
		.mask_id = (zms_id_t)0x0F,
		.use_mask = true,
	};
	zms_id_t id;
	size_t len;
	uint32_t data_v1 = 0xDEADBEEFU;
	uint32_t data_v2 = 0xCAFEBABEU;
	uint32_t data = 0x12345678;
	int count = 0;
	ssize_t written;

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	/* Write three entries: two match mask 0x0F, one does not */
	written = zms_write(&fixture->fs, (zms_id_t)0x01, &data_v1, sizeof(data_v1));
	zassert_equal(written, sizeof(data_v1), "zms_write ID 0x01 failed: %zd", written);

	written = zms_write(&fixture->fs, (zms_id_t)0x03, &data, sizeof(data));
	zassert_equal(written, sizeof(data), "zms_write ID 0x03 failed: %zd", written);

	written = zms_write(&fixture->fs, (zms_id_t)0x10, &data, sizeof(data));
	zassert_equal(written, sizeof(data), "zms_write ID 0x10 failed: %zd", written);

	/* Update 0x01 with different data so there are 2 ATEs for it */
	written = zms_write(&fixture->fs, (zms_id_t)0x01, &data_v2, sizeof(data_v2));
	zassert_equal(written, sizeof(data_v2), "zms_write ID 0x01 update failed: %zd", written);

	err = zms_iter_init_with_config(&fixture->fs, &iter, &config);
	zassert_equal(err, 0, "zms_iter_init_with_config failed: %d", err);

	while ((err = zms_iter_next_all(&fixture->fs, &iter, &id, &len, NULL, 0)) == 1) {
		/* Only IDs whose bits are a subset of 0x0F should appear */
		zassert_equal((id & (zms_id_t)0x0F), id,
			      "ID 0x%llx does not match mask 0x0F", (unsigned long long)id);
		count++;
	}
	zassert_equal(err, 0, "zms_iter_next_all returned error: %d", err);

	/* Expect 3: two ATEs for ID 0x01 plus one for ID 0x03; ID 0x10 must be excluded */
	zassert_equal(count, 3, "expected 3 ATEs with mask 0x0F, got %d", count);
}

ZTEST_F(zms, test_zms_iter_next_all_mask_and_range)
{
	int err;
	struct zms_iter iter;
	struct zms_iter_config config = {
		.mask_id = (zms_id_t)0x0F,
		.min_id = (zms_id_t)0x01,
		.max_id = (zms_id_t)0x03,
		.use_mask = true,
		.use_range = true,
	};
	zms_id_t id;
	size_t len;
	uint32_t data = 0x12345678;
	int count = 0;

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	zassert_equal(zms_write(&fixture->fs, (zms_id_t)0x01, &data, sizeof(data)),
		      sizeof(data), "zms_write ID 0x01 failed");
	zassert_equal(zms_write(&fixture->fs, (zms_id_t)0x03, &data, sizeof(data)),
		      sizeof(data), "zms_write ID 0x03 failed");
	zassert_equal(zms_write(&fixture->fs, (zms_id_t)0x07, &data, sizeof(data)),
		      sizeof(data), "zms_write ID 0x07 failed");
	zassert_equal(zms_write(&fixture->fs, (zms_id_t)0x10, &data, sizeof(data)),
		      sizeof(data), "zms_write ID 0x10 failed");

	err = zms_iter_init_with_config(&fixture->fs, &iter, &config);
	zassert_equal(err, 0, "zms_iter_init_with_config failed: %d", err);

	while ((err = zms_iter_next_all(&fixture->fs, &iter, &id, &len, NULL, 0)) == 1) {
		zassert_true(id >= (zms_id_t)0x01 && id <= (zms_id_t)0x03,
			     "ID 0x%llx not within configured range", (unsigned long long)id);
		zassert_equal((id & (zms_id_t)0x0F), id,
		      "ID 0x%llx does not match mask 0x0F", (unsigned long long)id);
		zassert_equal(len, sizeof(uint32_t), "unexpected len: %zu", len);
		count++;
	}
	zassert_equal(err, 0, "zms_iter_next_all returned error: %d", err);
	zassert_equal(count, 2, "expected 2 ATEs with mask+range, got %d", count);
}

ZTEST_F(zms, test_zms_iter_next_all_invalid_params)
{
	int err;
	struct zms_iter iter;
	zms_id_t id;
	size_t len;

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	zms_iter_init(&fixture->fs, &iter);

	/* NULL fs */
	err = zms_iter_next_all(NULL, &iter, &id, &len, NULL, 0);
	zassert_equal(err, -EINVAL, "zms_iter_next_all should return -EINVAL for NULL fs");

	/* NULL iter */
	err = zms_iter_next_all(&fixture->fs, NULL, &id, &len, NULL, 0);
	zassert_equal(err, -EINVAL, "zms_iter_next_all should return -EINVAL for NULL iter");

	/* NULL id */
	zms_iter_init(&fixture->fs, &iter);
	err = zms_iter_next_all(&fixture->fs, &iter, NULL, &len, NULL, 0);
	zassert_equal(err, -EINVAL, "zms_iter_next_all should return -EINVAL for NULL id");

	/* NULL len */
	zms_iter_init(&fixture->fs, &iter);
	err = zms_iter_next_all(&fixture->fs, &iter, &id, NULL, NULL, 0);
	zassert_equal(err, -EINVAL, "zms_iter_next_all should return -EINVAL for NULL len");
}

/* When the data fits inside the ATE and the caller provides a buffer, the
 * iterator copies that data into it.
 */
ZTEST_F(zms, test_zms_iter_next_data_in_ate)
{
	int err;
	struct zms_iter iter;
	zms_id_t id;
	size_t len;
	uint8_t wr_data[ZMS_DATA_IN_ATE_SIZE];
	uint8_t rd_data[ZMS_DATA_IN_ATE_SIZE];
	ssize_t written;

	for (size_t i = 0; i < sizeof(wr_data); i++) {
		wr_data[i] = (uint8_t)(0xA0 + i);
	}
	memset(rd_data, 0, sizeof(rd_data));

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	/* Data fits inside the ATE (len <= ZMS_DATA_IN_ATE_SIZE) */
	written = zms_write(&fixture->fs, 700, wr_data, sizeof(wr_data));
	zassert_equal(written, sizeof(wr_data), "zms_write failed: %zd", written);

	err = zms_iter_init(&fixture->fs, &iter);
	zassert_equal(err, 0, "zms_iter_init failed: %d", err);

	/* Iterator returns the entry and copies the in-ATE data into the buffer */
	err = zms_iter_next(&fixture->fs, &iter, &id, &len, rd_data, sizeof(rd_data));
	zassert_equal(err, 1, "zms_iter_next should find entry: %d", err);
	zassert_equal(id, 700, "ID mismatch: got %llu", (unsigned long long)id);
	zassert_equal(len, sizeof(wr_data), "len mismatch: got %zu", len);
	zassert_mem_equal(rd_data, wr_data, sizeof(wr_data),
			  "iterator did not copy in-ATE data correctly");
}

/* Data that is too large to be stored inside the ATE is not copied by the
 * iterator; the buffer is left untouched and the payload is fetched via
 * zms_read().
 */
ZTEST_F(zms, test_zms_iter_next_data_larger_than_ate)
{
	int err;
	struct zms_iter iter;
	zms_id_t id;
	size_t len;
	uint8_t wr_data[ZMS_DATA_IN_ATE_SIZE + 16];
	uint8_t rd_data[sizeof(wr_data)];
	uint8_t sentinel[sizeof(wr_data)];
	ssize_t ret;

	for (size_t i = 0; i < sizeof(wr_data); i++) {
		wr_data[i] = (uint8_t)(0x10 + i);
	}
	/* Prefill the iterator buffer with a sentinel to detect any writes */
	memset(rd_data, 0xEE, sizeof(rd_data));
	memset(sentinel, 0xEE, sizeof(sentinel));

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	/* Data too large to be stored inside the ATE */
	ret = zms_write(&fixture->fs, 701, wr_data, sizeof(wr_data));
	zassert_equal(ret, sizeof(wr_data), "zms_write failed: %zd", ret);

	err = zms_iter_init(&fixture->fs, &iter);
	zassert_equal(err, 0, "zms_iter_init failed: %d", err);

	err = zms_iter_next(&fixture->fs, &iter, &id, &len, rd_data, sizeof(rd_data));
	zassert_equal(err, 1, "zms_iter_next should find entry: %d", err);
	zassert_equal(id, 701, "ID mismatch: got %llu", (unsigned long long)id);
	zassert_equal(len, sizeof(wr_data), "len mismatch: got %zu", len);

	/* Buffer must be left untouched: data is not stored inside the ATE */
	zassert_mem_equal(rd_data, sentinel, sizeof(rd_data),
			  "iterator must not copy data that is not stored inside the ATE");

	/* The payload can still be retrieved with zms_read() */
	ret = zms_read(&fixture->fs, 701, rd_data, sizeof(rd_data));
	zassert_equal(ret, sizeof(wr_data), "zms_read failed: %zd", ret);
	zassert_mem_equal(rd_data, wr_data, sizeof(wr_data), "zms_read data mismatch");
}

/* A buffer smaller than the entry only receives data_len bytes; the iterator
 * never writes past the caller-provided length.
 */
ZTEST_F(zms, test_zms_iter_next_data_truncated)
{
	int err;
	struct zms_iter iter;
	zms_id_t id;
	size_t len;
	uint8_t wr_data[ZMS_DATA_IN_ATE_SIZE];
	uint8_t rd_data[ZMS_DATA_IN_ATE_SIZE];
	const size_t small = 1;
	ssize_t written;

	for (size_t i = 0; i < sizeof(wr_data); i++) {
		wr_data[i] = (uint8_t)(0x55 + i);
	}
	memset(rd_data, 0xEE, sizeof(rd_data));

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	written = zms_write(&fixture->fs, 702, wr_data, sizeof(wr_data));
	zassert_equal(written, sizeof(wr_data), "zms_write failed: %zd", written);

	err = zms_iter_init(&fixture->fs, &iter);
	zassert_equal(err, 0, "zms_iter_init failed: %d", err);

	/* Provide a buffer smaller than the entry: only 'small' bytes are copied */
	err = zms_iter_next(&fixture->fs, &iter, &id, &len, rd_data, small);
	zassert_equal(err, 1, "zms_iter_next should find entry: %d", err);
	zassert_equal(len, sizeof(wr_data), "len should be full data length: got %zu", len);

	/* Only the first 'small' bytes are copied; the rest keeps the sentinel */
	zassert_mem_equal(rd_data, wr_data, small, "truncated copy mismatch");
	for (size_t i = small; i < sizeof(rd_data); i++) {
		zassert_equal(rd_data[i], 0xEE, "iterator wrote past data_len at index %zu", i);
	}
}

/* zms_iter_next_all() copies in-ATE data for live entries but leaves the buffer
 * untouched for delete markers (len == 0).
 */
ZTEST_F(zms, test_zms_iter_next_all_data_in_ate)
{
	int err;
	struct zms_iter iter;
	zms_id_t id;
	size_t len;
	uint8_t wr_data[ZMS_DATA_IN_ATE_SIZE];
	uint8_t rd_data[ZMS_DATA_IN_ATE_SIZE];
	uint8_t sentinel[ZMS_DATA_IN_ATE_SIZE];
	ssize_t written;
	bool saw_data = false;
	bool saw_delete = false;

	for (size_t i = 0; i < sizeof(wr_data); i++) {
		wr_data[i] = (uint8_t)(0x33 + i);
	}
	memset(sentinel, 0xEE, sizeof(sentinel));

	err = zms_mount(&fixture->fs);
	zassert_true(err == 0, "zms_mount call failure: %d", err);

	/* Write a small entry then delete it: creates a data ATE + a delete marker */
	written = zms_write(&fixture->fs, 800, wr_data, sizeof(wr_data));
	zassert_equal(written, sizeof(wr_data), "zms_write failed: %zd", written);
	err = zms_delete(&fixture->fs, 800);
	zassert_equal(err, 0, "zms_delete failed: %d", err);

	err = zms_iter_init(&fixture->fs, &iter);
	zassert_equal(err, 0, "zms_iter_init failed: %d", err);

	while (1) {
		memset(rd_data, 0xEE, sizeof(rd_data));
		err = zms_iter_next_all(&fixture->fs, &iter, &id, &len, rd_data, sizeof(rd_data));
		if (err == 0) {
			break;
		}
		zassert_equal(err, 1, "zms_iter_next_all returned error: %d", err);
		zassert_equal(id, 800, "unexpected ID %llu", (unsigned long long)id);

		if (len == 0) {
			/* Delete marker: buffer must stay untouched */
			saw_delete = true;
			zassert_mem_equal(rd_data, sentinel, sizeof(rd_data),
					  "buffer modified for delete marker");
		} else {
			/* Live in-ATE entry: data must be copied */
			saw_data = true;
			zassert_equal(len, sizeof(wr_data), "len mismatch: %zu", len);
			zassert_mem_equal(rd_data, wr_data, sizeof(wr_data),
					  "in-ATE data not copied by zms_iter_next_all");
		}
	}

	zassert_true(saw_data, "did not encounter the live in-ATE entry");
	zassert_true(saw_delete, "did not encounter the delete marker");
}

#ifdef CONFIG_ZMS_PHYSICAL_DELETE
/* Count the occurrences of a byte pattern in the whole ZMS partition */
static uint32_t count_in_flash(struct zms_fs *fs, const uint8_t *pattern, size_t plen)
{
	uint8_t buf[64];
	uint32_t count = 0;
	off_t end = fs->offset + (off_t)fs->sector_size * fs->sector_count;

	zassert_true(plen <= sizeof(buf), "pattern too long: %zu", plen);

	for (off_t off = fs->offset; off + plen <= end; off++) {
		zassert_equal(flash_read(fs->flash_device, off, buf, plen), 0);
		if (memcmp(buf, pattern, plen) == 0) {
			count++;
		}
	}

	return count;
}

ZTEST_F(zms, test_zms_delete_physical)
{
	int err;
	ssize_t len;
	uint8_t big[2][40];
	uint8_t small[2][ZMS_DATA_IN_ATE_SIZE];
	uint8_t keep[40];
	uint8_t rd[40];

	fixture->fs.sector_count = 3;
	err = zms_mount(&fixture->fs);
	zassert_equal(err, 0, "zms_mount call failure: %d", err);

	memset(big[0], 0xA5, sizeof(big[0]));
	memset(big[1], 0x5A, sizeof(big[1]));
	memset(small[0], 0xC3, sizeof(small[0]));
	memset(small[1], 0x3C, sizeof(small[1]));
	memset(keep, 0x77, sizeof(keep));

	/* Several versions of IDs 10 (big) and 11 (in ATE) and an unrelated entry */
	for (int i = 0; i < 2; i++) {
		len = zms_write(&fixture->fs, 10, big[i], sizeof(big[i]));
		zassert_equal(len, sizeof(big[i]));
		len = zms_write(&fixture->fs, 11, small[i], sizeof(small[i]));
		zassert_equal(len, sizeof(small[i]));
	}
	len = zms_write(&fixture->fs, 12, keep, sizeof(keep));
	zassert_equal(len, sizeof(keep));

	zassert_true(count_in_flash(&fixture->fs, big[0], 8) > 0);
	zassert_true(count_in_flash(&fixture->fs, small[0], sizeof(small[0])) > 0);

	err = zms_delete_physical(&fixture->fs, 10);
	zassert_equal(err, 0, "zms_delete_physical failed: %d", err);
	err = zms_delete_physical(&fixture->fs, 11);
	zassert_equal(err, 0, "zms_delete_physical failed: %d", err);
	/* Idempotent, and a non-existing ID is not an error */
	err = zms_delete_physical(&fixture->fs, 10);
	zassert_equal(err, 0, "zms_delete_physical failed: %d", err);
	err = zms_delete_physical(&fixture->fs, 99);
	zassert_equal(err, 0, "zms_delete_physical failed: %d", err);

	for (int i = 0; i < 2; i++) {
		zassert_equal(count_in_flash(&fixture->fs, big[i], 8), 0, "big data %d left", i);
		zassert_equal(count_in_flash(&fixture->fs, small[i], sizeof(small[i])), 0,
			      "small data %d left", i);
	}
	zassert_equal(zms_read(&fixture->fs, 10, rd, sizeof(rd)), -ENOENT);
	zassert_equal(zms_read(&fixture->fs, 11, rd, sizeof(rd)), -ENOENT);

	/* Remount: the file system must recover, other entries stay intact and writable */
	err = zms_mount(&fixture->fs);
	zassert_equal(err, 0, "remount failed: %d", err);
	len = zms_read(&fixture->fs, 12, rd, sizeof(rd));
	zassert_equal(len, sizeof(keep));
	zassert_mem_equal(rd, keep, sizeof(keep));
	zassert_equal(zms_read(&fixture->fs, 10, rd, sizeof(rd)), -ENOENT);
	zassert_equal(zms_read(&fixture->fs, 11, rd, sizeof(rd)), -ENOENT);

	len = zms_write(&fixture->fs, 13, big[0], sizeof(big[0]));
	zassert_equal(len, sizeof(big[0]));
	len = zms_read(&fixture->fs, 13, rd, sizeof(rd));
	zassert_equal(len, sizeof(big[0]));
	zassert_mem_equal(rd, big[0], sizeof(big[0]));
}

ZTEST_F(zms, test_zms_delete_physical_multi_sector)
{
	int err;
	ssize_t len;
	uint8_t val[100];
	uint8_t small[ZMS_DATA_IN_ATE_SIZE];
	uint8_t other[60];
	uint8_t rd[100];
	uint8_t last_val = 0;

	fixture->fs.sector_count = 4;
	err = zms_mount(&fixture->fs);
	zassert_equal(err, 0, "zms_mount call failure: %d", err);

	memset(other, 0x11, sizeof(other));

	/* Interleave versions of ID 20 with other entries so that they spread over sectors,
	 * stay below the point where GC would drop the old versions.
	 */
	for (int i = 1; i <= 12; i++) {
		last_val = (uint8_t)(0xC0 + i);
		memset(val, last_val, sizeof(val));
		memset(small, last_val, sizeof(small));
		len = zms_write(&fixture->fs, 20, val, sizeof(val));
		zassert_equal(len, sizeof(val));
		len = zms_write(&fixture->fs, 21, small, sizeof(small));
		zassert_equal(len, sizeof(small));
		len = zms_write(&fixture->fs, 30 + i, other, sizeof(other));
		zassert_equal(len, sizeof(other));
	}

	err = zms_delete_physical(&fixture->fs, 20);
	zassert_equal(err, 0, "zms_delete_physical failed: %d", err);
	err = zms_delete_physical(&fixture->fs, 21);
	zassert_equal(err, 0, "zms_delete_physical failed: %d", err);

	/* No version of ID 20 or 21 may survive. Versions already dropped by GC are fine */
	for (int i = 1; i <= 12; i++) {
		memset(val, 0xC0 + i, sizeof(val));
		zassert_equal(count_in_flash(&fixture->fs, val, 16), 0, "version %d left", i);
	}
	zassert_equal(zms_read(&fixture->fs, 20, rd, sizeof(rd)), -ENOENT);
	zassert_equal(zms_read(&fixture->fs, 21, rd, sizeof(rd)), -ENOENT);

	err = zms_mount(&fixture->fs);
	zassert_equal(err, 0, "remount failed: %d", err);
	zassert_equal(zms_read(&fixture->fs, 20, rd, sizeof(rd)), -ENOENT);
	for (int i = 1; i <= 12; i++) {
		len = zms_read(&fixture->fs, 30 + i, rd, sizeof(rd));
		zassert_equal(len, sizeof(other), "entry %d lost: %d", 30 + i, len);
		zassert_mem_equal(rd, other, sizeof(other));
	}

	/* The file system is still writable until GC has to run */
	for (int i = 0; i < 40; i++) {
		len = zms_write(&fixture->fs, 100 + (i % 4), val, sizeof(val));
		zassert_equal(len, sizeof(val), "write after scrub failed: %d", len);
	}
}
#ifdef CONFIG_TEST_ZMS_SIMULATOR
#define PD_ID_BIG   40
#define PD_ID_SMALL 41
#define PD_ID_KEEP  42

static void pd_populate(struct zms_fs *fs)
{
	uint8_t big[48];
	uint8_t small[ZMS_DATA_IN_ATE_SIZE];
	uint8_t keep[48];

	memset(keep, 0x77, sizeof(keep));
	zassert_equal(zms_write(fs, PD_ID_KEEP, keep, sizeof(keep)), sizeof(keep));
	for (int i = 1; i <= 3; i++) {
		memset(big, 0xA0 + i, sizeof(big));
		memset(small, 0xB0 + i, sizeof(small));
		zassert_equal(zms_write(fs, PD_ID_BIG, big, sizeof(big)), sizeof(big));
		zassert_equal(zms_write(fs, PD_ID_SMALL, small, sizeof(small)), sizeof(small));
	}
}

/* Check that no version of the deleted IDs is left in flash */
static void pd_check_scrubbed(struct zms_fs *fs, uint32_t cut, uint32_t torn)
{
	uint8_t big[48];
	uint8_t small[ZMS_DATA_IN_ATE_SIZE];

	for (int i = 1; i <= 3; i++) {
		memset(big, 0xA0 + i, sizeof(big));
		memset(small, 0xB0 + i, sizeof(small));
		zassert_equal(count_in_flash(fs, big, 16), 0,
			      "big version %d left (cut %u torn %u)", i, cut, torn);
		zassert_equal(count_in_flash(fs, small, sizeof(small)), 0,
			      "small version %d left (cut %u torn %u)", i, cut, torn);
	}
}

/* Cut the power at every flash write issued by zms_delete_physical() in turn, with either a
 * dropped write or a torn one. After the remount the file system must be consistent, the
 * unrelated entry intact and a second call must finish the erasure.
 */
ZTEST_F(zms, test_zms_delete_physical_power_loss)
{
	uint32_t *write_calls;
	uint32_t *max_write_calls;
	uint32_t *max_len;
	uint32_t total_writes;
	uint8_t keep[48];
	uint8_t rd[48];

	memset(keep, 0x77, sizeof(keep));

	stats_walk(fixture->sim_thresholds, flash_sim_max_write_calls_find, &max_write_calls);
	stats_walk(fixture->sim_stats, flash_sim_write_calls_find, &write_calls);
	max_len = max_write_calls + 2;

	/* Measure the number of flash writes of an uninterrupted run */
	zassert_equal(zms_mount(&fixture->fs), 0);
	pd_populate(&fixture->fs);
	*write_calls = 0;
	zassert_equal(zms_delete_physical(&fixture->fs, PD_ID_BIG), 0);
	zassert_equal(zms_delete_physical(&fixture->fs, PD_ID_SMALL), 0);
	total_writes = *write_calls;
	pd_check_scrubbed(&fixture->fs, 0, 0);
	zassert_true(total_writes > 4, "unexpected number of writes: %u", total_writes);
	zassert_equal(zms_clear(&fixture->fs), 0);

	for (uint32_t torn = 0; torn <= 3; torn += 3) {
		for (uint32_t cut = 1; cut <= total_writes; cut++) {
			zassert_equal(zms_mount(&fixture->fs), 0);
			pd_populate(&fixture->fs);

			*write_calls = 0;
			*max_write_calls = cut;
			*max_len = torn;
			(void)zms_delete_physical(&fixture->fs, PD_ID_BIG);
			(void)zms_delete_physical(&fixture->fs, PD_ID_SMALL);
			*max_write_calls = 0;
			*max_len = 0;

			/* Power cycle */
			memset(&fixture->fs, 0, sizeof(fixture->fs));
			(void)setup();
			zassert_equal(zms_mount(&fixture->fs), 0,
				      "remount failed (cut %u torn %u)", cut, torn);

			zassert_equal(zms_read(&fixture->fs, PD_ID_KEEP, rd, sizeof(rd)),
				      sizeof(keep), "kept entry lost (cut %u torn %u)", cut, torn);
			zassert_mem_equal(rd, keep, sizeof(keep));

			zassert_equal(zms_delete_physical(&fixture->fs, PD_ID_BIG), 0);
			zassert_equal(zms_delete_physical(&fixture->fs, PD_ID_SMALL), 0);
			pd_check_scrubbed(&fixture->fs, cut, torn);
			zassert_equal(zms_read(&fixture->fs, PD_ID_BIG, rd, sizeof(rd)), -ENOENT);
			zassert_equal(zms_read(&fixture->fs, PD_ID_SMALL, rd, sizeof(rd)),
				      -ENOENT);

			/* Still usable */
			zassert_equal(zms_write(&fixture->fs, 50, keep, sizeof(keep)),
				      sizeof(keep));
			zassert_equal(zms_clear(&fixture->fs), 0);
		}
	}
}
#endif /* CONFIG_TEST_ZMS_SIMULATOR */
#define PD_IN_ATE      BIT(0) /* data stored inside the ATE */
#define PD_REWRITE     BIT(1) /* write the ID again after the delete */
#define PD_CLOSE_FIRST BIT(2) /* the versions are in a closed sector when they are deleted */
#define PD_HIST        BIT(3) /* erase the old versions and keep the newest one */

/* The cycle count of 64-bit IDs is a uint8_t that wraps */
static uint32_t cycles_delta(uint32_t after, uint32_t before)
{
	return IS_ENABLED(CONFIG_ZMS_ID_64BIT) ? (uint8_t)(after - before) : after - before;
}

/* Write versions of an entry in sector 0, delete it and recycle sector 0. Return how much the
 * cycle count of sector 0 grew.
 */
static uint32_t pd_cycles_of_one_recycle(struct zms_fixture *fixture, bool physical,
					 uint32_t flags)
{
	struct zms_fs *fs = &fixture->fs;
	uint8_t val[40];
	uint32_t before;
	uint32_t after;
	size_t len = (flags & PD_IN_ATE) ? ZMS_DATA_IN_ATE_SIZE : sizeof(val);

	fs->sector_count = 3;
	zassert_equal(zms_mount(fs), 0);
	zassert_equal(zms_clear(fs), 0);
	zassert_equal(zms_mount(fs), 0);
	zassert_equal(zms_get_sector_num_cycles(fs, 0, &before), 0);

	for (int i = 1; i <= 2; i++) {
		memset(val, 0xC0 + i, sizeof(val));
		zassert_equal(zms_write(fs, 60, val, len), len);
	}
	zassert_equal(zms_write(fs, 61, val, sizeof(val)), sizeof(val));

	if (flags & PD_CLOSE_FIRST) {
		zassert_equal(zms_sector_use_next(fs), 0);
	}

	if (physical) {
		zassert_equal((flags & PD_HIST) ? zms_delete_physical_hist(fs, 60, 0)
						: zms_delete_physical(fs, 60), 0);
	} else {
		zassert_equal(zms_delete(fs, 60), 0);
	}

	if (flags & PD_REWRITE) {
		memset(val, 0xE0, sizeof(val));
		zassert_equal(zms_write(fs, 60, val, len), len);
	}

	/* sector 0 is closed, then erased by the garbage collection of the next advance */
	zassert_equal(zms_sector_use_next(fs), 0);
	if (!(flags & PD_CLOSE_FIRST)) {
		zassert_equal(zms_sector_use_next(fs), 0);
	}
	zassert_equal(zms_get_sector_num_cycles(fs, 0, &after), 0);

	return cycles_delta(after, before);
}

/* The scrub writes memory cells a second time: it must count as one more cycle of the sector,
 * and only one whatever the number of entries scrubbed, even if the ID is written again before
 * the sector is erased. On a device that does not erase, the garbage collection already counts
 * this write for every recycled sector, so the scrub of the entries adds nothing.
 */
ZTEST_F(zms, test_zms_delete_physical_cycle_count)
{
	static const uint32_t cases[] = {
		0,
		PD_IN_ATE,
		PD_REWRITE,
		PD_IN_ATE | PD_REWRITE,
		PD_CLOSE_FIRST,
		PD_CLOSE_FIRST | PD_REWRITE,
		PD_CLOSE_FIRST | PD_IN_ATE | PD_REWRITE,
		PD_HIST,
		PD_HIST | PD_IN_ATE,
		PD_HIST | PD_CLOSE_FIRST,
	};

	for (int i = 0; i < ARRAY_SIZE(cases); i++) {
		uint32_t regular = pd_cycles_of_one_recycle(fixture, false, cases[i]);
		uint32_t scrubbed = pd_cycles_of_one_recycle(fixture, true, cases[i]);

		zassert_true(regular > 0, "sector 0 was not recycled (flags 0x%x)", cases[i]);
		zassert_equal(scrubbed, regular + (flash_erases(&fixture->fs) ? 1U : 0U),
			      "flags 0x%x: %u vs %u", cases[i], scrubbed, regular);
	}
}

/* The ATE of the last entry written in the open sector is overwritten: the mount must still
 * recover the data write address, otherwise new data would be written over scrubbed bytes.
 */
ZTEST_F(zms, test_zms_delete_physical_data_end_recovery)
{
	struct zms_fs *fs = &fixture->fs;
	uint8_t first[40];
	uint8_t last[40];
	uint8_t next[40];
	uint8_t rd[40];

	memset(first, 0x11, sizeof(first));
	memset(last, 0x22, sizeof(last));
	memset(next, 0x33, sizeof(next));

	zassert_equal(zms_mount(fs), 0);
	zassert_equal(zms_write(fs, 70, first, sizeof(first)), sizeof(first));
	zassert_equal(zms_write(fs, 71, last, sizeof(last)), sizeof(last));
	zassert_equal(zms_delete_physical(fs, 71), 0);
	zassert_equal(count_in_flash(fs, last, sizeof(last)), 0);

	/* Power cycle */
	memset(fs, 0, sizeof(*fs));
	(void)setup();
	zassert_equal(zms_mount(fs), 0);

	zassert_equal(zms_write(fs, 72, next, sizeof(next)), sizeof(next));
	zassert_equal(zms_read(fs, 70, rd, sizeof(rd)), sizeof(first));
	zassert_mem_equal(rd, first, sizeof(first));
	zassert_equal(zms_read(fs, 72, rd, sizeof(rd)), sizeof(next));
	zassert_mem_equal(rd, next, sizeof(next), "new data written over scrubbed data");
	zassert_equal(zms_read(fs, 71, rd, sizeof(rd)), -ENOENT);
}
static int flash_sim_erase_calls_find(struct stats_hdr *hdr, void *arg, const char *name,
				      uint16_t off)
{
	if (!strcmp(name, "flash_erase_calls")) {
		uint32_t **flash_erase_stat = (uint32_t **)arg;
		*flash_erase_stat = (uint32_t *)((uint8_t *)hdr + off);
	}

	return 0;
}

/* Power loss at every flash write of the garbage collection of a sector holding scrubbed data.
 * The mount completes the erase and the extra write must be accounted for in all cases: when the
 * garbage collection is restarted, and when it is only the erase that is completed. Erases that
 * the power loss would have prevented are blocked in the simulator.
 */
ZTEST_F(zms, test_zms_delete_physical_cycle_count_power_loss)
{
	struct zms_fs *fs = &fixture->fs;
	uint32_t *write_calls;
	uint32_t *erase_calls;
	uint32_t *max_write_calls;
	uint32_t *max_erase_calls;
	uint32_t *max_len;
	uint32_t total_writes = 0;
	uint32_t regular = 0;
	uint32_t expected;
	uint8_t val[40];
	uint32_t before;
	uint32_t after;

	stats_walk(fixture->sim_thresholds, flash_sim_max_write_calls_find, &max_write_calls);
	stats_walk(fixture->sim_stats, flash_sim_write_calls_find, &write_calls);
	stats_walk(fixture->sim_stats, flash_sim_erase_calls_find, &erase_calls);
	max_erase_calls = max_write_calls + 1;
	max_len = max_write_calls + 2;

	/* phase 0: regular delete, phase 1: physical delete */
	for (int phase = 0; phase < 2; phase++) {
		for (uint32_t cut = 0; cut <= total_writes; cut++) {
			fs->sector_count = 3;
			zassert_equal(zms_mount(fs), 0);
			zassert_equal(zms_clear(fs), 0);
			zassert_equal(zms_mount(fs), 0);
			zassert_equal(zms_get_sector_num_cycles(fs, 0, &before), 0);

			memset(val, 0xC1, sizeof(val));
			zassert_equal(zms_write(fs, 60, val, sizeof(val)), sizeof(val));
			memset(val, 0xC2, sizeof(val));
			zassert_equal(zms_write(fs, 60, val, sizeof(val)), sizeof(val));
			zassert_equal(zms_write(fs, 61, val, sizeof(val)), sizeof(val));
			zassert_equal(phase ? zms_delete_physical(fs, 60) : zms_delete(fs, 60), 0);
			zassert_equal(zms_sector_use_next(fs), 0);

			/* This advance garbage collects sector 0 */
			*write_calls = 0;
			*erase_calls = 0;
			if (cut > 0) {
				*max_write_calls = cut;
				*max_len = 0;
				*max_erase_calls = 1;
			}
			(void)zms_sector_use_next(fs);
			if (cut == 0) {
				total_writes = *write_calls;
			}
			*max_write_calls = 0;
			*max_erase_calls = 0;

			/* Power cycle */
			memset(fs, 0, sizeof(*fs));
			(void)setup();
			fs->sector_count = 3;
			zassert_equal(zms_mount(fs), 0, "remount failed");
			zassert_equal(zms_get_sector_num_cycles(fs, 0, &after), 0);

			if (cut == 0 && phase == 0) {
				regular = cycles_delta(after, before);
				zassert_true(regular > 0, "sector 0 was not recycled");
			}
			if (cut == total_writes) {
				/* Only the erase and the empty ATE are missing, the mount finishes
				 * the garbage collection from its gc_done ATE.
				 */
				zassert_not_equal(after, before, "sector 0 was not recycled");
			}
			if (after == before) {
				/* The power loss came before the garbage collection started */
				continue;
			}
			expected = regular + ((phase && flash_erases(fs)) ? 1U : 0U);
			zassert_equal(cycles_delta(after, before), expected,
				      "phase %d cut %u/%u: %u cycles, expected %u", phase, cut,
				      total_writes, cycles_delta(after, before), expected);
		}
	}
}

#define PD_GC_SECRET_ID 80
#define PD_GC_KEEP_ID   81
#define PD_GC_LIVE_ID   82

/* Open the sector 0 again after it was recycled, so that the ATEs of its new cycle overwrite the
 * ones of the old cycle.
 */
#define PD_GC_REOPEN BIT(0)

/* Count the write blocks of the area [from, to) of a sector that hold something else than the
 * erase value or the scrub value only: the ones that hold data. The number of the blocks that
 * hold the erase value only is returned in erased, when it is not NULL.
 */
static uint32_t pd_dirty_blocks(struct zms_fs *fs, uint32_t sector, uint32_t from, uint32_t to,
				uint32_t *erased)
{
	uint8_t erase_value = fs->flash_parameters->erase_value;
	size_t wbs = fs->flash_parameters->write_block_size;
	uint8_t buf[ZMS_BLOCK_SIZE];
	uint32_t count = 0;
	off_t base = fs->offset + (off_t)sector * fs->sector_size;

	if (erased != NULL) {
		*erased = 0;
	}

	for (uint32_t off = from; off + wbs <= to; off += wbs) {
		bool clean_erased = true;
		bool clean_scrubbed = true;

		zassert_equal(flash_read(fs->flash_device, base + off, buf, wbs), 0);
		for (size_t i = 0; i < wbs; i++) {
			clean_erased = clean_erased && (buf[i] == erase_value);
			clean_scrubbed = clean_scrubbed && (buf[i] == (uint8_t)~erase_value);
		}
		if (!clean_erased && !clean_scrubbed) {
			count++;
		} else if (clean_erased && (erased != NULL)) {
			(*erased)++;
		}
	}

	return count;
}

/* Leave data of a deleted entry and of an old version in sector 0, and fill the sectors up to the
 * advance that garbage collects sector 0. The entry is deleted with zms_delete(), not with
 * zms_delete_physical(). On a device that does not erase, the data would stay in the flash when
 * the sector is recycled, with no ATE that designates it.
 */
static void pd_gc_fill(struct zms_fs *fs)
{
	uint8_t secret[48];
	uint8_t keep[48];
	uint8_t live[48];

	memset(secret, 0xD7, sizeof(secret));
	memset(keep, 0x77, sizeof(keep));
	memset(live, 0x44, sizeof(live));

	fs->sector_count = 3;
	zassert_equal(zms_mount(fs), 0);
	zassert_equal(zms_clear(fs), 0);
	zassert_equal(zms_mount(fs), 0);

	zassert_equal(zms_write(fs, PD_GC_SECRET_ID, secret, sizeof(secret)), sizeof(secret));
	zassert_equal(zms_write(fs, PD_GC_SECRET_ID, secret, sizeof(secret)), sizeof(secret));
	zassert_equal(zms_write(fs, PD_GC_KEEP_ID, keep, sizeof(keep)), sizeof(keep));
	zassert_equal(zms_delete(fs, PD_GC_SECRET_ID), 0);

	/* Sector 0 is closed, an entry is written in sector 1 */
	zassert_equal(zms_sector_use_next(fs), 0);
	zassert_equal(zms_write(fs, PD_GC_LIVE_ID, live, sizeof(live)), sizeof(live));
	zassert_true(count_in_flash(fs, secret, 16) > 0);
}

/* The advance that garbage collects sector 0, and the writes that open it again */
static void pd_gc_finish(struct zms_fs *fs, uint32_t flags)
{
	uint8_t small[ZMS_DATA_IN_ATE_SIZE];

	memset(small, 0x5E, sizeof(small));

	zassert_equal(zms_sector_use_next(fs), 0);

	if (flags & PD_GC_REOPEN) {
		/* Sector 0 is open again: only small entries are written, they overwrite the ATEs
		 * at the end of the sector but not its data area.
		 */
		zassert_equal(zms_sector_use_next(fs), 0);
		for (int i = 0; i < 3; i++) {
			zassert_equal(zms_write(fs, 100 + i, small, sizeof(small)),
				      sizeof(small));
		}
	}
}

/* Nothing of the earlier cycle of sector 0 is left, the entries that are not deleted are intact */
static void pd_gc_check(struct zms_fs *fs, uint32_t flags, uint32_t cut, uint32_t torn)
{
	uint8_t secret[48];
	uint8_t keep[48];
	uint8_t live[48];
	uint8_t rd[48];
	uint32_t erased;
	/* When sector 0 is open again, it holds the entries moved by the garbage collection of
	 * sector 1: the check covers the free space between its data and its ATEs.
	 */
	uint32_t area_start = (flags & PD_GC_REOPEN) ? (uint32_t)SECTOR_OFFSET(fs->data_wra) : 0U;
	uint32_t area_end = (flags & PD_GC_REOPEN)
				    ? (uint32_t)SECTOR_OFFSET(fs->ate_wra + fs->ate_size)
				    : (uint32_t)(fs->sector_size - 2U * fs->ate_size);

	memset(secret, 0xD7, sizeof(secret));
	memset(keep, 0x77, sizeof(keep));
	memset(live, 0x44, sizeof(live));

	zassert_equal(count_in_flash(fs, secret, 16), 0, "flags 0x%x: data left (cut %u torn %u)",
		      flags, cut, torn);
	zassert_equal(pd_dirty_blocks(fs, 0, area_start, area_end, &erased), 0,
		      "flags 0x%x: sector 0 not clean (cut %u torn %u)", flags, cut, torn);
	/* The blocks that hold the erase value are not written: they hold no data */
	zassert_true(erased > 0, "flags 0x%x: no block left erased (cut %u torn %u)", flags, cut,
		     torn);
	zassert_equal(zms_read(fs, PD_GC_KEEP_ID, rd, sizeof(rd)), sizeof(keep),
		      "kept entry lost (cut %u torn %u)", cut, torn);
	zassert_mem_equal(rd, keep, sizeof(keep));
	zassert_equal(zms_read(fs, PD_GC_SECRET_ID, rd, sizeof(rd)), -ENOENT);
	zassert_equal(zms_read(fs, PD_GC_LIVE_ID, rd, sizeof(rd)), sizeof(live),
		      "live entry lost (cut %u torn %u)", cut, torn);
	zassert_mem_equal(rd, live, sizeof(live));
}

/* A sector that the garbage collection recycles holds nothing of its former cycle, whatever the
 * entry: on a device that does not erase, the garbage collection overwrites it.
 */
ZTEST_F(zms, test_zms_gc_scrub)
{
	struct zms_fs *fs = &fixture->fs;
	uint8_t next[48];
	uint8_t rd[48];
	uint32_t before;
	uint32_t after;

	memset(next, 0x33, sizeof(next));

	for (uint32_t flags = 0; flags <= PD_GC_REOPEN; flags++) {
		pd_gc_fill(fs);
		zassert_equal(zms_get_sector_num_cycles(fs, 0, &before), 0);
		pd_gc_finish(fs, flags);
		zassert_equal(zms_get_sector_num_cycles(fs, 0, &after), 0);
		zassert_true(after > before, "sector 0 was not recycled");

		pd_gc_check(fs, flags, 0, 0);
		/* The file system is consistent and the scrubbed area is writable again */
		zassert_equal(zms_mount(fs), 0, "remount failed");
		pd_gc_check(fs, flags, 0, 0);
		zassert_equal(zms_write(fs, 70, next, sizeof(next)), sizeof(next));
		zassert_equal(zms_read(fs, 70, rd, sizeof(rd)), sizeof(next));
		zassert_mem_equal(rd, next, sizeof(next));
		zassert_equal(zms_clear(fs), 0);
	}
}

/* zms_clear() leaves nothing of the data in the storage, on a device that does not erase as
 * well, and counts the extra write of the sector like a recycle does.
 */
ZTEST_F(zms, test_zms_clear_scrub)
{
	struct zms_fs *fs = &fixture->fs;
	uint8_t secret[48];
	uint8_t rd[48];
	uint32_t before;
	uint32_t after;

	memset(secret, 0xD7, sizeof(secret));

	fs->sector_count = 3;
	zassert_equal(zms_mount(fs), 0);
	zassert_equal(zms_write(fs, PD_GC_SECRET_ID, secret, sizeof(secret)), sizeof(secret));
	zassert_equal(zms_delete(fs, PD_GC_SECRET_ID), 0);
	zassert_equal(zms_sector_use_next(fs), 0);
	zassert_equal(zms_write(fs, PD_GC_LIVE_ID, secret, sizeof(secret)), sizeof(secret));
	zassert_true(count_in_flash(fs, secret, 16) > 0);
	zassert_equal(zms_get_sector_num_cycles(fs, 0, &before), 0);

	zassert_equal(zms_clear(fs), 0);
	zassert_equal(zms_mount(fs), 0);

	zassert_equal(count_in_flash(fs, secret, 16), 0, "data left after zms_clear");
	zassert_equal(zms_read(fs, PD_GC_LIVE_ID, rd, sizeof(rd)), -ENOENT);
	zassert_equal(zms_get_sector_num_cycles(fs, 0, &after), 0);
	zassert_equal(cycles_delta(after, before), cycles_per_recycle(fs),
		      "cycle count of sector 0: before %u after %u", before, after);
}

/* Number of flash writes of the garbage collection of sector 0, which holds two versions of an
 * entry that is deleted before.
 */
static uint32_t pd_gc_writes(struct zms_fixture *fixture, bool physical)
{
	struct zms_fs *fs = &fixture->fs;
	uint32_t *write_calls;
	uint32_t writes;
	uint8_t val[48];

	stats_walk(fixture->sim_stats, flash_sim_write_calls_find, &write_calls);

	memset(val, 0xA6, sizeof(val));
	fs->sector_count = 3;
	zassert_equal(zms_mount(fs), 0);
	zassert_equal(zms_clear(fs), 0);
	zassert_equal(zms_mount(fs), 0);
	zassert_equal(zms_write(fs, 60, val, sizeof(val)), sizeof(val));
	zassert_equal(zms_write(fs, 60, val, sizeof(val)), sizeof(val));
	zassert_equal(zms_write(fs, 61, val, sizeof(val)), sizeof(val));
	zassert_equal(physical ? zms_delete_physical(fs, 60) : zms_delete(fs, 60), 0);
	zassert_equal(zms_sector_use_next(fs), 0);
	zassert_equal(zms_write(fs, 62, val, sizeof(val)), sizeof(val));

	*write_calls = 0;
	zassert_equal(zms_sector_use_next(fs), 0);
	writes = *write_calls;
	zassert_equal(zms_clear(fs), 0);

	return writes;
}

/* The blocks that are already scrubbed are not written again by the garbage collection: it
 * writes less when zms_delete_physical() already overwrote the entry.
 */
ZTEST_F(zms, test_zms_gc_scrub_skips_clean_blocks)
{
	uint32_t regular;
	uint32_t physical;

	if (flash_erases(&fixture->fs)) {
		ztest_test_skip();
	}

	regular = pd_gc_writes(fixture, false);
	physical = pd_gc_writes(fixture, true);

	zassert_true(physical + 4U <= regular,
		     "%u writes after a physical delete, %u after a delete", physical, regular);
}

/* Power loss at every write of the garbage collection of sector 0, dropped and torn. When the
 * mount completes the garbage collection, the sector holds nothing of its former cycle and the
 * extra write is accounted for as with an uninterrupted garbage collection.
 */
ZTEST_F(zms, test_zms_gc_scrub_power_loss)
{
	struct zms_fs *fs = &fixture->fs;
	uint32_t *write_calls;
	uint32_t *max_write_calls;
	uint32_t *max_len;
	uint32_t total_writes;
	uint32_t step;
	uint32_t before;
	uint32_t after;
	uint32_t regular;

	if (flash_erases(fs)) {
		ztest_test_skip();
	}

	stats_walk(fixture->sim_thresholds, flash_sim_max_write_calls_find, &max_write_calls);
	stats_walk(fixture->sim_stats, flash_sim_write_calls_find, &write_calls);
	max_len = max_write_calls + 2;

	/* Measure the flash writes and the cycles of an uninterrupted garbage collection */
	pd_gc_fill(fs);
	zassert_equal(zms_get_sector_num_cycles(fs, 0, &before), 0);
	*write_calls = 0;
	pd_gc_finish(fs, 0);
	total_writes = *write_calls;
	zassert_equal(zms_get_sector_num_cycles(fs, 0, &after), 0);
	regular = cycles_delta(after, before);
	zassert_equal(regular, cycles_per_recycle(fs));
	zassert_true(total_writes > 8, "unexpected number of writes: %u", total_writes);
	zassert_equal(zms_clear(fs), 0);

	step = MAX(1U, total_writes / 48U);
	for (uint32_t torn = 0; torn <= 3; torn += 3) {
		for (uint32_t cut = 1; cut <= total_writes; cut += step) {
			pd_gc_fill(fs);
			zassert_equal(zms_get_sector_num_cycles(fs, 0, &before), 0);

			*write_calls = 0;
			*max_write_calls = cut;
			*max_len = torn;
			(void)zms_sector_use_next(fs);
			*max_write_calls = 0;
			*max_len = 0;

			/* Power cycle */
			memset(fs, 0, sizeof(*fs));
			(void)setup();
			fs->sector_count = 3;
			zassert_equal(zms_mount(fs), 0, "remount failed (cut %u torn %u)", cut,
				      torn);
			zassert_equal(zms_get_sector_num_cycles(fs, 0, &after), 0);

			if (after == before) {
				/* The power loss came before the garbage collection started */
				zassert_equal(zms_clear(fs), 0);
				continue;
			}

			zassert_equal(cycles_delta(after, before), regular,
				      "cut %u torn %u: %u cycles", cut, torn,
				      cycles_delta(after, before));
			pd_gc_check(fs, 0, cut, torn);
			zassert_equal(zms_clear(fs), 0);
		}
	}
}
#define PH_ID      120
#define PH_ID_KEEP 121

/* Write count versions of PH_ID, version i holding the byte 0xE0 + i */
static void ph_write_versions(struct zms_fs *fs, int count, bool last_in_ate)
{
	uint8_t big[48];
	uint8_t small[ZMS_DATA_IN_ATE_SIZE];

	for (int i = 1; i <= count; i++) {
		if (last_in_ate && (i == count)) {
			memset(small, 0xE0 + i, sizeof(small));
			zassert_equal(zms_write(fs, PH_ID, small, sizeof(small)), sizeof(small));
		} else {
			memset(big, 0xE0 + i, sizeof(big));
			zassert_equal(zms_write(fs, PH_ID, big, sizeof(big)), sizeof(big));
		}
	}
}

/* Version i is in the flash if its pattern is, whatever its size */
static bool ph_in_flash(struct zms_fs *fs, int version)
{
	uint8_t pattern[ZMS_DATA_IN_ATE_SIZE];

	memset(pattern, 0xE0 + version, sizeof(pattern));

	return count_in_flash(fs, pattern, sizeof(pattern)) > 0;
}

/* Check which versions are left in the flash, the newest one is the last */
static void ph_check_versions(struct zms_fs *fs, int count, int left_from, int left_to)
{
	uint8_t rd[48];

	for (int i = 1; i <= count; i++) {
		bool expected = (i >= left_from && i <= left_to) || (i == count);

		zassert_equal(ph_in_flash(fs, i), expected, "version %d: expected %d", i, expected);
	}

	/* The newest version is still readable */
	zassert_equal(zms_read(fs, PH_ID, rd, sizeof(rd)) > 0, true);
	zassert_equal(rd[0], 0xE0 + count);
}

ZTEST_F(zms, test_zms_delete_physical_hist)
{
	struct zms_fs *fs = &fixture->fs;
	uint8_t keep[48];
	uint8_t rd[48];

	memset(keep, 0x77, sizeof(keep));

	zassert_equal(zms_mount(fs), 0);
	zassert_equal(zms_write(fs, PH_ID_KEEP, keep, sizeof(keep)), sizeof(keep));

	/* Invalid arguments */
	zassert_equal(zms_delete_physical_hist(fs, PH_ID, -2), -EINVAL);
	zassert_equal(zms_delete_physical_hist(fs, ZMS_HEAD_ID, 0), -EINVAL);
	zassert_equal(zms_delete_physical_hist(NULL, PH_ID, 0), -EINVAL);

	/* 0: all the old versions go, the newest stays */
	ph_write_versions(fs, 4, false);
	zassert_equal(zms_delete_physical_hist(fs, PH_ID, 0), 0);
	ph_check_versions(fs, 4, 0, 0);
	zassert_equal(zms_read_hist(fs, PH_ID, rd, sizeof(rd), 1), -ENOENT);
	/* Idempotent */
	zassert_equal(zms_delete_physical_hist(fs, PH_ID, 0), 0);
	zassert_equal(zms_delete_physical_hist(fs, PH_ID, 0), 0);
	ph_check_versions(fs, 4, 0, 0);

	/* The newest version in the ATE */
	zassert_equal(zms_delete_physical(fs, PH_ID), 0);
	ph_write_versions(fs, 3, true);
	zassert_equal(zms_delete_physical_hist(fs, PH_ID, 0), 0);
	ph_check_versions(fs, 3, 0, 0);

	/* n > 0: the n versions that precede the newest one go, the others stay */
	zassert_equal(zms_delete_physical(fs, PH_ID), 0);
	ph_write_versions(fs, 4, false);
	zassert_equal(zms_delete_physical_hist(fs, PH_ID, 2), 0);
	ph_check_versions(fs, 4, 1, 1);
	zassert_equal(zms_read_hist(fs, PH_ID, rd, sizeof(rd), 1), sizeof(rd));
	zassert_equal(rd[0], 0xE1, "the oldest version must be the next one in history");
	zassert_equal(zms_delete_physical_hist(fs, PH_ID, 5), 0);
	ph_check_versions(fs, 4, 0, 0);

	/* The newest state is a delete: every version before it is an old one */
	ph_write_versions(fs, 3, false);
	zassert_equal(zms_delete(fs, PH_ID), 0);
	zassert_equal(zms_delete_physical_hist(fs, PH_ID, 0), 0);
	for (int i = 1; i <= 3; i++) {
		zassert_false(ph_in_flash(fs, i), "version %d left", i);
	}
	zassert_equal(zms_read(fs, PH_ID, rd, sizeof(rd)), -ENOENT);

	/* -1 is zms_delete_physical() */
	ph_write_versions(fs, 3, false);
	zassert_equal(zms_delete_physical_hist(fs, PH_ID, -1), 0);
	for (int i = 1; i <= 3; i++) {
		zassert_false(ph_in_flash(fs, i), "version %d left", i);
	}
	zassert_equal(zms_read(fs, PH_ID, rd, sizeof(rd)), -ENOENT);

	zassert_equal(zms_read(fs, PH_ID_KEEP, rd, sizeof(rd)), sizeof(keep));
	zassert_mem_equal(rd, keep, sizeof(keep));

	/* Remount */
	zassert_equal(zms_mount(fs), 0);
	zassert_equal(zms_read(fs, PH_ID_KEEP, rd, sizeof(rd)), sizeof(keep));
	zassert_mem_equal(rd, keep, sizeof(keep));
}

/* The newest version is a small one: the end of the data is only known from the ATE of the
 * version that is erased, so the mount must recover it from the marker ATE, otherwise new data
 * would be written over erased bytes.
 */
ZTEST_F(zms, test_zms_delete_physical_hist_data_end_recovery)
{
	struct zms_fs *fs = &fixture->fs;
	uint8_t next[40];
	uint8_t rd[40];

	memset(next, 0x33, sizeof(next));

	zassert_equal(zms_mount(fs), 0);
	ph_write_versions(fs, 2, true);
	zassert_equal(zms_delete_physical_hist(fs, PH_ID, 0), 0);
	ph_check_versions(fs, 2, 0, 0);

	/* Power cycle */
	memset(fs, 0, sizeof(*fs));
	(void)setup();
	zassert_equal(zms_mount(fs), 0);

	zassert_equal(zms_write(fs, 72, next, sizeof(next)), sizeof(next));
	zassert_equal(zms_read(fs, 72, rd, sizeof(rd)), sizeof(next));
	zassert_mem_equal(rd, next, sizeof(next), "new data written over erased data");
	zassert_equal(zms_read(fs, PH_ID, rd, sizeof(rd)), ZMS_DATA_IN_ATE_SIZE);
	zassert_equal(rd[0], 0xE2);
}

#ifdef CONFIG_TEST_ZMS_SIMULATOR
/* Power loss at every flash write of zms_delete_physical_hist(), dropped and torn: the newest
 * version and the other entries stay intact and a second call finishes the erasure.
 */
ZTEST_F(zms, test_zms_delete_physical_hist_power_loss)
{
	struct zms_fs *fs = &fixture->fs;
	uint32_t *write_calls;
	uint32_t *max_write_calls;
	uint32_t *max_len;
	uint32_t total_writes;
	uint8_t keep[48];
	uint8_t rd[48];

	memset(keep, 0x77, sizeof(keep));

	stats_walk(fixture->sim_thresholds, flash_sim_max_write_calls_find, &max_write_calls);
	stats_walk(fixture->sim_stats, flash_sim_write_calls_find, &write_calls);
	max_len = max_write_calls + 2;

	zassert_equal(zms_mount(fs), 0);
	zassert_equal(zms_write(fs, PH_ID_KEEP, keep, sizeof(keep)), sizeof(keep));
	ph_write_versions(fs, 4, true);
	*write_calls = 0;
	zassert_equal(zms_delete_physical_hist(fs, PH_ID, 0), 0);
	total_writes = *write_calls;
	zassert_true(total_writes > 4, "unexpected number of writes: %u", total_writes);
	zassert_equal(zms_clear(fs), 0);

	for (uint32_t torn = 0; torn <= 3; torn += 3) {
		for (uint32_t cut = 1; cut <= total_writes; cut++) {
			zassert_equal(zms_mount(fs), 0);
			zassert_equal(zms_write(fs, PH_ID_KEEP, keep, sizeof(keep)), sizeof(keep));
			ph_write_versions(fs, 4, true);

			*write_calls = 0;
			*max_write_calls = cut;
			*max_len = torn;
			(void)zms_delete_physical_hist(fs, PH_ID, 0);
			*max_write_calls = 0;
			*max_len = 0;

			/* Power cycle */
			memset(fs, 0, sizeof(*fs));
			(void)setup();
			zassert_equal(zms_mount(fs), 0,
				      "remount failed (cut %u torn %u)", cut, torn);

			zassert_equal(zms_read(fs, PH_ID_KEEP, rd, sizeof(rd)), sizeof(keep),
				      "kept entry lost (cut %u torn %u)", cut, torn);
			zassert_mem_equal(rd, keep, sizeof(keep));
			zassert_equal(zms_read(fs, PH_ID, rd, sizeof(rd)), ZMS_DATA_IN_ATE_SIZE,
				      "newest version lost (cut %u torn %u)", cut, torn);
			zassert_equal(rd[0], 0xE4);

			zassert_equal(zms_delete_physical_hist(fs, PH_ID, 0), 0);
			ph_check_versions(fs, 4, 0, 0);

			/* Still usable */
			zassert_equal(zms_write(fs, 50, keep, sizeof(keep)), sizeof(keep));
			zassert_equal(zms_clear(fs), 0);
		}
	}
}
#endif /* CONFIG_TEST_ZMS_SIMULATOR */
#endif /* CONFIG_ZMS_PHYSICAL_DELETE */
