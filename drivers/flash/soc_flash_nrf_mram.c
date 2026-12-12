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

#if defined(CONFIG_HAS_IRONSIDE_SE)
#include <ironside/se/boot_report.h>
#endif

#if defined(CONFIG_HAS_IRONSIDE_SE) && defined(IRONSIDE_SE_BOOT_REPORT)
#define HAS_IRONSIDE_VERSION 1
#if defined(CONFIG_SOC_SERIES_NRF54H)
#define IRONSIDE_SE_SUPPORT_READY_VER IRONSIDE_SE_V23_1_2_21
#elif defined(CONFIG_SOC_SERIES_NRF92)
#define IRONSIDE_SE_SUPPORT_READY_VER IRONSIDE_SE_V23_5_0_28
#endif
#else
#define HAS_IRONSIDE_VERSION 0
#endif

#if defined(CONFIG_NRF_MRAM_CHECK_READY_BIT) && !defined(IRONSIDE_SE_SUPPORT_READY_VER)
#error "MRAM polling requires a supported Ironside SE version"
#endif

#if defined(CONFIG_MRAM_LATENCY) && HAS_IRONSIDE_VERSION
#define USE_MRAM_LATENCY_SERVICE 1
#else
#define USE_MRAM_LATENCY_SERVICE 0
#endif

#if USE_MRAM_LATENCY_SERVICE
#include "../soc/nordic/common/mram_latency.h"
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

BUILD_ASSERT(MRAM_START > 0, "nordic,mram: start address expected to be non-zero");
BUILD_ASSERT((WRITE_BLOCK_SIZE % MRAM_WORD_SIZE) == 0,
	     "write-block-size expected to be a multiple of MRAM_WORD_SIZE");
BUILD_ASSERT((ERASE_BLOCK_SIZE % WRITE_BLOCK_SIZE) == 0,
	     "erase-block-size expected to be a multiple of write-block-size");

struct nrf_mram_data_t {
	uint32_t ironside_se_ver;
	struct k_mutex nrf_mram_mutex;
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
static uint32_t nrf_mram_detect_corrupt_word(uint32_t addr)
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

#if defined(CONFIG_NRF_MRAM_CHECK_READY_BIT)
static inline NRF_MRAMC_Type *nrf_mram_ctrl(uint32_t addr)
{
	return (addr < SOC_NRF_MRAM_BANK_11_ADDRESS) ? NRF_MRAMC110 : NRF_MRAMC111;
}

static int nrf_mram_poll(volatile const uint32_t *reg)
{
	if (WAIT_FOR(*reg != 0U, CONFIG_NRF_MRAM_READY_TIMEOUT_US, NULL)) {
		return 0;
	}

	return -ETIMEDOUT;
}
#endif

#if defined(CONFIG_NRF_MRAM_CHECK_READY_BIT)
static inline int nrf_mram_wait_ready(const struct device *dev, uint32_t addr)
{
	const struct nrf_mram_data_t *mram_data = dev->data;

	if (mram_data->ironside_se_ver >= IRONSIDE_SE_SUPPORT_READY_VER) {
		return nrf_mram_poll(&nrf_mram_ctrl(addr)->READY);
	}

	return 0;
}
#else
static inline int nrf_mram_wait_ready(const struct device *dev, uint32_t addr)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(addr);

	return 0;
}
#endif

#if defined(CONFIG_NRF_MRAM_CHECK_READY_BIT)
static inline int nrf_mram_wait_write_done(const struct device *dev, uint32_t addr)
{
	const struct nrf_mram_data_t *mram_data = dev->data;
	int ret = 0;

	if (mram_data->ironside_se_ver >= IRONSIDE_SE_SUPPORT_READY_VER) {
		barrier_dsync_fence_full();
#if defined(CONFIG_NRF_MRAM_CHECK_READYNEXT_BIT)
		ret = nrf_mram_poll(&nrf_mram_ctrl(addr)->READYNEXT);

		if (ret) {
			return ret;
		}
#endif
		ret = nrf_mram_wait_ready(dev, addr);
	}

	return ret;
}
#else
static inline int nrf_mram_wait_write_done(const struct device *dev, uint32_t addr)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(addr);

	return 0;
}
#endif

/**
 * Prepare MRAM for write operation.
 *
 * In case of an error returned by the latency call,
 * the operation is not retried and -EIO is returned instead.
 *
 * @param dev   Pointer to the device structure for the MRAM controller.
 * @retval 0    Success
 * @retval -EIO I/O error occurred
 */
static int nrf_mram_write_prepare(const struct device *dev)
{
	ARG_UNUSED(dev);
#if defined(CONFIG_NRF_MRAM_CHECK_READY_BIT)
#if USE_MRAM_LATENCY_SERVICE
	const struct nrf_mram_data_t *nrf_mram_data = dev->data;

	if (nrf_mram_data->ironside_se_ver >= IRONSIDE_SE_SUPPORT_READY_VER) {
		int rc = mram_no_latency_sync_request();

		if (rc) {
			return -EIO;
		}
	}
#endif
#endif
	return 0;
}

