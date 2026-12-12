/*
 * Copyright (c) 2024 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/drivers/flash.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/barrier.h>
#include <ironside/se/versions.h>

#if defined(CONFIG_MRAM_LATENCY) && defined(CONFIG_SOC_SERIES_NRF54H)
#define USE_MRAM_LATENCY_SERVICE 1
#else
#define USE_MRAM_LATENCY_SERVICE 0
#endif

#if USE_MRAM_LATENCY_SERVICE
#include "../soc/nordic/common/mram_latency.h"
#endif
#if defined(CONFIG_HAS_IRONSIDE_SE)
#include <ironside/se/boot_report.h>
#endif

LOG_MODULE_REGISTER(flash_nrf_mram, CONFIG_FLASH_LOG_LEVEL);

#define DT_DRV_COMPAT nordic_mram

#define MRAM_NVM_CHILD_NODE DT_INST_CHILD(0, mram_memory_0)

#define MRAM_START DT_REG_ADDR(MRAM_NVM_CHILD_NODE)
#define MRAM_SIZE  DT_REG_SIZE(MRAM_NVM_CHILD_NODE)

#define MRAM_WORD_SIZE 16
#define MRAM_WORD_MASK 0xf

#define WRITE_BLOCK_SIZE DT_PROP_OR(MRAM_NVM_CHILD_NODE, write_block_size, MRAM_WORD_SIZE)
#define ERASE_BLOCK_SIZE DT_PROP_OR(MRAM_NVM_CHILD_NODE, erase_block_size, WRITE_BLOCK_SIZE)

#define ERASE_VALUE 0xff

#define SOC_NRF_MRAM_BANK_11_ADDRESS (DT_REG_ADDR(DT_NODELABEL(mram11)))

#define IRONSIDE_SE_SUPPORT_READY_VER IRONSIDE_SE_V23_1_2_21

BUILD_ASSERT(MRAM_START > 0, "nordic,mram: start address expected to be non-zero");
BUILD_ASSERT((WRITE_BLOCK_SIZE % MRAM_WORD_SIZE) == 0,
	     "write-block-size expected to be a multiple of MRAM_WORD_SIZE");
BUILD_ASSERT((ERASE_BLOCK_SIZE % WRITE_BLOCK_SIZE) == 0,
	     "erase-block-size expected to be a multiple of write-block-size");

struct flash_nrf_mram_data {
	uint32_t ironside_se_ver;
	struct k_mutex mutex;
};

/**
 * Safely probes one MRAM word to detect a BusFault.
 *
 * The function temporarily masks fault handling and ignores BusFault escalation
 * while reading one aligned MRAM word. It then checks and clears BFSR status
 * bits to determine whether the read faulted.
 *
 * @param addr Address to probe. The read is performed on the 16-byte-aligned
 *             base address that contains this location.
 *
 * @retval 0 Read completed without BusFault.
 * @retval non-zero BusFault was observed during the read.
 */
static uint32_t flash_nrf_mram_detect_corrupt_word(uint32_t addr)
{
	uint32_t rdata;
	uint32_t faulted;
	unsigned int irq_lock_key = irq_lock();

	/* Clear any pre-existing BusFault status bits (write-1-to-clear) */
	SCB->CFSR = SCB_CFSR_BUSFAULTSR_Msk;   /* 0x0000FF00 — entire BFSR byte */

	__set_FAULTMASK(1);
	SCB->CCR |= SCB_CCR_BFHFNMIGN_Msk;

	/* Ensure that all operations are in effect before doing the risky read */
	barrier_dsync_fence_full();
	barrier_isync_fence_full();

	/* Read operation that may fault */
	rdata = *(volatile uint32_t *)(addr & ~MRAM_WORD_MASK);

	/* DSB ensures the load and any resulting fault status write complete */
	barrier_dsync_fence_full();

	/* Read fault status BEFORE re-enabling faults */
	faulted = (SCB->CFSR & SCB_CFSR_BUSFAULTSR_Msk);

	/* Clear whatever was recorded so we don't leave stale status */
	SCB->CFSR = SCB_CFSR_BUSFAULTSR_Msk;

	__set_FAULTMASK(0);
	SCB->CCR &= ~SCB_CCR_BFHFNMIGN_Msk;

	barrier_dsync_fence_full();
	barrier_isync_fence_full();

	irq_unlock(irq_lock_key);

	return faulted;    /* 0 = read succeeded, non-zero = bus fault occurred */
}


