/*
 * Copyright (c) 2026 Harsimranjeet Singh
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/stats/stats.h>

#include "fcb_test.h"

/* Only the flash simulator can cut power, real flash boards skip these tests */
#ifdef CONFIG_FLASH_SIMULATOR_STATS

/*
 * These tests cut power in the middle of a flash write using the flash
 * simulator: the write numbered max_write_calls keeps only its first
 * max_len bytes, and every write after it is dropped.
 */

static uint32_t *write_calls;
static uint32_t *max_write_calls;
static uint32_t *max_len;

static int find_sim_stat(struct stats_hdr *hdr, void *arg, const char *name, uint16_t off)
{
	uint32_t *stat = (uint32_t *)((uint8_t *)hdr + off);

	if (strcmp(name, "flash_write_calls") == 0) {
		write_calls = stat;
	} else if (strcmp(name, "max_write_calls") == 0) {
		max_write_calls = stat;
	} else if (strcmp(name, "max_len") == 0) {
		max_len = stat;
	}

	return 0;
}

/* Cut power during the next flash write, keeping only its first bytes. */
static void cut_power_on_next_write(uint32_t bytes)
{
	*max_len = bytes;
	*max_write_calls = *write_calls + 1;
}

static void restore_power(void)
{
	*max_write_calls = 0;
	*max_len = 0;
}

/* Throw away the FCB state in RAM, like a reboot, and init it again. */
static int reboot_fcb(struct fcb *fcbp)
{
	uint8_t sector_cnt = fcbp->f_sector_cnt;

	memset(fcbp, 0, sizeof(*fcbp));
	fcbp->f_sector_cnt = sector_cnt;
	fcbp->f_sectors = test_fcb_sector;

	return fcb_init(TEST_FCB_FLASH_AREA_ID, fcbp);
}

/* Write one complete entry using the same data pattern as the other tests. */
static void append_entry(struct fcb *fcbp, uint16_t len)
{
	struct fcb_entry loc;
	uint8_t data[64];
	int rc;

	zassert_true(len <= sizeof(data));

	rc = fcb_append(fcbp, len, &loc);
	zassert_equal(rc, 0, "fcb_append failed: %d", rc);

	for (int i = 0; i < len; i++) {
		data[i] = fcb_test_append_data(len, i);
	}

	rc = flash_area_write(fcbp->fap, FCB_ENTRY_FA_DATA_OFF(loc), data, len);
	zassert_equal(rc, 0, "flash_area_write failed: %d", rc);

	rc = fcb_append_finish(fcbp, &loc);
	zassert_equal(rc, 0, "fcb_append_finish failed: %d", rc);
}

/* #121748: power cut while writing the 2 byte length of an entry */
ZTEST(fcb_test_power_loss, test_fcb_torn_len)
{
	struct fcb *fcbp = &test_fcb;
	struct fcb_entry loc;
	int cnt;
	int rc;

	append_entry(fcbp, 32);
	append_entry(fcbp, 33);

	/* 200 bytes needs a 2 byte length, only the first byte gets written */
	cut_power_on_next_write(1);
	rc = fcb_append(fcbp, 200, &loc);
	zassert_equal(rc, 0, "fcb_append failed: %d", rc);
	restore_power();

	rc = reboot_fcb(fcbp);
	zassert_equal(rc, 0, "fcb_init after torn length failed: %d", rc);

	/* the two entries written before the power cut are still there */
	cnt = 32;
	rc = fcb_walk(fcbp, NULL, fcb_test_data_walk_cb, &cnt);
	zassert_equal(rc, 0, "fcb_walk failed: %d", rc);
	zassert_equal(cnt, 34, "entries written before the power cut are missing");

	/* and we can still add new ones */
	append_entry(fcbp, 34);

	cnt = 32;
	rc = fcb_walk(fcbp, NULL, fcb_test_data_walk_cb, &cnt);
	zassert_equal(rc, 0, "fcb_walk failed: %d", rc);
	zassert_equal(cnt, 35, "new entry missing after recovery");
}

/* A cut can also leave the second length byte half written. If the length
 * that comes out still looks valid but runs past the end of the sector,
 * it must be treated as the end of the log too.
 */
