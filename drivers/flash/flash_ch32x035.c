/*
 * SPDX-FileCopyrightText: Copyright Michael Hope <michaelh@juju.nz>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <errno.h>
#include <hal_ch32fun.h>
#include <string.h>

#include "flash_priv.h"

#define DT_DRV_COMPAT wch_ch32x035_flash_controller

/* CH32X035 uses 256-byte fast erase and programming pages. */
#define FLASH_CH32X035_PAGE_SIZE 256U

static K_MUTEX_DEFINE(flash_ch32x035_mutex);

struct flash_ch32x035_config {
	FLASH_TypeDef *regs;
	uint8_t *base_addr;
	size_t size;
	struct flash_parameters params;
#if defined(CONFIG_FLASH_PAGE_LAYOUT)
	struct flash_pages_layout layout;
#endif
};

static void flash_ch32x035_unlock(FLASH_TypeDef *regs)
{
	if ((regs->CTLR & FLASH_CTLR_LOCK) != 0) {
		regs->KEYR = FLASH_KEY1;
		regs->KEYR = FLASH_KEY2;
	}
	if ((regs->CTLR & FLASH_CTLR_FLOCK) != 0) {
		regs->MODEKEYR = FLASH_KEY1;
		regs->MODEKEYR = FLASH_KEY2;
	}
}

static void flash_ch32x035_lock(FLASH_TypeDef *regs)
{
	regs->CTLR |= FLASH_CTLR_FLOCK | FLASH_CTLR_LOCK;
}

static int flash_ch32x035_wait_busy(FLASH_TypeDef *regs)
{
	while ((regs->STATR & FLASH_STATR_BSY) != 0) {
	}

	if ((regs->STATR & FLASH_STATR_EOP) != 0) {
		regs->STATR = FLASH_STATR_EOP;
	}

	if ((regs->STATR & FLASH_STATR_WRPRTERR) != 0) {
		regs->STATR = FLASH_STATR_WRPRTERR;
		return -EIO;
	}

	return 0;
}

static int flash_ch32x035_read(const struct device *dev, off_t offset, void *data, size_t len)
{
	const struct flash_ch32x035_config *config = dev->config;

	if (len == 0) {
		return 0;
	}

	if (data == NULL || offset < 0 || (size_t)offset > config->size ||
	    len > config->size - (size_t)offset) {
		return -EINVAL;
	}

	k_mutex_lock(&flash_ch32x035_mutex, K_FOREVER);
	memcpy(data, config->base_addr + offset, len);
	k_mutex_unlock(&flash_ch32x035_mutex);

	return 0;
}

static int flash_ch32x035_write(const struct device *dev, off_t offset, const void *data,
				size_t len)
{
	const struct flash_ch32x035_config *config = dev->config;
	FLASH_TypeDef *regs = config->regs;
	const uint8_t *src = data;
	int rc;

	if (len == 0) {
		return 0;
	}

	if (data == NULL || offset < 0 || (size_t)offset > config->size ||
	    len > config->size - (size_t)offset) {
		return -EINVAL;
	}

	/* Offset and length must be aligned to the page size */
	if ((offset % FLASH_CH32X035_PAGE_SIZE) != 0 || (len % FLASH_CH32X035_PAGE_SIZE) != 0) {
		return -EINVAL;
	}

	k_mutex_lock(&flash_ch32x035_mutex, K_FOREVER);
	flash_ch32x035_unlock(regs);

	rc = flash_ch32x035_wait_busy(regs);
	if (rc < 0) {
		goto out;
	}

	/* Enable fast programming mode */
	regs->CTLR |= FLASH_CTLR_FTPG;

	/* CH32X035 loads each 32-bit word into its page buffer explicitly. */
	for (size_t p = 0; p < len; p += FLASH_CH32X035_PAGE_SIZE) {
		uint8_t *page_addr = config->base_addr + offset + p;

		/* Clear the internal buffer. */
		regs->CTLR |= FLASH_CTLR_BUFRST;
		rc = flash_ch32x035_wait_busy(regs);
		if (rc < 0) {
			goto out;
		}

		for (size_t i = 0; i < FLASH_CH32X035_PAGE_SIZE; i += sizeof(uint32_t)) {
			*(volatile uint32_t *)(page_addr + i) = sys_get_le32(src + p + i);

			/* Load the write into the buffer */
			regs->CTLR |= FLASH_CTLR_BUFLOAD;
			rc = flash_ch32x035_wait_busy(regs);
			if (rc < 0) {
				goto out;
			}
		}

		regs->ADDR = (uint32_t)page_addr;
		regs->CTLR |= FLASH_CTLR_STRT;
		rc = flash_ch32x035_wait_busy(regs);
		if (rc < 0) {
			goto out;
		}
	}

out:
	regs->CTLR &= ~FLASH_CTLR_FTPG;
	flash_ch32x035_lock(regs);
	k_mutex_unlock(&flash_ch32x035_mutex);
	return rc;
}