/**
 * Write data to an aligned MRAM word and verify the write succeeded.
 *
 * Writes @p len bytes to @p addr and then calls flash_nrf_mram_detect_corrupt_word()
 * to confirm the write did not leave a corrupted word. The operation is retried
 * up to CONFIG_NRF_MRAM_MAX_RETRIES times before returning an error.
 *
 * @param addr  Destination address. Must be aligned to MRAM_WORD_SIZE (16 bytes).
 * @param data  Pointer to the source data buffer.
 * @param len   Number of bytes to write. Must be a multiple of MRAM_WORD_SIZE.
 *
 * @retval 0       Write succeeded and no corruption was detected.
 * @retval -EIO    Write failed after all retries.
 */
static int flash_nrf_mram_write_and_verify_word(uint32_t addr, const void *data, size_t len)
{
	uint8_t retries = CONFIG_NRF_MRAM_MAX_RETRIES;

	while (retries--) {
		/* Check if data address is aligned to 4 bytes */
		if (((uintptr_t)data % 4) == 0) {
			/* Aligned: use fast uint32_t copies */
			for (size_t i = 0; i < len / 4; i++) {
				((uint32_t *)addr)[i] = ((const uint32_t *)data)[i];
			}
		} else {
			/* Not aligned: use memcpy */
			memcpy((void *)addr, data, len);
		}

		if (!flash_nrf_mram_detect_corrupt_word(addr)) {
			return 0;
		}
		LOG_ERR("MRAM write verification failed at address 0x%x, retrying... (%u retries "
			"left)",
			addr, retries);
	}

	return -EIO;
}

/**
 * Erase an aligned MRAM word region and verify the erase succeeded.
 *
 * Fills @p len bytes starting at @p addr with ERASE_VALUE (0xFF) and then
 * calls flash_nrf_mram_detect_corrupt_word() to confirm the operation did not leave
 * a corrupted word. The operation is retried up to CONFIG_NRF_MRAM_MAX_RETRIES
 * times before returning an error.
 *
 * @param addr  Destination address. Must be aligned to MRAM_WORD_SIZE (16 bytes).
 * @param len   Number of bytes to erase. Must be a multiple of MRAM_WORD_SIZE.
 *
 * @retval 0       Erase succeeded and no corruption was detected.
 * @retval -EIO    Erase failed after all retries.
 */
static int flash_nrf_mram_erase_and_verify_word(uint32_t addr, size_t len)
{
	uint8_t retries = CONFIG_NRF_MRAM_MAX_RETRIES;

	while (retries--) {
		for (size_t i = 0; i < len / 4; i++) {
			((uint32_t *)addr)[i] = 0xffffffffU;
		}
		if (!flash_nrf_mram_detect_corrupt_word(addr)) {
			return 0;
		}
		LOG_ERR("MRAM erase verification failed at address 0x%x, retrying... (%u retries "
			"left)",
			addr, retries);
	}

	return -EIO;
}

#if USE_MRAM_LATENCY_SERVICE
static inline bool flash_nrf_mram_ready(uint32_t addr, uint32_t ironside_se_ver)
{
	if (ironside_se_ver < IRONSIDE_SE_SUPPORT_READY_VER) {
		return true;
	}

	if (addr < SOC_NRF_MRAM_BANK_11_ADDRESS) {
		return (bool)NRF_MRAMC110->READY;
	} else {
		return (bool)NRF_MRAMC111->READY;
	}
}
#else
static inline bool flash_nrf_mram_ready(uint32_t addr, uint32_t ironside_se_ver)
{
	ARG_UNUSED(addr);
	ARG_UNUSED(ironside_se_ver);
	return true;
}
#endif

