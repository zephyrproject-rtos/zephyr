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

#define MRAM_EMULATE_UNALIGNED IS_ENABLED(CONFIG_SOC_FLASH_NRF_EMULATE_ONE_BYTE_WRITE_ACCESS)

#define WRITE_BLOCK_SIZE_FROM_DT                                                                   \
	DT_PROP_OR(MRAM_NVM_CHILD_NODE, write_block_size, MRAM_WORD_SIZE)
/* When unaligned accesses are emulated, the driver accepts single byte writes. */
#define WRITE_BLOCK_SIZE (MRAM_EMULATE_UNALIGNED ? 1 : WRITE_BLOCK_SIZE_FROM_DT)
#define ERASE_BLOCK_SIZE DT_PROP_OR(MRAM_NVM_CHILD_NODE, erase_block_size, WRITE_BLOCK_SIZE_FROM_DT)

#define ERASE_VALUE 0xff

#define SOC_NRF_MRAM_BANK_11_ADDRESS (DT_REG_ADDR(DT_NODELABEL(mram11)))

#define IRONSIDE_SE_SUPPORT_READY_VER IRONSIDE_SE_V23_1_2_21

BUILD_ASSERT(MRAM_START > 0, "nordic,mram: start address expected to be non-zero");
BUILD_ASSERT((WRITE_BLOCK_SIZE_FROM_DT % MRAM_WORD_SIZE) == 0,
	     "write-block-size expected to be a multiple of MRAM_WORD_SIZE");
