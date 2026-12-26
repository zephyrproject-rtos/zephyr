/*
 * Copyright (c) 2021-2025 Espressif Systems (Shanghai) Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT espressif_esp32_flash_controller

#include "flash_priv.h"

#define SOC_NV_FLASH_NODE SOC_NV_FLASH_CHILD_NODE(0)

#define FLASH_WRITE_BLK_SZ DT_PROP(SOC_NV_FLASH_NODE, write_block_size)
#define FLASH_ERASE_BLK_SZ DT_PROP(SOC_NV_FLASH_NODE, erase_block_size)

/*
 * HAL includes go first to
 * avoid BIT macro redefinition
 */
#include <esp_cpu.h>
#include <esp_efuse.h>
#include <esp_flash.h>
#include <esp_memory_utils.h>
#include <spi_flash_mmap.h>
#include <soc/spi_struct.h>
#include <esp_flash_encrypt.h>
#include <esp_flash_internal.h>
#include <bootloader_flash_priv.h>
#include <hal/efuse_hal.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/sys/util.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>
#include <stdint.h>
#include <zephyr/drivers/flash.h>
#include <soc.h>
#ifdef CONFIG_ESP_FLASH_ASYNC_IPM
#include <zephyr/drivers/ipm.h>
#endif
#ifdef CONFIG_SOC_FAMILY_ESPRESSIF_FLASH_ENCRYPTION
#include "hal/cache_hal.h"
#include "hal/mmu_hal.h"
#include "rom/cache.h"
#include "esp_private/cache_utils.h"
#endif

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(flash_esp32, CONFIG_FLASH_LOG_LEVEL);

#define FLASH_SEM_TIMEOUT (k_is_in_isr() ? K_NO_WAIT : K_FOREVER)

#ifdef CONFIG_SOC_FAMILY_ESPRESSIF_EFUSE_VIRTUAL_KEEP_IN_FLASH
#define ENCRYPTION_IS_VIRTUAL (!efuse_hal_flash_encryption_enabled())
#else
#define ENCRYPTION_IS_VIRTUAL 0
#endif

#ifndef ALIGN_OFFSET
#define ALIGN_OFFSET(num, align) ((num) & ((align) - 1))
#endif

struct flash_esp32_dev_config {
	spi_dev_t *controller;
};

#if defined(CONFIG_ESP_FLASH_ASYNC) || defined(CONFIG_ESP_FLASH_PSRAM_STACK_HANDOFF)
#define FLASH_HAS_REQ 1
#endif

#if defined(CONFIG_ESP_FLASH_ASYNC_WORK) || defined(CONFIG_ESP_FLASH_PSRAM_STACK_HANDOFF)
#define FLASH_HAS_WORKQ 1
#endif

#ifdef FLASH_HAS_REQ

#ifdef FLASH_HAS_WORKQ
K_KERNEL_STACK_DEFINE(esp_flash_workqueue_stack, CONFIG_ESP_FLASH_ASYNC_WORK_STACK_SIZE);
static struct k_work_q esp_flash_workqueue;
#endif

enum flash_op {
	FLASH_OP_NONE,
	FLASH_OP_READ,
	FLASH_OP_WRITE,
	FLASH_OP_ERASE
};

typedef void (*flash_done_cb_t)(void *);

struct flash_req {
	enum flash_op op;
	off_t addr;
	size_t len;
	void *buf;
	int result;
};

#ifdef CONFIG_ESP_FLASH_ASYNC_IPM
enum host_remote_cmd {
	CMD_NONE,
	CMD_REQUEST,
	CMD_RESPONSE
};
#endif
#endif /* FLASH_HAS_REQ */

struct flash_esp32_dev_data {
#ifdef CONFIG_MULTITHREADING
#ifdef FLASH_HAS_REQ
	const struct device *dev;
	struct k_mutex lock;
	struct flash_req req;
	struct k_work work;
	struct k_sem sync;
#ifdef CONFIG_ESP_FLASH_ASYNC_IPM
	const struct device *ipm;
	struct k_work remote_work;
	struct flash_req remote_req;
	struct k_sem remote_sync;
#endif
#endif
	struct k_sem sem;
#endif /* CONFIG_MULTITHREADING */
};

static const struct flash_parameters flash_esp32_parameters = {
	.write_block_size = FLASH_WRITE_BLK_SZ,
	.erase_value = 0xff,
};

#if defined(CONFIG_MULTITHREADING) && !defined(CONFIG_ESP_FLASH_ASYNC) && !defined(CONFIG_MCUBOOT)
static inline void flash_esp32_sem_take(const struct device *dev)
{
	struct flash_esp32_dev_data *data = dev->data;

	k_sem_take(&data->sem, FLASH_SEM_TIMEOUT);
}