/**
 * @param[in,out] offset      Relative offset into memory, from the driver API.
 * @param[in]     len         Number of bytes for the intended operation.
 * @param[in]     must_align  Require MRAM word alignment, if applicable.
 *
 * @return Absolute address in MRAM, or NULL if @p offset or @p len are not
 *         within bounds or appropriately aligned.
 */
static uintptr_t validate_and_map_addr(off_t offset, size_t len, bool must_align)
{
	if (unlikely(offset < 0 || offset >= MRAM_SIZE || len > MRAM_SIZE - offset)) {
		LOG_ERR("invalid offset: %ld:%zu", (long)offset, len);
		return 0;
	}

	const uintptr_t addr = MRAM_START + offset;

	if (WRITE_BLOCK_SIZE > 1 && must_align &&
	    unlikely((addr % WRITE_BLOCK_SIZE) != 0 || (len % WRITE_BLOCK_SIZE) != 0)) {
		LOG_ERR("invalid alignment: %p:%zu", (void *)addr, len);
		return 0;
	}

	return addr;
}

static int flash_nrf_mram_read(const struct device *dev, off_t offset, void *data, size_t len)
{
	ARG_UNUSED(dev);

	const uintptr_t addr = validate_and_map_addr(offset, len, false);

	if (!addr) {
		return -EINVAL;
	}

	LOG_DBG("read: %p:%zu", (void *)addr, len);

	memcpy(data, (void *)addr, len);

	return 0;
}

static int flash_nrf_mram_write(const struct device *dev, off_t offset, const void *data,
				size_t len)
{
	struct flash_nrf_mram_data *dev_data = dev->data;
	uint32_t ironside_se_ver = dev_data->ironside_se_ver;
	int ret = 0;

	const uintptr_t addr = validate_and_map_addr(offset, len, true);

	if (!addr) {
		return -EINVAL;
	}

	LOG_DBG("write: %p:%zu", (void *)addr, len);

	k_mutex_lock(&dev_data->mutex, K_FOREVER);

	if (ironside_se_ver >= IRONSIDE_SE_SUPPORT_READY_VER) {
#if USE_MRAM_LATENCY_SERVICE
		int rc = mram_no_latency_sync_request();

		if (rc) {
			LOG_ERR("Failed to request no-latency mode for MRAM write");
			ret = -EIO;
			goto unlock;
		}
#endif
	}

	for (uint32_t i = 0; i < (len / MRAM_WORD_SIZE); i++) {
		while (!flash_nrf_mram_ready(addr + (i * MRAM_WORD_SIZE), ironside_se_ver)) {
			/* Wait until MRAM controller is ready */
		}
		ret = flash_nrf_mram_write_and_verify_word(
			addr + (i * MRAM_WORD_SIZE),
			(void *)((uintptr_t)data + (i * MRAM_WORD_SIZE)), MRAM_WORD_SIZE);
		if (ret) {
			goto latency_release;
		}
	}

latency_release:
	if (ironside_se_ver >= IRONSIDE_SE_SUPPORT_READY_VER) {
#if USE_MRAM_LATENCY_SERVICE
		int rc = mram_no_latency_sync_release();

		if (rc) {
			LOG_ERR("Failed to release no-latency mode for MRAM write");
			ret = -EIO;
		}
#endif
	}
#if USE_MRAM_LATENCY_SERVICE
unlock:
#endif
	k_mutex_unlock(&dev_data->mutex);
	return ret;
}

