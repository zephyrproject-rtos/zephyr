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
	QSPI_FLASH_EX_OP_EXIT_QPI = FLASH_EX_OP_VENDOR_BASE,

	/**
	 * Swap the start-up bank of the code flash in dual bank mode.
	 *
	 * The banks are swapped after the next reset, which the caller has to trigger. Requires
	 * @kconfig{CONFIG_FLASH_RENESAS_RA_HP_DUAL_BANK} and a code flash device.
	 *
	 * - @c in, @c out: unused.
	 *
	 * Return values:
	 * - 0 on success.
	 * - -ENOTSUP if the code flash is not in dual bank mode.
	 * - -EBUSY if the flash controller is busy.
	 * - -EIO on a flash controller error.
	 */
	FLASH_EX_OP_RA_BANK_SWAP,

	/**
	 * Get the bank configuration of the code flash.
	 *
	 * - @c in: unused.
	 * - @c out: pointer to a @ref flash_ra_bank_info.
	 *
	 * Return values:
	 * - 0 on success.
	 * - -ENOTSUP if not supported.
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
