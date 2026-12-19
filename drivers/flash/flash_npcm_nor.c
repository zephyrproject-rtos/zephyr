/*
 * Copyright (c) 2024 Nuvoton Technology Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nuvoton_npcm_nor

#include <zephyr/kernel.h>
#include <zephyr/cache.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/drivers/flash/npcm_flash_api_ex.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/dt-bindings/flash_controller/npcm_qspi.h>
#include <soc.h>
#ifdef CONFIG_USERSPACE
#include <zephyr/syscall.h>
#include <zephyr/internal/syscall_handler.h>
#endif

#include "flash_npcm_qspi.h"
#include "spi_nor.h"

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(flash_npcm_nor, CONFIG_FLASH_LOG_LEVEL);

#define BLOCK_64K_SIZE KB(64)
#define BLOCK_4K_SIZE  KB(4)
#define MAPPED_ADDR_NOT_SUPPORT	0xffffffffU
/* Status register WIP polling interval */
#define NPCM_NOR_WIP_POLL_US	100

/* Device config */
struct flash_npcm_nor_config {
	/* QSPI bus device for mutex control and bus configuration */
	const struct device *qspi_bus;
	/* Mapped address for flash read via direct access */
	uintptr_t mapped_addr;
	/* Size of nor device in bytes, from size property */
	uint32_t flash_size;
	/* Maximum chip erase time-out in ms */
	uint32_t max_timeout_ms;
	/* SPI Nor device configuration on QSPI bus */
	struct npcm_qspi_cfg qspi_cfg;
#if defined(CONFIG_FLASH_PAGE_LAYOUT)
	struct flash_pages_layout layout;
#endif
};

/* Device data */
struct flash_npcm_nor_data {
	/* Serializes multi-command sequences such as WREN + program + WIP polling */
	struct k_sem lock_sem;
	/* Specific control operation for Quad-SPI Nor Flash */
	uint32_t operation;
};

static const struct flash_parameters flash_npcm_nor_parameters = {
	.write_block_size = 1,
	.erase_value = 0xff,
};

#define DT_INST_QUAD_EN_PROP_OR(inst)						\
	COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, quad_enable_requirements),	\
		    (_CONCAT(JESD216_DW15_QER_VAL_,				\
		     DT_INST_STRING_TOKEN(inst, quad_enable_requirements))),	\
		    ((JESD216_DW15_QER_VAL_NONE)))

static inline bool is_within_region(off_t addr, size_t size, size_t region_size)
{
	return (addr >= 0) && ((size_t)addr <= region_size) &&
	       (size <= (region_size - (size_t)addr));
}

static inline void flash_npcm_nor_lock(const struct device *dev)
{
	struct flash_npcm_nor_data *data = dev->data;

	k_sem_take(&data->lock_sem, K_FOREVER);
}

static inline void flash_npcm_nor_unlock(const struct device *dev)
{
	struct flash_npcm_nor_data *data = dev->data;

	k_sem_give(&data->lock_sem);
}

static int flash_npcm_transceive(const struct device *dev, struct npcm_transceive_cfg *cfg,
				     uint32_t flags)
{
	const struct flash_npcm_nor_config *config = dev->config;
	struct flash_npcm_nor_data *data = dev->data;
	int ret;

	/* Lock SPI bus and configure it if needed */
	qspi_npcm_fiu_mutex_lock_configure(config->qspi_bus, &config->qspi_cfg,
					   data->operation);

	/* Execute transaction */
	ret = qspi_npcm_fiu_uma_transceive(config->qspi_bus, cfg, flags);

	/* Unlock SPI bus */
	qspi_npcm_fiu_mutex_unlock(config->qspi_bus);

	return ret;
}

/* NPCM functions for SPI NOR flash */
static int flash_npcm_transceive_cmd_only(const struct device *dev, uint8_t opcode)
{
	struct npcm_transceive_cfg cfg = { .opcode = opcode, .addr_count = 0};

	return flash_npcm_transceive(dev, &cfg, 0); /* opcode only */
}

static int flash_npcm_transceive_cmd_by_addr(const struct device *dev, uint8_t opcode,
					     uint32_t addr)
{
	const struct flash_npcm_nor_config *config = dev->config;
	size_t addr_count = (config->qspi_cfg.enter_4ba != 0) ? 4 : 3;
	struct npcm_transceive_cfg cfg = { .opcode = opcode, .addr_count = addr_count};

	cfg.addr.u32 = sys_cpu_to_be32(addr);
	return flash_npcm_transceive(dev, &cfg, NPCM_TRANSCEIVE_ACCESS_ADDR);
}

