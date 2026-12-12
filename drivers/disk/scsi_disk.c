/*
 * Copyright (c) 2026 Advanced Micro Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/drivers/disk.h>
#include <zephyr/drivers/disk/scsi_disk.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/scsi/scsi.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(scsi_disk, CONFIG_SCSI_DISK_LOG_LEVEL);

#define SCSI_DISK_MAX_XFER_BLOCKS 65535U

#if (CONFIG_SCSI_DISK_BUF_ALIGN <= 0) ||                                                           \
	((CONFIG_SCSI_DISK_BUF_ALIGN & (CONFIG_SCSI_DISK_BUF_ALIGN - 1)) != 0)
#error CONFIG_SCSI_DISK_BUF_ALIGN must be a positive power of two
#endif

static bool scsi_disk_xfer_len(uint32_t blocks, uint32_t block_size, uint32_t *len_out)
{
	if (block_size == 0U || len_out == NULL) {
		return false;
	}

	if (blocks > UINT32_MAX / block_size) {
		return false;
	}

	*len_out = blocks * block_size;
	return true;
}

static uint32_t scsi_disk_xfer_chunk_blocks(uint32_t remaining, uint32_t block_size)
{
	uint32_t max_by_len;

	if (block_size == 0U) {
		return 0U;
	}

	max_by_len = UINT32_MAX / block_size;
	if (max_by_len == 0U) {
		return 0U;
	}

	return MIN(remaining, MIN(SCSI_DISK_MAX_XFER_BLOCKS, max_by_len));
}

static bool scsi_disk_u64_add(uint64_t a, uint64_t b, uint64_t *sum)
{
	if (a > (UINT64_MAX - b)) {
		return false;
	}

	*sum = a + b;
	return true;
}

static uint64_t scsi_disk_visible_sectors(const struct scsi_disk *ctx)
{
	uint64_t block_count;

	if (ctx->sdev == NULL) {
		return 0U;
	}

	block_count = ctx->sdev->block_count;

	if (ctx->sector_count != 0U) {
		return ctx->sector_count;
	}

	if (ctx->lba_offset >= block_count) {
		return 0U;
	}

	return block_count - ctx->lba_offset;
}

static int scsi_disk_validate_slice(const struct scsi_device *sdev, uint64_t lba_offset,
				    uint64_t sector_count)
{
	const uint64_t block_count = sdev->block_count;

	if (lba_offset > block_count) {
		return -EINVAL;
	}

	if (lba_offset == block_count && sector_count == 0U) {
		return -EINVAL;
	}

	if (sector_count == 0U) {
		return 0;
	}

	if (sector_count > block_count - lba_offset) {
		return -EINVAL;
	}

	return 0;
}

static int scsi_disk_check_io_range(const struct scsi_disk *ctx, uint32_t start_sector,
				    uint32_t num_sector)
{
	const uint64_t visible = scsi_disk_visible_sectors(ctx);
	uint64_t raw_lba;

	if (ctx->sdev == NULL) {
		return -ENODEV;
	}

	if (ctx->sdev->state == SCSI_DEV_REMOVED) {
		return -ENODEV;
	}

	if (num_sector == 0U) {
		return (start_sector <= visible) ? 0 : -EINVAL;
	}

	if (start_sector > visible || num_sector > visible - start_sector) {
		return -EINVAL;
	}

	if (!scsi_disk_u64_add(ctx->lba_offset, start_sector, &raw_lba)) {
		return -EINVAL;
	}

	if (raw_lba >= ctx->sdev->block_count || num_sector > ctx->sdev->block_count - raw_lba) {
		return -EINVAL;
	}

	return 0;
}

static int scsi_disk_xfer_blocks_aligned(struct scsi_disk *ctx, uint64_t lba, uint32_t blocks,
					 void *buf, bool write)
{
	const uint32_t block_size = ctx->sdev->block_size;
	/*
	 * Byte offset into @a buf for multi-chunk disk_access I/O.
	 * disk_access uses uint32_t sector counts; reject totals past UINT32_MAX.
	 */
	uint32_t offset = 0U;
	int ret;

	if (block_size == 0U) {
		return -EINVAL;
	}

	while (blocks > 0U) {
		const uint32_t chunk = scsi_disk_xfer_chunk_blocks(blocks, block_size);
		uint32_t len;
		void *ptr;

		if (chunk == 0U) {
			return -EINVAL;
		}

		if (!scsi_disk_xfer_len(chunk, block_size, &len)) {
			return -EINVAL;
		}

		if (offset > UINT32_MAX - len) {
			return -EINVAL;
		}

		ptr = (uint8_t *)buf + offset;

		if (write) {
			ret = scsi_io_write(ctx->sdev, lba, chunk, ptr, len);
		} else {
			ret = scsi_io_read(ctx->sdev, lba, chunk, ptr, len);
		}

		if (ret != 0) {
			return ret;
		}

		lba += chunk;
		blocks -= chunk;
		offset += len;
	}

	return 0;
}