ZTEST(fcb_test_power_loss, test_fcb_len_past_sector_end)
{
	struct fcb *fcbp = &test_fcb;
	/* a 246 byte entry has length f6 01. If only bit 7 of the second byte
	 * gets programmed, it reads f6 7f: 118 + 127 * 128 = 16374 bytes, under
	 * FCB_MAX_LEN but past the end of the 16K test sector
	 */
	const uint8_t bad_len[2] = {0xf6, 0x7f};
	int cnt;
	int rc;

	append_entry(fcbp, 32);
	append_entry(fcbp, 33);

	rc = flash_area_write(fcbp->fap,
			      fcbp->f_active.fe_sector->fs_off + fcbp->f_active.fe_elem_off,
			      bad_len, sizeof(bad_len));
	zassert_equal(rc, 0, "flash_area_write failed: %d", rc);

	rc = reboot_fcb(fcbp);
	zassert_equal(rc, 0, "fcb_init after bad length failed: %d", rc);

	cnt = 32;
	rc = fcb_walk(fcbp, NULL, fcb_test_data_walk_cb, &cnt);
	zassert_equal(rc, 0, "fcb_walk failed: %d", rc);
	zassert_equal(cnt, 34, "entries written before the power cut are missing");

	append_entry(fcbp, 34);

	cnt = 32;
	rc = fcb_walk(fcbp, NULL, fcb_test_data_walk_cb, &cnt);
	zassert_equal(rc, 0, "fcb_walk failed: %d", rc);
	zassert_equal(cnt, 35, "new entry missing after recovery");
}

static int count_entries_cb(struct fcb_entry_ctx *entry_ctx, void *arg)
{
	int *count = arg;

	(*count)++;
	return 0;
}

/* Fill the active sector with 32 byte entries until the next one won't fit. */
static int fill_active_sector(struct fcb *fcbp)
{
	int entry_size = fcb_len_in_flash(fcbp, 1) + fcb_len_in_flash(fcbp, 32) +
			 fcb_len_in_flash(fcbp, FCB_CRC_SZ);
	int n = 0;

	while (fcbp->f_active.fe_elem_off + entry_size <= fcbp->f_active.fe_sector->fs_size) {
		append_entry(fcbp, 32);
		n++;
	}

	return n;
}

/* #121749: power cut while writing the header of a new sector */
ZTEST(fcb_test_power_loss, test_fcb_torn_sector_hdr)
{
	struct fcb *fcbp = &test_fcb;
	struct fcb_entry loc;
	int written;
	int cnt;
	int rc;

	written = fill_active_sector(fcbp);
	zassert_true(written > 0);

	/* the next entry needs a new sector, so fcb_append writes the new
	 * sector header first; only 2 bytes of its magic get written
	 */
	cut_power_on_next_write(2);
	rc = fcb_append(fcbp, 32, &loc);
	zassert_equal(rc, 0, "fcb_append failed: %d", rc);
	restore_power();

	rc = reboot_fcb(fcbp);
	zassert_equal(rc, 0, "fcb_init after torn sector header failed: %d", rc);

	/* everything in the full sector is still there */
	cnt = 0;
	rc = fcb_walk(fcbp, NULL, count_entries_cb, &cnt);
	zassert_equal(rc, 0, "fcb_walk failed: %d", rc);
	zassert_equal(cnt, written, "entries written before the power cut are missing");

	/* and the next entry can go into the sector with the torn header */
	append_entry(fcbp, 32);

	cnt = 0;
	rc = fcb_walk(fcbp, NULL, count_entries_cb, &cnt);
	zassert_equal(rc, 0, "fcb_walk failed: %d", rc);
	zassert_equal(cnt, written + 1, "new entry missing after recovery");
}

/* fcb_rotate() erase cut short while other sectors are still unused: the
 * oldest sector is left with a bad header
 */