static int flash_npcm_transceive_read_by_addr(const struct device *dev, uint8_t opcode,
					      uint8_t *dst, const size_t size, uint32_t addr)
{
	const struct flash_npcm_nor_config *config = dev->config;
	size_t addr_count = (config->qspi_cfg.enter_4ba != 0) ? 4 : 3;
	struct npcm_transceive_cfg cfg = { .opcode = opcode,
					   .rx_buf = dst,
					   .rx_count = size,
					   .addr_count = addr_count};

	cfg.addr.u32 = sys_cpu_to_be32(addr);
	return flash_npcm_transceive(dev, &cfg, NPCM_TRANSCEIVE_ACCESS_READ |
					 NPCM_TRANSCEIVE_ACCESS_ADDR);
}

static int flash_npcm_transceive_read(const struct device *dev, uint8_t opcode,
			       uint8_t *dst, const size_t size)
{
	struct npcm_transceive_cfg cfg = { .opcode = opcode,
					   .rx_buf = dst,
					   .rx_count = size,
					   .addr_count = 0};

	return flash_npcm_transceive(dev, &cfg, NPCM_TRANSCEIVE_ACCESS_READ);
}

static int flash_npcm_transceive_write(const struct device *dev, uint8_t opcode,
				       const uint8_t *src, const size_t size)
{
	struct npcm_transceive_cfg cfg = { .opcode = opcode,
					   .tx_buf = src,
					   .tx_count = size,
					   .addr_count = 0};

	return flash_npcm_transceive(dev, &cfg, NPCM_TRANSCEIVE_ACCESS_WRITE);
}

static int flash_npcm_transceive_write_by_addr(const struct device *dev, uint8_t opcode,
					       const uint8_t *src, const size_t size,
					       uint32_t addr)
{
	const struct flash_npcm_nor_config *config = dev->config;
	size_t addr_count = (config->qspi_cfg.enter_4ba != 0) ? 4 : 3;
	struct npcm_transceive_cfg cfg = { .opcode = opcode,
					   .tx_buf = src,
					   .tx_count = size,
					   .addr_count = addr_count};

	cfg.addr.u32 = sys_cpu_to_be32(addr);
	return flash_npcm_transceive(dev, &cfg, NPCM_TRANSCEIVE_ACCESS_WRITE |
					 NPCM_TRANSCEIVE_ACCESS_ADDR);
}

/* Local SPI NOR flash functions */
static int flash_npcm_nor_wait_until_ready(const struct device *dev)
{
	int ret;
	uint8_t reg;
	const struct flash_npcm_nor_config *config = dev->config;
	k_timepoint_t end = sys_timepoint_calc(K_MSEC(config->max_timeout_ms));

	do {
		ret = flash_npcm_transceive_read(dev, SPI_NOR_CMD_RDSR, &reg, sizeof(reg));
		if (ret != 0) {
			return ret;
		} else if ((reg & SPI_NOR_WIP_BIT) == 0) {
			return 0;
		}

		k_sleep(K_USEC(NPCM_NOR_WIP_POLL_US));
	} while (!sys_timepoint_expired(end));

	return -EBUSY;
}

static int flash_npcm_nor_read_status_regs(const struct device *dev, uint8_t *sts_reg)
{
	int ret = flash_npcm_transceive_read(dev, SPI_NOR_CMD_RDSR, sts_reg, 1);

	if (ret != 0) {
		return ret;
	}
	return flash_npcm_transceive_read(dev, SPI_NOR_CMD_RDSR2, sts_reg + 1, 1);
}

static int flash_npcm_nor_write_status_regs(const struct device *dev, uint8_t *sts_reg)
{
	int ret;

	ret = flash_npcm_transceive_cmd_only(dev, SPI_NOR_CMD_WREN);
	if (ret != 0) {
		return ret;
	}

	ret = flash_npcm_transceive_write(dev, SPI_NOR_CMD_WRSR, sts_reg, 2);
	if (ret != 0) {
		return ret;
	}

	return flash_npcm_nor_wait_until_ready(dev);
}

/* Flash API functions */
#if defined(CONFIG_FLASH_JESD216_API)
static int flash_npcm_nor_read_jedec_id(const struct device *dev, uint8_t *id)
{
	int ret;

	if (id == NULL) {
		return -EINVAL;
	}

	flash_npcm_nor_lock(dev);
	ret = flash_npcm_transceive_read(dev, SPI_NOR_CMD_RDID, id, SPI_NOR_MAX_ID_LEN);
	flash_npcm_nor_unlock(dev);

	return ret;
}

