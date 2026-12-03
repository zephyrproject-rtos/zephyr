/*
 * Copyright (c) 2026 GigaDevice Semiconductor Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "flash_gd32.h"

#include <string.h>
#include <zephyr/cache.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <gd32_fmc.h>

LOG_MODULE_DECLARE(flash_gd32);

#define GD32_NV_FLASH_H73X_75X_NODE      SOC_NV_FLASH_NODE
#define GD32_NV_FLASH_H73X_75X_TIMEOUT   DT_PROP(GD32_NV_FLASH_H73X_75X_NODE, max_erase_time_ms)
#define GD32_NV_FLASH_H73X_75X_PAGE_SIZE DT_PROP(GD32_NV_FLASH_H73X_75X_NODE, page_size)

#define GD32_FMC_H73X_75X_WORD_SIZE 4U

BUILD_ASSERT(SOC_NV_FLASH_PRG_SIZE == GD32_FMC_H73X_75X_WORD_SIZE,
	     "GD32H73x_75x FMC requires write-block-size = <4>");

BUILD_ASSERT(SOC_NV_FLASH_SIZE % GD32_NV_FLASH_H73X_75X_PAGE_SIZE == 0,
	     "GD32H73x_75x flash size must be a multiple of page-size");

#define GD32_FMC_H73X_75X_WRITE_ERR (FMC_STAT_WPERR | FMC_STAT_PGSERR)
#define GD32_FMC_H73X_75X_ERASE_ERR (FMC_STAT_WPERR | FMC_STAT_PGSERR)

#ifdef CONFIG_FLASH_PAGE_LAYOUT
static const struct flash_pages_layout gd32_fmc_h73x_75x_layout[] = {
	{.pages_size = GD32_NV_FLASH_H73X_75X_PAGE_SIZE,
	 .pages_count = SOC_NV_FLASH_SIZE / GD32_NV_FLASH_H73X_75X_PAGE_SIZE}};
#endif

static inline void gd32_fmc_h73x_75x_unlock(void)
{
	if ((FMC_CTL & FMC_CTL_LK) != 0U) {
		FMC_KEY = UNLOCK_KEY0;
		FMC_KEY = UNLOCK_KEY1;
	}
}

static inline void gd32_fmc_h73x_75x_lock(void)
{
	FMC_CTL |= FMC_CTL_LK;
}

static int gd32_fmc_h73x_75x_wait_idle(void)
{
	const int64_t expired_time = k_uptime_get() + GD32_NV_FLASH_H73X_75X_TIMEOUT;

	while ((FMC_STAT & FMC_STAT_BUSY) != 0U) {
		if (k_uptime_get() > expired_time) {
			return -ETIMEDOUT;
		}
	}

	return 0;
}

static int gd32_fmc_h73x_75x_cache_sync(uint32_t addr, size_t len)
{
#if defined(CONFIG_DCACHE) && defined(CONFIG_CACHE_MANAGEMENT)
	return arch_dcache_flush_and_invd_range((void *)addr, len);
#else
	ARG_UNUSED(addr);
	ARG_UNUSED(len);

	return 0;
#endif
}

bool flash_gd32_valid_range(off_t offset, uint32_t len, bool write)
{
	const uint32_t align =
		write ? GD32_FMC_H73X_75X_WORD_SIZE : GD32_NV_FLASH_H73X_75X_PAGE_SIZE;

	if ((offset < 0) || ((uint32_t)offset > SOC_NV_FLASH_SIZE) ||
	    (len > (SOC_NV_FLASH_SIZE - (uint32_t)offset))) {
		return false;
	}

	return ((offset % align) == 0) && ((len % align) == 0U);
}

static int gd32_fmc_h73x_75x_word_program(uint32_t addr, const uint8_t *data)
{
	uint32_t word;
	int ret;

	/* The caller buffer carries no alignment guarantee. */
	memcpy(&word, data, sizeof(word));

	*(volatile uint32_t *)addr = word;
	__ISB();
	__DSB();

	ret = gd32_fmc_h73x_75x_wait_idle();
	if (ret < 0) {
		return ret;
	}

	if ((FMC_STAT & GD32_FMC_H73X_75X_WRITE_ERR) != 0U) {
		FMC_STAT = GD32_FMC_H73X_75X_WRITE_ERR;
		LOG_ERR("FMC word program at 0x%08x failed", addr);
		return -EIO;
	}

	FMC_STAT = FMC_STAT_ENDF;

	return 0;
}