static inline void flash_esp32_sem_give(const struct device *dev)
{
	struct flash_esp32_dev_data *data = dev->data;

	k_sem_give(&data->sem);
}
#else /* CONFIG_MULTITHREADING && !CONFIG_ESP_FLASH_ASYNC && !CONFIG_MCUBOOT */

#define flash_esp32_sem_take(dev) do {} while (0)
#define flash_esp32_sem_give(dev) do {} while (0)

#endif /* CONFIG_MULTITHREADING && !CONFIG_ESP_FLASH_ASYNC && !CONFIG_MCUBOOT */

#ifdef CONFIG_ESP_FLASH_PSRAM_STACK_HANDOFF
/*
 * External RAM is unreachable while a flash operation has the cache disabled, so a caller
 * running on a stack in external RAM hands the operation to the flash work queue, whose stack
 * is in internal RAM. The work queue thread runs the operation directly, as its stack is not in
 * external RAM.
 */
static bool flash_esp32_stack_in_ext_ram(void)
{
	return !k_is_in_isr() && esp_ptr_external_ram(esp_cpu_get_sp());
}

static int flash_esp32_handoff(const struct device *dev, enum flash_op op, off_t addr, void *buf,
			       size_t len)
{
	struct flash_esp32_dev_data *data = dev->data;
	struct flash_req *req = &data->req;
	k_tid_t wq_thread = k_work_queue_thread_get(&esp_flash_workqueue);
	int ret;

	/* No timeout, as on the direct path: flash_esp32_sem_take() waits forever too. */
	(void)k_mutex_lock(&data->lock, K_FOREVER);
	req->op = op;
	req->addr = addr;
	req->len = len;
	req->buf = buf;

	/* Run the request at the caller's priority if that is higher, to avoid inversion. */
	k_thread_priority_set(wq_thread, MIN(k_thread_priority_get(k_current_get()),
					     CONFIG_ESP_FLASH_ASYNC_WORK_PRIORITY));
	ret = k_work_submit_to_queue(&esp_flash_workqueue, &data->work);
	if (ret < 0) {
		k_thread_priority_set(wq_thread, CONFIG_ESP_FLASH_ASYNC_WORK_PRIORITY);
		k_mutex_unlock(&data->lock);
		return ret;
	}

	/* No timeout: the worker uses req and buf, maybe on this stack, until it gives sync. */
	(void)k_sem_take(&data->sync, K_FOREVER);
	ret = req->result;
	k_thread_priority_set(wq_thread, CONFIG_ESP_FLASH_ASYNC_WORK_PRIORITY);
	k_mutex_unlock(&data->lock);

	return ret;
}
#endif /* CONFIG_ESP_FLASH_PSRAM_STACK_HANDOFF */

#ifdef CONFIG_ESP_FLASH_HOST

static int flash_esp32_read_check_enc(off_t address, void *buffer, size_t length)
{
	int ret = 0;

	if (esp_efuse_is_flash_encryption_enabled()) {
		LOG_DBG("Flash read ENCRYPTED - address 0x%lx size 0x%x", (long)address, length);
#ifndef CONFIG_MCUBOOT
		ret = esp_flash_read_encrypted(NULL, address, buffer, length);
#else
		ret = bootloader_flash_read(address, buffer, length, true);
#endif
	} else {
		LOG_DBG("Flash read RAW - address 0x%lx size 0x%x", (long)address, length);
#ifndef CONFIG_MCUBOOT
		ret = esp_flash_read(NULL, buffer, address, length);
#else
		ret = bootloader_flash_read(address, buffer, length, false);
#endif
	}

	if (ret != 0) {
		LOG_ERR("Flash read error: %d", ret);
		return -EIO;
	}

	return 0;
}

static int flash_esp32_write_check_enc(off_t address, const void *buffer, size_t length)
{
	int ret = 0;

	if (esp_efuse_is_flash_encryption_enabled() && !ENCRYPTION_IS_VIRTUAL) {
		LOG_DBG("Flash write ENCRYPTED - address 0x%lx size 0x%x", (long)address, length);
#ifndef CONFIG_MCUBOOT
		ret = esp_flash_write_encrypted(NULL, address, buffer, length);
#else
		ret = bootloader_flash_write(address, (void *)buffer, length, true);
#endif
	} else {
		LOG_DBG("Flash write RAW - address 0x%lx size 0x%x", (long)address, length);
#ifndef CONFIG_MCUBOOT
		ret = esp_flash_write(NULL, buffer, address, length);
#else
		ret = bootloader_flash_write(address, (void *)buffer, length, false);
#endif
	}

	if (ret != 0) {
		LOG_ERR("Flash write error: %d", ret);
		return -EIO;
	}

	return 0;
}