static int flash_npcm_nor_read_sfdp(const struct device *dev, off_t addr,
				    void *data, size_t size)
{
	uint8_t sfdp_addr[4];
	struct npcm_transceive_cfg cfg = { .opcode = JESD216_CMD_READ_SFDP,
					   .tx_buf = sfdp_addr,
					   .tx_count = 4,
					   .rx_buf = data,
					   .rx_count = size,
					   .addr_count = 0};
	int ret;

	if (data == NULL) {
		return -EINVAL;
	}

	/* CMD_READ_SFDP needs a 24-bit address followed by a dummy byte */
	sfdp_addr[0] = (addr >> 16) & 0xff;
	sfdp_addr[1] = (addr >> 8) & 0xff;
	sfdp_addr[2] = addr & 0xff;
	sfdp_addr[3] = 0;

	flash_npcm_nor_lock(dev);
	ret = flash_npcm_transceive(dev, &cfg,
				    NPCM_TRANSCEIVE_ACCESS_WRITE | NPCM_TRANSCEIVE_ACCESS_READ);
	flash_npcm_nor_unlock(dev);

	return ret;
}
#endif /* CONFIG_FLASH_JESD216_API */

#if defined(CONFIG_FLASH_PAGE_LAYOUT)
static void flash_npcm_nor_pages_layout(const struct device *dev,
					const struct flash_pages_layout **layout,
					size_t *layout_size)
{
	const struct flash_npcm_nor_config *config = dev->config;

	*layout = &config->layout;
	*layout_size = 1;
}
#endif /* CONFIG_FLASH_PAGE_LAYOUT */

static int flash_npcm_nor_read(const struct device *dev, off_t addr,
				 void *data, size_t size)
{
	const struct flash_npcm_nor_config *config = dev->config;
	struct flash_npcm_nor_data *dev_data = dev->data;

	if (size == 0) {
		return 0;
	}

	/* Out of the region of nor flash device? */
	if (!is_within_region(addr, size, config->flash_size)) {
		return -EINVAL;
	}

	flash_npcm_nor_lock(dev);

	/* handle by transceive, use genernal Read I/O */
	if (config->mapped_addr == MAPPED_ADDR_NOT_SUPPORT) {
		int ret =
			flash_npcm_transceive_read_by_addr(dev, SPI_NOR_CMD_READ, data, size, addr);

		flash_npcm_nor_unlock(dev);
		return ret;
	}

	/* Lock/Unlock SPI bus also for DRA mode */
	qspi_npcm_fiu_mutex_lock_configure(config->qspi_bus, &config->qspi_cfg,
					   dev_data->operation);

	/* Invalidate the D-cache range over the DRA window before memcpy */
	sys_cache_data_invd_range((void *)(config->mapped_addr + addr), size);

	/* Trigger Direct Read Access (DRA) via reading memory mapped-address */
	memcpy(data, (void *)(config->mapped_addr + addr), size);

	qspi_npcm_fiu_mutex_unlock(config->qspi_bus);

	flash_npcm_nor_unlock(dev);

	return 0;
}

