/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Hand a firmware update staged in slot 1 to the NXP boot ROM.
 *
 * The update is a container in the format of the boot ROM, for example an SB3.1 container on
 * MCX W71 and MCX W72, wrapped with imgtool --non-bootable. Each SoC that selects
 * CONFIG_SOC_NXP_HAS_ROM_IMG_INSTALL implements these functions for its boot ROM.
 *
 * With CONFIG_SOC_NXP_ROM_IMG_INSTALL_MCUMGR the MCUmgr image group calls them itself. An
 * application that receives the update over another transport calls
 * nxp_rom_img_install_cancel(), checks the first chunk with nxp_rom_img_install_check(), writes
 * the image to slot 1, for example with flash_img, then calls nxp_rom_img_install_arm() and
 * resets the device. The boot ROM installs the container at that reset. At the next boot the SoC
 * code logs the result of the boot ROM and clears slot 1.
 */

#ifndef ZEPHYR_SOC_NXP_COMMON_NXP_ROM_IMG_INSTALL_H_
#define ZEPHYR_SOC_NXP_COMMON_NXP_ROM_IMG_INSTALL_H_

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Check the first chunk of an image before it is written to slot 1.
 *
 * @param chunk First bytes of the image, starting with its MCUboot header.
 * @param len Number of bytes in @p chunk.
 * @param total Size of the whole image.
 *
 * @retval 0 The image is a container for the boot ROM, or @p chunk is too short to tell. In the
 *         second case nxp_rom_img_install_arm() checks the container.
 * @retval -ENOTSUP The image is an application image, which MCUboot installs.
 * @retval -EINVAL The image is not a container for the boot ROM and cannot be installed.
 * @retval -EBUSY Slot 0 is not confirmed, so slot 1 holds the image MCUboot reverts to.
 */
int nxp_rom_img_install_check(const void *chunk, size_t len, size_t total);

/**
 * @brief Ask the boot ROM to install the container in slot 1 at the next reset.
 *
 * @retval 0 The request is written. The boot ROM runs it at the next reset.
 * @retval -ENOTSUP Slot 1 holds an application image, which MCUboot installs.
 * @retval -EBADMSG Slot 1 holds no valid container. A non-bootable image is erased.
 * @retval -EFBIG The image size in the header does not fit in slot 1.
 * @retval -errno Reading slot 1 or writing the request failed.
 */
int nxp_rom_img_install_arm(void);

/**
 * @brief Drop a request that the boot ROM has not run yet.
 *
 * Call it before writing slot 1 again. It does nothing when no request is pending.
 */
void nxp_rom_img_install_cancel(void);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_SOC_NXP_COMMON_NXP_ROM_IMG_INSTALL_H_ */
