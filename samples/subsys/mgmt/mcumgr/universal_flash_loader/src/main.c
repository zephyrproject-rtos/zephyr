/*
 * Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(universal_flash_loader);

int main(void)
{
	while (1) {
		k_sleep(K_MSEC(1000));
	}
	return 0;
}
