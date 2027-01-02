/*
 * Copyright (c) 2024 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nordic_rram_controller

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/logging/log.h>
#include <zephyr/irq.h>
#include <zephyr/sys/barrier.h>

#if !defined(CONFIG_TRUSTED_EXECUTION_NONSECURE)
#include <nrfx_rramc.h>
#endif

#include <zephyr/../../drivers/flash/soc_flash_nrf.h>
#include <soc_secure.h>

/* Note that it is supported to compile this driver for both secure
 * and non-secure images, but non-secure images cannot call
 * nrfx_rramc_write_enable_set() because NRF_RRAMC_NS does not exist.
 *
 * Instead, when TF-M boots, it will configure RRAMC with static configuration
 * (write mode, buffer size, preload timeout). For more details see NCSDK-26982.
 */

LOG_MODULE_REGISTER(flash_nrf_rram, CONFIG_FLASH_LOG_LEVEL);

#define RRAM DT_INST(0, soc_nv_flash)

#if defined(CONFIG_SOC_SERIES_BSIM_NRFXX)
#define RRAM_START NRF_RRAM_BASE_ADDR
#else
#define RRAM_START DT_REG_ADDR(RRAM)
#endif
#define RRAM_SIZE  DT_REG_SIZE(RRAM)

#define PAGE_SIZE  DT_PROP(RRAM, erase_block_size)
#define PAGE_COUNT ((RRAM_SIZE) / (PAGE_SIZE))

#define WRITE_BLOCK_SIZE_FROM_DT DT_PROP(RRAM, write_block_size)
#define ERASE_VALUE              0xFF

#ifdef CONFIG_MULTITHREADING
static struct k_sem sem_lock;
#define SYNC_INIT()   k_sem_init(&sem_lock, 1, 1)
/* Writes may come from ISR context (e.g. a fatal-error coredump), where blocking is not allowed. */
#define SYNC_LOCK()   k_sem_take(&sem_lock, k_is_in_isr() ? K_NO_WAIT : K_FOREVER)
#define SYNC_UNLOCK() k_sem_give(&sem_lock)
#else
#define SYNC_INIT()
#define SYNC_LOCK()   0
#define SYNC_UNLOCK()
#endif /* CONFIG_MULTITHREADING */

#if CONFIG_NRF_RRAM_WRITE_BUFFER_SIZE > 0
#define WRITE_BUFFER_ENABLE   1
#define WRITE_BUFFER_SIZE     CONFIG_NRF_RRAM_WRITE_BUFFER_SIZE
#define WRITE_LINE_SIZE       16 /* In bytes, one line is 128 bits. */
#define WRITE_BUFFER_MAX_SIZE (WRITE_BUFFER_SIZE * WRITE_LINE_SIZE)
BUILD_ASSERT((PAGE_SIZE % (WRITE_LINE_SIZE) == 0), "erase-block-size must be a multiple of 16");
BUILD_ASSERT((WRITE_BLOCK_SIZE_FROM_DT % (WRITE_LINE_SIZE) == 0),
	     "if NRF_RRAM_WRITE_BUFFER_SIZE > 0, then write-block-size must be a multiple of 16");
#else
#define WRITE_BUFFER_ENABLE   0
#define WRITE_BUFFER_SIZE     0
#define WRITE_LINE_SIZE       WRITE_BLOCK_SIZE_FROM_DT
#define WRITE_BUFFER_MAX_SIZE 16 /* In bytes, one line is 128 bits. */
BUILD_ASSERT((PAGE_SIZE % (WRITE_LINE_SIZE) == 0),
	     "erase-block-size must be a multiple of write-block-size");
#endif

#ifndef CONFIG_SOC_FLASH_NRF_RADIO_SYNC_NONE

static int write_op(void *context); /* instance of flash_op_handler_t */
static int write_synchronously(off_t addr, const void *data, uint8_t fill_val, size_t len);

#endif /* !CONFIG_SOC_FLASH_NRF_RADIO_SYNC_NONE */

static inline bool is_within_bounds(off_t addr, size_t len, off_t boundary_start,
				    size_t boundary_size)
{
	return (addr >= boundary_start && (addr < (boundary_start + boundary_size)) &&
		(len <= (boundary_start + boundary_size - addr)));
}

static inline bool is_regular_addr_valid(off_t addr, size_t len)
{
	return is_within_bounds(addr, len, 0, RRAM_SIZE);
}