static int flash_ch32x035_erase(const struct device *dev, off_t offset, size_t size)
{
	const struct flash_ch32x035_config *config = dev->config;
	FLASH_TypeDef *regs = config->regs;
	int rc;

	if (size == 0) {
		return 0;
	}

	if (offset < 0 || (size_t)offset > config->size || size > config->size - (size_t)offset) {
		return -EINVAL;
	}

	/* Offset and size must be aligned to the erase block size */
	if ((offset % FLASH_CH32X035_PAGE_SIZE) != 0 || (size % FLASH_CH32X035_PAGE_SIZE) != 0) {
		return -EINVAL;
	}

	k_mutex_lock(&flash_ch32x035_mutex, K_FOREVER);
	flash_ch32x035_unlock(regs);

	rc = flash_ch32x035_wait_busy(regs);
	if (rc < 0) {
		goto out;
	}

	regs->CTLR |= FLASH_CTLR_FTER;

	for (size_t addr = offset; addr < offset + size; addr += FLASH_CH32X035_PAGE_SIZE) {
		regs->ADDR = (uint32_t)(config->base_addr + addr);
		regs->CTLR |= FLASH_CTLR_STRT;

		rc = flash_ch32x035_wait_busy(regs);
		if (rc < 0) {
			goto out;
		}
	}

out:
	regs->CTLR &= ~FLASH_CTLR_FTER;
	flash_ch32x035_lock(regs);
	k_mutex_unlock(&flash_ch32x035_mutex);
	return rc;
}

static const struct flash_parameters *flash_ch32x035_get_parameters(const struct device *dev)
{
	const struct flash_ch32x035_config *config = dev->config;

	return &config->params;
}

static int flash_ch32x035_get_size(const struct device *dev, uint64_t *size)
{
	const struct flash_ch32x035_config *config = dev->config;

	*size = config->size;
	return 0;
}

#if defined(CONFIG_FLASH_PAGE_LAYOUT)
static void flash_ch32x035_page_layout(const struct device *dev,
				       const struct flash_pages_layout **layout,
				       size_t *layout_size)
{
	const struct flash_ch32x035_config *config = dev->config;

	*layout = &config->layout;
	*layout_size = 1;
}
#endif

static DEVICE_API(flash, flash_ch32x035_api) = {
	.read = flash_ch32x035_read,
	.write = flash_ch32x035_write,
	.erase = flash_ch32x035_erase,
	.get_parameters = flash_ch32x035_get_parameters,
	.get_size = flash_ch32x035_get_size,
#if defined(CONFIG_FLASH_PAGE_LAYOUT)
	.page_layout = flash_ch32x035_page_layout,
#endif
};

static int flash_ch32x035_init(const struct device *dev)
{
	const struct flash_ch32x035_config *config = dev->config;
	FLASH_TypeDef *regs = config->regs;

	flash_ch32x035_lock(regs);

	return 0;
}

#define FLASH_NODE(idx) SOC_NV_FLASH_CHILD_NODE(idx)

#if defined(CONFIG_FLASH_PAGE_LAYOUT)
#define FLASH_CH32X035_INIT_LAYOUT(idx)                                                            \
	.layout = {                                                                                \
		.pages_count = DT_REG_SIZE(FLASH_NODE(idx)) / FLASH_CH32X035_PAGE_SIZE,            \
		.pages_size = FLASH_CH32X035_PAGE_SIZE,                                            \
	},
#else
#define FLASH_CH32X035_INIT_LAYOUT(idx)
#endif

#define FLASH_CH32X035_INIT(idx)                                                                   \
	BUILD_ASSERT(DT_PROP(FLASH_NODE(idx), erase_block_size) == FLASH_CH32X035_PAGE_SIZE);      \
	BUILD_ASSERT(DT_PROP(FLASH_NODE(idx), write_block_size) == FLASH_CH32X035_PAGE_SIZE);      \
	static const struct flash_ch32x035_config flash_config_##idx = {                           \
		.regs = (FLASH_TypeDef *)DT_INST_REG_ADDR(idx),                                    \
		.base_addr = (uint8_t *)DT_REG_ADDR(FLASH_NODE(idx)),                              \
		.size = DT_REG_SIZE(FLASH_NODE(idx)),                                              \
		.params = {                                                                        \
			.write_block_size = FLASH_CH32X035_PAGE_SIZE,                              \
			.erase_value = 0xff,                                                       \
		},                                                                                 \
		FLASH_CH32X035_INIT_LAYOUT(idx)                                                    \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(idx, flash_ch32x035_init, NULL, NULL, &flash_config_##idx,           \
			      POST_KERNEL, CONFIG_FLASH_INIT_PRIORITY, &flash_ch32x035_api);

DT_INST_FOREACH_STATUS_OKAY(FLASH_CH32X035_INIT)
