/*
 * Copyright (c) 2026 Advanced Micro Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief SCSI LUN exposed as a disk_access volume (block slice)
 *
 * Translates disk_access sector indices to SCSI LBAs using @a lba_offset.
 * Register a whole LUN with @c lba_offset = 0 and @c sector_count = 0.
 * Preset @c lba_offset / @c sector_count before registration for explicit slices.
 * @ref scsi_device and @a name must stay valid until @ref scsi_disk_unregister;
 * callers must quiesce disk_access I/O and wait for in-flight transfers to
 * finish before @ref scsi_disk_unregister. Call @ref scsi_device_mark_removed
 * before unregister on detach so new SCSI commands fail with @c -ENODEV.
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_DISK_SCSI_DISK_H_
#define ZEPHYR_INCLUDE_DRIVERS_DISK_SCSI_DISK_H_

#include <stdint.h>

#include <zephyr/drivers/disk.h>
#include <zephyr/scsi/scsi.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Runtime context for a SCSI-backed disk_access volume */
struct scsi_disk {
	/** disk_access registration and name */
	struct disk_info info;
	/** SCSI LUN backing this volume */
	struct scsi_device *sdev;
	/** First SCSI LBA exposed as disk_access sector 0 (slice start within the LUN) */
	uint64_t lba_offset;
	/**
	 * Visible sector count for disk_access. When zero, the span from
	 * @a lba_offset through the end of the LUN is exposed (@a lba_offset zero
	 * selects the full LUN). When non-zero, exactly that many sectors are
	 * visible. Invalid offset or size combinations fail @ref scsi_disk_register.
	 */
	uint64_t sector_count;
#if IS_ENABLED(CONFIG_SCSI_DISK_BOUNCE_BUF)
	/**
	 * Internal buffer for unaligned disk_access read/write (SD card_buffer
	 * analogue). Wider @kconfig:option:`CONFIG_SCSI_DISK_BUF_ALIGN` when the
	 * transport requires DMA-suitable alignment.
	 */
	uint8_t bounce_buf[CONFIG_SCSI_DISK_BOUNCE_SIZE] __aligned(CONFIG_SCSI_DISK_BUF_ALIGN);
	/** Serializes bounce-buffer use for concurrent disk_access callers */
	struct k_mutex bounce_lock;
#endif
	/** Set when registered with disk_access */
	bool registered;
};

/**
 * @brief Register a disk_access volume backed by a SCSI device
 *
 * @a sdev must remain valid until @ref scsi_disk_unregister is called.
 * Call @c scsi_device_mark_removed() on detach before unregister.
 * Preset @a lba_offset and @a sector_count before registration to expose a
 * slice. @c lba_offset = 0 and @c sector_count = 0 register the full LUN.
 * @c sector_count = 0 with @c lba_offset &gt; 0 registers the remaining LUN
 * span. Explicit @c sector_count values must not extend past the backing LUN.
 * Registration returns @c -EINVAL when the slice is empty or out of range.
 */
int scsi_disk_register(struct scsi_disk *disk, struct scsi_device *sdev, const char *name);

/**
 * @brief Unregister a SCSI disk_access volume
 *
 * @retval 0 Volume removed or already unregistered
 * @retval negative errno from @ref disk_access_unregister on failure (registration retained)
 */
int scsi_disk_unregister(struct scsi_disk *disk);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_DISK_SCSI_DISK_H_ */