static int flash_esp32_erase_range(off_t address, size_t length)
{
	int ret = 0;

#ifndef CONFIG_MCUBOOT
	ret = esp_flash_erase_region(NULL, address, length);
#else
	ret = bootloader_flash_erase_range(address, length);
#endif

	if (ret != 0) {
		LOG_ERR("Flash erase range error: %d", ret);
		return -EIO;
	}

	return 0;
}

#ifdef CONFIG_SOC_FAMILY_ESPRESSIF_FLASH_ENCRYPTION
#define FLASH_BUFFER_SIZE 32

static bool aligned_flash_write(size_t dest_addr, const void *src, size_t size, bool erase);
static bool aligned_flash_erase(size_t addr, size_t size);

/* Auxiliary buffer for partial sector write/erase RMW. */
static uint8_t write_aux_buf[FLASH_SECTOR_SIZE] __aligned(32) = {0};

static void flush_cache(size_t start_addr, size_t length)
{

#ifndef CONFIG_MCUBOOT
	spi_flash_op_lock();
	spi_flash_check_and_flush_cache(start_addr, length);
	spi_flash_op_unlock();
#else
#if CONFIG_IDF_TARGET_ESP32
	Cache_Read_Disable(0);
#if !CONFIG_ESP_SYSTEM_SINGLE_CORE_MODE
	Cache_Read_Disable(1);
#endif
	Cache_Flush(0);
#if !CONFIG_ESP_SYSTEM_SINGLE_CORE_MODE
	Cache_Flush(1);
#endif
	Cache_Read_Enable(0);
#if !CONFIG_ESP_SYSTEM_SINGLE_CORE_MODE
	Cache_Read_Enable(1);
#endif
#else
	/* MCUboot cannot call spi_flash_check_and_flush_cache() (OS-level
	 * esp_mmu / heap / spinlocks). Walk MMU pages with the HAL only.
	 */
	uint32_t page_size = SPI_FLASH_MMU_PAGE_SIZE;
	uint32_t page_start = start_addr & ~(page_size - 1);
	uint32_t page_end = (start_addr + length + page_size - 1) & ~(page_size - 1);

	for (uint32_t addr = page_start; addr < page_end; addr += page_size) {
		uint32_t vaddr;

		if (mmu_hal_paddr_to_vaddr(0, addr, MMU_TARGET_FLASH0, MMU_VADDR_DATA,
					   &vaddr)) {
			cache_hal_invalidate_addr(vaddr, page_size);
		}
		if (mmu_hal_paddr_to_vaddr(0, addr, MMU_TARGET_FLASH0,
					   MMU_VADDR_INSTRUCTION, &vaddr)) {
			cache_hal_invalidate_addr(vaddr, page_size);
		}
	}
#endif /* CONFIG_IDF_TARGET_ESP32 */
#endif /* !CONFIG_MCUBOOT */
}