static int flash_nrf_mram_erase(const struct device *dev, off_t offset, size_t size)
{
	struct flash_nrf_mram_data *dev_data = dev->data;
	uint32_t ironside_se_ver = dev_data->ironside_se_ver;
	int ret = 0;

	const uintptr_t addr = validate_and_map_addr(offset, size, true);

	if (!addr) {
		return -EINVAL;
	}

	LOG_DBG("erase: %p:%zu", (void *)addr, size);

	k_mutex_lock(&dev_data->mutex, K_FOREVER);

	/* Ensure that the mramc banks are powered on */
	if (ironside_se_ver >= IRONSIDE_SE_SUPPORT_READY_VER) {
#if USE_MRAM_LATENCY_SERVICE
		int rc = mram_no_latency_sync_request();

		if (rc) {
			LOG_ERR("Failed to request no-latency mode for MRAM erase");
			ret = -EIO;
			goto unlock;
		}
#endif
	}

	for (uint32_t i = 0; i < (size / MRAM_WORD_SIZE); i++) {
		while (!flash_nrf_mram_ready(addr + (i * MRAM_WORD_SIZE), ironside_se_ver)) {
			/* Wait until MRAM controller is ready */
		}
		ret = flash_nrf_mram_erase_and_verify_word(addr + (i * MRAM_WORD_SIZE),
							   MRAM_WORD_SIZE);
		if (ret) {
			goto latency_release;
		}
	}

latency_release:
	if (ironside_se_ver >= IRONSIDE_SE_SUPPORT_READY_VER) {
#if USE_MRAM_LATENCY_SERVICE
		int rc = mram_no_latency_sync_release();

		if (rc) {
			LOG_ERR("Failed to release no-latency mode for MRAM erase");
			ret = -EIO;
		}
#endif
	}
#if USE_MRAM_LATENCY_SERVICE
unlock:
#endif
	k_mutex_unlock(&dev_data->mutex);
	return ret;
}

static int flash_nrf_mram_get_size(const struct device *dev, uint64_t *size)
{
	ARG_UNUSED(dev);

	*size = MRAM_SIZE;

	return 0;
}

static const struct flash_parameters *flash_nrf_mram_get_parameters(const struct device *dev)
{
	ARG_UNUSED(dev);

	static const struct flash_parameters parameters = {
		.write_block_size = WRITE_BLOCK_SIZE,
		.erase_value = ERASE_VALUE,
		.caps = {
			.no_explicit_erase = true,
		},
	};

	return &parameters;
}

#if defined(CONFIG_FLASH_PAGE_LAYOUT)
static void flash_nrf_mram_page_layout(const struct device *dev,
				       const struct flash_pages_layout **layout,
				       size_t *layout_size)
{
	ARG_UNUSED(dev);

	static const struct flash_pages_layout pages_layout = {
		.pages_count = (MRAM_SIZE) / (ERASE_BLOCK_SIZE),
		.pages_size = ERASE_BLOCK_SIZE,
	};

	*layout = &pages_layout;
	*layout_size = 1;
}
#endif

static DEVICE_API(flash, flash_nrf_mram_api) = {
	.read = flash_nrf_mram_read,
	.write = flash_nrf_mram_write,
	.erase = flash_nrf_mram_erase,
	.get_size = flash_nrf_mram_get_size,
	.get_parameters = flash_nrf_mram_get_parameters,
#if defined(CONFIG_FLASH_PAGE_LAYOUT)
	.page_layout = flash_nrf_mram_page_layout,
#endif
};

static int flash_nrf_mram_init(const struct device *dev)
{
	struct flash_nrf_mram_data *dev_data = dev->data;
#if defined(CONFIG_HAS_IRONSIDE_SE) && defined(IRONSIDE_SE_BOOT_REPORT)
	dev_data->ironside_se_ver = IRONSIDE_SE_BOOT_REPORT->ironside_se_version_int;
#else
	dev_data->ironside_se_ver = 0;
#endif
	LOG_DBG("Ironside SE version: %u", dev_data->ironside_se_ver);

	k_mutex_init(&dev_data->mutex);

	return 0;
}

static struct flash_nrf_mram_data flash_nrf_mram_dev_data;

DEVICE_DT_INST_DEFINE(0, flash_nrf_mram_init, NULL, &flash_nrf_mram_dev_data, NULL, POST_KERNEL,
		      CONFIG_FLASH_INIT_PRIORITY, &flash_nrf_mram_api);
