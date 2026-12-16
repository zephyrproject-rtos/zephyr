/*
 * Copyright (c) 2021 Espressif Systems (Shanghai) Co., Ltd.
 * Copyright (c) 2025 Espressif Systems (Shanghai) CO LTD.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <soc.h>
#include <esp_rom_serial_output.h>
#include <soc_init.h>
#include <flash_init.h>
#include <esp_private/cache_utils.h>
#include <esp_private/spi_flash_os.h>
#include <esp_private/system_internal.h>
#include <esp_timer.h>
#include <efuse_virtual.h>
#include <soc/interrupts.h>
#include <zephyr/drivers/interrupt_controller/intc_esp32.h>
#include <zephyr/kernel_structs.h>
#include <zephyr/arch/common/init.h>

extern void esp_reset_reason_init(void);
extern FUNC_NORETURN void z_cstart(void);

/*
 * A software reset keeps the interrupt matrix: route every source away, so
 * that none still points at a CPU interrupt the allocator hands out again.
 */
static void IRAM_ATTR core_intr_matrix_clear(void)
{
	for (int i = 0; i < ETS_MAX_INTR_SOURCE; i++) {
		intr_matrix_set(0, i, ETS_INVALID_INUM);
	}
}

void IRAM_ATTR __esp_platform_app_start(void)
{
	core_intr_matrix_clear();

	esp_reset_reason_init();

	esp_timer_early_init();

	esp_flash_config();
	esp_mspi_pin_reserve();

	esp_efuse_init_virtual();

	/* Start Zephyr */
	z_cstart();

	CODE_UNREACHABLE;
}

void IRAM_ATTR __esp_platform_mcuboot_start(void)
{
	core_intr_matrix_clear();

	/* Start Zephyr */
	z_cstart();

	CODE_UNREACHABLE;
}

#ifndef CONFIG_SEMIHOST_CONSOLE
/* Boot-time static default printk handler, possibly to be overridden later. */
int IRAM_ATTR arch_printk_char_out(int c)
{
	if (c == '\n') {
		esp_rom_output_tx_one_char('\r');
	}
	esp_rom_output_tx_one_char(c);
	return 0;
}
#endif /* !CONFIG_SEMIHOST_CONSOLE */

void sys_arch_reboot(int type)
{
	esp_restart();
}