static bool aligned_flash_write(size_t dest_addr, const void *src, size_t size, bool erase)
{
	bool flash_encryption_enabled = esp_efuse_is_flash_encryption_enabled();

	/* When flash encryption is enabled, write alignment is 32 bytes, however to avoid
	 * inconsistences the region may be erased right before writing, thus the alignment
	 * is set to the erase required alignment (FLASH_SECTOR_SIZE).
	 * When flash encryption is not enabled, regular write alignment is 4 bytes.
	 */
	size_t alignment = flash_encryption_enabled ? (erase ? FLASH_SECTOR_SIZE : 32) : 4;

	if (IS_ALIGNED(dest_addr, alignment) && IS_ALIGNED((uintptr_t)src, 4) &&
	    IS_ALIGNED(size, alignment)) {
		/* A single write operation is enough when all parameters are aligned */

		if (flash_encryption_enabled && erase) {
			if (flash_esp32_erase_range(dest_addr, size) != ESP_OK) {
				LOG_ERR("%s: Flash erase failed at 0x%08lx", __func__,
					(uintptr_t)dest_addr);
				return false;
			}
			flush_cache(dest_addr, size);
		}
		if (flash_esp32_write_check_enc(dest_addr, (void *)src, size) != ESP_OK) {
			LOG_ERR("%s: Flash write failed at 0x%08lx", __func__,
				(uintptr_t)dest_addr);
			return false;
		}
		flush_cache(dest_addr, size);
		return true;
	}

	LOG_DBG("%s: forcing unaligned write dest_addr: 0x%08lx src: 0x%08lx size: 0x%x erase: %c",
		__func__, (uintptr_t)dest_addr, (uintptr_t)src, size, erase ? 't' : 'f');

	size_t write_addr = dest_addr;
	size_t bytes_remaining = size;
	size_t src_offset = 0;

	while (bytes_remaining > 0) {
		size_t aligned_curr_addr = ROUND_DOWN(write_addr, alignment);
		size_t curr_buf_off = write_addr - aligned_curr_addr;
		size_t chunk_len = MIN(bytes_remaining, FLASH_SECTOR_SIZE - curr_buf_off);
		/* Include curr_buf_off so unaligned dest does not truncate the merge. */
		size_t aligned_len = ROUND_UP(curr_buf_off + chunk_len, alignment);

		/* Read data before modifying */
		if (flash_esp32_read_check_enc(aligned_curr_addr, write_aux_buf,
					       aligned_len) != ESP_OK) {
			LOG_ERR("%s: Flash read failed at 0x%08lx", __func__,
				(uintptr_t)aligned_curr_addr);
			return false;
		}

		/* Erase if needed */
		if (flash_encryption_enabled && erase) {
			if (flash_esp32_erase_range(aligned_curr_addr,
						    ROUND_UP(chunk_len, FLASH_SECTOR_SIZE)) != 0) {
				LOG_ERR("%s: Flash erase failed at 0x%08lx", __func__,
					(uintptr_t)aligned_curr_addr);
				return false;
			}
			flush_cache(aligned_curr_addr, ROUND_UP(chunk_len, FLASH_SECTOR_SIZE));
		}

		/* Merge data into buffer */
		memcpy(&write_aux_buf[curr_buf_off], &((const uint8_t *)src)[src_offset],
		       chunk_len);

		/* Write back aligned chunk */
		if (flash_esp32_write_check_enc(aligned_curr_addr, write_aux_buf,
						aligned_len) != ESP_OK) {
			LOG_ERR("%s: Flash write failed at 0x%08lx", __func__,
				(uintptr_t)aligned_curr_addr);
			return false;
		}
		flush_cache(aligned_curr_addr, aligned_len);

		write_addr += chunk_len;
		src_offset += chunk_len;
		bytes_remaining -= chunk_len;
	}

	return true;
}

static bool erase_partial_sector(size_t addr, size_t sector_size, size_t erase_start,
								 size_t erase_end)
{
	/* Read full sector before erasing */
	if (flash_esp32_read_check_enc(addr, write_aux_buf, sector_size) != ESP_OK) {
		LOG_ERR("%s: Flash read failed at 0x%08lx", __func__, (uintptr_t)addr);
		return false;
	}
	/* Erase full sector */
	if (flash_esp32_erase_range(addr, sector_size) != ESP_OK) {
		LOG_ERR("%s: Flash erase failed at 0x%08lx", __func__, (uintptr_t)addr);
		return false;
	}
	flush_cache(addr, sector_size);

	/*
	 * One sector write onto blank flash: preserved head/tail plus 0xFF in the
	 * erase window. Avoids a later 0xFF refill RMW that would rewrite the
	 * restored edges without an erase (unsafe under flash encryption).
	 */
	memset(&write_aux_buf[erase_start], 0xff, erase_end - erase_start);
	if (flash_esp32_write_check_enc(addr, write_aux_buf, sector_size) != ESP_OK) {
		LOG_ERR("%s: Flash write failed at 0x%08lx", __func__, (uintptr_t)addr);
		return false;
	}
	flush_cache(addr, sector_size);
	return true;
}