static int flash_npcm_nor_erase(const struct device *dev, off_t addr, size_t size)
{
	const struct flash_npcm_nor_config *config = dev->config;
	int ret = 0;

	if (size == 0) {
		return 0;
	}

	/* Out of the region of nor flash device? */
	if (!is_within_region(addr, size, config->flash_size)) {
		LOG_ERR("Addr %ld, size %zu are out of range", (long)addr, size);
		return -EINVAL;
	}

	/* address must be sector-aligned */
	if (!SPI_NOR_IS_SECTOR_ALIGNED(addr)) {
		LOG_ERR("Addr %ld is not sector-aligned", (long)addr);
		return -EINVAL;
	}

	/* size must be a multiple of sectors */
	if ((size % BLOCK_4K_SIZE) != 0) {
		LOG_ERR("Size %zu is not a multiple of sectors", size);
		return -EINVAL;
	}

	flash_npcm_nor_lock(dev);

	/* Select erase opcode by size */
	if (size == config->flash_size) {
		ret = flash_npcm_transceive_cmd_only(dev, SPI_NOR_CMD_WREN);
		if (ret != 0) {
			LOG_ERR("WREN failed before chip erase: %d", ret);
			goto out;
		}
		/* Send chip erase command */
		ret = flash_npcm_transceive_cmd_only(dev, SPI_NOR_CMD_CE);
		if (ret != 0) {
			LOG_ERR("Chip erase command failed: %d", ret);
			goto out;
		}
		ret = flash_npcm_nor_wait_until_ready(dev);
		if (ret == 0 && config->mapped_addr != MAPPED_ADDR_NOT_SUPPORT) {
			sys_cache_data_invd_range((void *)config->mapped_addr,
						  config->flash_size);
		}
		goto out;
	}

	while (size > 0) {
		size_t blk_sz;

		ret = flash_npcm_transceive_cmd_only(dev, SPI_NOR_CMD_WREN);
		if (ret != 0) {
			LOG_ERR("WREN failed before erase: %d", ret);
			break;
		}
		/* Send page/block erase command with addr */
		if ((size >= BLOCK_64K_SIZE) && SPI_NOR_IS_64K_ALIGNED(addr)) {
			ret = flash_npcm_transceive_cmd_by_addr(dev, SPI_NOR_CMD_BE, addr);
			blk_sz = BLOCK_64K_SIZE;
		} else {
			ret = flash_npcm_transceive_cmd_by_addr(dev, SPI_NOR_CMD_SE, addr);
			blk_sz = BLOCK_4K_SIZE;
		}
		if (ret != 0) {
			LOG_ERR("Erase command failed: %d", ret);
			break;
		}
		ret = flash_npcm_nor_wait_until_ready(dev);
		if (ret != 0) {
			break;
		}
		if (config->mapped_addr != MAPPED_ADDR_NOT_SUPPORT) {
			sys_cache_data_invd_range(
				(void *)(config->mapped_addr + addr), blk_sz);
		}
		addr += blk_sz;
		size -= blk_sz;
	}

out:
	flash_npcm_nor_unlock(dev);

	return ret;
}

static int flash_npcm_nor_write(const struct device *dev, off_t addr,
				  const void *data, size_t size)
{
	const struct flash_npcm_nor_config *config = dev->config;
	const uint8_t *tx_buf = data;
	int ret = 0;
	size_t sz_write;

	if (size == 0) {
		return 0;
	}

	/* Out of the region of nor flash device? */
	if (!is_within_region(addr, size, config->flash_size)) {
		return -EINVAL;
	}

	/* Don't write more than a page. */
	if (size > SPI_NOR_PAGE_SIZE) {
		sz_write = SPI_NOR_PAGE_SIZE;
	} else {
		sz_write = size;
	}

	/*
	 * Correct the size of first write to not go through page boundary and
	 * make the address of next write to align to page boundary.
	 */
	if (((addr + sz_write - 1U) / SPI_NOR_PAGE_SIZE) != (addr / SPI_NOR_PAGE_SIZE)) {
		sz_write -= (addr + sz_write) & (SPI_NOR_PAGE_SIZE - 1);
	}

	flash_npcm_nor_lock(dev);

	while (size > 0) {
		/* Start to write */
		ret = flash_npcm_transceive_cmd_only(dev, SPI_NOR_CMD_WREN);
		if (ret != 0) {
			LOG_ERR("WREN failed before program: %d", ret);
			break;
		}
		ret = flash_npcm_transceive_write_by_addr(dev, SPI_NOR_CMD_PP, tx_buf,
						   sz_write, addr);
		if (ret != 0) {
			break;
		}

		/* Wait for writing completed */
		ret = flash_npcm_nor_wait_until_ready(dev);
		if (ret != 0) {
			break;
		}

		if (config->mapped_addr != MAPPED_ADDR_NOT_SUPPORT) {
			sys_cache_data_invd_range(
				(void *)(config->mapped_addr + addr), sz_write);
		}

		size -= sz_write;
		tx_buf += sz_write;
		addr += sz_write;

		if (size > SPI_NOR_PAGE_SIZE) {
			sz_write = SPI_NOR_PAGE_SIZE;
		} else {
			sz_write = size;
		}
	}

	flash_npcm_nor_unlock(dev);

	return ret;
}

static const struct flash_parameters *
flash_npcm_nor_get_parameters(const struct device *dev)
{
	ARG_UNUSED(dev);

	return &flash_npcm_nor_parameters;
}

static int flash_npcm_nor_get_size(const struct device *dev, uint64_t *size)
{
	const struct flash_npcm_nor_config *config = dev->config;

	*size = config->flash_size;

	return 0;
}

#ifdef CONFIG_FLASH_EX_OP_ENABLED
static int flash_npcm_nor_set_4b_mode(const struct device *dev, bool enable)
{
	const struct flash_npcm_nor_config *config = dev->config;
	const struct device *fiu_dev = config->qspi_bus;

	if (!fiu_dev) {
		return -ENODEV;
	}

	return flash_npcm_fiu_set_4b_mode(fiu_dev, &config->qspi_cfg, enable);
}