static inline bool is_uicr_addr_valid(off_t addr, size_t len)
{
#ifdef CONFIG_SOC_FLASH_NRF_RRAM_UICR
	return is_within_bounds(addr, len, (off_t)NRF_UICR, sizeof(NRF_UICR_Type));
#else
	return false;
#endif /* CONFIG_SOC_FLASH_NRF_UICR */
}

#if WRITE_BUFFER_ENABLE
static void commit_changes(off_t addr, size_t len)
{
#if !defined(CONFIG_TRUSTED_EXECUTION_NONSECURE)
	if (nrfx_rramc_write_buffer_empty_check()) {
		/* The internal write-buffer has been committed to RRAM and is now empty. */
		return;
	}
#endif

	if ((len % (WRITE_BUFFER_MAX_SIZE)) == 0) {
		/* Our last operation was buffer size-aligned, so we're done. */
		return;
	}

#if !defined(CONFIG_TRUSTED_EXECUTION_NONSECURE)
	ARG_UNUSED(addr);

	nrfx_rramc_write_buffer_commit();
#else
	/*
	 * When the commit task is unavailable we need to get creative to
	 * ensure this is committed.
	 *
	 * According to the PS the buffer is committed when "There is a
	 * read operation from a 128-bit word line in the buffer that has
	 * already been written to".
	 *
	 * So we read the last byte that has been written to trigger this
	 * commit.
	 *
	 * If this approach proves to be problematic, e.g. for writes to
	 * write-only memory, then one would have to rely on
	 * READYNEXTTIMEOUT to eventually commit the write.
	 */
	volatile uint8_t dummy_read = *(volatile uint8_t *)(uintptr_t)(addr + len - 1);
	ARG_UNUSED(dummy_read);
#endif

	barrier_dmem_fence_full();
}
#endif

/*
 * Write a single block of @p len bytes at @p addr.
 * This primitive never sleeps, so it is safe to call from the
 * radio-sync timeslot (interrupt) context via write_op().
 */
static void rram_write(off_t addr, const void *data, uint8_t fill_val, size_t len)
{
	if (is_uicr_addr_valid(addr, len) && (len % sizeof(uint32_t) == 0)) {
		const size_t chunk_len = sizeof(uint32_t);
		uint32_t *uicr_mem = (uint32_t *)addr;
		uint32_t fill_val_32 = 0;
		size_t remaining = len;

		/* The UICR memory can be written once, in 32-bit chunks.
		 * Enforce the writes to be 32-bit long by using direct accesses
		 * to the memory location instead of using memcpy()/memset().
		 */
		memset((void *)&fill_val_32, fill_val, chunk_len);

		while (remaining > 0) {
			if (data) {
				*uicr_mem = UNALIGNED_GET((const uint32_t *)data);
			} else {
				*uicr_mem = fill_val_32;
			}

			uicr_mem += 1;
			data = (const uint8_t *)data + chunk_len;
			remaining -= chunk_len;
		}
	} else if (data) {
		memcpy((void *)(uintptr_t)addr, data, len);
	} else {
		memset((void *)(uintptr_t)addr, fill_val, len);
	}

	barrier_dmem_fence_full(); /* Barrier following our last write. */

#if WRITE_BUFFER_ENABLE
	commit_changes(addr, len);
#endif
}

#ifndef CONFIG_SOC_FLASH_NRF_RADIO_SYNC_NONE
static void shift_write_context(uint32_t shift, struct flash_context *w_ctx)
{
	w_ctx->flash_addr += shift;

	/* NULL data_addr => erase emulation request*/
	if (w_ctx->data_addr) {
		w_ctx->data_addr += shift;
	}

	w_ctx->len -= shift;
}

static int write_op(void *context)
{
	struct flash_context *w_ctx = context;
	size_t len;

#ifndef CONFIG_SOC_FLASH_NRF_THROTTLING
	uint32_t i = 0U;
#endif

#if !defined(CONFIG_TRUSTED_EXECUTION_NONSECURE)
	/* Defensive re-program of RRAMC write mode at the start of every radio time slot.
	 * Setting it again here makes write_op() self-contained.
	 */
	nrfx_rramc_write_enable_set(true, WRITE_BUFFER_SIZE);
#endif

	if (w_ctx->enable_time_limit) {
		nrf_flash_sync_get_timestamp_begin();
	}

	while (w_ctx->len > 0) {
		len = (WRITE_BUFFER_MAX_SIZE < w_ctx->len) ? WRITE_BUFFER_MAX_SIZE : w_ctx->len;

		rram_write(w_ctx->flash_addr, (const void *)w_ctx->data_addr,
			   w_ctx->fill_val, len);

		shift_write_context(len, w_ctx);

		if (w_ctx->len == 0) {
			break;
		}

#ifdef CONFIG_SOC_FLASH_NRF_THROTTLING
		/* Throttling: emit exactly one write block per timeslot and let
		 * the sync backend space the next timeslot by the throttling
		 * delay.
		 */
		nrf_flash_sync_set_delay(CONFIG_NRF_RRAM_THROTTLING_DELAY);
		return FLASH_OP_ONGOING;
#else
		i++;

		if (w_ctx->enable_time_limit) {
			if (nrf_flash_sync_check_time_limit(i)) {
				return FLASH_OP_ONGOING;
			}
		}
#endif /* CONFIG_SOC_FLASH_NRF_THROTTLING */
	}

	return FLASH_OP_DONE;
}