static int scsi_disk_xfer_blocks(struct scsi_disk *ctx, uint64_t lba, uint32_t blocks, void *buf,
				 bool write)
{
#if IS_ENABLED(CONFIG_SCSI_DISK_BOUNCE_BUF)
	const uint32_t block_size = ctx->sdev->block_size;
	const uintptr_t align_mask = (uintptr_t)CONFIG_SCSI_DISK_BUF_ALIGN - 1U;
	uint32_t chunk_blocks;
	int ret;

	if ((((uintptr_t)buf) & align_mask) == 0U) {
		return scsi_disk_xfer_blocks_aligned(ctx, lba, blocks, buf, write);
	}

	/* block_size is non-zero: scsi_disk_access_read/write validate before calling. */
	chunk_blocks = CONFIG_SCSI_DISK_BOUNCE_SIZE / block_size;
	if (chunk_blocks == 0U) {
		return -ENOBUFS;
	}

	(void)k_mutex_lock(&ctx->bounce_lock, K_FOREVER);

	while (blocks > 0U) {
		const uint32_t cmd_chunk = scsi_disk_xfer_chunk_blocks(blocks, block_size);
		const uint32_t chunk = MIN(cmd_chunk, chunk_blocks);
		uint32_t len;

		if (chunk == 0U) {
			(void)k_mutex_unlock(&ctx->bounce_lock);
			return -EINVAL;
		}

		if (!scsi_disk_xfer_len(chunk, block_size, &len)) {
			(void)k_mutex_unlock(&ctx->bounce_lock);
			return -EINVAL;
		}

		if (write) {
			(void)memcpy(ctx->bounce_buf, (uint8_t *)buf, len);
			ret = scsi_io_write(ctx->sdev, lba, chunk, ctx->bounce_buf, len);
		} else {
			ret = scsi_io_read(ctx->sdev, lba, chunk, ctx->bounce_buf, len);
			if (ret == 0) {
				(void)memcpy(buf, ctx->bounce_buf, len);
			}
		}

		if (ret != 0) {
			(void)k_mutex_unlock(&ctx->bounce_lock);
			return ret;
		}

		lba += chunk;
		blocks -= chunk;
		buf = (uint8_t *)buf + len;
	}

	(void)k_mutex_unlock(&ctx->bounce_lock);
	return 0;
#else
	return scsi_disk_xfer_blocks_aligned(ctx, lba, blocks, buf, write);
#endif
}

static int scsi_disk_access_status(struct disk_info *disk)
{
	struct scsi_disk *ctx = CONTAINER_OF(disk, struct scsi_disk, info);

	if (ctx->sdev == NULL || ctx->sdev->state == SCSI_DEV_REMOVED) {
		return DISK_STATUS_UNINIT;
	}

	if (ctx->sdev->state == SCSI_DEV_MEDIA_CHANGED) {
		return DISK_STATUS_UNINIT;
	}

	if (ctx->sdev->state == SCSI_DEV_READY && ctx->sdev->block_size != 0U &&
	    ctx->sdev->block_count != 0U) {
		return DISK_STATUS_OK;
	}

	return DISK_STATUS_UNINIT;
}

static int scsi_disk_access_init(struct disk_info *disk)
{
	ARG_UNUSED(disk);

	return 0;
}

static int scsi_disk_access_read(struct disk_info *disk, uint8_t *data_buf, uint32_t start_sector,
				 uint32_t num_sector)
{
	struct scsi_disk *ctx = CONTAINER_OF(disk, struct scsi_disk, info);
	int ret;

	if (ctx->sdev == NULL || ctx->sdev->block_size == 0U) {
		return -ENODEV;
	}

	ret = scsi_disk_check_io_range(ctx, start_sector, num_sector);
	if (ret != 0) {
		return ret;
	}

	return scsi_disk_xfer_blocks(ctx, ctx->lba_offset + start_sector, num_sector, data_buf,
				     false);
}