/*
 * For opcodes that mutate the flash data array, invalidate the matching
 * range of the DRA window so a subsequent DRA read sees fresh contents.
 * Non-mutating opcodes (reads, status-reg, JEDEC ID, ...) are no-ops.
 */
static void flash_npcm_nor_ex_invd_after_op(
	const struct flash_npcm_nor_config *config,
	const struct npcm_ex_ops_transceive_in *op_in)
{
	uint32_t start;
	size_t len;

	if (config->mapped_addr == MAPPED_ADDR_NOT_SUPPORT) {
		return;
	}

	switch (op_in->opcode) {
	case SPI_NOR_CMD_PP:
	case SPI_NOR_CMD_PP_1_1_2:
	case SPI_NOR_CMD_PP_1_1_4:
	case SPI_NOR_CMD_PP_1_4_4:
	case SPI_NOR_CMD_PP_4B:
	case SPI_NOR_CMD_PP_1_1_4_4B:
	case SPI_NOR_CMD_PP_1_4_4_4B:
		len = SPI_NOR_PAGE_SIZE;
		break;
	case SPI_NOR_CMD_SE:
	case SPI_NOR_CMD_SE_4B:
		len = BLOCK_4K_SIZE;
		break;
	case SPI_NOR_CMD_BE_32K:
	case SPI_NOR_CMD_BE_32K_4B:
		len = KB(32);
		break;
	case SPI_NOR_CMD_BE:
	case SPI_NOR_CMD_BE_4B:
		len = BLOCK_64K_SIZE;
		break;
	case SPI_NOR_CMD_CE:
		sys_cache_data_invd_range((void *)config->mapped_addr,
					  config->flash_size);
		return;
	default:
		return;
	}

	/* The flash updates the whole page/block that contains the address */
	start = ROUND_DOWN(op_in->addr, len);
	if (start >= config->flash_size) {
		return;
	}

	sys_cache_data_invd_range((void *)(config->mapped_addr + start),
				  MIN(len, config->flash_size - start));
}

static int flash_npcm_nor_ex_exec_transceive(const struct device *dev,
				      const struct npcm_ex_ops_transceive_in *op_in,
				      const struct npcm_ex_ops_transceive_out *op_out)
{
	const struct flash_npcm_nor_config *config = dev->config;
	int flag = 0;
	struct npcm_transceive_cfg cfg = {0};
	int ret;

	if (op_in == NULL || op_in->addr_count > sizeof(cfg.addr)) {
		return -EINVAL;
	}

	if (op_in->rx_count != 0 && op_out == NULL) {
		return -EINVAL;
	}

	/* Organize a transaction */
	cfg.opcode = op_in->opcode;
	if (op_in->tx_count != 0) {
		cfg.tx_buf = op_in->tx_buf;
		cfg.tx_count = op_in->tx_count;
		flag |= NPCM_TRANSCEIVE_ACCESS_WRITE;
	}

	if (op_in->addr_count != 0) {
		cfg.addr.u32 = sys_cpu_to_be32(op_in->addr);
		cfg.addr_count = op_in->addr_count;
		flag |= NPCM_TRANSCEIVE_ACCESS_ADDR;
	}

	if (op_in->rx_count != 0) {
		cfg.rx_buf = op_out->rx_buf;
		cfg.rx_count = op_in->rx_count;
		flag |= NPCM_TRANSCEIVE_ACCESS_READ;
	}

	flash_npcm_nor_lock(dev);
	ret = flash_npcm_transceive(dev, &cfg, flag);
	if (ret == 0) {
		flash_npcm_nor_ex_invd_after_op(config, op_in);
	}
	flash_npcm_nor_unlock(dev);

	return ret;
}

static int flash_npcm_nor_ex_set_spi_spec(const struct device *dev,
					  const struct npcm_ex_ops_qspi_oper_in *op_in)
{
	struct flash_npcm_nor_data *data = dev->data;

	if (op_in == NULL) {
		return -EINVAL;
	}

	flash_npcm_nor_lock(dev);
	if (op_in->enable) {
		data->operation |= op_in->mask;
	} else {
		data->operation &= ~op_in->mask;
	}
	flash_npcm_nor_unlock(dev);

	return 0;
}

static int flash_npcm_nor_ex_get_spi_spec(const struct device *dev,
					  struct npcm_ex_ops_qspi_oper_out *op_out)
{
	struct flash_npcm_nor_data *data = dev->data;

