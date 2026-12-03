/*
 * Copyright (c) 2020 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <string.h>
#include <zephyr/drivers/flash.h>
#include <errno.h>
#include <zephyr/init.h>
#include <soc.h>
#include "flash_priv.h"

#include "fsl_common.h"
#include "fsl_flashiap.h"


#if DT_NODE_HAS_STATUS(DT_INST(0, nxp_iap_fmc11), okay)
#define DT_DRV_COMPAT nxp_iap_fmc11
#elif DT_NODE_HAS_STATUS(DT_INST(0, nxp_iap_fmc54), okay)
#define DT_DRV_COMPAT nxp_iap_fmc54
#else
#error No matching compatible for soc_flash_lpc.c
#endif

#define SOC_NV_FLASH_NODE DT_INST(0, soc_nv_flash)

struct flash_priv {
	/* HACK: flash write protection is managed in software. */
	struct k_sem write_lock;
	uint32_t pflash_block_base;
	uint32_t sector_size;
	/* The IAP reads its source while the flash is inaccessible, so it must be in RAM. */
	uint32_t page_buf[FSL_FEATURE_SYSCON_FLASH_PAGE_SIZE_BYTES / sizeof(uint32_t)];
};

static const struct flash_parameters flash_lpc_parameters = {
#if DT_NODE_HAS_PROP(SOC_NV_FLASH_NODE, write_block_size)
	.write_block_size = DT_PROP(SOC_NV_FLASH_NODE, write_block_size),
#else
	.write_block_size = FSL_FEATURE_FLASH_PFLASH_BLOCK_WRITE_UNIT_SIZE,
#endif
	.erase_value = 0xff,
};

static inline status_t prepare_erase_write(off_t offset, size_t len, uint32_t sector_size)
{
	uint32_t start;
	uint32_t stop;

	start = offset / sector_size;
	stop = (offset+len-1) / sector_size;

	return FLASHIAP_PrepareSectorForWrite(start, stop);
}

static int flashiap_to_errno(status_t status)
{
	switch (status) {
	case kStatus_FLASHIAP_Success:
		return 0;
	case kStatus_FLASHIAP_Busy:
		return -EBUSY;
	case kStatus_FLASHIAP_NotPrepared:
		return -EACCES;
	case kStatus_FLASHIAP_SectorNotblank:
		return -ENOTEMPTY;
	case kStatus_FLASHIAP_CompareError:
	case kStatus_FLASHIAP_NoPower:
	case kStatus_FLASHIAP_NoClock:
		return -EIO;
	default:
		return -EINVAL;
	}
}

static bool range_is_valid(off_t offset, size_t len)
{
	const size_t flash_size = DT_REG_SIZE(SOC_NV_FLASH_NODE);

	return (offset >= 0) && (len <= flash_size) && ((size_t)offset <= (flash_size - len));
}

static bool range_is_page_aligned(off_t offset, size_t len)
{
	return IS_ALIGNED(offset, FSL_FEATURE_SYSCON_FLASH_PAGE_SIZE_BYTES) &&
	       IS_ALIGNED(len, FSL_FEATURE_SYSCON_FLASH_PAGE_SIZE_BYTES);
}

static status_t erase_part(uint32_t start, uint32_t end, uint32_t sector_size)
{
	bool whole_sectors = IS_ALIGNED(start, sector_size) && IS_ALIGNED(end, sector_size);
	uint32_t unit = whole_sectors ? sector_size : FSL_FEATURE_SYSCON_FLASH_PAGE_SIZE_BYTES;
	unsigned int key;
	status_t rc;

	key = irq_lock();
	rc = prepare_erase_write(start, end - start, sector_size);
	if (rc == kStatus_FLASHIAP_Success) {
		if (whole_sectors) {
			rc = FLASHIAP_EraseSector(start / unit, (end - 1) / unit,
						  CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC);
		} else {
			rc = FLASHIAP_ErasePage(start / unit, (end - 1) / unit,
						CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC);
		}
	}
	irq_unlock(key);

	return rc;
}