static int scsi_disk_access_write(struct disk_info *disk, const uint8_t *data_buf,
				  uint32_t start_sector, uint32_t num_sector)
{
	struct scsi_disk *ctx = CONTAINER_OF(disk, struct scsi_disk, info);
	int ret;

	if (ctx->sdev == NULL || ctx->sdev->block_size == 0U) {
		return -ENODEV;
	}

	if (ctx->sdev->write_protected) {
		return -EROFS;
	}

	ret = scsi_disk_check_io_range(ctx, start_sector, num_sector);
	if (ret != 0) {
		return ret;
	}

	return scsi_disk_xfer_blocks(ctx, ctx->lba_offset + start_sector, num_sector,
				     (void *)(uintptr_t)data_buf, true);
}

static int scsi_disk_access_ioctl(struct disk_info *disk, uint8_t cmd, void *buff)
{
	struct scsi_disk *ctx = CONTAINER_OF(disk, struct scsi_disk, info);

	switch (cmd) {
	case DISK_IOCTL_CTRL_INIT:
		return scsi_disk_access_init(disk);
	case DISK_IOCTL_CTRL_DEINIT:
		return 0;
	case DISK_IOCTL_CTRL_SYNC:
		if (ctx->sdev == NULL) {
			return -ENODEV;
		}
		return scsi_synchronize_cache_10(ctx->sdev);
	case DISK_IOCTL_GET_SECTOR_COUNT: {
		const uint64_t sectors = scsi_disk_visible_sectors(ctx);

		if (ctx->sdev == NULL || sectors == 0U || buff == NULL) {
			return -ENODEV;
		}

		if (sectors > UINT32_MAX) {
			return -ENOTSUP;
		}

		*(uint32_t *)buff = (uint32_t)sectors;
		return 0;
	}
	case DISK_IOCTL_GET_SECTOR_SIZE:
		if (ctx->sdev == NULL || ctx->sdev->block_size == 0U || buff == NULL) {
			return -ENODEV;
		}
		*(uint32_t *)buff = ctx->sdev->block_size;
		return 0;
	case DISK_IOCTL_GET_ERASE_BLOCK_SZ:
		if (buff == NULL) {
			return -EINVAL;
		}
		*(uint32_t *)buff = 1U;
		return 0;
	default:
		return -ENOTSUP;
	}
}

static const struct disk_operations scsi_disk_operations = {
	.init = scsi_disk_access_init,
	.status = scsi_disk_access_status,
	.read = scsi_disk_access_read,
	.write = scsi_disk_access_write,
	.ioctl = scsi_disk_access_ioctl,
};

static void scsi_disk_attach(struct scsi_disk *disk, struct scsi_device *sdev)
{
	if (disk == NULL) {
		return;
	}

	disk->sdev = sdev;
}

int scsi_disk_register(struct scsi_disk *disk, struct scsi_device *sdev, const char *name)
{
	int ret;

	if (disk == NULL || sdev == NULL || name == NULL) {
		return -EINVAL;
	}

	if (disk->registered) {
		return -EALREADY;
	}

	if (sdev->state == SCSI_DEV_REMOVED) {
		return -ENODEV;
	}

	if (sdev->state != SCSI_DEV_READY || sdev->block_size == 0U || sdev->block_count == 0U) {
		ret = scsi_device_probe(sdev);
		if (ret != 0) {
			return ret;
		}
	}

	ret = scsi_disk_validate_slice(sdev, disk->lba_offset, disk->sector_count);
	if (ret != 0) {
		return ret;
	}

	scsi_disk_attach(disk, sdev);
	disk->info.name = name;
	disk->info.ops = &scsi_disk_operations;
#if IS_ENABLED(CONFIG_SCSI_DISK_BOUNCE_BUF)
	k_mutex_init(&disk->bounce_lock);
#endif

	ret = disk_access_register(&disk->info);
	if (ret != 0) {
		disk->sdev = NULL;
		disk->info.name = NULL;
		disk->info.ops = NULL;
		return ret;
	}

	disk->registered = true;
	return 0;
}

int scsi_disk_unregister(struct scsi_disk *disk)
{
	int ret;

	if (disk == NULL) {
		return -EINVAL;
	}

	if (!disk->registered) {
		return 0;
	}

	ret = disk_access_unregister(&disk->info);
	if (ret != 0) {
		return ret;
	}

	disk->registered = false;
	disk->sdev = NULL;
	disk->lba_offset = 0U;
	disk->sector_count = 0U;
	disk->info.name = NULL;
	disk->info.ops = NULL;

	return 0;
}