	if (op_out == NULL) {
		return -EINVAL;
	}

	op_out->oper = data->operation;
	return 0;
}

static int flash_npcm_nor_crc_init(const struct device *dev,
				   const struct npcm_ex_ops_crc_init_in *crc_init)
{
	const struct flash_npcm_nor_config *config = dev->config;

	if (crc_init == NULL) {
		return -EINVAL;
	}

	return qspi_npcm_fiu_crc_init(config->qspi_bus, crc_init->mode,
				      crc_init->source, crc_init->initial_value);
}

static int flash_npcm_nor_crc_add_data(const struct device *dev,
				       const struct npcm_ex_ops_crc_add_data_in *add_data)
{
	const struct flash_npcm_nor_config *config = dev->config;

	if (add_data == NULL || add_data->data == NULL) {
		return -EINVAL;
	}

	return qspi_npcm_fiu_crc_add_data(config->qspi_bus, add_data->data,
					  add_data->length);
}

static int flash_npcm_nor_crc_get_result(const struct device *dev,
					 struct npcm_ex_ops_crc_result_out *result)
{
	const struct flash_npcm_nor_config *config = dev->config;

	if (result == NULL) {
		return -EINVAL;
	}

	return qspi_npcm_fiu_crc_get_result(config->qspi_bus, &result->result);
}

static int flash_npcm_nor_ex_op(const struct device *dev, uint16_t code,
				const uintptr_t in, void *out)
{
#ifdef CONFIG_USERSPACE
	bool syscall_trap = z_syscall_trap();
#endif
	int ret;

	switch (code) {
	case FLASH_NPCM_EX_OP_EXEC_TRANSCEIVE:
	{
		struct npcm_ex_ops_transceive_in *op_in =
			(struct npcm_ex_ops_transceive_in *)in;
		struct npcm_ex_ops_transceive_out *op_out =
			(struct npcm_ex_ops_transceive_out *)out;
#ifdef CONFIG_USERSPACE
		struct npcm_ex_ops_transceive_in op_in_copy;
		struct npcm_ex_ops_transceive_out out_copy;

		if (syscall_trap) {
			K_OOPS(k_usermode_from_copy(&op_in_copy, op_in, sizeof(op_in_copy)));
			op_in = &op_in_copy;
			if (op_in->tx_count != 0) {
				K_OOPS(K_SYSCALL_MEMORY_READ(op_in->tx_buf, op_in->tx_count));
			}
			if (op_out != NULL) {
				K_OOPS(k_usermode_from_copy(&out_copy, op_out, sizeof(out_copy)));
				op_out = &out_copy;
				if (op_in->rx_count != 0) {
					K_OOPS(K_SYSCALL_MEMORY_WRITE(op_out->rx_buf,
								      op_in->rx_count));
				}
			}
		}
#endif

		ret = flash_npcm_nor_ex_exec_transceive(dev, op_in, op_out);
		break;
	}
	case FLASH_NPCM_EX_OP_SET_QSPI_OPER:
	{
		struct npcm_ex_ops_qspi_oper_in *op_in = (struct npcm_ex_ops_qspi_oper_in *)in;
#ifdef CONFIG_USERSPACE
		struct npcm_ex_ops_qspi_oper_in op_in_copy;

		if (syscall_trap) {
			K_OOPS(k_usermode_from_copy(&op_in_copy, op_in, sizeof(op_in_copy)));
			op_in = &op_in_copy;
		}
#endif
		ret = flash_npcm_nor_ex_set_spi_spec(dev, op_in);
		break;
	}
	case FLASH_NPCM_EX_OP_GET_QSPI_OPER:
	{
		struct npcm_ex_ops_qspi_oper_out *op_out =
		(struct npcm_ex_ops_qspi_oper_out *)out;
#ifdef CONFIG_USERSPACE
		struct npcm_ex_ops_qspi_oper_out out_copy;

		if (syscall_trap) {
			op_out = &out_copy;
		}
#endif
		ret = flash_npcm_nor_ex_get_spi_spec(dev, op_out);
#ifdef CONFIG_USERSPACE
		if (ret == 0 && syscall_trap) {
			K_OOPS(k_usermode_to_copy(out, op_out, sizeof(out_copy)));
		}
#endif
		break;
	}
	case FLASH_NPCM_EX_OP_SET_4B_MODE:
	{
		const struct npcm_ex_ops_set_4b_mode_in *set_4b_in =
			(const struct npcm_ex_ops_set_4b_mode_in *)in;
#ifdef CONFIG_USERSPACE
		struct npcm_ex_ops_set_4b_mode_in set_4b_in_copy;

		if (syscall_trap) {
			K_OOPS(k_usermode_from_copy(&set_4b_in_copy, set_4b_in,
						    sizeof(set_4b_in_copy)));
			set_4b_in = &set_4b_in_copy;
		}
#endif

		if (set_4b_in == NULL) {
			return -EINVAL;
		}

		return flash_npcm_nor_set_4b_mode(dev, set_4b_in->enable);
	}
	case FLASH_NPCM_EX_OP_CRC_INIT:
	{
		const struct npcm_ex_ops_crc_init_in *crc_init =
			(const struct npcm_ex_ops_crc_init_in *)in;
#ifdef CONFIG_USERSPACE
		struct npcm_ex_ops_crc_init_in crc_init_copy;

		if (syscall_trap) {
			K_OOPS(k_usermode_from_copy(&crc_init_copy, crc_init,
						    sizeof(crc_init_copy)));
			crc_init = &crc_init_copy;
		}
#endif

		if (crc_init == NULL) {
			return -EINVAL;
		}

		return flash_npcm_nor_crc_init(dev, crc_init);
	}
	case FLASH_NPCM_EX_OP_CRC_ADD_DATA:
	{
		const struct npcm_ex_ops_crc_add_data_in *add_data =
			(const struct npcm_ex_ops_crc_add_data_in *)in;
#ifdef CONFIG_USERSPACE
		struct npcm_ex_ops_crc_add_data_in add_data_copy;

		if (syscall_trap) {
			K_OOPS(k_usermode_from_copy(&add_data_copy, add_data,
						    sizeof(add_data_copy)));
			add_data = &add_data_copy;
			if (add_data->length != 0) {
				K_OOPS(K_SYSCALL_MEMORY_READ(add_data->data, add_data->length));
			}
		}
#endif

		if (add_data == NULL) {
			return -EINVAL;
		}

		return flash_npcm_nor_crc_add_data(dev, add_data);
	}
	case FLASH_NPCM_EX_OP_CRC_GET_RESULT:
	{
		struct npcm_ex_ops_crc_result_out *crc_result =
			(struct npcm_ex_ops_crc_result_out *)out;
#ifdef CONFIG_USERSPACE
		struct npcm_ex_ops_crc_result_out crc_result_copy;

		if (syscall_trap) {
			crc_result = &crc_result_copy;
		}
#endif

		if (crc_result == NULL) {
			return -EINVAL;
		}

		ret = flash_npcm_nor_crc_get_result(dev, crc_result);
#ifdef CONFIG_USERSPACE
		if (ret == 0 && syscall_trap) {
			K_OOPS(k_usermode_to_copy(out, crc_result, sizeof(crc_result_copy)));
		}
#endif
		break;
	}
	default:
		ret = -ENOTSUP;
		break;
	}

	return ret;
}
#endif