static bool aligned_flash_erase(size_t addr, size_t size)
{
	if (IS_ALIGNED(addr, FLASH_SECTOR_SIZE) && IS_ALIGNED(size, FLASH_SECTOR_SIZE)) {
		/* A single erase operation is enough when all parameters are aligned */
		if (flash_esp32_erase_range(addr, size) != ESP_OK) {
			LOG_ERR("%s: Flash erase failed at 0x%08lx", __func__, (uintptr_t)addr);
			return false;
		}
		flush_cache(addr, size);
		return true;
	}

	const size_t sector_size = FLASH_SECTOR_SIZE;
	const size_t start_addr = ROUND_DOWN(addr, sector_size);
	const size_t end_addr = ROUND_UP(addr + size, sector_size);
	const size_t total_len = end_addr - start_addr;

	LOG_DBG("%s: forcing unaligned erase on sector Offset: "
		"0x%08lx Length: 0x%x total_len: 0x%x",
		__func__, (uintptr_t)addr, (int)size, total_len);

	size_t current_addr = start_addr;

	while (current_addr < end_addr) {
		bool preserve_head = (addr > current_addr);
		bool preserve_tail = ((addr + size) < (current_addr + sector_size));

		if (preserve_head || preserve_tail) {
			size_t erase_start = preserve_head ? (addr - current_addr) : 0;
			size_t erase_end =
				MIN(current_addr + sector_size, addr + size) - current_addr;

			LOG_DBG("%s: partial sector erase from: 0x%08lx to: 0x%08lx Length: 0x%x",
				__func__, (uintptr_t)(current_addr + erase_start),
				(uintptr_t)(current_addr + erase_end), erase_end - erase_start);

			if (!erase_partial_sector(current_addr, sector_size, erase_start,
						  erase_end)) {
				return false;
			}

			current_addr += sector_size;
		} else {
			/* Full sector erase is safe, erase the next consecutive full sectors */
			size_t contiguous_size =
				ROUND_DOWN(addr + size, sector_size) - current_addr;

			LOG_DBG("%s: sectors erased from: 0x%08lx length: 0x%x", __func__,
				(uintptr_t)current_addr, contiguous_size);

			if (flash_esp32_erase_range(current_addr, contiguous_size) != ESP_OK) {
				LOG_ERR("%s: Flash erase failed at 0x%08lx", __func__,
					(uintptr_t)current_addr);
				return false;
			}
			flush_cache(current_addr, contiguous_size);

			current_addr += contiguous_size;
		}
	}

	return true;
}
#endif /* CONFIG_SOC_FAMILY_ESPRESSIF_FLASH_ENCRYPTION */

#ifdef CONFIG_MCUBOOT
#define READ_BUFFER_SIZE 32
static bool flash_esp32_is_aligned(off_t address, void *buffer, size_t length)
{
	/* check if address, buffer pointer, and length are 4-byte aligned */
	return ((address & 3) == 0) && (((uintptr_t)buffer & 3) == 0) && ((length & 3) == 0);
}
#endif /* CONFIG_MCUBOOT */

static int flash_esp32_read(const struct device *dev, off_t address, void *buffer, size_t length)
{
	int ret = 0;

	if (length == 0U) {
		return 0;
	}

#ifdef CONFIG_MCUBOOT
	uint8_t *dest_ptr = (uint8_t *)buffer;
	size_t remaining = length;
	size_t copy_size = 0;
	size_t aligned_size = 0;

	if (flash_esp32_is_aligned(address, buffer, length)) {
		ret = flash_esp32_read_check_enc(address, buffer, length);
		return (ret == ESP_OK) ? 0 : -EIO;
	}

	/* handle unaligned reading */
	uint8_t __aligned(32) temp_buf[READ_BUFFER_SIZE + 8];
	while (remaining > 0) {
		size_t addr_offset = address & 3;
		size_t buf_offset = (uintptr_t)dest_ptr & 3;

		copy_size = (remaining > READ_BUFFER_SIZE) ? READ_BUFFER_SIZE : remaining;

		if (addr_offset == 0 && buf_offset == 0 && copy_size >= 4) {
			aligned_size = copy_size & ~3;
			ret = flash_esp32_read_check_enc(address, dest_ptr, aligned_size);
			if (ret != ESP_OK) {
				return -EIO;
			}

			address += aligned_size;
			dest_ptr += aligned_size;
			remaining -= aligned_size;
		} else {
			size_t start_addr = address - addr_offset;

			aligned_size = (copy_size + addr_offset + 3) & ~3;

			ret = flash_esp32_read_check_enc(start_addr, temp_buf, aligned_size);
			if (ret != ESP_OK) {
				return -EIO;
			}

			memcpy(dest_ptr, temp_buf + addr_offset, copy_size);

			address += copy_size;
			dest_ptr += copy_size;
			remaining -= copy_size;
		}
	}
#else
#ifdef CONFIG_ESP_FLASH_PSRAM_STACK_HANDOFF
	if (flash_esp32_stack_in_ext_ram()) {
		return flash_esp32_handoff(dev, FLASH_OP_READ, address, buffer, length);
	}
#endif
	/* Encrypted read uses esp_mmu_map (mutex); not safe from an ISR. */
	if (k_is_in_isr() && esp_efuse_is_flash_encryption_enabled()) {
		return -EWOULDBLOCK;
	}
	flash_esp32_sem_take(dev);
	ret = flash_esp32_read_check_enc(address, buffer, length);
	flash_esp32_sem_give(dev);
#endif /* CONFIG_MCUBOOT */

	if (ret != 0) {
		LOG_ERR("Flash read error: %d", ret);
		return -EIO;
	}

	return 0;
}