int flash_gd32_write_range(off_t offset, const void *data, size_t len)
{
	const uint32_t start = SOC_NV_FLASH_ADDR + offset;
	const size_t total = len;
	uint32_t addr = start;
	const uint8_t *src = data;
	int ret;
	int cache_ret;

	gd32_fmc_h73x_75x_unlock();

	ret = gd32_fmc_h73x_75x_wait_idle();
	if (ret < 0) {
		goto lock_out;
	}

	FMC_CTL |= FMC_CTL_PG;
	__ISB();
	__DSB();

	while (len > 0U) {
		ret = gd32_fmc_h73x_75x_word_program(addr, src);
		if (ret < 0) {
			break;
		}

		addr += GD32_FMC_H73X_75X_WORD_SIZE;
		src += GD32_FMC_H73X_75X_WORD_SIZE;
		len -= GD32_FMC_H73X_75X_WORD_SIZE;
	}

	FMC_CTL &= ~FMC_CTL_PG;

lock_out:
	gd32_fmc_h73x_75x_lock();

	/* Invalidate the written range, even on partial failure. */
	cache_ret = gd32_fmc_h73x_75x_cache_sync(start, total);
	if (ret == 0) {
		ret = cache_ret;
	}

	return ret;
}

static int gd32_fmc_h73x_75x_sector_erase(uint32_t address)
{
	int ret;

	gd32_fmc_h73x_75x_unlock();

	ret = gd32_fmc_h73x_75x_wait_idle();
	if (ret < 0) {
		goto lock_out;
	}

	FMC_CTL |= FMC_CTL_SER;
	FMC_ADDR = address;
	FMC_CTL |= FMC_CTL_START;

	ret = gd32_fmc_h73x_75x_wait_idle();
	if (ret < 0) {
		goto clear_out;
	}

	if ((FMC_STAT & GD32_FMC_H73X_75X_ERASE_ERR) != 0U) {
		ret = -EIO;
		FMC_STAT = GD32_FMC_H73X_75X_ERASE_ERR;
		LOG_ERR("FMC sector 0x%08x erase failed", address);
	} else {
		FMC_STAT = FMC_STAT_ENDF;
	}

clear_out:
	FMC_CTL &= ~FMC_CTL_SER;

lock_out:
	gd32_fmc_h73x_75x_lock();

	return ret;
}

int flash_gd32_erase_block(off_t offset, size_t size)
{
	const uint32_t start = SOC_NV_FLASH_ADDR + offset;
	const size_t total = size;
	uint32_t page_addr = start;
	int ret = 0;
	int cache_ret;

	while (size > 0U) {
		ret = gd32_fmc_h73x_75x_sector_erase(page_addr);
		if (ret < 0) {
			break;
		}

		page_addr += GD32_NV_FLASH_H73X_75X_PAGE_SIZE;
		size -= GD32_NV_FLASH_H73X_75X_PAGE_SIZE;
	}

	/* Invalidate the erased range, even on partial failure. */
	cache_ret = gd32_fmc_h73x_75x_cache_sync(start, total);
	if (ret == 0) {
		ret = cache_ret;
	}

	return ret;
}

#ifdef CONFIG_FLASH_PAGE_LAYOUT
void flash_gd32_pages_layout(const struct device *dev, const struct flash_pages_layout **layout,
			     size_t *layout_size)
{
	ARG_UNUSED(dev);

	*layout = gd32_fmc_h73x_75x_layout;
	*layout_size = ARRAY_SIZE(gd32_fmc_h73x_75x_layout);
}
#endif /* CONFIG_FLASH_PAGE_LAYOUT */
