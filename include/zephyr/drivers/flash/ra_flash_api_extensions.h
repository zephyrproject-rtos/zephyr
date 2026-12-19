/*
 * Copyright (c) 2024-2025 Renesas Electronics Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Header file for Renesas RA flash extended operations.
 * @ingroup ra_flash_ex_op
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_FLASH_RA_FLASH_API_EXTENSIONS_H_
#define ZEPHYR_INCLUDE_DRIVERS_FLASH_RA_FLASH_API_EXTENSIONS_H_

/**
 * @brief Extended operations for Renesas RA flash controllers.
 * @defgroup ra_flash_ex_op Renesas RA
 * @ingroup flash_ex_op
 * @{
 */

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/drivers/flash.h>

/**
 * @brief Enumeration for Renesas RA flash extended operations.
 */
enum ra_ex_ops {
	/**
	 * Reset Flash device (at QPI(4-4-4) mode).
	 */
	QSPI_FLASH_EX_OP_EXIT_QPI = 1,

	/**
	 * Swap the code flash banks used as the startup bank (Flash-HP dual bank mode).
	 *
	 * The operation toggles BANKSEL_SEC.BANKSWP[2:0] in the option-setting memory. The new
	 * mapping takes effect at the next reset, the caller is responsible for resetting
	 * the MCU (for example with @c sys_reboot()). After the reset the bank that was at the
	 * upper address window (0x00200000) is mapped to the lower address window (0x0) and
	 * vice versa. The target of the FACI program/erase commands is swapped as well.
	 *
	 * Must be issued on a code flash device. The code flash must be in dual bank mode,
	 * see @kconfig{CONFIG_FLASH_RENESAS_RA_HP_DUAL_BANK}.
	 *
	 * - @c in: unused, pass 0.
	 * - @c out: unused, pass NULL.
	 *
	 * Return values:
	 * - 0 on success.
	 * - -ENOTSUP if the device is not a code flash device, the code flash is in
	 *   linear mode or BANKSEL_SEL.BANKSWP does not select BANKSEL_SEC.
	 * - -EBUSY if the flash controller is busy.
	 * - -EIO if the flash controller reported an error.
	 */
	FLASH_EX_OP_RA_BANK_SWAP = FLASH_EX_OP_VENDOR_BASE,

	/**
	 * Read the bank configuration from the option-setting memory.
	 *
	 * The returned values describe the configuration stored in the option-setting
	 * memory. After @ref FLASH_EX_OP_RA_BANK_SWAP the value of @c bankswp changes
	 * immediately but the mapping of the banks only changes after the next reset.
	 *
	 * - @c in: unused, pass 0.
	 * - @c out: pointer to a @ref flash_ra_bank_info structure.
	 *
	 * Return values:
	 * - 0 on success.
	 * - -ENOTSUP if the device is not a code flash device, or the code flash is in dual
	 *   bank mode and BANKSEL_SEL.BANKSWP does not select BANKSEL_SEC.
	 * - -EINVAL if @c out is NULL.
	 */
	FLASH_EX_OP_RA_BANK_GET,
};

/**
 * @brief Result of the @ref FLASH_EX_OP_RA_BANK_GET operation.
 */
struct flash_ra_bank_info {
	/**
	 * true if the code flash is in dual bank mode (DUALSEL.BANKMD[2:0] != 111b),
	 * false if it is in linear mode.
	 */
	bool dual_mode;

	/**
	 * Value of BANKSEL_SEC.BANKSWP[2:0].
	 *
	 * - 0x7 (111b): bank 0 starts at 0x00000000 and bank 1 starts at 0x00200000.
	 * - 0x0 (000b): bank 0 starts at 0x00200000 and bank 1 starts at 0x00000000.
	 *
	 * Only meaningful if @c dual_mode is true.
	 */
	uint8_t bankswp;
};

/**
 * @}
 */

#endif /* ZEPHYR_INCLUDE_DRIVERS_FLASH_RA_FLASH_API_EXTENSIONS_H_ */