static int flash_esp32_write(const struct device *dev, off_t address, const void *buffer,
			     size_t length)
{
	int ret = 0;

#ifdef CONFIG_ESP_FLASH_PSRAM_STACK_HANDOFF
	if (flash_esp32_stack_in_ext_ram()) {
		return flash_esp32_handoff(dev, FLASH_OP_WRITE, address, (void *)buffer, length);
	}
#endif

#ifndef CONFIG_MCUBOOT
	/* Encrypted RMW may call esp_mmu_map (mutex); not safe from an ISR. */
	if (k_is_in_isr() && esp_efuse_is_flash_encryption_enabled()) {
		return -EWOULDBLOCK;
	}
#endif

	flash_esp32_sem_take(dev);

#ifdef CONFIG_SOC_FAMILY_ESPRESSIF_FLASH_ENCRYPTION
	bool erase = false;

	if (esp_efuse_is_flash_encryption_enabled()) {
		/* Ensuring flash region has been erased before writing in order to
		 * avoid inconsistences when hardware flash encryption is enabled.
		 */
		erase = true;
	}

	if (!aligned_flash_write(address, buffer, length, erase)) {
		LOG_ERR("%s: Flash erase before write failed", __func__);
		ret = -1;
	}
#else
	ret = flash_esp32_write_check_enc(address, buffer, length);
#endif /* CONFIG_SOC_FAMILY_ESPRESSIF_FLASH_ENCRYPTION */

	flash_esp32_sem_give(dev);

	if (ret != 0) {
		LOG_ERR("Flash write error: %d", ret);
		return -EIO;
	}

	return 0;
}

static int flash_esp32_erase(const struct device *dev, off_t start, size_t len)
{
	int ret = 0;

#ifdef CONFIG_ESP_FLASH_PSRAM_STACK_HANDOFF
	if (flash_esp32_stack_in_ext_ram()) {
		return flash_esp32_handoff(dev, FLASH_OP_ERASE, start, NULL, len);
	}
#endif

#ifndef CONFIG_MCUBOOT
	/* Encrypted RMW may call esp_mmu_map (mutex); not safe from an ISR. */
	if (k_is_in_isr() && esp_efuse_is_flash_encryption_enabled()) {
		return -EWOULDBLOCK;
	}
#endif

	flash_esp32_sem_take(dev);

#ifdef CONFIG_SOC_FAMILY_ESPRESSIF_FLASH_ENCRYPTION
	if (!aligned_flash_erase(start, len)) {
		ret = -EIO;
	}

	if ((ret == 0) && esp_efuse_is_flash_encryption_enabled()) {
		/*
		 * Under FE, a physically erased region does not decrypt as 0xFF.
		 * Program plaintext 0xFF so MCUboot sees the expected erase value.
		 *
		 * Partial edge sectors already got head|0xFF|tail in
		 * erase_partial_sector. Only refill fully erased interior sectors
		 * so restored ciphertext is not rewritten without an erase.
		 */
		size_t ff_start = ROUND_UP((size_t)start, FLASH_SECTOR_SIZE);
		size_t ff_end = ROUND_DOWN((size_t)start + len, FLASH_SECTOR_SIZE);

		if (ff_start < ff_end) {
			uint8_t erased_val_buf[FLASH_BUFFER_SIZE];
			size_t bytes_remaining = ff_end - ff_start;
			size_t offset = ff_start;

			memset(erased_val_buf, flash_get_parameters(dev)->erase_value,
			       sizeof(erased_val_buf));

			while (bytes_remaining != 0) {
				size_t bytes_written =
					MIN(sizeof(erased_val_buf), bytes_remaining);

				if (!aligned_flash_write(offset, erased_val_buf, bytes_written,
							 false)) {
					LOG_ERR("%s: Flash erase failed", __func__);
					ret = -EIO;
					break;
				}
				offset += bytes_written;
				bytes_remaining -= bytes_written;
			}
		}
	}
#else
	ret = flash_esp32_erase_range(start, len);
#endif /* CONFIG_SOC_FAMILY_ESPRESSIF_FLASH_ENCRYPTION */

	flash_esp32_sem_give(dev);

	if (ret != 0) {
		LOG_ERR("Flash erase error: %d", ret);
		return -EIO;
	}
	return 0;
}
#endif /* CONFIG_ESP_FLASH_HOST */

