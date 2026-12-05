/*
 * Copyright (c) 2026 Aaron Paterson
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "fcb_test.h"

/*
 * Sector ids are 16-bit and count up with each new active sector, so the
 * sector started after the one with id 0x7fff has id 0x8000. After a reset,
 * fcb_init() has to find the sector with id 0x8000 as the newest.
 */
ZTEST(fcb_test_with_2sectors_set, test_fcb_id_wrap)
{
	struct fcb *fcbp;
	struct flash_sector *newest;
	struct fcb_entry loc;
	uint8_t test_data[128] = {0};
	int rc;

	fcbp = &test_fcb;

	/*
	 * With one sector in use, each rotation erases the active sector and
	 * starts the next one with the next id.
	 */
	while (fcbp->f_active_id != 0x7fff) {
		rc = fcb_rotate(fcbp);
		zassert_true(rc == 0, "fcb_rotate call failure");
	}

	/*
	 * Fill the sector with id 0x7fff until an append starts the sector
	 * with id 0x8000.
	 */
	while (fcbp->f_active_id == 0x7fff) {
		rc = fcb_append(fcbp, sizeof(test_data), &loc);
		zassert_true(rc == 0, "fcb_append call failure");

		rc = flash_area_write(fcbp->fap, FCB_ENTRY_FA_DATA_OFF(loc),
				      test_data, sizeof(test_data));
		zassert_true(rc == 0, "flash_area_write call failure");

		rc = fcb_append_finish(fcbp, &loc);
		zassert_true(rc == 0, "fcb_append_finish call failure");
	}
	zassert_true(fcbp->f_active_id == 0x8000,
		     "the next sector's id should be 0x8000");
	newest = fcbp->f_active.fe_sector;

	/*
	 * Pretend reset
	 */
	(void)memset(fcbp, 0, sizeof(*fcbp));
	fcbp->f_sector_cnt = 2U;
	fcbp->f_sectors = test_fcb_sector;

	rc = fcb_init(TEST_FCB_FLASH_AREA_ID, fcbp);
	zassert_true(rc == 0, "fcb_init call failure");
	zassert_equal(fcbp->f_active_id, 0x8000,
		      "fcb_init found id 0x%x as the newest", fcbp->f_active_id);
	zassert_equal_ptr(fcbp->f_active.fe_sector, newest,
			  "fcb_init found the wrong sector as the newest");
	zassert_true(fcbp->f_oldest != newest,
		     "fcb_init found the newest sector as the oldest");
}
