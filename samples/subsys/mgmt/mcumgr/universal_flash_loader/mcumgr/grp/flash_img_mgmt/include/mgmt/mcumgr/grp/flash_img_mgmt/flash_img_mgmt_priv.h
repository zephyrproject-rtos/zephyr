/*
 * Copyright (c) 2018-2021 mcumgr authors
 * Copyright (c) 2022-2023 Nordic Semiconductor ASA
 * Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef H_FLASH_IMG_MGMT_PRIV_
#define H_FLASH_IMG_MGMT_PRIV_

#include <zephyr/kernel.h>
#include <stdbool.h>
#include <inttypes.h>

#include <zephyr/mgmt/mcumgr/smp/smp.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Erase the specified slot.
 *
 * @param slot		A slot to erase.
 *
 * @return 0 on success, FLASH_IMG_MGMT_ERR_[...] code on failure.
 */
int flash_img_mgmt_erase_slot(uint8_t slot);

/**
 * @brief Reads the specified chunk of image data from a flash partition.
 *
 * @param id		The flash partition id.
 * @param offset	The offset within the partition to read from.
 * @param dst		On success, the read data gets written here.
 * @param num_bytes	The number of bytes to read.
 *
 * @return 0 on success, FLASH_IMG_MGMT_ERR_[...] code on failure.
 */
int flash_img_mgmt_read_data(uint8_t id, off_t offset, void *dst, size_t num_bytes);

/**
 * @brief Writes the specified chunk of image data to a partition.
 *
 * @param id		The flash partition id.
 * @param offset	The offset within the partition to write to.
 * @param data		The image data to write.
 * @param num_bytes	The number of bytes to write.
 *
 * @return 0 on success, FLASH_IMG_MGMT_ERR_[...] code on failure.
 */
int flash_img_mgmt_write_data(uint8_t id, off_t offset, const void *data, size_t num_bytes);

/**
 * Erases partition data at given offset.
 *
 * @param id		The flash partition id.
 * @param offset	The offset to erase at.
 * @param num_bytes	The number of bytes to erase.
 *
 * @return 0 on success, FLASH_IMG_MGMT_ERR_[...] code on failure.
 */
int flash_img_mgmt_erase_data(uint8_t id, off_t offset, size_t num_bytes);

/**
 * @brief	Takes the image management lock (if enabled) to prevent other
 *		threads interfering with an ongoing operation.
 */
void flash_img_mgmt_take_lock(void);

/**
 * @brief	Releases the held image management lock (if enabled) to allow
 *		other threads to use image management operations.
 */
void flash_img_mgmt_release_lock(void);

/**
 * Get erase pages offsets for a offset and size.
 * It returns the range unchanged on devices without explicit erase.
 *
 * @param dev		The partition's backing device.
 * @param start		The starting page output.
 * @param end		The ending page output.
 * @param offset	The offset to erase, in the device's referential.
 * @param num_bytes	The number of bytes to erase.
 *
 * @return 0 on success, or negative errno
 */
int flash_img_mgmt_get_erase_pages(const struct device *dev,
				   off_t *start, off_t *end,
				   off_t offset, size_t num_bytes);

/**
 * Get alignment for partition.
 *
 * @param id	The flash partition id.
 * @param end	The align output.
 *
 * @return 0 on success, or negative errno
 */
int flash_img_mgmt_get_align(uint8_t id, uint32_t *align);

#define ERASED_VAL_32(x) ((uint32_t)(x) * 0x01010101U)

extern const struct flash_img_mgmt_entry {
	const char *const *labels;
	/* For read-only access ONLY */
	const struct flash_area *fa;
#ifndef CONFIG_MCUMGR_GRP_FLASH_IMG_IGNORE_READ_ONLY
	bool read_only;
#endif
} flash_img_mgmt_entries[];
extern const size_t flash_img_mgmt_entry_cnt;
extern uint8_t flash_img_mgmt_data_buffer[CONFIG_MCUMGR_TRANSPORT_NETBUF_SIZE];

#ifdef __cplusplus
}
#endif

#endif