static int write_synchronously(off_t addr, const void *data, uint8_t fill_val, size_t len)
{
	struct flash_context context = {
		.data_addr = (uint32_t)data,
		.flash_addr = addr,
		.len = len,
		.fill_val = fill_val,
		.enable_time_limit = 1 /* enable time limit */
	};

	struct flash_op_desc flash_op_desc = {.handler = write_op, .context = &context};

	nrf_flash_sync_set_context(NRF_RRAM_WRITE_WINDOW_US(WRITE_BUFFER_SIZE));
	return nrf_flash_sync_exe(&flash_op_desc);
}

#ifdef CONFIG_SOC_FLASH_NRF_THROTTLING
/* Weak fallback for sync backends that cannot control inter-timeslot spacing */
__weak void nrf_flash_sync_set_delay(uint32_t delay_us)
{
	ARG_UNUSED(delay_us);
}
#endif /* CONFIG_SOC_FLASH_NRF_THROTTLING */

void nrf_flash_sync_driver_lock(void)
{
	(void)SYNC_LOCK();
}

void nrf_flash_sync_driver_unlock(void)
{
	SYNC_UNLOCK();
}

#endif /* !CONFIG_SOC_FLASH_NRF_RADIO_SYNC_NONE */

/* Internal write workhorse. Callers (flash_nrf_rram_write /
 * flash_nrf_rram_fill_impl) are responsible for validating @p addr and
 * @p len against RRAM_SIZE and for upholding the WRITE_LINE_SIZE
 * alignment contract before reaching this helper - mirroring the layering
 * used by flash_nrf_rram_read.
 */
static int nrf_write(off_t addr, const void *data, uint8_t fill_val, size_t len)
{
	int ret = 0;

	if (!len) {
		return 0;
	}

	LOG_DBG("Write: %p:%zu", (void *)(uintptr_t)addr, len);

	if (SYNC_LOCK() != 0) {
		return -EBUSY;
	}

#if !defined(CONFIG_TRUSTED_EXECUTION_NONSECURE)
	/* Enable RRAMC write mode once for the whole API call.
	 * The SYNC_LOCK above guarantees no concurrent driver call
	 * touches RRAMC config in between. write_op() additionally
	 * re-programs write mode at the start of every radio slot for
	 * defence in depth.
	 */
	nrfx_rramc_write_enable_set(true, WRITE_BUFFER_SIZE);
#endif

#ifndef CONFIG_SOC_FLASH_NRF_RADIO_SYNC_NONE
	if (nrf_flash_sync_is_required()) {
		ret = write_synchronously(addr, data, fill_val, len);
	} else
#endif /* !CONFIG_SOC_FLASH_NRF_RADIO_SYNC_NONE */
	{
#ifdef CONFIG_SOC_FLASH_NRF_THROTTLING
		/* Thread-context throttling: write one block at a time and
		 * sleep after each block to spread the RRAM write current over
		 * time.
		 */
		while (len > 0) {
			size_t chunk_len =
				MIN(len, CONFIG_NRF_RRAM_THROTTLING_DATA_BLOCK * WRITE_LINE_SIZE);

			rram_write(addr, data, fill_val, chunk_len);

			addr += chunk_len;
			/* Only advance the source pointer for real data. The
			 * erase-emulation path passes data == NULL and relies on
			 * rram_write() dispatching to memset() for every chunk;
			 * advancing NULL would fabricate a bogus pointer and turn
			 * later chunks into memcpy() from low memory.
			 */
			if (data != NULL) {
				data = (const uint8_t *)data + chunk_len;
			}
			len -= chunk_len;

			if (!k_is_in_isr()) {
				k_usleep(CONFIG_NRF_RRAM_THROTTLING_DELAY);
			}
		}
#else
		rram_write(addr, data, fill_val, len);
#endif /* CONFIG_SOC_FLASH_NRF_THROTTLING */
	}

#if !defined(CONFIG_TRUSTED_EXECUTION_NONSECURE)
	nrfx_rramc_write_enable_set(false, WRITE_BUFFER_SIZE);
#endif

	SYNC_UNLOCK();

	return ret;
}