BUILD_ASSERT((ERASE_BLOCK_SIZE % WRITE_BLOCK_SIZE_FROM_DT) == 0,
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


/**
 * Write data to an aligned MRAM word and verify the write succeeded.
 *
 * Writes @p len bytes to @p addr and then calls nrf_mram_detect_corrupt_word()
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
static int nrf_mram_write_and_verify_word(uint32_t addr, const void *data, size_t len)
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

		if (!nrf_mram_detect_corrupt_word(addr)) {
			return 0;
		}
		LOG_ERR("MRAM write verification failed at address 0x%x, retrying... (%u retries "
			"left)",
			addr, retries);
	}

	return -EIO;
}

#if MRAM_EMULATE_UNALIGNED
/**
 * Write a partial MRAM word using read-modify-write and verify the result.
 *
 * Reads the containing MRAM word into a temporary buffer, updates only the
 * requested byte range, then writes and verifies the full word. Working on a
 * copy also means the bytes outside of the range are intact on every retry.
 *
 * @param addr  Destination address of the partial write.
 * @param data  Source data to write.
 * @param len   Number of bytes to write from @p data.
 *
 * @retval 0        Partial write and verification succeeded.
 * @retval -EINVAL  Provided range does not fit in the containing MRAM word.
 * @retval -EIO     Verification failed after retries.
 */
static int nrf_mram_write_and_verify_partial(uint32_t addr, const void *data, size_t len)
{
	uint8_t rbuf[MRAM_WORD_SIZE] __aligned(sizeof(uint32_t));

	if (unlikely(len > (MRAM_WORD_SIZE - (addr & MRAM_WORD_MASK)))) {
		LOG_ERR("invalid partial write length: addr=0x%x len=%zu", addr, len);
		return -EINVAL;
	}

	memcpy(rbuf, (void *)(addr & ~MRAM_WORD_MASK), MRAM_WORD_SIZE);
	memcpy(rbuf + (addr & MRAM_WORD_MASK), data, len);

	return nrf_mram_write_and_verify_word(addr & ~MRAM_WORD_MASK, rbuf, MRAM_WORD_SIZE);
}
#endif /* MRAM_EMULATE_UNALIGNED */

/**
 * Erase an aligned MRAM word region and verify the erase succeeded.
 *
 * Fills @p len bytes starting at @p addr with ERASE_VALUE (0xFF) and then
 * calls nrf_mram_detect_corrupt_word() to confirm the operation did not leave
 * a corrupted word. The operation is retried up to CONFIG_NRF_MRAM_MAX_RETRIES
 * times before returning an error.
 *
 * @param addr  Destination address. Must be aligned to MRAM_WORD_SIZE (16 bytes).
 * @param len   Number of bytes to erase. Must be a multiple of MRAM_WORD_SIZE.
 *
 * @retval 0       Erase succeeded and no corruption was detected.
 * @retval -EIO    Erase failed after all retries.
 */
static int nrf_mram_erase_and_verify_word(uint32_t addr, size_t len)
{
	uint8_t retries = CONFIG_NRF_MRAM_MAX_RETRIES;

	while (retries--) {
		for (size_t i = 0; i < len / 4; i++) {
			((uint32_t *)addr)[i] = 0xffffffffU;
		}
		if (!nrf_mram_detect_corrupt_word(addr)) {
			return 0;
		}
		LOG_ERR("MRAM erase verification failed at address 0x%x, retrying... (%u retries "
			"left)",
			addr, retries);
	}

	return -EIO;
}

#if MRAM_EMULATE_UNALIGNED
/**
 * Erase a partial MRAM word using read-modify-write and verify the result.
 *
 * Reads the containing MRAM word into a temporary buffer, applies the erase
 * value only to the requested byte range, then writes and verifies the full
 * word.
 *
 * @param addr  Destination address of the partial erase.
 * @param len   Number of bytes to erase.
 *
 * @retval 0        Partial erase and verification succeeded.
 * @retval -EINVAL  Provided range does not fit in the containing MRAM word.
 * @retval -EIO     Verification failed after retries.
 */
static int nrf_mram_erase_and_verify_partial(uint32_t addr, size_t len)
{
	uint8_t rbuf[MRAM_WORD_SIZE] __aligned(sizeof(uint32_t));

	if (unlikely(len > (MRAM_WORD_SIZE - (addr & MRAM_WORD_MASK)))) {
		LOG_ERR("invalid partial erase length: addr=0x%x len=%zu", addr, len);
		return -EINVAL;
	}

	memcpy(rbuf, (void *)(addr & ~MRAM_WORD_MASK), MRAM_WORD_SIZE);
	memset(rbuf + (addr & MRAM_WORD_MASK), ERASE_VALUE, len);

	return nrf_mram_write_and_verify_word(addr & ~MRAM_WORD_MASK, rbuf, MRAM_WORD_SIZE);
}
#endif /* MRAM_EMULATE_UNALIGNED */

#if USE_MRAM_LATENCY_SERVICE
static inline bool nrf_mram_ready(uint32_t addr, uint32_t ironside_se_ver)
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
static inline bool nrf_mram_ready(uint32_t addr, uint32_t ironside_se_ver)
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

#if MRAM_EMULATE_UNALIGNED
/**
 * @brief Split an operation into a partial head, whole MRAM words and a partial tail.
 */
struct nrf_mram_length_breakdown {
	size_t head_bytes;    /**< Bytes in the first, partially covered MRAM word */
	size_t aligned_bytes; /**< Bytes in fully covered MRAM words */
	size_t tail_bytes;    /**< Bytes in the last, partially covered MRAM word */
};

static inline struct nrf_mram_length_breakdown nrf_mram_divide_length(uintptr_t addr, size_t len)
{
	struct nrf_mram_length_breakdown lb;

	lb.head_bytes = MIN((MRAM_WORD_SIZE - (addr & MRAM_WORD_MASK)) & MRAM_WORD_MASK, len);
	lb.aligned_bytes = (len - lb.head_bytes) & ~(size_t)MRAM_WORD_MASK;
	lb.tail_bytes = len - lb.head_bytes - lb.aligned_bytes;

	return lb;
}
#endif /* MRAM_EMULATE_UNALIGNED */

static int nrf_mram_write(const struct device *dev, off_t offset, const void *data, size_t len)
{
	struct nrf_mram_data_t *nrf_mram_data = dev->data;
	uint32_t ironside_se_ver = nrf_mram_data->ironside_se_ver;
	int ret = 0;

	uintptr_t addr = validate_and_map_addr(offset, len, true);

	if (!addr) {
		return -EINVAL;
	}

	LOG_DBG("write: %p:%zu", (void *)addr, len);

	k_mutex_lock(&nrf_mram_data->nrf_mram_mutex, K_FOREVER);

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

#if MRAM_EMULATE_UNALIGNED
	const struct nrf_mram_length_breakdown lb = nrf_mram_divide_length(addr, len);

	if (lb.head_bytes) {
		while (!nrf_mram_ready(addr, ironside_se_ver)) {
			/* Wait until MRAM controller is ready */
		}
		ret = nrf_mram_write_and_verify_partial(addr, data, lb.head_bytes);
		if (ret) {
			goto latency_release;
		}
		addr += lb.head_bytes;
		data = (const void *)((uintptr_t)data + lb.head_bytes);
	}
	len = lb.aligned_bytes;
#endif
	for (uint32_t i = 0; i < (len / MRAM_WORD_SIZE); i++) {
		while (!nrf_mram_ready(addr + (i * MRAM_WORD_SIZE), ironside_se_ver)) {
			/* Wait until MRAM controller is ready */
		}
		ret = nrf_mram_write_and_verify_word(
			addr + (i * MRAM_WORD_SIZE),
			(void *)((uintptr_t)data + (i * MRAM_WORD_SIZE)), MRAM_WORD_SIZE);
		if (ret) {
			goto latency_release;
		}
	}

#if MRAM_EMULATE_UNALIGNED
	if (lb.tail_bytes) {
		while (!nrf_mram_ready(addr + len, ironside_se_ver)) {
			/* Wait until MRAM controller is ready */
		}
		ret = nrf_mram_write_and_verify_partial(addr + len,
							(const void *)((uintptr_t)data + len),
							lb.tail_bytes);
	}
#endif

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
	k_mutex_unlock(&nrf_mram_data->nrf_mram_mutex);
	return ret;
}

static int nrf_mram_erase(const struct device *dev, off_t offset, size_t size)
{
	struct nrf_mram_data_t *nrf_mram_data = dev->data;
	uint32_t ironside_se_ver = nrf_mram_data->ironside_se_ver;
	int ret = 0;

	uintptr_t addr = validate_and_map_addr(offset, size, true);

	if (!addr) {
		return -EINVAL;
	}

	LOG_DBG("erase: %p:%zu", (void *)addr, size);

	k_mutex_lock(&nrf_mram_data->nrf_mram_mutex, K_FOREVER);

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

#if MRAM_EMULATE_UNALIGNED
	const struct nrf_mram_length_breakdown lb = nrf_mram_divide_length(addr, size);

	if (lb.head_bytes) {
		while (!nrf_mram_ready(addr, ironside_se_ver)) {
			/* Wait until MRAM controller is ready */
		}
		ret = nrf_mram_erase_and_verify_partial(addr, lb.head_bytes);
		if (ret) {
			goto latency_release;
		}
		addr += lb.head_bytes;
	}
	size = lb.aligned_bytes;
#endif
	for (uint32_t i = 0; i < (size / MRAM_WORD_SIZE); i++) {
		while (!nrf_mram_ready(addr + (i * MRAM_WORD_SIZE), ironside_se_ver)) {
			/* Wait until MRAM controller is ready */
		}
		ret = nrf_mram_erase_and_verify_word(addr + (i * MRAM_WORD_SIZE), MRAM_WORD_SIZE);
		if (ret) {
			goto latency_release;
		}
	}

#if MRAM_EMULATE_UNALIGNED
	if (lb.tail_bytes) {
		while (!nrf_mram_ready(addr + size, ironside_se_ver)) {
			/* Wait until MRAM controller is ready */
		}
		ret = nrf_mram_erase_and_verify_partial(addr + size, lb.tail_bytes);
	}
#endif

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
	k_mutex_unlock(&nrf_mram_data->nrf_mram_mutex);
	return ret;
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
#if defined(CONFIG_HAS_IRONSIDE_SE) && defined(IRONSIDE_SE_BOOT_REPORT)
	nrf_mram_data->ironside_se_ver = IRONSIDE_SE_BOOT_REPORT->ironside_se_version_int;
#else
	nrf_mram_data->ironside_se_ver = 0;
#endif
	LOG_DBG("Ironside SE version: %u", nrf_mram_data->ironside_se_ver);

	k_mutex_init(&nrf_mram_data->nrf_mram_mutex);

	return 0;
}

static struct nrf_mram_data_t nrf_mram_data;

DEVICE_DT_INST_DEFINE(0, nrf_mram_init, NULL, &nrf_mram_data, NULL, POST_KERNEL,
		      CONFIG_FLASH_INIT_PRIORITY, &nrf_mram_api);