#ifdef CONFIG_ESP_FLASH_ASYNC
static IRAM_ATTR int flash_esp32_read_async(const struct device *dev, off_t address,
					    void *buffer, size_t length)
{
	struct flash_esp32_dev_data *data = dev->data;
	struct flash_req *req = &data->req;

	if (k_is_in_isr()) {
		return -EINVAL;
	}
	if (k_mutex_lock(&data->lock, K_SECONDS(CONFIG_ESP_FLASH_ASYNC_TIMEOUT))) {
		return -ETIMEDOUT;
	}
	req->op = FLASH_OP_READ;
	req->addr = address;
	req->len = length;
	req->buf = buffer;

	k_work_submit(&data->work);
	k_sem_take(&data->sync, FLASH_SEM_TIMEOUT);
	k_mutex_unlock(&data->lock);

	return req->result;
}

static IRAM_ATTR int flash_esp32_write_async(const struct device *dev, off_t address,
					     const void *buffer, size_t length)
{
	struct flash_esp32_dev_data *data = dev->data;
	struct flash_req *req = &data->req;

	if (k_is_in_isr()) {
		return -EINVAL;
	}
	if (k_mutex_lock(&data->lock, K_SECONDS(CONFIG_ESP_FLASH_ASYNC_TIMEOUT))) {
		return -ETIMEDOUT;
	}
	req->op = FLASH_OP_WRITE;
	req->addr = address;
	req->len = length;
	req->buf = (void *)buffer;

	k_work_submit(&data->work);
	k_sem_take(&data->sync, FLASH_SEM_TIMEOUT);
	k_mutex_unlock(&data->lock);

	return req->result;
}

static IRAM_ATTR int flash_esp32_erase_async(const struct device *dev, off_t start, size_t length)
{
	struct flash_esp32_dev_data *data = dev->data;
	struct flash_req *req = &data->req;

	if (k_is_in_isr()) {
		return -EINVAL;
	}
	if (k_mutex_lock(&data->lock, K_SECONDS(CONFIG_ESP_FLASH_ASYNC_TIMEOUT))) {
		return -ETIMEDOUT;
	}
	req->op = FLASH_OP_ERASE;
	req->addr = start;
	req->len = length;
	req->buf = NULL;

	k_work_submit(&data->work);
	k_sem_take(&data->sync, FLASH_SEM_TIMEOUT);
	k_mutex_unlock(&data->lock);

	return req->result;
}
#endif /* CONFIG_ESP_FLASH_ASYNC */

#ifdef FLASH_HAS_REQ
#ifdef CONFIG_ESP_FLASH_HOST
static void flash_process_request(const struct device *dev, struct flash_req *req)
{
	switch (req->op) {
	case FLASH_OP_READ:
		req->result = flash_esp32_read(dev, req->addr, req->buf, req->len);
		break;
	case FLASH_OP_WRITE:
		req->result = flash_esp32_write(dev, req->addr, req->buf, req->len);
		break;
	case FLASH_OP_ERASE:
		req->result = flash_esp32_erase(dev, req->addr, req->len);
		break;
	default:
		req->result = -EINVAL;
		break;
	}
}
#endif

static IRAM_ATTR void flash_worker(struct k_work *work)
{
	struct flash_esp32_dev_data *data = CONTAINER_OF(work, struct flash_esp32_dev_data, work);

#ifdef CONFIG_ESP_FLASH_HOST
	if (data->req.op) {
		flash_process_request(data->dev, &data->req);
		data->req.op = FLASH_OP_NONE;
		k_sem_give(&data->sync);
	}
#else /* CONFIG_ESP_FLASH_REMOTE */
#ifdef CONFIG_ESP_FLASH_ASYNC_IPM
	/* remote cpu -> host cpu request */
	ipm_send(data->ipm, -1, CMD_REQUEST, &data->req, sizeof(struct flash_req));
#else
	ARG_UNUSED(data);
#endif
#endif
}

#ifdef CONFIG_ESP_FLASH_ASYNC_IPM
#ifdef CONFIG_ESP_FLASH_HOST
static IRAM_ATTR void flash_remote_worker(struct k_work *work)
{
	struct flash_esp32_dev_data *data = CONTAINER_OF(work, struct flash_esp32_dev_data,
							remote_work);
	if (data->remote_req.op) {
		/* TODO: without waiting here the subsequent IPM operations would fail */
		k_sleep(K_USEC(1));
		flash_process_request(data->dev, &data->remote_req);
		data->remote_req.op = FLASH_OP_NONE;
		/* host cpu -> remote cpu response */
		ipm_send(data->ipm, -1, CMD_RESPONSE, &data->remote_req, sizeof(struct flash_req));
	}
}
#endif