#ifdef CONFIG_NRF_RRAM_FILL_SKIP_IF_FILLED
static inline bool rram_line_holds(const uint8_t *line, uint32_t pat)
{
	__ASSERT(((uintptr_t)line & (WRITE_LINE_SIZE - 1U)) == 0,
		 "line must be write-line aligned");
	const uint32_t *w = (const uint32_t *)line;

	BUILD_ASSERT(WRITE_LINE_SIZE == 16,
		     "skip-if-filled fast path assumes WRITE_LINE_SIZE == 16");
	return (w[0] == pat) && (w[1] == pat) && (w[2] == pat) && (w[3] == pat);
}
#endif /* CONFIG_NRF_RRAM_FILL_SKIP_IF_FILLED */

/**
 * @brief Internal helper used by both erase emulation and the api->fill
 *        callback. Writes @p len bytes of @p val starting at flash @p addr,
 *        going through the same locking, throttling, RRAMC config and
 *        radio-sync paths as a regular write.
 *
 * When CONFIG_NRF_RRAM_FILL_SKIP_IF_FILLED is enabled the helper first
 * scans the target region in write-line granularity and skips lines that
 * already hold @p val. Consecutive dirty lines are batched into a single
 * underlying nrf_write() call. The optimisation works for any @p val,
 * not only the device ERASE_VALUE.
 */
static int flash_nrf_rram_fill_impl(off_t addr, uint8_t val, size_t len)
{
#ifdef CONFIG_NRF_RRAM_FILL_SKIP_IF_FILLED
	const uint32_t pat = (uint32_t)val * 0x01010101U;
	int ret = 0;
	off_t cur = addr;
	const off_t end = addr + (off_t)len;

	while (cur < end) {
		while (cur < end &&
		       rram_line_holds((const uint8_t *)cur, pat)) {
			cur += WRITE_LINE_SIZE;
		}
		if (cur >= end) {
			break;
		}

		const off_t dirty_start = cur;

		while (cur < end &&
		       !rram_line_holds((const uint8_t *)cur, pat)) {
			cur += WRITE_LINE_SIZE;
		}

		ret = nrf_write(dirty_start, NULL, val, (size_t)(cur - dirty_start));
		if (ret) {
			return ret;
		}
	}

	return ret;
#else
	return nrf_write(addr, NULL, val, len);
#endif /* CONFIG_NRF_RRAM_FILL_SKIP_IF_FILLED */
}

static int flash_nrf_rram_read(const struct device *dev, off_t addr, void *data, size_t len)
{
	ARG_UNUSED(dev);

	if (is_regular_addr_valid(addr, len)) {
		addr += RRAM_START;
	} else if (!is_uicr_addr_valid(addr, len)) {
		LOG_ERR("invalid address: 0x%08lx:%zu", (unsigned long)addr, len);
		return -EINVAL;
	}

	if (soc_secure_flash_range_is_secure((uintptr_t)addr, len)) {
		return soc_secure_mem_read(data, (void *)(uintptr_t)addr, len);
	}

	memcpy(data, (void *)(uintptr_t)addr, len);
	return 0;
}

static int flash_nrf_rram_write(const struct device *dev, off_t addr, const void *data, size_t len)
{
	ARG_UNUSED(dev);

	if (data == NULL) {
		return -EINVAL;
	}

	if (is_regular_addr_valid(addr, len)) {
		if ((addr % WRITE_LINE_SIZE) != 0 || (len % WRITE_LINE_SIZE) != 0) {
			return -EINVAL;
		}

		addr += RRAM_START;
#ifdef CONFIG_SOC_FLASH_NRF_RRAM_UICR
	} else if (is_uicr_addr_valid(addr, len)) {
		/* UICR accesses must be aligned to 4 bytes. */
		if ((addr % sizeof(uint32_t)) != 0 || (len % sizeof(uint32_t)) != 0) {
			return -EINVAL;
		}

		/* If the UICR is not erased, return an error.
		 * Otherwise - it will result in bus fault.
		 */
		for (size_t off = 0; off < len; off += sizeof(uint32_t)) {
			if (*((uint32_t *)(addr + off)) != 0xFFFFFFFFU) {
				return -EIO;
			}
		}
#endif /* CONFIG_SOC_FLASH_NRF_RRAM_UICR */
	} else {
		LOG_ERR("invalid address: 0x%08lx:%zu", (unsigned long)addr, len);
		return -EINVAL;
	}

	return nrf_write(addr, data, 0 /* fill_val unused for data writes */, len);
}

