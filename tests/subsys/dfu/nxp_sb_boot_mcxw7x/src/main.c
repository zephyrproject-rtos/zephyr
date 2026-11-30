/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Build test for the MCX W71/W72 boot ROM backend of the NXP SB staging
 * subsystem. It only has to link every function of the public API against the
 * real backend, so there is nothing to run.
 */

#include <zephyr/kernel.h>
#include <zephyr/dfu/nxp_sb.h>

int main(void)
{
	struct nxp_sb_status status;
	enum nxp_sb_result result;
	static const uint8_t chunk[16];

	(void)nxp_sb_get_status(&status);
	(void)nxp_sb_erase(0);
	(void)nxp_sb_write(0, chunk, sizeof(chunk), sizeof(chunk));
	(void)nxp_sb_commit();
	(void)nxp_sb_cancel();
	(void)nxp_sb_get_result(&result);

	return 0;
}