/**
 * Release MRAM after write operation.
 *
 * In case of an error returned by the latency call,
 * the operation is not retried and -EIO is returned instead.
 *
 * @param dev   Pointer to the device structure for the MRAM controller.
 * @retval 0    Success
 * @retval -EIO I/O error occurred
 */
static int nrf_mram_write_release(const struct device *dev)
{
	ARG_UNUSED(dev);
#if defined(CONFIG_NRF_MRAM_CHECK_READY_BIT)
#if USE_MRAM_LATENCY_SERVICE
	const struct nrf_mram_data_t *nrf_mram_data = dev->data;

	if (nrf_mram_data->ironside_se_ver >= IRONSIDE_SE_SUPPORT_READY_VER) {
		int rc = mram_no_latency_sync_release();

		if (rc) {
			return -EIO;
		}
	}
#endif
#endif
	return 0;
}

/**
 * Write data to an aligned MRAM word and verify the write succeeded.
 *
 * Writes @p len bytes to @p addr and then calls nrf_mram_detect_corrupt_word()
 * to confirm the write did not leave a corrupted word. The operation is retried
 * up to CONFIG_NRF_MRAM_MAX_RETRIES times before returning an error.
 *
 * @param dev   Pointer to the device structure for the MRAM controller.
 * @param addr  Destination address. Must be aligned to MRAM_WORD_SIZE (16 bytes).
 * @param data  Pointer to the source data buffer.
 * @param len   Number of bytes to write. Must be a multiple of MRAM_WORD_SIZE.
 * @param[out] retries      Number of retries attempted.
 *
 * @retval 0          Write succeeded and no corruption was detected.
 * @retval -EINVAL    Invalid argument (e.g., retries is NULL).
 * @retval -EIO       Write failed after all retries.
 * @retval -ETIMEDOUT Write timed out waiting for MRAM ready signal.
 */
static int nrf_mram_write_and_verify_word(const struct device *dev, uint32_t addr, const void *data,
					  size_t len, uint8_t *retries)
{
	int ret;

	if (!retries) {
		return -EINVAL;
	}

	*retries = 0;

	while (*retries < CONFIG_NRF_MRAM_MAX_RETRIES) {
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

		ret = nrf_mram_wait_write_done(dev, addr);
		if (ret) {
			return ret;
		}

		if (!nrf_mram_detect_corrupt_word(addr)) {
			return 0;
		}

		(*retries)++;
	}

	return -EIO;
}

/**
 * Erase an aligned MRAM word region and verify the erase succeeded.
 *
 * Fills @p len bytes starting at @p addr with ERASE_VALUE (0xFF) and then
 * calls nrf_mram_detect_corrupt_word() to confirm the operation did not leave
 * a corrupted word. The operation is retried up to CONFIG_NRF_MRAM_MAX_RETRIES
 * times before returning an error.
 *
 * @param dev   Pointer to the device structure for the MRAM controller.
 * @param addr  Destination address. Must be aligned to MRAM_WORD_SIZE (16 bytes).
 * @param len   Number of bytes to erase. Must be a multiple of MRAM_WORD_SIZE.
 * @param[out] retries      Number of retries attempted.
 *
 * @retval 0          Erase succeeded and no corruption was detected.
 * @retval -EIO       Erase failed after all retries.
 * @retval -EINVAL    Invalid argument (e.g., retries is NULL).
 * @retval -ETIMEDOUT Erase timed out waiting for MRAM ready signal.
 */
static int nrf_mram_erase_and_verify_word(const struct device *dev, uint32_t addr, size_t len,
					  uint8_t *retries)
{
	int ret;

	if (!retries) {
		return -EINVAL;
	}

	*retries = 0;

	while (*retries < CONFIG_NRF_MRAM_MAX_RETRIES) {
		for (size_t i = 0; i < len / 4; i++) {
			((uint32_t *)addr)[i] = 0xffffffffU;
		}

		ret = nrf_mram_wait_write_done(dev, addr);
		if (ret) {
			return ret;
		}

		if (!nrf_mram_detect_corrupt_word(addr)) {
			return 0;
		}

		(*retries)++;
	}

	return -EIO;
}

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

static int nrf_mram_read(const struct device *dev, off_t offset, void *data, size_t len)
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