ZTEST(fcb_test_power_loss, test_fcb_torn_rotate_erase)
{
	struct fcb *fcbp = &test_fcb;
	const uint8_t garbage[2] = {0x12, 0x34};
	int kept;
	int cnt;
	int rc;

	/* sector 0 full (oldest), sector 1 full, one entry in sector 2 */
	fcb_tc_pretest(4, fcbp);
	fill_active_sector(fcbp);
	append_entry(fcbp, 32);
	kept = 1 + fill_active_sector(fcbp);
	append_entry(fcbp, 32);
	kept++;
	zassert_equal(fcbp->f_oldest, &test_fcb_sector[0]);
	zassert_equal(fcbp->f_active.fe_sector, &test_fcb_sector[2]);

	/* the erase of sector 0 stopped with part of the old header left */
	rc = flash_area_flatten(fcbp->fap, test_fcb_sector[0].fs_off, test_fcb_sector[0].fs_size);
	zassert_equal(rc, 0, "flash_area_flatten failed: %d", rc);
	rc = flash_area_write(fcbp->fap, test_fcb_sector[0].fs_off, garbage, sizeof(garbage));
	zassert_equal(rc, 0, "flash_area_write failed: %d", rc);

	rc = reboot_fcb(fcbp);
	zassert_equal(rc, 0, "fcb_init after a cut erase failed: %d", rc);
	zassert_equal(fcbp->f_oldest, &test_fcb_sector[1]);

	cnt = 0;
	rc = fcb_walk(fcbp, NULL, count_entries_cb, &cnt);
	zassert_equal(rc, 0, "fcb_walk failed: %d", rc);
	zassert_equal(cnt, kept, "entries in the other sectors are missing");

	append_entry(fcbp, 32);

	cnt = 0;
	rc = fcb_walk(fcbp, NULL, count_entries_cb, &cnt);
	zassert_equal(rc, 0, "fcb_walk failed: %d", rc);
	zassert_equal(cnt, kept + 1, "new entry missing after recovery");
}

/* A bad header that is not next to the sectors in use can't come from a power cut */
ZTEST(fcb_test_power_loss, test_fcb_bad_sector_hdr_rejected)
{
	struct fcb *fcbp = &test_fcb;
	const uint8_t garbage[4] = {0x12, 0x34, 0x56, 0x78};
	int rc;

	/* only sector 0 is in use, sector 2 is not next to it on either side */
	fcb_tc_pretest(4, fcbp);
	append_entry(fcbp, 32);
	rc = flash_area_write(fcbp->fap, test_fcb_sector[2].fs_off, garbage, sizeof(garbage));
	zassert_equal(rc, 0, "flash_area_write failed: %d", rc);

	rc = reboot_fcb(fcbp);
	zassert_equal(rc, -ENOMSG, "fcb_init should reject the bad sector, got %d", rc);
}

/* A sector that was never ours must still be rejected, the fix must not hide that. */
ZTEST(fcb_test_power_loss, test_fcb_foreign_sector_rejected)
{
	struct fcb *fcbp = &test_fcb;
	const uint8_t garbage[4] = {0x12, 0x34, 0x56, 0x78};
	int rc;

	test_fcb_wipe();
	rc = flash_area_write(fcbp->fap, test_fcb_sector[0].fs_off, garbage, sizeof(garbage));
	zassert_equal(rc, 0, "flash_area_write failed: %d", rc);

	rc = reboot_fcb(fcbp);
	zassert_equal(rc, -ENOMSG, "fcb_init should reject a foreign sector, got %d", rc);
}

static void power_loss_before(void *data)
{
	stats_walk(stats_group_find("flash_sim_stats"), find_sim_stat, NULL);
	stats_walk(stats_group_find("flash_sim_thresholds"), find_sim_stat, NULL);
	zassert_not_null(write_calls);
	zassert_not_null(max_write_calls);
	zassert_not_null(max_len);

	restore_power();
	fcb_tc_pretest(2, &test_fcb);
}

/* restore power even if a test failed half way, so other tests aren't affected */
static void power_loss_after(void *data)
{
	if (max_write_calls != NULL) {
		restore_power();
	}
}

ZTEST_SUITE(fcb_test_power_loss, NULL, NULL, power_loss_before, power_loss_after, NULL);

#endif /* CONFIG_FLASH_SIMULATOR_STATS */