static void flash_cpu01_receive_cb(const struct device *ipm, void *user_data, uint32_t id,
				volatile void *shm)
{
	struct flash_esp32_dev_data *data = (struct flash_esp32_dev_data *) user_data;
	volatile struct flash_req *req = (volatile struct flash_req *)shm;

#ifdef CONFIG_ESP_FLASH_HOST
	if (id == CMD_REQUEST) {
		data->remote_req = *req;
		k_work_submit(&data->remote_work);
	}
#else
	if (id == CMD_RESPONSE) {
		data->req.result = req->result;
		k_sem_give(&data->sync);
	}
#endif
}
#endif
#endif /* FLASH_HAS_REQ */

#if CONFIG_FLASH_PAGE_LAYOUT
static const struct flash_pages_layout flash_esp32_pages_layout = {
	.pages_count = DT_REG_SIZE(SOC_NV_FLASH_NODE) / FLASH_ERASE_BLK_SZ,
	.pages_size = DT_PROP(SOC_NV_FLASH_NODE, erase_block_size),
};

void flash_esp32_page_layout(const struct device *dev,
			     const struct flash_pages_layout **layout,
			     size_t *layout_size)
{
	*layout = &flash_esp32_pages_layout;
	*layout_size = 1;
}
#endif

static const struct flash_parameters *flash_esp32_get_parameters(const struct device *dev)
{
	ARG_UNUSED(dev);

	return &flash_esp32_parameters;
}

static int flash_esp32_init(const struct device *dev)
{
#ifndef CONFIG_MCUBOOT
	/*
	 * Switch the main flash chip to OS-aware functions now that the
	 * scheduler is running. These were left as the no-OS (cache-suspend)
	 * functions during early boot in esp_flash_config(), because the
	 * OS-aware path can guard flash access with a mutex. MCUboot runs
	 * single-threaded and keeps the no-OS functions.
	 */
	esp_flash_app_init();
#endif

#ifdef CONFIG_MULTITHREADING
	struct flash_esp32_dev_data *const data = dev->data;

#ifdef FLASH_HAS_REQ
	data->dev = dev;
	k_mutex_init(&data->lock);
	k_sem_init(&data->sync, 0, 1);
	k_work_init(&data->work, flash_worker);
#endif

#ifdef FLASH_HAS_WORKQ
	k_work_queue_init(&esp_flash_workqueue);
	k_work_queue_start(&esp_flash_workqueue, esp_flash_workqueue_stack,
			   K_KERNEL_STACK_SIZEOF(esp_flash_workqueue_stack),
			   CONFIG_ESP_FLASH_ASYNC_WORK_PRIORITY, NULL);
#endif

#ifdef CONFIG_ESP_FLASH_ASYNC
	k_sem_init(&data->sem, 0, 1);

#ifdef CONFIG_ESP_FLASH_ASYNC_WORK
	k_work_submit_to_queue(&esp_flash_workqueue, &data->work);
#endif

#ifdef CONFIG_ESP_FLASH_ASYNC_IPM
	data->ipm = DEVICE_DT_GET(DT_NODELABEL(ipm0));

	if (data->ipm) {
		ipm_register_callback(data->ipm, flash_cpu01_receive_cb, data);
	} else {
		LOG_ERR("Failed to get ipm0 device");
		return -ENODEV;
	}
#ifdef CONFIG_ESP_FLASH_HOST
	k_sem_init(&data->remote_sync, 0, 1);
	k_work_init(&data->remote_work, flash_remote_worker);
#endif
#endif

#else /* CONFIG_ESP_FLASH_ASYNC */

	k_sem_init(&data->sem, 1, 1);

#endif /* CONFIG_ESP_FLASH_ASYNC */
#endif /* CONFIG_MULTITHREADING */
	return 0;
}

static DEVICE_API(flash, flash_esp32_driver_api) = {
#ifdef CONFIG_ESP_FLASH_ASYNC
	.read = flash_esp32_read_async,
	.write = flash_esp32_write_async,
	.erase = flash_esp32_erase_async,
#else
	.read = flash_esp32_read,
	.write = flash_esp32_write,
	.erase = flash_esp32_erase,
#endif
	.get_parameters = flash_esp32_get_parameters,
#ifdef CONFIG_FLASH_PAGE_LAYOUT
	.page_layout = flash_esp32_page_layout,
#endif
};

static struct flash_esp32_dev_data flash_esp32_data;

static const struct flash_esp32_dev_config flash_esp32_config = {
	.controller = (spi_dev_t *) DT_INST_REG_ADDR(0),
};

DEVICE_DT_INST_DEFINE(0, flash_esp32_init,
		      NULL,
		      &flash_esp32_data, &flash_esp32_config,
		      POST_KERNEL, CONFIG_FLASH_INIT_PRIORITY,
		      &flash_esp32_driver_api);