static int nrf_mram_write(const struct device *dev, off_t offset, const void *data, size_t len)
{
	struct nrf_mram_data_t *nrf_mram_data = dev->data;
	int ret = 0;
	int prep_rc = 0;
	int rel_rc = 0;
	uint8_t retries = 0;
	uint32_t last_addr = 0;

	const uintptr_t addr = validate_and_map_addr(offset, len, true);

	if (!addr) {
		return -EINVAL;
	}

	if (len == 0) {
		return 0;
	}

	LOG_DBG("write: %p:%zu", (void *)addr, len);

	k_mutex_lock(&nrf_mram_data->nrf_mram_mutex, K_FOREVER);

	prep_rc = nrf_mram_write_prepare(dev);
	if (prep_rc) {
		goto unlock;
	}

	for (uint32_t i = 0; i < (len / MRAM_WORD_SIZE); i++) {
		const uint32_t waddr = addr + (i * MRAM_WORD_SIZE);

		retries = 0;
		last_addr = waddr;
		if (i == 0) {
			ret = nrf_mram_wait_ready(dev, waddr);
		}
		if (ret == 0) {
			ret = nrf_mram_write_and_verify_word(dev, waddr,
				(const void *)((uintptr_t)data + (i * MRAM_WORD_SIZE)),
				MRAM_WORD_SIZE, &retries);
		}
		if (ret) {
			break;
		}
	}

	rel_rc = nrf_mram_write_release(dev);
unlock:
	k_mutex_unlock(&nrf_mram_data->nrf_mram_mutex);

	if (prep_rc) {
		LOG_ERR("Failed to prepare MRAM for write %d", prep_rc);
		return prep_rc;
	}

	if (ret) {
		if (retries == 0) {
			LOG_ERR("write failed: %d", ret);
		} else {
			LOG_ERR("write failed at address 0x%08x after %d retries: %d",
				last_addr, retries, ret);
		}
	}

	if (rel_rc) {
		LOG_ERR("Failed to release MRAM after write %d", rel_rc);
	}

	return ret ? ret : rel_rc;
}

static int nrf_mram_erase(const struct device *dev, off_t offset, size_t size)
{
	struct nrf_mram_data_t *nrf_mram_data = dev->data;
	int ret = 0;
	int prep_rc = 0;
	int rel_rc = 0;
	uint8_t retries = 0;
	uint32_t last_addr = 0;

	const uintptr_t addr = validate_and_map_addr(offset, size, true);

	if (!addr) {
		return -EINVAL;
	}

	if (size == 0) {
		return 0;
	}

	LOG_DBG("erase: %p:%zu", (void *)addr, size);

	k_mutex_lock(&nrf_mram_data->nrf_mram_mutex, K_FOREVER);

	prep_rc = nrf_mram_write_prepare(dev);
	if (prep_rc) {
		goto unlock;
	}

	for (uint32_t i = 0; i < (size / MRAM_WORD_SIZE); i++) {
		const uint32_t waddr = addr + (i * MRAM_WORD_SIZE);

		retries = 0;
		last_addr = waddr;
		if (i == 0) {
			ret = nrf_mram_wait_ready(dev, waddr);
		}
		if (ret == 0) {
			ret = nrf_mram_erase_and_verify_word(dev,
							     waddr,
							     MRAM_WORD_SIZE, &retries);
		}
		if (ret) {
			break;
		}
	}

	rel_rc = nrf_mram_write_release(dev);
unlock:
	k_mutex_unlock(&nrf_mram_data->nrf_mram_mutex);

	if (prep_rc) {
		LOG_ERR("Failed to prepare MRAM for erase %d", prep_rc);
		return prep_rc;
	}

	if (ret) {
		if (retries == 0) {
			LOG_ERR("erase failed: %d", ret);
		} else {
			LOG_ERR("erase failed at address 0x%08x after %d retries: %d",
				last_addr, retries, ret);
		}
	}

	if (rel_rc) {
		LOG_ERR("Failed to release MRAM after erase %d", rel_rc);
	}

	return ret ? ret : rel_rc;
}

static int nrf_mram_get_size(const struct device *dev, uint64_t *size)
{
	ARG_UNUSED(dev);

	*size = MRAM_SIZE;

	return 0;
}

static const struct flash_parameters *nrf_mram_get_parameters(const struct device *dev)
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
static void nrf_mram_page_layout(const struct device *dev, const struct flash_pages_layout **layout,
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

static DEVICE_API(flash, nrf_mram_api) = {
	.read = nrf_mram_read,
	.write = nrf_mram_write,
	.erase = nrf_mram_erase,
	.get_size = nrf_mram_get_size,
	.get_parameters = nrf_mram_get_parameters,
#if defined(CONFIG_FLASH_PAGE_LAYOUT)
	.page_layout = nrf_mram_page_layout,
#endif
};

static int nrf_mram_init(const struct device *dev)
{
	struct nrf_mram_data_t *nrf_mram_data = dev->data;

#if HAS_IRONSIDE_VERSION
	nrf_mram_data->ironside_se_ver = IRONSIDE_SE_BOOT_REPORT->ironside_se_version_int;
	LOG_DBG("Ironside SE version: %u", nrf_mram_data->ironside_se_ver);
#endif

	k_mutex_init(&nrf_mram_data->nrf_mram_mutex);

	return 0;
}

static struct nrf_mram_data_t nrf_mram_data;

DEVICE_DT_INST_DEFINE(0, nrf_mram_init, NULL, &nrf_mram_data, NULL, POST_KERNEL,
		      CONFIG_FLASH_INIT_PRIORITY, &nrf_mram_api);