static DEVICE_API(flash, flash_npcm_nor_driver_api) = {
	.read = flash_npcm_nor_read,
	.write = flash_npcm_nor_write,
	.erase = flash_npcm_nor_erase,
	.get_parameters = flash_npcm_nor_get_parameters,
	.get_size = flash_npcm_nor_get_size,
#if defined(CONFIG_FLASH_PAGE_LAYOUT)
	.page_layout = flash_npcm_nor_pages_layout,
#endif
#if defined(CONFIG_FLASH_JESD216_API)
	.sfdp_read = flash_npcm_nor_read_sfdp,
	.read_jedec_id = flash_npcm_nor_read_jedec_id,
#endif
#ifdef CONFIG_FLASH_EX_OP_ENABLED
	.ex_op = flash_npcm_nor_ex_op,
#endif
};

static int flash_npcm_nor_init(const struct device *dev)
{
	const struct flash_npcm_nor_config *config = dev->config;
	struct flash_npcm_nor_data *data = dev->data;
	int ret;

	if (!device_is_ready(config->qspi_bus)) {
		LOG_ERR_DEVICE_NOT_READY(config->qspi_bus);
		return -ENODEV;
	}

	k_sem_init(&data->lock_sem, 1, 1);

	/* Enable quad access of spi NOR flash */
	if (config->qspi_cfg.qer_type != JESD216_DW15_QER_NONE) {
		uint8_t qe_idx, qe_bit, sts_reg[2];
		/* Read status registers first */
		ret = flash_npcm_nor_read_status_regs(dev, sts_reg);
		if (ret != 0) {
			LOG_ERR("Enable quad access: read reg failed %d", ret);
			return ret;
		}
		switch (config->qspi_cfg.qer_type) {
		case JESD216_DW15_QER_S1B6:
			qe_idx = 1;
			qe_bit = 6;
			break;
		case JESD216_DW15_QER_S2B1v1:
			__fallthrough;
		case JESD216_DW15_QER_S2B1v4:
			__fallthrough;
		case JESD216_DW15_QER_S2B1v5:
			qe_idx = 2;
			qe_bit = 1;
			break;
		default:
			return -ENOTSUP;
		}
		/* Set QE bit in status register */
		sts_reg[qe_idx - 1] |= BIT(qe_bit);
		ret = flash_npcm_nor_write_status_regs(dev, sts_reg);
		if (ret != 0) {
			LOG_ERR("Enable quad access: write reg failed %d", ret);
			return ret;
		}
	}

	/* Enable 4-byte address of spi NOR flash */
	if (config->qspi_cfg.enter_4ba != 0) {
		bool wr_en = (config->qspi_cfg.enter_4ba & 0x02) != 0;

		if (wr_en) {
			ret = flash_npcm_transceive_cmd_only(dev, SPI_NOR_CMD_WREN);
			if (ret != 0) {
				LOG_ERR("Enable 4byte addr: WREN failed %d", ret);
				return ret;
			}
		}
		ret = flash_npcm_transceive_cmd_only(dev, SPI_NOR_CMD_4BA);
		if (ret != 0) {
			LOG_ERR("Enable 4byte addr: 4BA failed %d", ret);
			return ret;
		}
	}

	return 0;
}

