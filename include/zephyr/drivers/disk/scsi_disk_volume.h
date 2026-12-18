/*
 * Copyright (c) 2026 Advanced Micro Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Transport-neutral @ref scsi_disk registration for a probed @ref scsi_device
 *
 * Owns @ref scsi_disk instances and disk_access names. USB MSC, UFS, and other
 * SCSI transports call these helpers after probe; they do not embed @ref scsi_disk.
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_DISK_SCSI_DISK_VOLUME_H_
#define ZEPHYR_INCLUDE_DRIVERS_DISK_SCSI_DISK_VOLUME_H_

#include <stdbool.h>

#include <zephyr/scsi/scsi.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(CONFIG_SCSI_DISK_VOLUME) || defined(__DOXYGEN__)
/**
 * @brief Register a whole-LUN disk_access volume for @a sdev
 *
 * @a sdev must remain valid until @ref scsi_disk_volume_unregister.
 *
 * @retval 0 Success
 * @retval negative errno Registration failure
 */
int scsi_disk_volume_register(struct scsi_device *sdev, const char *disk_name);

/**
 * @brief Unregister the volume bound to @a sdev
 *
 * @retval 0 Success or not registered
 */
int scsi_disk_volume_unregister(struct scsi_device *sdev);

/** @return true when @a sdev has a registered scsi_disk volume */
bool scsi_disk_volume_is_registered(const struct scsi_device *sdev);
#endif /* CONFIG_SCSI_DISK_VOLUME */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_DISK_SCSI_DISK_VOLUME_H_ */
