/*
 * Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_MGMT_MCUMGR_GRP_FLASH_IMG_MGMT_FLASH_IMG_MGMT_H_
#define ZEPHYR_INCLUDE_MGMT_MCUMGR_GRP_FLASH_IMG_MGMT_FLASH_IMG_MGMT_H_

/**
 * @file
 * @brief Header file for the MCUmgr flash image management group API.
 * @ingroup mcumgr_flash_img_mgmt
 */

#include <inttypes.h>

/** Zephyr-specific Flash Image management group:
 * used for reading and writing from flash areas
 */
#define MGMT_GROUP_ID_FLASH_IMAGE	0xf1

/**
 * @brief MCUmgr Flash Image Management API
 * @defgroup mcumgr_flash_img_mgmt Flash Image Management
 * @ingroup mcumgr_mgmt_api
 * @{
 */

#ifdef __cplusplus
extern "C" {
#endif

/** Maximum length of a label string */
#define FLASH_IMG_MGMT_LABEL_MAX_STR_LEN	64U

/**
 * @name Command IDs for flash image management group.
 * @{
 */
#define FLASH_IMG_MGMT_ID_LIST		0 /**< List flash partitions */
#define FLASH_IMG_MGMT_ID_WRITE		1 /**< Write flash image */
#define FLASH_IMG_MGMT_ID_READ		2 /**< Read flash image */
#define FLASH_IMG_MGMT_ID_ERASE		3 /**< Erase flash partition */
/** @} */

/**
 * Command result codes for flash image management group.
 */
enum flash_img_mgmt_err_code_t {
	/** No error, this is implied if there is no ret value in the response */
	FLASH_IMG_MGMT_ERR_OK = 0,

	/** Unknown error occurred. */
	FLASH_IMG_MGMT_ERR_UNKNOWN,

	/** Flash area opening failed. */
	FLASH_IMG_MGMT_ERR_FLASH_OPEN_FAILED,

	/** Flash area reading failed. */
	FLASH_IMG_MGMT_ERR_FLASH_READ_FAILED,

	/** Flash area writing failed. */
	FLASH_IMG_MGMT_ERR_FLASH_WRITE_FAILED,

	/** Flash area erase failed. */
	FLASH_IMG_MGMT_ERR_FLASH_ERASE_FAILED,

	/** The device for the flash area is NULL. */
	FLASH_IMG_MGMT_ERR_FLASH_AREA_DEVICE_NULL,

	/** The offset for a page number is invalid. */
	FLASH_IMG_MGMT_ERR_INVALID_PAGE_OFFSET,

	/** The provided partition is not valid. */
	FLASH_IMG_MGMT_ERR_INVALID_PARTITION,

	/** The provided partition is not the expected value. */
	FLASH_IMG_MGMT_ERR_UNEXPECTED_PARTITION,

	/** The provided partition may not be touched. */
	FLASH_IMG_MGMT_ERR_READ_ONLY_PARTITION,

	/**
	 * The offset parameter is absent, unaligned (erase),
	 * or at or past the end of the partition.
	 */
	FLASH_IMG_MGMT_ERR_INVALID_OFFSET,

	/** The offset parameter is not the expected value. */
	FLASH_IMG_MGMT_ERR_UNEXPECTED_OFFSET,

	/** The length parameter is 0, absent in the first write chunk, or unaligned (erase) */
	FLASH_IMG_MGMT_ERR_INVALID_LENGTH,

	/** The length parameter is not the expected value */
	FLASH_IMG_MGMT_ERR_UNEXPECTED_LENGTH,

	/** The image is too large to fit. */
	FLASH_IMG_MGMT_ERR_INVALID_IMAGE_TOO_LARGE,

	/** The amount of data sent is larger than the provided image size. */
	FLASH_IMG_MGMT_ERR_INVALID_IMAGE_DATA_OVERRUN,

	/** The data is absent (write) or there is nothing left to read */
	FLASH_IMG_MGMT_ERR_NO_IMAGE_DATA,

	/** The data written does not match. */
	FLASH_IMG_MGMT_ERR_MISMATCH,

	/** Invalid order of operation or out of order transfer. */
	FLASH_IMG_MGMT_ERR_INVALID_STATE,
};

/**
 * FLASH_IMG_MGMT_ID_OP statuses.
 */
enum flash_img_mgmt_id_op_status_t {
	FLASH_IMG_MGMT_ID_OP_STATUS_START = 0,
	FLASH_IMG_MGMT_ID_OP_STATUS_ONGOING,
	FLASH_IMG_MGMT_ID_OP_STATUS_COMPLETE,
};

/**
 * FLASH_IMG_MGMT_ID_OP kinds.
 */
enum flash_img_mgmt_id_op_t {
	FLASH_IMG_MGMT_ID_OP_NONE = 0,
	FLASH_IMG_MGMT_ID_OP_WRITE = FLASH_IMG_MGMT_ID_WRITE,
	FLASH_IMG_MGMT_ID_OP_READ = FLASH_IMG_MGMT_ID_READ,
	FLASH_IMG_MGMT_ID_OP_ERASE = FLASH_IMG_MGMT_ID_ERASE,
};

#if defined(CONFIG_MCUMGR_GRP_FLASH_IMG_MUTEX)
/**
 * @brief	Will reset the image management state back to default (no ongoing operations),
 *		requires that CONFIG_MCUMGR_GRP_FLASH_IMG_MUTEX be enabled to allow for mutex
 *		locking of the image management state object.
 */
void flash_img_mgmt_reset_op(void);
#endif

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_MGMT_MCUMGR_GRP_FLASH_IMG_MGMT_FLASH_IMG_MGMT_H_ */