#define NPCM_FLASH_NOR_INIT(n)							\
BUILD_ASSERT(DT_RANGES_LENGTH_BY_IDX(DT_DRV_INST(n), 0) ==			\
	     DT_INST_PROP(n, size) / 8,						\
	     "ranges length must match the flash size");			\
BUILD_ASSERT(DT_INST_QUAD_EN_PROP_OR(n) == JESD216_DW15_QER_NONE ||		\
	     DT_INST_STRING_TOKEN(n, rd_mode) == NPCM_RD_MODE_FAST_DUAL ||	\
	     DT_INST_STRING_TOKEN(n, rd_mode) == NPCM_RD_MODE_QUAD,		\
	     "Fast Dual IO or Quad read must be selected in Quad mode");	\
BUILD_ASSERT((DT_INST_PROP(n, qspi_flags) & NPCM_QSPI_SW_CS_MASK) ==		\
	     BIT(DT_INST_REG_ADDR(n)),						\
	     "qspi-flags must select the chip select given by reg");	\
PINCTRL_DT_INST_DEFINE(n);							\
static const struct flash_npcm_nor_config flash_npcm_nor_config_##n = {		\
	.qspi_bus = DEVICE_DT_GET(DT_PARENT(DT_DRV_INST(n))),			\
	.mapped_addr = DT_RANGES_PARENT_BUS_ADDRESS_BY_IDX(DT_DRV_INST(n), 0),	\
	.flash_size = DT_INST_PROP(n, size) / 8,				\
	.max_timeout_ms = DT_INST_PROP(n, max_timeout_ms),			\
	.qspi_cfg = {								\
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),			\
		.flags = DT_INST_PROP(n, qspi_flags),				\
		.enter_4ba = DT_INST_PROP_OR(n, enter_4byte_addr, 0),		\
		.qer_type = DT_INST_QUAD_EN_PROP_OR(n),				\
		.rd_mode = DT_INST_STRING_TOKEN(n, rd_mode),			\
	},									\
	IF_ENABLED(CONFIG_FLASH_PAGE_LAYOUT, (					\
		/* Page = 4 KB sector, the smallest unit erase() supports */	\
		.layout = {							\
			.pages_count = DT_INST_PROP(n, size) /			\
				      (8 * BLOCK_4K_SIZE),			\
			.pages_size  = BLOCK_4K_SIZE,				\
		},))								\
};										\
static struct flash_npcm_nor_data flash_npcm_nor_data_##n;			\
DEVICE_DT_INST_DEFINE(n, flash_npcm_nor_init, NULL,				\
		      &flash_npcm_nor_data_##n, &flash_npcm_nor_config_##n,	\
		      POST_KERNEL, CONFIG_FLASH_INIT_PRIORITY,			\
		      &flash_npcm_nor_driver_api);

DT_INST_FOREACH_STATUS_OKAY(NPCM_FLASH_NOR_INIT)
