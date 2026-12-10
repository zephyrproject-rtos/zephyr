/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief NXP boot image manager API
 *
 * CONFIG_NXP_BOOT_IMG_MANAGER implements the API of zephyr/dfu/mcuboot.h, except for the RAM
 * load and direct XIP modes, and hands containers for the boot ROM of an NXP SoC to the boot ROM.
 * A container is wrapped in an MCUboot image header with imgtool --non-bootable and is stored
 * in slot 1. For example an SB3.1 container on MCX W71 and MCX W72. boot_set_next_slot()
 * checks the container in slot 1 and asks the boot ROM to install it at the next reset. At
 * the next boot the image manager logs the result of the boot ROM and clears slot 1.
 *
 * The MCUmgr image group does this by itself with CONFIG_NXP_BOOT_IMG_MANAGER_MCUMGR. A client
 * of another transport that is told the format of the payload before it is written can stop a
 * wrong upload early:
 *
 * 1. nxp_boot_cancel() before it writes slot 1.
 * 2. nxp_boot_check_header() on the first bytes of the upload. It stops the upload on an error.
 * 3. It writes slot 1, for example with flash_img.
 * 4. Optional, nxp_boot_check_slot() on the written image.
 * 5. boot_set_next_slot() to select slot 1, then a reset.
 *
 * Steps 2 and 4 are optional, because boot_set_next_slot() runs the check of step 4.
 */

#ifndef ZEPHYR_INCLUDE_DFU_NXP_BOOT_H_
#define ZEPHYR_INCLUDE_DFU_NXP_BOOT_H_

#include <stddef.h>
#include <stdint.h>

#include <zephyr/dfu/mcuboot.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief NXP boot image manager API
 *
 * @defgroup nxp_boot_api NXP boot image manager API
 * @ingroup os_services
 * @{
 */

/**
 * @brief Check the first bytes of an image before it is written to slot 1.
 *
 * @param data First bytes of the image, starting with its MCUboot header.
 * @param len Number of bytes in @p data.
 * @param size Size of the whole image, headers and trailing data included.
 *
 * @retval 0 The image is a container for the boot ROM that nxp_boot_check_slot() accepts.
 * @retval -EAGAIN @p data is too short to decide. Call again with more bytes, or rely on the
 *         check of boot_set_next_slot().
 * @retval -ENOTSUP The image is an application image, which MCUboot installs. Only when
 *         MCUboot is the boot loader.
 * @retval -EINVAL The image is not a container for the boot ROM. The image header is wrong,
 *         the non-bootable flag is not set or the format of the payload is wrong.
 * @retval -EBUSY MCUboot is the boot loader and slot 0 is not confirmed, so slot 1 holds the
 *         image that MCUboot reverts to.
 */
int nxp_boot_check_header(const void *data, size_t len, size_t size);

/**
 * @brief Check the image in slot 1.
 *
 * Runs the checks of nxp_boot_check_header() on the whole image in slot 1 and checks that
 * it fits the slot. boot_set_next_slot() does this when it selects slot 1.
 *
 * @retval 0 Slot 1 holds a container for the boot ROM.
 * @retval -ENOTSUP Slot 1 holds an application image, which MCUboot installs.
 * @retval -EINVAL Slot 1 holds no valid container.
 * @retval -EFBIG The image does not fit slot 1.
 * @retval -EBUSY MCUboot is the boot loader and slot 0 is not confirmed.
 * @retval -errno Reading slot 1 failed.
 */
int nxp_boot_check_slot(void);

/**
 * @brief Drop a boot ROM request that has not run yet.
 *
 * Call it before writing slot 1 again. It does nothing when no request is pending.
 */
void nxp_boot_cancel(void);

/**
 * @}
 */

/** @cond INTERNAL_HIDDEN */

/* Most bytes of a container that nxp_boot_soc_check_container() needs. */
#define NXP_BOOT_PEEK_MAX 128

/** State of the boot ROM request, as reported by nxp_boot_soc_get_status(). */
enum nxp_boot_soc_status {
	/** No request is stored. */
	NXP_BOOT_SOC_IDLE,
	/** A request is stored. The boot ROM runs it at the next reset. */
	NXP_BOOT_SOC_PENDING,
	/** A request ran. The backend logged the result and cleared it. */
	NXP_BOOT_SOC_DONE,
};

/*
 * Backend of the boot ROM. The SoC code implements these functions when it selects
 * HAS_NXP_BOOT.
 */

/**
 * Check the format of a container.
 *
 * @param data Payload of the image, after the MCUboot header.
 * @param len Number of bytes in @p data. At most NXP_BOOT_PEEK_MAX are needed.
 * @param size Size of the whole payload.
 *
 * @retval 0 The container is valid.
 * @retval -EAGAIN @p len is too short to decide.
 * @retval -EINVAL The container is not valid.
 */
int nxp_boot_soc_check_container(const void *data, size_t len, size_t size);

/**
 * Ask the boot ROM to install the container in flash at the next reset.
 *
 * @param addr Address of the container in the flash of the SoC.
 * @param size Size of the container.
 *
 * @retval 0 The request is stored.
 * @retval -errno Storing the request failed.
 */
int nxp_boot_soc_arm(uint32_t addr, uint32_t size);

/** Drop a request that the boot ROM has not run. It does nothing when none is stored. */
void nxp_boot_soc_cancel(void);

/** Report and clear the result of the boot ROM. Called once at each boot. */
enum nxp_boot_soc_status nxp_boot_soc_get_status(void);

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DFU_NXP_BOOT_H_ */