static int flash_nrf_rram_erase(const struct device *dev, off_t addr, size_t len)
{
	ARG_UNUSED(dev);

	if (len == 0) {
		return 0;
	}

	if ((addr % PAGE_SIZE) != 0 || (len % PAGE_SIZE) != 0) {
		return -EINVAL;
	}

	if (!is_regular_addr_valid(addr, len)) {
		return -EINVAL;
	}

	addr += RRAM_START;

	return flash_nrf_rram_fill_impl(addr, ERASE_VALUE, len);
}

#if defined(CONFIG_FLASH_HAS_DRIVER_FILL)
static int flash_nrf_rram_fill(const struct device *dev, uint8_t val, off_t addr, size_t len)
{
	ARG_UNUSED(dev);

	if (len == 0) {
		return 0;
	}

	if ((addr % WRITE_LINE_SIZE) != 0 || (len % WRITE_LINE_SIZE) != 0) {
		return -EINVAL;
	}

	if (!is_regular_addr_valid(addr, len)) {
		return -EINVAL;
	}

	addr += RRAM_START;

	return flash_nrf_rram_fill_impl(addr, val, len);
}
#endif /* CONFIG_FLASH_HAS_DRIVER_FILL */

int flash_nrf_rram_get_size(const struct device *dev, uint64_t *size)
{
	ARG_UNUSED(dev);

	*size = RRAM_SIZE;

	return 0;
}

static const struct flash_parameters *flash_nrf_rram_get_parameters(const struct device *dev)
{
	ARG_UNUSED(dev);

	static const struct flash_parameters parameters = {
		.write_block_size = WRITE_LINE_SIZE,
		.erase_value = ERASE_VALUE,
		.caps = {
			.no_explicit_erase = true,
		},
	};

	return &parameters;
}

#if defined(CONFIG_FLASH_PAGE_LAYOUT)
static void flash_nrf_rram_page_layout(const struct device *dev,
				       const struct flash_pages_layout **layout,
				       size_t *layout_size)
{
	ARG_UNUSED(dev);

	static const struct flash_pages_layout pages_layout = {
		.pages_count = PAGE_COUNT,
		.pages_size = PAGE_SIZE,
	};

	*layout = &pages_layout;
	*layout_size = 1;
}
#endif

static DEVICE_API(flash, flash_nrf_rram_api) = {
	.read = flash_nrf_rram_read,
	.write = flash_nrf_rram_write,
	.erase = flash_nrf_rram_erase,
#if defined(CONFIG_FLASH_HAS_DRIVER_FILL)
	.fill = flash_nrf_rram_fill,
#endif
	.get_size = flash_nrf_rram_get_size,
	.get_parameters = flash_nrf_rram_get_parameters,
#if defined(CONFIG_FLASH_PAGE_LAYOUT)
	.page_layout = flash_nrf_rram_page_layout,
#endif
};

static int flash_nrf_rram_init(const struct device *dev)
{
	ARG_UNUSED(dev);

	SYNC_INIT();

#ifndef CONFIG_SOC_FLASH_NRF_RADIO_SYNC_NONE
	nrf_flash_sync_init();
#endif /* !CONFIG_SOC_FLASH_NRF_RADIO_SYNC_NONE */

#if !defined(CONFIG_TRUSTED_EXECUTION_NONSECURE)
	nrfx_rramc_config_t config = NRFX_RRAMC_DEFAULT_CONFIG(WRITE_BUFFER_SIZE);

#if CONFIG_NRF_RRAM_READYNEXT_TIMEOUT_VALUE > 0
	config.preload_timeout_enable = true;
	config.preload_timeout = CONFIG_NRF_RRAM_READYNEXT_TIMEOUT_VALUE;
#else
	config.preload_timeout_enable = false;
	config.preload_timeout = 0;
#endif

	int err = nrfx_rramc_init(&config, NULL);

	if (err != 0 && err != -EALREADY) {
		return err;
	}
#endif

	return 0;
}

DEVICE_DT_INST_DEFINE(0, flash_nrf_rram_init, NULL, NULL, NULL, POST_KERNEL,
		      CONFIG_FLASH_INIT_PRIORITY, &flash_nrf_rram_api);
