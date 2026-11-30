/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Metratec GmbH
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SOC_ST_STM32_COMMON_STM32_FLASH_SHARED_H_
#define ZEPHYR_SOC_ST_STM32_COMMON_STM32_FLASH_SHARED_H_

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include <zephyr/device.h>

/**
 * Program half-words into an OTP area located in embedded NVM.
 *
 * Called by the STM32 NVM OTP driver (drivers/otp/otp_nvm_stm32.c), which
 * provides a weak default returning -ENOTSUP; series that support it provide
 * a strong definition in their flash driver (e.g. flash_stm32l5x.c for
 * STM32H5). The programming is serialized against regular flash operations
 * using the flash driver's own lock.
 *
 * @param dev      flash controller device (parent of the OTP node)
 * @param otp_base memory-mapped base address of the OTP area
 * @param offset   byte offset within the OTP area (half-word aligned)
 * @param data     source buffer
 * @param len      number of bytes to program (multiple of a half-word)
 */
int flash_stm32_otp_program(const struct device *dev, uint8_t *otp_base, off_t offset,
			    const void *data, size_t len);

#endif /* ZEPHYR_SOC_ST_STM32_COMMON_STM32_FLASH_SHARED_H_ */
