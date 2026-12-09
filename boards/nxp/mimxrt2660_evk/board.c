/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/devicetree.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#if DT_NODE_HAS_STATUS(DT_NODELABEL(pcal6524), okay)

#define PCAL6524_BOARD_STARTUP_MS 5

BUILD_ASSERT(CONFIG_KERNEL_INIT_PRIORITY_DEFAULT < CONFIG_GPIO_PCA_SERIES_INIT_PRIORITY,
	     "Board startup delay must precede GPIO expander initialization");

static int board_expander_startup(void)
{
	/* Allow the board's PCAL6524 to become responsive after reset. */
	k_msleep(PCAL6524_BOARD_STARTUP_MS);

	return 0;
}

SYS_INIT(board_expander_startup, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);

#endif
