/*
 * Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Header file for the MCUmgr flash image management client API.
 * @ingroup mcumgr_flash_img_mgmt_client
 */

#ifndef ZEPHYR_INCLUDE_MGMT_MCUMGR_GRP_FLASH_IMG_MGMT_FLASH_IMG_MGMT_CLIENT_H_
#define ZEPHYR_INCLUDE_MGMT_MCUMGR_GRP_FLASH_IMG_MGMT_FLASH_IMG_MGMT_CLIENT_H_

#include <inttypes.h>
#include <zephyr/mgmt/mcumgr/mgmt/mgmt_defines.h>
#include <zephyr/mgmt/mcumgr/grp/flash_img_mgmt/flash_img_mgmt.h>
#include <zephyr/mgmt/mcumgr/smp/smp_client.h>

/**
 * @brief MCUmgr Flash Image management client API
 * @defgroup mcumgr_flash_img_mgmt_client Flash Image Management Client
 * @ingroup mcumgr_flash_img_mgmt
 * @{
 */

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Partition list data.
 */
struct mcumgr_partition_data {
	/** Partition ID */
	uint8_t partition;
	/** Partition label */
	char label[FLASH_IMG_MGMT_LABEL_MAX_STR_LEN + 1U];
	/** Partition size */
	size_t size;
	/** Optional partition offset in flash */
	off_t offset;
};

/**
 * @brief MCUmgr Partition list response.
 */
struct mcumgr_partition_list {
	/** Status */
	enum mcumgr_err_t status;
	/** Length of partition_list */
	size_t partition_list_length;
	/** Partition list pointer */
	struct mcumgr_partition_data *partition_list;
};

/**
 * @brief MCUmgr Image write response.
 */
struct mcumgr_image_write {
	/** Status */
	enum mcumgr_err_t status;
	/** Next expected write offset */
	off_t offset;
};

/**
 * @brief MCUmgr Image read response.
 */
struct mcumgr_image_read {
	/** Status */
	enum mcumgr_err_t status;
	/** Offset of the data in the partition */
	off_t offset;
	/** Length of read data */
	size_t data_length;
	/** Read data within provided buffer */
	uint8_t *data;
};

/**
 * @brief Flash image mgmt client operation structure
 */
struct flash_img_mgmt_gr_op {
	/** Operation ID */
	enum flash_img_mgmt_id_op_t op;
	/** Partition ID */
	uint8_t partition;
	/** Image size */
	size_t image_size;
	/** Image offset state */
	off_t offset;
};

/**
 * @brief Flash image client object.
 */
struct flash_img_mgmt_client {
	/** SMP client object */
	struct smp_client_object *smp_client;
	/** Flash operation state data for client internal use */
	struct flash_img_mgmt_gr_op state;
	/** Client partition list buffer size */
	size_t partition_list_length;
	/** Partition images list pointer */
	struct mcumgr_partition_data *partition_list;
	/** Command status */
	enum mcumgr_err_t status;
};

/**
 * @brief Initialize flash image group client.
 *
 * Function initializes flash image group client for given SMP client.
 * This will retrieve the partition list and fill it in.
 *
 * @param client		Flash image mgmt client object
 * @param smp_client		SMP client object
 * @param partition_buf		Buffer to store partition list
 * @param partition_buf_length	Count of the partition_buf buffer entries
 *
 * @return 0 on success.
 * @return @ref mcumgr_err_t code on failure.
 */
int flash_img_mgmt_client_init(struct flash_img_mgmt_client *client,
			       struct smp_client_object *smp_client,
			       struct mcumgr_partition_data *partition_buf,
			       size_t partition_buf_length);

/**
 * @brief Initialize partition operation, set configuration for write, read, and erase.
 *
 * @param client	Flash image mgmt client object
 * @param op		Flash image operation specifications
 *
 * @return 0 on success.
 * @return @ref mcumgr_err_t code on failure.
 */
int flash_img_mgmt_client_operation_init(struct flash_img_mgmt_client *client,
					 const struct flash_img_mgmt_gr_op *op);

/**
 * @brief Write part of a flash image.
 *
 * @param client	Flash image mgmt client object
 * @param data		Pointer to data
 * @param length	Length of data
 * @param res_buf	Pointer for command response structure.
 *
 * @return 0 on success.
 * @return @ref mcumgr_err_t code on failure.
 */
int flash_img_mgmt_client_write(struct flash_img_mgmt_client *client,
				const uint8_t *data, size_t length,
				struct mcumgr_image_write *res_buf);

/**
 * @brief Read part of a flash image.
 *
 * @param client	Flash image mgmt client object
 * @param data		Pointer to a data buffer for the response data
 * @param length	Length of data buffer
 * @param res_buf	Pointer for command response structure.
 *
 * @return 0 on success.
 * @return @ref mcumgr_err_t code on failure.
 */
int flash_img_mgmt_client_read(struct flash_img_mgmt_client *client,
			       uint8_t *data, size_t length,
			       struct mcumgr_image_read *res_buf);

/**
 * @brief Erase part of a partition and wait for its completion.
 *
 * @param client	Flash image mgmt client object
 *
 * @return 0 on success.
 * @return @ref mcumgr_err_t code on failure.
 */
int flash_img_mgmt_client_erase(struct flash_img_mgmt_client *client);

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_MGMT_MCUMGR_GRP_FLASH_IMG_MGMT_FLASH_IMG_MGMT_CLIENT_H_ */