static int flash_lpc_erase(const struct device *dev, off_t offset, size_t len)
{
	struct flash_priv *priv = dev->data;
	uint32_t start;
	uint32_t end;
	uint32_t head_end;
	uint32_t tail_start;
	status_t rc = kStatus_FLASHIAP_Success;

	if (len == 0) {
		return 0;
	}

	if (!range_is_valid(offset, len) || !range_is_page_aligned(offset, len)) {
		return -EINVAL;
	}

	if (k_sem_take(&priv->write_lock, K_FOREVER)) {
		return -EACCES;
	}

	start = (uint32_t)offset;
	end = start + len;
	head_end = MIN(ROUND_UP(start, priv->sector_size), end);
	tail_start = MAX(ROUND_DOWN(end, priv->sector_size), head_end);

	if (start < head_end) {
		rc = erase_part(start, head_end, priv->sector_size);
	}
	if ((rc == kStatus_FLASHIAP_Success) && (head_end < tail_start)) {
		rc = erase_part(head_end, tail_start, priv->sector_size);
	}
	if ((rc == kStatus_FLASHIAP_Success) && (tail_start < end)) {
		rc = erase_part(tail_start, end, priv->sector_size);
	}

	k_sem_give(&priv->write_lock);

	return flashiap_to_errno(rc);
}

static int flash_lpc_read(const struct device *dev, off_t offset,
				void *data, size_t len)
{
	struct flash_priv *priv = dev->data;
	uint32_t addr;

	if (len == 0) {
		return 0;
	}

	if (!range_is_valid(offset, len)) {
		return -EINVAL;
	}

	addr = offset + priv->pflash_block_base;

	memcpy(data, (void *) addr, len);

	return 0;
}

static int flash_lpc_write(const struct device *dev, off_t offset,
				const void *data, size_t len)
{
	struct flash_priv *priv = dev->data;
	const uint8_t *src = data;
	status_t rc = kStatus_FLASHIAP_Success;
	unsigned int key;

	if (len == 0) {
		return 0;
	}

	if (!range_is_valid(offset, len) || !range_is_page_aligned(offset, len)) {
		return -EINVAL;
	}

	if (k_sem_take(&priv->write_lock, K_FOREVER)) {
		return -EACCES;
	}

	for (size_t done = 0; (done < len) && (rc == kStatus_FLASHIAP_Success);
	     done += sizeof(priv->page_buf)) {
		memcpy(priv->page_buf, &src[done], sizeof(priv->page_buf));

		key = irq_lock();
		rc = prepare_erase_write(offset + done, sizeof(priv->page_buf), priv->sector_size);
		if (rc == kStatus_FLASHIAP_Success) {
			rc = FLASHIAP_CopyRamToFlash(priv->pflash_block_base + offset + done,
						     priv->page_buf, sizeof(priv->page_buf),
						     CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC);
		}
		irq_unlock(key);
	}

	k_sem_give(&priv->write_lock);

	return flashiap_to_errno(rc);
}

#if defined(CONFIG_FLASH_PAGE_LAYOUT)
static const struct flash_pages_layout dev_layout = {
	.pages_count = DT_REG_SIZE(SOC_NV_FLASH_NODE) /
				DT_PROP(SOC_NV_FLASH_NODE, erase_block_size),
	.pages_size = DT_PROP(SOC_NV_FLASH_NODE, erase_block_size),
};

static void flash_lpc_pages_layout(const struct device *dev,
			const struct flash_pages_layout **layout,
			size_t *layout_size)
{
	*layout = &dev_layout;
	*layout_size = 1;
}
#endif /* CONFIG_FLASH_PAGE_LAYOUT */

static const struct flash_parameters *
flash_lpc_get_parameters(const struct device *dev)
{
	ARG_UNUSED(dev);

	return &flash_lpc_parameters;
}

static struct flash_priv flash_data;

static const struct flash_driver_api flash_lpc_api = {
	.erase = flash_lpc_erase,
	.write = flash_lpc_write,
	.read = flash_lpc_read,
	.get_parameters = flash_lpc_get_parameters,
#if defined(CONFIG_FLASH_PAGE_LAYOUT)
	.page_layout = flash_lpc_pages_layout,
#endif
};

static int flash_lpc_init(const struct device *dev)
{
	struct flash_priv *priv = dev->data;

	k_sem_init(&priv->write_lock, 1, 1);

	priv->pflash_block_base = DT_REG_ADDR(SOC_NV_FLASH_NODE);

#if defined(FSL_FEATURE_SYSCON_FLASH_SECTOR_SIZE_BYTES)
	priv->sector_size = FSL_FEATURE_SYSCON_FLASH_SECTOR_SIZE_BYTES;
#else
	#error "Sector size not set"
#endif

	return 0;
}

DEVICE_DT_INST_DEFINE(0, flash_lpc_init, NULL,
			&flash_data, NULL, POST_KERNEL,
			CONFIG_FLASH_INIT_PRIORITY, &flash_lpc_api);
