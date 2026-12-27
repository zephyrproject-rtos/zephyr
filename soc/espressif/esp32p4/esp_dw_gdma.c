/*
 * Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdlib.h>

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <hal/dw_gdma_ll.h>

#define ESP_DW_GDMA_CLK_TIMEOUT_US 1000

static int esp_dw_gdma_init(void)
{
	dw_gdma_dev_t *dma = DW_GDMA_LL_GET_HW(0);

	dw_gdma_ll_enable_bus_clock(0, true);
	if (!WAIT_FOR(dw_gdma_ll_is_bus_clock_enabled(0), ESP_DW_GDMA_CLK_TIMEOUT_US,
		      k_busy_wait(1))) {
		return -ETIMEDOUT;
	}

	dw_gdma_ll_reset(dma);
	dw_gdma_ll_enable_controller(dma, true);
	dw_gdma_ll_enable_intr_global(dma, true);

	return 0;
}

SYS_INIT(esp_dw_gdma_init, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);
