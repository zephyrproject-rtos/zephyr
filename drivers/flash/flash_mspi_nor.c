/*
 * Copyright (c) 2024 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT jedec_nor

#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>

#include "flash_mspi_nor.h"
#include "flash_mspi_nor_sfdp.h"

LOG_MODULE_REGISTER(flash_mspi_nor, CONFIG_FLASH_LOG_LEVEL);

#if defined(CONFIG_FLASH_MSPI_NOR_ACTIVE_DWELL_MS)
#define ACTIVE_DWELL_MS CONFIG_FLASH_MSPI_NOR_ACTIVE_DWELL_MS
#else
#define ACTIVE_DWELL_MS 0
#endif

#define XIP_DEV_CFG_MASK (MSPI_DEVICE_CONFIG_CMD_LEN | \
			  MSPI_DEVICE_CONFIG_ADDR_LEN | \
			  MSPI_DEVICE_CONFIG_READ_CMD | \
			  MSPI_DEVICE_CONFIG_WRITE_CMD | \
			  MSPI_DEVICE_CONFIG_RX_DUMMY | \
			  MSPI_DEVICE_CONFIG_TX_DUMMY | \
			  MSPI_DEVICE_CONFIG_IO_MODE)

#define NON_XIP_DEV_CFG_MASK ((MSPI_DEVICE_CONFIG_ALL & ~XIP_DEV_CFG_MASK) | \
			      MSPI_DEVICE_CONFIG_IO_MODE)

static void set_up_xfer(const struct device *dev, enum mspi_xfer_direction dir,
			enum mspi_xfer_mode xfer_mode);
static void set_up_xfer_with_addr(const struct device *dev,
					enum mspi_xfer_direction dir,
					uint32_t addr,
					enum mspi_xfer_mode xfer_mode);
static int perform_xfer(const struct device *dev, uint8_t cmd);
static int cmd_rdsr(const struct device *dev, uint8_t op_code, uint8_t *sr);
static int wait_until_ready(const struct device *dev, k_timeout_t poll_period);
static int cmd_wren(const struct device *dev);
static int cmd_wrsr(const struct device *dev, uint8_t op_code,
		    uint8_t sr_cnt, uint8_t *sr);
static int read_jedec_id(const struct device *dev, uint8_t *id);

#include "flash_mspi_nor_quirks.h"

static bool in_octal_io(const struct device *dev)
{
	struct flash_mspi_nor_data *dev_data = dev->data;

	return dev_data->last_applied_cfg &&
		dev_data->last_applied_cfg->io_mode == MSPI_IO_MODE_OCTAL;
}


static bool in_ddr(const struct device *dev)
{
	struct flash_mspi_nor_data *dev_data = dev->data;

	return dev_data->last_applied_cfg &&
	       dev_data->last_applied_cfg->data_rate == MSPI_DATA_RATE_DUAL;
}

static bool is_quad_enable_needed(const struct mspi_dev_cfg *cfg)
{
	return cfg && (cfg->io_mode == MSPI_IO_MODE_QUAD_1_1_4 ||
		cfg->io_mode == MSPI_IO_MODE_QUAD_1_4_4);
}

static bool is_octal_enable_needed(const struct mspi_dev_cfg *cfg)
{
	return cfg && (cfg->io_mode == MSPI_IO_MODE_OCTAL_1_1_8 ||
		cfg->io_mode == MSPI_IO_MODE_OCTAL_1_8_8);
}

static void set_up_xfer(const struct device *dev, enum mspi_xfer_direction dir,
			enum mspi_xfer_mode xfer_mode)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	struct flash_mspi_nor_data *dev_data = dev->data;

	memset(&dev_data->xfer, 0, sizeof(dev_data->xfer));
	memset(&dev_data->packet, 0, sizeof(dev_data->packet));

	dev_data->xfer.xfer_mode  = xfer_mode;
	dev_data->xfer.packets    = &dev_data->packet;
	dev_data->xfer.num_packet = 1;
	dev_data->xfer.timeout    = dev_config->transfer_timeout;

	dev_data->packet.dir = dir;
}

static void set_up_xfer_with_addr(const struct device *dev,
				  enum mspi_xfer_direction dir,
				  uint32_t addr,
				  enum mspi_xfer_mode xfer_mode)
{
	struct flash_mspi_nor_data *dev_data = dev->data;

	set_up_xfer(dev, dir, xfer_mode);
	dev_data->xfer.addr_length = dev_data->cmd_info.uses_4byte_addr
				   ? 4 : 3;
	dev_data->packet.address = addr;
}

static uint16_t get_extended_command(const struct device *dev,
				     uint8_t cmd)
{
	struct flash_mspi_nor_data *dev_data = dev->data;
	uint8_t cmd_extension = cmd;

	if (dev_data->cmd_info.cmd_extension == CMD_EXTENSION_INVERSE) {
		cmd_extension = ~cmd_extension;
	}

	return ((uint16_t)cmd << 8) | cmd_extension;
}

static int perform_xfer(const struct device *dev, uint8_t cmd)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	struct flash_mspi_nor_data *dev_data = dev->data;
	const struct mspi_dev_cfg *cfg = NULL;
	int rc;

	if (dev_data->cmd_info.cmd_extension != CMD_EXTENSION_NONE &&
	    in_octal_io(dev)) {
		dev_data->xfer.cmd_length = 2;
		dev_data->packet.cmd = get_extended_command(dev, cmd);
	} else {
		dev_data->xfer.cmd_length = 1;
		dev_data->packet.cmd = cmd;
	}

	/* Commands before chip is initialized manually apply an MSPI config
	 * which all flash chips support by JEDEC standard. Do not switch
	 * to device tree config yet.
	 * If multiple IO lines are used in all the transfer phases
	 * there's no need to switch the IO mode.
	 */
	if (dev_data->chip_initialized && !dev_config->multi_io_cmd) {
		if (cmd == dev_data->cmd_info.read_cmd) {
			cfg = dev_data->read_cfg;
		} else if (cmd == dev_data->cmd_info.pp_cmd) {
			cfg = dev_data->write_cfg;
		} else {
			/* For all other commands, use control command config */
			cfg = &dev_config->mspi_control_cfg;
		}
	}

	if (cfg && cfg != dev_data->last_applied_cfg) {
		rc = mspi_dev_config(dev_config->bus, &dev_config->mspi_id,
			MSPI_DEVICE_CONFIG_IO_MODE | MSPI_DEVICE_CONFIG_FREQUENCY, cfg);
		if (rc < 0) {
			LOG_ERR("%s: dev_config() failed: %d", __func__, rc);
			return rc;
		}
		dev_data->last_applied_cfg = cfg;
	}

	rc = mspi_transceive(dev_config->bus, &dev_config->mspi_id,
			     &dev_data->xfer);
	if (rc < 0) {
		LOG_ERR("%s: transceive() failed: %d", __func__, rc);
		return rc;
	}

	return 0;
}

static int cmd_rdsr(const struct device *dev, uint8_t op_code, uint8_t *sr)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	struct flash_mspi_nor_data *dev_data = dev->data;
	uint8_t sr_even[2] = {0};
	int rc;

	set_up_xfer(dev, MSPI_RX, dev_config->control_xfer_mode);
	if (in_octal_io(dev)) {
		dev_data->xfer.rx_dummy    = dev_data->cmd_info.rdsr_dummy;
		dev_data->xfer.addr_length = dev_data->cmd_info.rdsr_addr_4
					   ? 4 : 0;
		dev_data->packet.address = 0;
	}

	if (in_ddr(dev)) {
		dev_data->packet.num_bytes = sizeof(uint8_t) * 2;
	} else {
		dev_data->packet.num_bytes = sizeof(uint8_t);
	}

	dev_data->packet.data_buf = sr_even;
	rc = perform_xfer(dev, op_code);
	if (rc < 0) {
		LOG_ERR("%s 0x%02x failed: %d", __func__, op_code, rc);
		return rc;
	}

	*sr = sr_even[0];

	return 0;
}

static int wait_until_ready(const struct device *dev, k_timeout_t poll_period)
{
	int rc;
	uint8_t status_reg;

	while (true) {
		rc = cmd_rdsr(dev, SPI_NOR_CMD_RDSR, &status_reg);
		if (rc < 0) {
			LOG_ERR("%s - status xfer failed: %d", __func__, rc);
			return rc;
		}

		if (!(status_reg & SPI_NOR_WIP_BIT)) {
			break;
		}

		k_sleep(poll_period);
	}

	return 0;
}

static int cmd_wren(const struct device *dev)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	int rc;

	set_up_xfer(dev, MSPI_TX, dev_config->control_xfer_mode);
	rc = perform_xfer(dev, SPI_NOR_CMD_WREN);
	if (rc < 0) {
		LOG_ERR("%s failed: %d", __func__, rc);
		return rc;
	}

	return 0;
}

static int cmd_wrsr(const struct device *dev, uint8_t op_code,
		    uint8_t sr_cnt, uint8_t *sr)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	struct flash_mspi_nor_data *dev_data = dev->data;
	int rc;

	rc = cmd_wren(dev);
	if (rc < 0) {
		return rc;
	}

	set_up_xfer(dev, MSPI_TX, dev_config->control_xfer_mode);
	dev_data->packet.num_bytes = sr_cnt;
	dev_data->packet.data_buf  = sr;
	rc = perform_xfer(dev, op_code);
	if (rc < 0) {
		LOG_ERR("%s 0x%02x failed: %d", __func__, op_code, rc);
		return rc;
	}

	rc = wait_until_ready(dev, K_USEC(1));
	if (rc < 0) {
		return rc;
	}

	return 0;
}

static void release_power(const struct device *dev)
{
	if (ACTIVE_DWELL_MS != 0 &&
	    IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME_ASYNC)) {
		k_timeout_t delay = K_MSEC(ACTIVE_DWELL_MS);

		(void)pm_device_runtime_put_async(dev, delay);
	} else {
		(void)pm_device_runtime_put(dev);
	}
}

static int _acquire(const struct device *dev)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	struct flash_mspi_nor_data *dev_data = dev->data;
	int rc;

#if defined(CONFIG_MULTITHREADING)
	k_sem_take(&dev_data->acquired, K_FOREVER);
#endif

	rc = pm_device_runtime_get(dev_config->bus);
	if (rc < 0) {
		LOG_ERR_PM_DEVICE_RUNTIME_GET(dev_config->bus, rc);
	} else {
		enum mspi_dev_cfg_mask mask;

		if (dev_config->multiperipheral_bus) {
			mask = NON_XIP_DEV_CFG_MASK;
		} else {
			mask = MSPI_DEVICE_CONFIG_NONE;
		}

		/* This acquires the MSPI controller and reconfigures it
		 * if needed for the flash device.
		 */
		rc = mspi_dev_config(dev_config->bus, &dev_config->mspi_id,
				     mask, &dev_config->mspi_nor_cfg);
		if (rc < 0) {
			LOG_ERR("mspi_dev_config() failed: %d", rc);
		} else {
			if (dev_config->multiperipheral_bus) {
				dev_data->last_applied_cfg = &dev_config->mspi_nor_cfg;
			}

			return 0;
		}

		(void)pm_device_runtime_put(dev_config->bus);
	}

#if defined(CONFIG_MULTITHREADING)
	k_sem_give(&dev_data->acquired);
#endif

	return rc;
}

static int acquire(const struct device *dev)
{
	int rc;

	rc = pm_device_runtime_get(dev);
	if (rc < 0) {
		LOG_ERR_PM_DEVICE_RUNTIME_GET(dev, rc);
		return rc;
	}

	rc = _acquire(dev);
	if (rc < 0) {
		release_power(dev);
	}

	return rc;
}

static void _release(const struct device *dev)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;

	/* This releases the MSPI controller. */
	(void)mspi_get_channel_status(dev_config->bus, 0);

	(void)pm_device_runtime_put(dev_config->bus);

#if defined(CONFIG_MULTITHREADING)
	struct flash_mspi_nor_data *dev_data = dev->data;

	k_sem_give(&dev_data->acquired);
#endif
}

static void release(const struct device *dev)
{
	_release(dev);

	release_power(dev);
}

static inline uint32_t dev_flash_size(const struct device *dev)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;

#if defined(WITH_RUNTIME_SFDP)
	/* Use the value read from SFDP only if the flash size is not
	 * specified in dts.
	 */
	if (dev_config->flash_size == 0 && dev_config->uses_runtime_sfdp) {
		struct flash_mspi_nor_data *dev_data = dev->data;

		return dev_data->flash_size;
	}
#endif

	return dev_config->flash_size;
}

static inline uint16_t dev_page_size(const struct device *dev)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;

#if defined(WITH_RUNTIME_SFDP)
	if (dev_config->page_size == 0) {
		/* Use the value read from SFDP only if the page size is not
		 * specified in dts.
		 */
		if (dev_config->uses_runtime_sfdp) {
			struct flash_mspi_nor_data *dev_data = dev->data;

			return dev_data->page_size;
		} else {
			return SPI_NOR_PAGE_SIZE;
		}
	}
#endif

	return dev_config->page_size;
}

static inline uint32_t dev_erase_block_size(const struct device *dev)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;

	return dev_config->erase_block_size;
}

static inline
const struct jesd216_erase_type *dev_erase_types(const struct device *dev)
{
	struct flash_mspi_nor_data *dev_data = dev->data;

	return dev_data->erase_types;
}

static int validate_erase_block_size(const struct device *dev)
{
	const uint32_t erase_block_size = dev_erase_block_size(dev);
	const struct jesd216_erase_type *erase_types = dev_erase_types(dev);
	uint32_t min_erase_size = 0;

	for (int i = 0; i < JESD216_NUM_ERASE_TYPES; ++i) {
		const struct jesd216_erase_type *et = &erase_types[i];

		if ((et->exp != 0) &&
		    ((min_erase_size == 0) || (BIT(et->exp) < min_erase_size))) {
			min_erase_size = BIT(et->exp);
		}
	}

	if ((min_erase_size == 0) || (erase_block_size < min_erase_size) ||
	    ((erase_block_size % min_erase_size) != 0)) {
		LOG_ERR("%s: erase-block-size %u is incompatible with minimum "
			"supported erase size %u",
			dev->name, erase_block_size, min_erase_size);
		return -EINVAL;
	}

	return 0;
}

static uint8_t get_rx_dummy(const struct device *dev)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	struct flash_mspi_nor_data *dev_data = dev->data;

	/* If the number of RX dummy cycles is specified in dts, use that value. */
	if (dev_config->rx_dummy_specified) {
		return dev_config->mspi_nor_cfg.rx_dummy;
	}

	/* Since it's not yet possible to specify mode bits with MSPI API,
	 * treat mode bit cycles as just dummy.
	 */
	return dev_data->cmd_info.read_mode_bit_cycles +
	       dev_data->cmd_info.read_dummy_cycles;
}

static int api_read(const struct device *dev, off_t addr, void *dest,
		    size_t size)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	struct flash_mspi_nor_data *dev_data = dev->data;
	const uint32_t flash_size = dev_flash_size(dev);
	int rc;

	if (size == 0) {
		return 0;
	}

	if ((addr < 0) || ((addr + size) > flash_size)) {
		return -EINVAL;
	}

	rc = acquire(dev);
	if (rc < 0) {
		return rc;
	}

	while (size > 0) {
		uint32_t to_read;

		if (dev_config->packet_data_limit &&
		    dev_config->packet_data_limit < size) {
			to_read = dev_config->packet_data_limit;
		} else {
			to_read = size;
		}

		set_up_xfer_with_addr(dev, MSPI_RX, addr, dev_config->data_xfer_mode);
		dev_data->xfer.rx_dummy = get_rx_dummy(dev);
		dev_data->packet.data_buf  = dest;
		dev_data->packet.num_bytes = to_read;
		rc = perform_xfer(dev, dev_data->cmd_info.read_cmd);

		addr += to_read;
		dest  = (uint8_t *)dest + to_read;
		size -= to_read;
	}

	release(dev);

	if (rc < 0) {
		LOG_ERR("Read xfer failed: %d", rc);
		return rc;
	}

	return 0;
}

#if defined(CONFIG_MSPI_MEMMAP)
/* Page programs can be serviced through the memory mapped region when the
 * controller has memory mapping enabled for this chip and writes are permitted
 * there. This is optional, so a controller that cannot do it reports -ENOTSUP
 * and the driver keeps using the regular data transfer mode afterwards.
 */
static enum mspi_xfer_mode page_program_xfer_mode(const struct device *dev)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	struct flash_mspi_nor_data *dev_data = dev->data;

	if (dev_data->no_memmap_write || !dev_config->memmap_cfg.enable ||
	    dev_config->memmap_cfg.permission != MSPI_MEMMAP_READ_WRITE) {
		return dev_config->data_xfer_mode;
	}

	return MSPI_MEMMAP;
}
#endif /* CONFIG_MSPI_MEMMAP */

static int api_write(const struct device *dev, off_t addr, const void *src,
		     size_t size)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	struct flash_mspi_nor_data *dev_data = dev->data;
	const uint32_t flash_size = dev_flash_size(dev);
	const uint16_t page_size = dev_page_size(dev);
	int rc;

	if (size == 0) {
		return 0;
	}

	if ((addr < 0) || ((addr + size) > flash_size)) {
		return -EINVAL;
	}

	rc = acquire(dev);
	if (rc < 0) {
		return rc;
	}

	while (size > 0) {
		/* Split write into parts, each within one page only. */
		uint16_t page_offset = (uint16_t)(addr % page_size);
		uint16_t page_left = page_size - page_offset;
		uint16_t to_write = (uint16_t)MIN(size, page_left);
		enum mspi_xfer_mode xfer_mode = dev_config->data_xfer_mode;

#if defined(CONFIG_MSPI_MEMMAP)
		xfer_mode = page_program_xfer_mode(dev);
#endif

		if (cmd_wren(dev) < 0) {
			break;
		}

		set_up_xfer_with_addr(dev, MSPI_TX, addr, xfer_mode);
		dev_data->packet.data_buf  = (uint8_t *)src;
		dev_data->packet.num_bytes = to_write;
		rc = perform_xfer(dev, dev_data->cmd_info.pp_cmd);

#if defined(CONFIG_MSPI_MEMMAP)
		if ((rc == -ENOTSUP) && (xfer_mode == MSPI_MEMMAP)) {
			/* The controller rejected the request before driving the
			 * bus, so the write enable latch is still set and this page
			 * can be retried right away.
			 */
			dev_data->no_memmap_write = true;

			set_up_xfer_with_addr(dev, MSPI_TX, addr, dev_config->data_xfer_mode);
			dev_data->packet.data_buf = (uint8_t *)src;
			dev_data->packet.num_bytes = to_write;
			rc = perform_xfer(dev, dev_data->cmd_info.pp_cmd);
		}
#endif

		if (rc < 0) {
			LOG_ERR("Page program xfer failed: %d", rc);
			break;
		}

		addr += to_write;
		src   = (const uint8_t *)src + to_write;
		size -= to_write;

		rc = wait_until_ready(dev, K_MSEC(1));
		if (rc < 0) {
			break;
		}
	}

	release(dev);

	return rc;
}

static const struct jesd216_erase_type *find_best_erase_type(
	const struct device *dev, off_t addr, size_t size)
{
	const struct jesd216_erase_type *erase_types = dev_erase_types(dev);
	const struct jesd216_erase_type *best_et = NULL;

	for (int i = 0; i < JESD216_NUM_ERASE_TYPES; ++i) {
		const struct jesd216_erase_type *et = &erase_types[i];

		if ((et->exp != 0)
		    && SPI_NOR_IS_ALIGNED(addr, et->exp)
		    && (size >= BIT(et->exp))
		    && ((best_et == NULL) || (et->exp > best_et->exp))) {
			best_et = et;
		}
	}

	return best_et;
}

static int api_erase(const struct device *dev, off_t addr, size_t size)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	struct flash_mspi_nor_data *dev_data = dev->data;
	const uint32_t flash_size = dev_flash_size(dev);
	const uint32_t erase_block_size = dev_erase_block_size(dev);
	int rc = 0;

	if ((addr < 0) || ((addr + size) > flash_size)) {
		return -EINVAL;
	}

	if ((addr % erase_block_size) != 0) {
		return -EINVAL;
	}

	if ((size % erase_block_size) != 0) {
		return -EINVAL;
	}

	rc = acquire(dev);
	if (rc < 0) {
		return rc;
	}

	while (size > 0) {
		if (cmd_wren(dev) < 0) {
			break;
		}

		if (size == flash_size) {
			/* Chip erase. */
			set_up_xfer(dev, MSPI_TX, dev_config->control_xfer_mode);
			rc = perform_xfer(dev, SPI_NOR_CMD_CE);

			size -= flash_size;
		} else {
			const struct jesd216_erase_type *best_et =
				find_best_erase_type(dev, addr, size);

			if (best_et != NULL) {
				set_up_xfer_with_addr(dev, MSPI_TX, addr,
						      dev_config->control_xfer_mode);
				rc = perform_xfer(dev, best_et->cmd);

				addr += BIT(best_et->exp);
				size -= BIT(best_et->exp);
			} else {
				LOG_ERR("Can't erase %zu at 0x%lx",
					size, (long)addr);
				rc = -EINVAL;
				break;
			}
		}
		if (rc < 0) {
			LOG_ERR("Erase command 0x%02x xfer failed: %d",
				dev_data->packet.cmd, rc);
			break;
		}

		rc = wait_until_ready(dev, K_MSEC(1));
		if (rc < 0) {
			break;
		}
	}

	release(dev);

	return rc;
}

static int api_get_size(const struct device *dev, uint64_t *size)
{
	*size = dev_flash_size(dev);
	return 0;
}

static const
struct flash_parameters *api_get_parameters(const struct device *dev)
{
	ARG_UNUSED(dev);

	static const struct flash_parameters parameters = {
		.write_block_size = 1,
		.erase_value = 0xff,
	};

	return &parameters;
}

static int sfdp_read(const struct device *dev, off_t addr, void *dest,
		     size_t size)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	struct flash_mspi_nor_data *dev_data = dev->data;
	int rc;

	set_up_xfer(dev, MSPI_RX, dev_config->data_xfer_mode);
	if (in_octal_io(dev)) {
		dev_data->xfer.rx_dummy    = dev_data->cmd_info.sfdp_dummy_20
					   ? 20 : 8;
		dev_data->xfer.addr_length = dev_data->cmd_info.sfdp_addr_4
					   ? 4 : 3;
	} else {
		dev_data->xfer.rx_dummy    = 8;
		dev_data->xfer.addr_length = 3;
	}
	dev_data->packet.address   = addr;
	dev_data->packet.data_buf  = dest;
	dev_data->packet.num_bytes = size;
	rc = perform_xfer(dev, JESD216_CMD_READ_SFDP);
	if (rc < 0) {
		LOG_ERR("Read SFDP xfer failed: %d", rc);
	}

	return rc;
}

static int read_jedec_id(const struct device *dev, uint8_t *id)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	struct flash_mspi_nor_data *dev_data = dev->data;
	uint8_t id_even[JESD216_READ_ID_LEN + 1] = {0};
	int rc;

#ifdef CONFIG_FLASH_MSPI_NOR_QUIRK_DDR_JEDEC_ID
	if (in_ddr(dev) && (dev_config->quirks != NULL) &&
	    (dev_config->quirks->read_jedec_id_ddr != NULL)) {
		return dev_config->quirks->read_jedec_id_ddr(dev, id);
	}
#endif

	set_up_xfer(dev, MSPI_RX, dev_config->control_xfer_mode);
	if (in_octal_io(dev)) {
		dev_data->xfer.rx_dummy    = dev_data->cmd_info.rdid_dummy;
		dev_data->xfer.addr_length = dev_data->cmd_info.rdid_addr_4
					   ? 4 : 0;
		dev_data->packet.address = 0;
	}

	if (in_ddr(dev)) {
		dev_data->packet.num_bytes = JESD216_READ_ID_LEN + 1;
	} else {
		dev_data->packet.num_bytes = JESD216_READ_ID_LEN;
	}

	dev_data->packet.data_buf = id_even;
	rc = perform_xfer(dev, SPI_NOR_CMD_RDID);
	if (rc < 0) {
		LOG_ERR("Read JEDEC ID failed: %d", rc);
	}

	memcpy(id, id_even, JESD216_READ_ID_LEN);

	return rc;
}

static int verify_jedec_id(const struct device *dev)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	uint8_t id[JESD216_READ_ID_LEN] = {0};
	int rc;

	if (!dev_config->jedec_id_specified) {
		return 0;
	}

	rc = read_jedec_id(dev, id);
	if (rc < 0) {
		LOG_ERR("Failed to read JEDEC ID: %d", rc);
		return rc;
	}

	if (memcmp(id, dev_config->jedec_id, sizeof(id)) != 0) {
		LOG_ERR("JEDEC ID mismatch, read: %02x %02x %02x, "
			"expected: %02x %02x %02x",
			id[0], id[1], id[2],
			dev_config->jedec_id[0],
			dev_config->jedec_id[1],
			dev_config->jedec_id[2]);
		return -ENODEV;
	}

	return 0;
}

#if defined(CONFIG_FLASH_PAGE_LAYOUT)
static void api_page_layout(const struct device *dev,
			     const struct flash_pages_layout **layout,
			     size_t *layout_size)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;

	*layout_size = 1;

#if defined(WITH_RUNTIME_SFDP)
	if (dev_config->uses_runtime_sfdp) {
		struct flash_mspi_nor_data *dev_data = dev->data;

		*layout = &dev_data->layout;
		return;
	}
#endif

	*layout = &dev_config->layout;
}
#endif /* CONFIG_FLASH_PAGE_LAYOUT */

#if defined(CONFIG_FLASH_JESD216_API)
static int api_sfdp_read(const struct device *dev, off_t addr, void *dest,
			 size_t size)
{
	int rc;

	if (size == 0) {
		return 0;
	}

	rc = acquire(dev);
	if (rc < 0) {
		return rc;
	}

	rc = sfdp_read(dev, addr, dest, size);

	release(dev);

	return rc;
}

static int api_read_jedec_id(const struct device *dev, uint8_t *id)
{
	int rc = acquire(dev);
	if (rc < 0) {
		return rc;
	}

	rc = read_jedec_id(dev, id);

	release(dev);

	return rc;
}
#endif /* CONFIG_FLASH_JESD216_API */

#if defined(CONFIG_FLASH_EX_OP_ENABLED)
static int api_ex_op(const struct device *dev, uint16_t code,
		     const uintptr_t in, void *out)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	int rc;

	if ((dev_config->quirks == NULL) ||
	    (dev_config->quirks->ex_op == NULL)) {
		return -ENOTSUP;
	}

	rc = acquire(dev);
	if (rc < 0) {
		return rc;
	}

	rc = dev_config->quirks->ex_op(dev, code, in, out);
	release(dev);

	return rc;
}
#endif /* CONFIG_FLASH_EX_OP_ENABLED */

#if defined(WITH_DPD)
static int enter_dpd(const struct device *const dev)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	struct flash_mspi_nor_data *dev_data = dev->data;
	int rc = 0;

	if (dev_config->has_dpd) {
		set_up_xfer(dev, MSPI_TX, dev_config->control_xfer_mode);
		rc = perform_xfer(dev, SPI_NOR_CMD_DPD);

		if (rc >= 0) {
			dev_data->enter_dpd_cycle = k_cycle_get_32();
		}
	}

	return rc;
}

static int exit_dpd(const struct device *const dev)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	struct flash_mspi_nor_data *dev_data = dev->data;
	int rc = 0;

	if (dev_config->has_dpd) {
		/* When releasing the flash chip from DPD mode, make sure that
		 * enough time has passed since the DPD command was issued,
		 * otherwise the request might get ignored by the chip.
		 * This minimal interval is the sum of the time the flash
		 * chip needs to enter DPD mode after receiving the DPD
		 * command (t-enter-dpd in dts) and the time the chip needs
		 * to be in DPD mode before it can handle a request to exit
		 * the mode (item 0 in dpd-wakeup-sequence).
		 */
		uint32_t min_interval_us = dev_config->t_enter_dpd_us
					 + dev_config->t_dpdd_us;
		uint32_t since_enter_cyc = k_cycle_get_32()
					 - dev_data->enter_dpd_cycle;
		uint32_t since_enter_us = k_cyc_to_us_floor32(since_enter_cyc);

		if (since_enter_us < min_interval_us) {
			k_busy_wait(min_interval_us - since_enter_us);
		}

		/* It is not possible to request the MSPI controller to just
		 * do a pulse on the CS line, thus even if dpd-wakeup-sequence
		 * is defined, we just send the RDPD command - this will cause
		 * the CS line to be asserted and the pulse should always be
		 * longer than the required tCDRP from dpd-wakeup-sequence as
		 * that time is usually less than two SCK cycles.
		 */
		set_up_xfer(dev, MSPI_TX, dev_config->control_xfer_mode);
		rc = perform_xfer(dev, SPI_NOR_CMD_RDPD);

		if (rc >= 0) {
			k_busy_wait(dev_config->t_exit_dpd_us);
		}
	}

	return rc;
}
#endif /* WITH_DPD */

static int dev_pm_action_cb(const struct device *dev,
			    enum pm_device_action action)
{
	int rc = 0;

	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
#if defined(WITH_DPD)
		_acquire(dev);
		rc = enter_dpd(dev);
		_release(dev);
#endif
		break;

	case PM_DEVICE_ACTION_RESUME:
#if defined(WITH_DPD)
		_acquire(dev);
		rc = exit_dpd(dev);
		_release(dev);
#endif
		break;

	default:
		return -ENOTSUP;
	}

	return rc;
}

static int quad_enable_set(const struct device *dev, bool enable)
{
	struct flash_mspi_nor_data *dev_data = dev->data;
	uint8_t op_code;
	uint8_t qe_bit;
	uint8_t status_reg;
	uint8_t payload_len;
	uint8_t payload[2];
	int rc;

	switch (dev_data->switch_info.quad_enable_req) {
	case JESD216_DW15_QER_VAL_S1B6:
		op_code = SPI_NOR_CMD_RDSR;
		qe_bit = BIT(6);
		break;
	case JESD216_DW15_QER_VAL_S2B7:
		/* Use special Read status register 2 instruction. */
		op_code = 0x3F;
		qe_bit = BIT(7);
		break;
	case JESD216_DW15_QER_VAL_S2B1v1:
	case JESD216_DW15_QER_VAL_S2B1v4:
	case JESD216_DW15_QER_VAL_S2B1v5:
	case JESD216_DW15_QER_VAL_S2B1v6:
		op_code = SPI_NOR_CMD_RDSR2;
		qe_bit = BIT(1);
		break;
	default:
		LOG_ERR("Unknown Quad Enable Requirement: %u",
			dev_data->switch_info.quad_enable_req);
		return -ENOTSUP;
	}

	rc = cmd_rdsr(dev, op_code, &status_reg);
	if (rc < 0) {
		return rc;
	}

	if (((status_reg & qe_bit) != 0) == enable) {
		/* Nothing to do, the QE bit is already set properly. */
		return 0;
	}

	status_reg ^= qe_bit;

	switch (dev_data->switch_info.quad_enable_req) {
	default:
	case JESD216_DW15_QER_VAL_S1B6:
		payload_len = 1;
		op_code = SPI_NOR_CMD_WRSR;
		break;
	case JESD216_DW15_QER_VAL_S2B7:
		payload_len = 1;
		/* Use special Write status register 2 instruction. */
		op_code = 0x3E;
		break;
	case JESD216_DW15_QER_VAL_S2B1v1:
	case JESD216_DW15_QER_VAL_S2B1v4:
	case JESD216_DW15_QER_VAL_S2B1v5:
		payload_len = 2;
		op_code = SPI_NOR_CMD_WRSR;
		break;
	case JESD216_DW15_QER_VAL_S2B1v6:
		payload_len = 1;
		op_code = SPI_NOR_CMD_WRSR2;
		break;
	}

	if (payload_len == 1) {
		payload[0] = status_reg;
	} else {
		payload[1] = status_reg;

		/* When the Write Status command is to be sent with two data
		 * bytes (this is the case for S2B1v1, S2B1v4, and S2B1v5 QER
		 * values), the first status register needs to be read and
		 * sent as the first byte, so that its value is not modified.
		 */
		rc = cmd_rdsr(dev, SPI_NOR_CMD_RDSR, &payload[0]);
		if (rc < 0) {
			return rc;
		}
	}

	rc = cmd_wrsr(dev, op_code, payload_len, payload);
	if (rc < 0) {
		return rc;
	}

	return 0;
}

static int octal_enable_set(const struct device *dev, bool enable)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	struct flash_mspi_nor_data *dev_data = dev->data;
	uint8_t op_code;
	uint8_t oe_bit;
	uint8_t status_reg;
	int rc;

	if (dev_data->switch_info.octal_enable_req != OCTAL_ENABLE_REQ_S2B3) {
		LOG_ERR("Unknown Octal Enable Requirement: %u",
			dev_data->switch_info.octal_enable_req);
		return -ENOTSUP;
	}

	oe_bit = BIT(3);

	/* Use special Read status register 2 instruction 0x65 with one address
	 * byte 0x02 and one dummy byte.
	 */
	op_code = 0x65;
	set_up_xfer(dev, MSPI_RX, dev_config->control_xfer_mode);
	dev_data->xfer.rx_dummy    = 8;
	dev_data->xfer.addr_length = 1;
	dev_data->packet.address   = 0x02;
	dev_data->packet.num_bytes = sizeof(uint8_t);
	dev_data->packet.data_buf  = &status_reg;
	rc = perform_xfer(dev, op_code);
	if (rc < 0) {
		LOG_ERR("cmd_rdsr 0x%02x failed: %d", op_code, rc);
		return rc;
	}

	if (((status_reg & oe_bit) != 0) == enable) {
		/* Nothing to do, the OE bit is already set properly. */
		return 0;
	}

	status_reg ^= oe_bit;

	/* Use special Write status register 2 instruction to clear the bit. */
	op_code = (status_reg & oe_bit) ? SPI_NOR_CMD_WRSR2 : 0x3E;
	rc = cmd_wrsr(dev, op_code, 1, &status_reg);
	if (rc < 0) {
		return rc;
	}

	return 0;
}

static int enter_4byte_addressing_mode(const struct device *dev)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	struct flash_mspi_nor_data *dev_data = dev->data;
	int rc;

	if (dev_data->switch_info.enter_4byte_addr == ENTER_4BYTE_ADDR_06_B7) {
		rc = cmd_wren(dev);
		if (rc < 0) {
			return rc;
		}
	}

	set_up_xfer(dev, MSPI_TX, dev_config->control_xfer_mode);
	rc = perform_xfer(dev, 0xB7);
	if (rc < 0) {
		LOG_ERR("Command 0xB7 failed: %d", rc);
		return rc;
	}

	return 0;
}

static int switch_to_target_io_mode(const struct device *dev)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	struct flash_mspi_nor_data *dev_data = dev->data;
	int rc = 0;

	if (dev_data->switch_info.quad_enable_req != JESD216_DW15_QER_VAL_NONE) {
		bool quad_needed = is_quad_enable_needed(dev_data->read_cfg) ||
				   is_quad_enable_needed(dev_data->write_cfg);

		rc = quad_enable_set(dev, quad_needed);
		if (rc < 0) {
			LOG_ERR("Failed to modify Quad Enable bit: %d", rc);
			return rc;
		}
	}

	if (dev_data->switch_info.octal_enable_req != OCTAL_ENABLE_REQ_NONE) {
		bool octal_needed = is_octal_enable_needed(dev_data->read_cfg) ||
				    is_octal_enable_needed(dev_data->write_cfg);

		rc = octal_enable_set(dev, octal_needed);
		if (rc < 0) {
			LOG_ERR("Failed to modify Octal Enable bit: %d", rc);
			return rc;
		}
	}

	if (dev_data->switch_info.enter_4byte_addr != ENTER_4BYTE_ADDR_NONE) {
		rc = enter_4byte_addressing_mode(dev);
		if (rc < 0) {
			LOG_ERR("Failed to enter 4-byte addressing mode: %d", rc);
			return rc;
		}
	}

	if (dev_config->quirks != NULL &&
	    dev_config->quirks->post_switch_mode != NULL) {
		rc = dev_config->quirks->post_switch_mode(dev);
		if (rc < 0) {
			return rc;
		}
	}

	rc = mspi_dev_config(dev_config->bus, &dev_config->mspi_id,
			       NON_XIP_DEV_CFG_MASK,
			       &dev_config->mspi_nor_cfg);
	if (rc < 0) {
		return rc;
	}
	dev_data->last_applied_cfg = &dev_config->mspi_nor_cfg;

	return 0;
}

#if defined(WITH_RUNTIME_SFDP)
#define BFP_DW_MAX 23
static void sfdp_process_bfp(const struct device *dev,
			     const struct jesd216_param_header *php,
			     uint32_t param_data[])
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	struct flash_mspi_nor_data *dev_data = dev->data;
	enum mspi_data_rate data_rate = dev_config->mspi_control_cfg.data_rate;
	const struct jesd216_bfp *bfp = (const struct jesd216_bfp *)param_data;
	struct jesd216_erase_type *et = dev_data->erase_types;
	uint16_t read_cmd_bf = 0;

	/* Make sure that all DWORDs that are processed by this function
	 * but were not read from the flash chip have the value of 0.
	 */
	if (php->len_dw < BFP_DW_MAX) {
		memset(&param_data[php->len_dw], 0,
			(BFP_DW_MAX - php->len_dw) * sizeof(uint32_t));
	}

	dev_data->flash_size = jesd216_bfp_density(bfp) / 8;
	dev_data->page_size = jesd216_bfp_page_size(php, bfp);

	if (jesd216_bfp_addrbytes(bfp) == JESD216_SFDP_BFP_DW1_ADDRBYTES_VAL_4B) {
		dev_data->cmd_info.uses_4byte_addr = true;
	}

	dev_data->switch_info.quad_enable_req =
		FIELD_GET(GENMASK(22, 20), bfp->dw10[5]);

	dev_data->switch_info.octal_enable_req =
		FIELD_GET(GENMASK(22, 20), bfp->dw10[9]);

	if (dev_data->cmd_info.uses_4byte_addr) {
		uint8_t opts = FIELD_GET(GENMASK(31, 24), bfp->dw10[6]);

		if (opts & (BFP_DW16_4B_ADDR_PER_CMD | BFP_DW16_4B_ADDR_ALWAYS)) {
			dev_data->switch_info.enter_4byte_addr =
				ENTER_4BYTE_ADDR_NONE;
		} else if (opts & BFP_DW16_4B_ADDR_ENTER_B7) {
			dev_data->switch_info.enter_4byte_addr =
				ENTER_4BYTE_ADDR_B7;
		} else if (opts & BFP_DW16_4B_ADDR_ENTER_06_B7) {
			dev_data->switch_info.enter_4byte_addr =
				ENTER_4BYTE_ADDR_06_B7;
		}
	}

	/* If 4-byte addressing mode is to be used, the erase types array
	 * items as well as the read and page program instruction codes will
	 * be modified accordingly in sfdp_process_4b_addr_instr().
	 */

	et[0].cmd = FIELD_GET(GENMASK(15, 8),  bfp->dw8);
	et[0].exp = FIELD_GET(GENMASK(7, 0),   bfp->dw8);
	et[1].cmd = FIELD_GET(GENMASK(31, 24), bfp->dw8);
	et[1].exp = FIELD_GET(GENMASK(23, 16), bfp->dw8);
	et[2].cmd = FIELD_GET(GENMASK(15, 8),  bfp->dw9);
	et[2].exp = FIELD_GET(GENMASK(7, 0),   bfp->dw9);
	et[3].cmd = FIELD_GET(GENMASK(31, 24), bfp->dw9);
	et[3].exp = FIELD_GET(GENMASK(23, 16), bfp->dw9);

	switch (dev_config->read_io_mode) {
	case MSPI_IO_MODE_OCTAL_1_8_8:
		/* 1S-8S-8S */
		if (data_rate == MSPI_DATA_RATE_SINGLE) {
			read_cmd_bf = bfp->dw10[7] & 0xFFFF;
		}
		break;
	case MSPI_IO_MODE_OCTAL_1_1_8:
		/* 1S-1S-8S */
		if (data_rate == MSPI_DATA_RATE_SINGLE) {
			read_cmd_bf = bfp->dw10[7] >> 16;
		}
		break;
	case MSPI_IO_MODE_QUAD:
		/* 4S-4D-4D */
		if (data_rate == MSPI_DATA_RATE_S_D_D) {
			read_cmd_bf = bfp->dw10[13] >> 16;
		}
		/* 4S-4S-4S */
		if (data_rate == MSPI_DATA_RATE_SINGLE) {
			read_cmd_bf = bfp->dw7 >> 16;
		}
		break;
	case MSPI_IO_MODE_QUAD_1_4_4:
		/* 1S-4D-4D */
		if (data_rate == MSPI_DATA_RATE_S_D_D) {
			read_cmd_bf = bfp->dw10[13] & 0xFFFF;
		}
		/* 1S-4S-4S */
		if (data_rate == MSPI_DATA_RATE_SINGLE) {
			read_cmd_bf = bfp->dw3 & 0xFFFF;
		}
		break;
	case MSPI_IO_MODE_QUAD_1_1_4:
		/* 1S-1S-4S */
		if (data_rate == MSPI_DATA_RATE_SINGLE) {
			read_cmd_bf = bfp->dw3 >> 16;
		}
		break;
	case MSPI_IO_MODE_DUAL:
		/* 2S-2S-2S */
		if (data_rate == MSPI_DATA_RATE_SINGLE) {
			read_cmd_bf = bfp->dw6 >> 16;
		}
		break;
	case MSPI_IO_MODE_DUAL_1_2_2:
		/* 1S-2D-2D */
		if (data_rate == MSPI_DATA_RATE_S_D_D) {
			read_cmd_bf = bfp->dw10[12] >> 16;
		}
		/* 1S-2S-2S */
		if (data_rate == MSPI_DATA_RATE_SINGLE) {
			read_cmd_bf = bfp->dw4 >> 16;
		}
		break;
	case MSPI_IO_MODE_DUAL_1_1_2:
		/* 1S-1S-2S */
		if (data_rate == MSPI_DATA_RATE_SINGLE) {
			read_cmd_bf = bfp->dw4 & 0xFFFF;
		}
		break;
	case MSPI_IO_MODE_SINGLE:
		/* 1S-1D-1D */
		if (data_rate == MSPI_DATA_RATE_S_D_D) {
			read_cmd_bf = bfp->dw10[12] & 0xFFFF;
		}
		/* 1S-1S-1S */
		if (data_rate == MSPI_DATA_RATE_SINGLE) {
			/* Form a bit field for the standard fast read command
			 * (with 0 mode bit and 8 dummy cycles).
			 */
			read_cmd_bf = (SPI_NOR_CMD_READ_FAST << 8)
				    | (0 << 5)
				    | 8;
		}
		break;
	default:
	}

	if (read_cmd_bf != 0) {
		dev_data->cmd_info.read_cmd =
			FIELD_GET(GENMASK(15, 8), read_cmd_bf);
		dev_data->cmd_info.read_mode_bit_cycles =
			FIELD_GET(GENMASK(7, 5), read_cmd_bf);
		dev_data->cmd_info.read_dummy_cycles =
			FIELD_GET(GENMASK(4, 0), read_cmd_bf);
	}

	switch (dev_config->write_io_mode) {
	case MSPI_IO_MODE_OCTAL_1_8_8:
		if (data_rate == MSPI_DATA_RATE_SINGLE) {
			dev_data->cmd_info.pp_cmd = SPI_NOR_CMD_PP_1_8_8;
		}
		break;
	case MSPI_IO_MODE_OCTAL_1_1_8:
		if (data_rate == MSPI_DATA_RATE_SINGLE) {
			dev_data->cmd_info.pp_cmd = SPI_NOR_CMD_PP_1_1_8;
		}
		break;
	case MSPI_IO_MODE_QUAD_1_4_4:
		if (data_rate == MSPI_DATA_RATE_SINGLE) {
			dev_data->cmd_info.pp_cmd = SPI_NOR_CMD_PP_1_4_4;
		}
		break;
	case MSPI_IO_MODE_QUAD_1_1_4:
		if (data_rate == MSPI_DATA_RATE_SINGLE) {
			dev_data->cmd_info.pp_cmd = SPI_NOR_CMD_PP_1_1_4;
		}
		break;
	case MSPI_IO_MODE_SINGLE:
		if (data_rate == MSPI_DATA_RATE_SINGLE) {
			dev_data->cmd_info.pp_cmd = SPI_NOR_CMD_PP;
		}
		break;
	default:
	}

	if (dev_config->read_io_mode  != MSPI_IO_MODE_OCTAL &&
	    dev_config->write_io_mode != MSPI_IO_MODE_OCTAL) {
		dev_data->cmd_info.cmd_extension = CMD_EXTENSION_NONE;
	} else if (FIELD_GET(GENMASK(30, 29), bfp->dw10[8]) ==
		   BFP_DW18_CMD_EXT_INV) {
		dev_data->cmd_info.cmd_extension = CMD_EXTENSION_INVERSE;
	} else {
		dev_data->cmd_info.cmd_extension = CMD_EXTENSION_SAME;
	}
}

static void sfdp_process_4b_addr_instr(const struct device *dev,
				       uint32_t param_data[2])
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	struct flash_mspi_nor_data *dev_data = dev->data;
	enum mspi_data_rate data_rate = dev_config->mspi_control_cfg.data_rate;
	uint32_t dw1 = param_data[0],
		 dw2 = param_data[1];
	struct jesd216_erase_type *et = dev_data->erase_types;
	uint8_t read_cmd = 0;
	uint8_t pp_cmd = 0;

	/* If a given erase type is supported in 4-byte addressing mode,
	 * get its instruction code, otherwise, clear its exponent to mark
	 * that it is not available.
	 */
	if (dw1 & JESD216_SFDP_4B_ADDR_DW1_ERASE_TYPE_1_SUP) {
		et[0].cmd = FIELD_GET(GENMASK(7, 0), dw2);
	} else {
		et[0].exp = 0;
	}
	if (dw1 & JESD216_SFDP_4B_ADDR_DW1_ERASE_TYPE_2_SUP) {
		et[1].cmd = FIELD_GET(GENMASK(15, 8), dw2);
	} else {
		et[1].exp = 0;
	}
	if (dw1 &  JESD216_SFDP_4B_ADDR_DW1_ERASE_TYPE_3_SUP) {
		et[2].cmd = FIELD_GET(GENMASK(23, 16), dw2);
	} else {
		et[2].exp = 0;
	}
	if (dw1 &  JESD216_SFDP_4B_ADDR_DW1_ERASE_TYPE_4_SUP) {
		et[3].cmd = FIELD_GET(GENMASK(31, 24), dw2);
	} else {
		et[3].exp = 0;
	}

	switch (dev_config->read_io_mode) {
	case MSPI_IO_MODE_OCTAL:
		/* 8D-8D-8D */
		if (data_rate == MSPI_DATA_RATE_DUAL) {
			read_cmd = 0xEE;
		}
		/* 8S-8S-8S */
		if (data_rate == MSPI_DATA_RATE_SINGLE) {
			read_cmd = 0xEC;
		}
		break;
	case MSPI_IO_MODE_OCTAL_1_8_8:
		/* 1S-8D-8D */
		if (data_rate == MSPI_DATA_RATE_S_D_D &&
		    (dw1 & JESD216_SFDP_4B_ADDR_DW1_1S_8D_8D_DTR_READ_FD_SUP)) {
			read_cmd = 0xFD;
		}
		/* 1S-8S-8S */
		if (data_rate == MSPI_DATA_RATE_SINGLE &&
		    (dw1 & JESD216_SFDP_4B_ADDR_DW1_1S_8S_8S_FAST_READ_CC_SUP)) {
			read_cmd = 0xCC;
		}
		break;
	case MSPI_IO_MODE_OCTAL_1_1_8:
		/* 1S-1S-8S */
		if (data_rate == MSPI_DATA_RATE_SINGLE &&
		    (dw1 & JESD216_SFDP_4B_ADDR_DW1_1S_1S_8S_FAST_READ_7C_SUP)) {
			read_cmd = 0x7C;
		}
		break;
	case MSPI_IO_MODE_QUAD_1_4_4:
		/* 1S-4D-4D */
		if (data_rate == MSPI_DATA_RATE_S_D_D &&
		    (dw1 & JESD216_SFDP_4B_ADDR_DW1_1S_4D_4D_DTR_READ_EE_SUP)) {
			read_cmd = 0xEE;
		}
		/* 1S-4S-4S */
		if (data_rate == MSPI_DATA_RATE_SINGLE &&
		    (dw1 & JESD216_SFDP_4B_ADDR_DW1_1S_4S_4_FAST_READ_EC_SUP)) {
			read_cmd = 0xEC;
		}
		break;
	case MSPI_IO_MODE_DUAL_1_2_2:
		/* 1S-2D-2D */
		if (data_rate == MSPI_DATA_RATE_S_D_D &&
		    (dw1 & JESD216_SFDP_4B_ADDR_DW1_1S_2D_2D_DTR_READ_BE_SUP)) {
			read_cmd = 0xBE;
		}
		/* 1S-2S-2S */
		if (data_rate == MSPI_DATA_RATE_SINGLE &&
		    (dw1 & JESD216_SFDP_4B_ADDR_DW1_1S_2S_2S_FAST_READ_BC_SUP)) {
			read_cmd = 0xBC;
		}
		break;
	case MSPI_IO_MODE_SINGLE:
		/* 1S-1D-1D */
		if (data_rate == MSPI_DATA_RATE_S_D_D &&
		    (dw1 & JESD216_SFDP_4B_ADDR_DW1_1S_1D_1D_DTR_READ_0E_SUP)) {
			read_cmd = 0x0E;
		}
		/* 1S-1S-1S */
		if (data_rate == MSPI_DATA_RATE_SINGLE &&
		    (dw1 & JESD216_SFDP_4B_ADDR_DW1_1S_1S_1S_FAST_READ_0C_SUP)) {
			read_cmd = 0x0C;
		}
		break;
	default:
	}

	switch (dev_config->write_io_mode) {
	case MSPI_IO_MODE_OCTAL_1_8_8:
		/* 1S-8S-8S */
		if (data_rate == MSPI_DATA_RATE_SINGLE &&
		    (dw1 & JESD216_SFDP_4B_ADDR_DW1_1S_8S_8S_PP_8E_SUP)) {
			pp_cmd = 0x8E;
		}
		break;
	case MSPI_IO_MODE_OCTAL_1_1_8:
		/* 1S-1S-8S */
		if (data_rate == MSPI_DATA_RATE_SINGLE &&
		    (dw1 & JESD216_SFDP_4B_ADDR_DW1_1S_1S_8S_PP_84_SUP)) {
			pp_cmd = 0x84;
		}
		break;
	case MSPI_IO_MODE_QUAD_1_4_4:
		/* 1S-4S-4S */
		if (data_rate == MSPI_DATA_RATE_SINGLE &&
		    (dw1 & JESD216_SFDP_4B_ADDR_DW1_1S_4S_4S_PP_3E_SUP)) {
			pp_cmd = 0x3E;
		}
		break;
	case MSPI_IO_MODE_QUAD_1_1_4:
		/* 1S-1S-4S */
		if (data_rate == MSPI_DATA_RATE_SINGLE &&
		    (dw1 & JESD216_SFDP_4B_ADDR_DW1_1S_1S_4S_PP_34_SUP)) {
			pp_cmd = 0x34;
		}
		break;
	case MSPI_IO_MODE_SINGLE:
		/* 1S-1S-1S */
		if (data_rate == MSPI_DATA_RATE_SINGLE &&
		    (dw1 & JESD216_SFDP_4B_ADDR_DW1_1S_1S_1S_PP_12_SUP)) {
			pp_cmd = 0x12;
		}
		break;
	default:
	}

	if (read_cmd != 0) {
		dev_data->cmd_info.read_cmd = read_cmd;
	}

	if (pp_cmd != 0) {
		dev_data->cmd_info.pp_cmd = pp_cmd;
	}
}

static void sfdp_process_xspi_prof_1v0(const struct device *dev,
				       const struct jesd216_param_header *php,
				       uint32_t param_data[])
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	struct flash_mspi_nor_data *dev_data = dev->data;
	uint32_t dw1 = param_data[0];

	if (dev_config->read_io_mode != MSPI_IO_MODE_OCTAL) {
		return;
	}

	dev_data->cmd_info.sfdp_addr_4   = (dw1 & BIT(31)) == 0;
	dev_data->cmd_info.sfdp_dummy_20 = (dw1 & BIT(30)) != 0;
	dev_data->cmd_info.rdsr_addr_4   = (dw1 & BIT(29)) != 0;
	dev_data->cmd_info.rdsr_dummy    = (dw1 & BIT(28)) ? 8 : 4;
	dev_data->cmd_info.rdid_addr_4   = dev_data->cmd_info.rdsr_addr_4;
	dev_data->cmd_info.rdid_dummy    = dev_data->cmd_info.rdid_dummy;
}

static int sfdp_process(const struct device *dev)
{
	struct flash_mspi_nor_data *dev_data = dev->data;
	struct jesd216_sfdp_header sfdp_header;
	uint32_t par_data_4b_addr_instr[2] = {0};
	uint32_t magic;
	int rc;

	rc = sfdp_read(dev, 0, &sfdp_header, sizeof(sfdp_header));
	if (rc != 0) {
		LOG_ERR("Failed to read SFDP header: %d", rc);
		return rc;
	}

	magic = jesd216_sfdp_magic(&sfdp_header);
	if (magic != JESD216_SFDP_MAGIC) {
		LOG_ERR("SFDP magic %08x invalid", magic);
		return -EINVAL;
	}

	LOG_DBG("%s: SFDP v %u.%u AP %x with %u PH", dev->name,
		sfdp_header.rev_major, sfdp_header.rev_minor,
		sfdp_header.access, 1 + sfdp_header.nph);

	for (uint32_t i = 0; i <= sfdp_header.nph; ++i) {
		void (*process_func)(const struct device *dev,
				     const struct jesd216_param_header *php,
				     uint32_t param_data[]) = NULL;
		struct jesd216_param_header par_head;
		uint32_t head_addr;
		uint32_t data_addr;
		uint32_t par_data[BFP_DW_MAX];
		uint32_t *read_buf;
		uint32_t read_len;
		uint16_t id;

		head_addr = sizeof(sfdp_header) + i * sizeof(par_head);
		rc = sfdp_read(dev, head_addr, &par_head, sizeof(par_head));
		if (rc != 0) {
			LOG_ERR("Failed to read parameter #%u header: %d",
				i, rc);
			return rc;
		}

		id = jesd216_param_id(&par_head);
		data_addr = jesd216_param_addr(&par_head);

		LOG_DBG("PH%u: %04x rev %u.%u: %u DW @ 0x%x",
			i, id, par_head.rev_major, par_head.rev_minor,
			par_head.len_dw, data_addr);

		read_buf = par_data;
		read_len = MIN(sizeof(uint32_t) * par_head.len_dw,
			       sizeof(par_data));

		switch (id) {
		case JESD216_SFDP_PARAM_ID_BFP:
			process_func = sfdp_process_bfp;
			break;
		/* The 4-Byte Address Instruction Parameter must be processed
		 * after the Basic Flash Parameter, because it needs to alter
		 * the erase types array that is populated by the latter.
		 * That's why this parameter is processed after the loop.
		 */
		case JESD216_SFDP_PARAM_ID_4B_ADDR_INSTR:
			read_buf = par_data_4b_addr_instr;
			read_len = MIN(sizeof(uint32_t) * par_head.len_dw,
				       sizeof(par_data_4b_addr_instr));
			break;
		case JESD216_SFDP_PARAM_ID_XSPI_PROFILE_1V0:
			process_func = sfdp_process_xspi_prof_1v0;
			break;
		default:
			continue;
		}

		rc = sfdp_read(dev, data_addr, read_buf, read_len);
		if (rc != 0) {
			LOG_ERR("Failed to read parameter #%u data: %d", i, rc);
			return rc;
		}

		if (process_func) {
			process_func(dev, &par_head, par_data);
		}
	}

	/* If the first DWORD of the 4-Byte Address Instruction Parameter is 0,
	 * this means that the parameter was not present in the SFDP database
	 * or no 4-byte address instruction is supported; anyway, no processing
	 * is needed.
	 */
	if (dev_data->cmd_info.uses_4byte_addr &&
	    par_data_4b_addr_instr[0] != 0) {
		sfdp_process_4b_addr_instr(dev, par_data_4b_addr_instr);
	}

	return rc;
}
#endif /* WITH_RUNTIME_SFDP */

#if defined(WITH_SUPPLY_GPIO)
static int power_supply(const struct device *dev)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	int rc;

	if (!gpio_is_ready_dt(&dev_config->supply)) {
		LOG_ERR("Device %s is not ready",
			dev_config->supply.port->name);
		return -ENODEV;
	}

	rc = gpio_pin_configure_dt(&dev_config->supply, GPIO_OUTPUT_ACTIVE);
	if (rc < 0) {
		LOG_ERR("Failed to activate power supply GPIO: %d", rc);
		return -EIO;
	}

	return 0;
}
#endif

#if defined(WITH_RESET_GPIO)
static int gpio_reset(const struct device *dev)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	int rc;

	if (!gpio_is_ready_dt(&dev_config->reset)) {
		LOG_ERR("Device %s is not ready",
			dev_config->reset.port->name);
		return -ENODEV;
	}

	rc = gpio_pin_configure_dt(&dev_config->reset, GPIO_OUTPUT_ACTIVE);
	if (rc < 0) {
		LOG_ERR("Failed to activate RESET: %d", rc);
		return -EIO;
	}

	if (dev_config->reset_pulse_us != 0) {
		k_busy_wait(dev_config->reset_pulse_us);
	}

	rc = gpio_pin_set_dt(&dev_config->reset, 0);
	if (rc < 0) {
		LOG_ERR("Failed to deactivate RESET: %d", rc);
		return -EIO;
	}

	return 0;
}
#endif

#if defined(WITH_SOFT_RESET)

/* Flash chips can hold the configuration even if MCU has done reset. This is
 * possible in several cases: A bootloader, an external loader or a previous
 * run of this driver may have left the chip in any of these protocols. The
 * flash can only be recovered with a true power cycle.
 */
struct soft_reset_variant {
	const char *name;
	enum mspi_io_mode io_mode;
	enum mspi_data_rate data_rate;
	uint8_t cmd_length; /* command field followed by its extension */
	bool inverse_ext; /* command extension is the inverted command */
};

static const struct soft_reset_variant soft_reset_variants[] = {
	{ "1-1-1 SDR",           MSPI_IO_MODE_SINGLE, MSPI_DATA_RATE_SINGLE, 1, false },
	{ "4-4-4 SDR",           MSPI_IO_MODE_QUAD,   MSPI_DATA_RATE_SINGLE, 1, false },
	{ "8-8-8 SDR",           MSPI_IO_MODE_OCTAL,  MSPI_DATA_RATE_SINGLE, 1, false },
	{ "8-8-8 SDR, CMD=INV",  MSPI_IO_MODE_OCTAL,  MSPI_DATA_RATE_SINGLE, 2, true  },
	{ "8-8-8 DDR, CMD=INV",  MSPI_IO_MODE_OCTAL,  MSPI_DATA_RATE_DUAL,   2, true  },
	{ "8-8-8 DDR, CMD=SAME", MSPI_IO_MODE_OCTAL,  MSPI_DATA_RATE_DUAL,   2, false },
};

/**
 * Send one reset command in the protocol given by the variant.
 */
static int soft_reset_send(const struct device *dev,
						   const struct soft_reset_variant *var,
						   uint8_t cmd)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	struct flash_mspi_nor_data *dev_data = dev->data;

	set_up_xfer(dev, MSPI_TX, dev_config->control_xfer_mode);
	dev_data->xfer.cmd_length = var->cmd_length;
	if (var->cmd_length == 2U) {
		uint8_t cmd_ext = var->inverse_ext ? (uint8_t)~cmd : cmd;

		dev_data->packet.cmd = ((uint16_t)cmd << 8) | cmd_ext;
	} else {
		dev_data->packet.cmd = cmd;
	}

	return mspi_transceive(dev_config->bus, &dev_config->mspi_id, &dev_data->xfer);
}

static int soft_reset_set_cfg(const struct device *dev, const struct mspi_dev_cfg *cfg)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;

	return mspi_dev_config(dev_config->bus, &dev_config->mspi_id,
							MSPI_DEVICE_CONFIG_IO_MODE |
							MSPI_DEVICE_CONFIG_DATA_RATE, cfg);
}

/**
 * After the successful reset the flash chip is in 1-1-1 SDR mode. Reading the JEDEC ID
 * works the same way for every JEDEC-compliant chip.
 */
static int soft_reset_verify(const struct device *dev)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	uint8_t id[JESD216_READ_ID_LEN] = {0};
	int rc;

	rc = read_jedec_id(dev, id);
	if (rc < 0) {
		return rc;
	}

	if (dev_config->jedec_id_specified) {
		if (memcmp(id, dev_config->jedec_id, sizeof(id)) == 0) {
			return 0;
		} else {
			return -ENODEV;
		}
	}

	/* no JEDEC ID in the devicetree. Reject idle or stuck bus. */
	if ((id[0] == 0xFFU && id[1] == 0xFFU && id[2] == 0xFFU) ||
		 (id[0] == 0x00U && id[1] == 0x00U && id[2] == 0x00U)) {
		return -ENODEV;
	}

	return 0;
}

static int soft_reset(const struct device *dev)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	struct flash_mspi_nor_data *dev_data = dev->data;
	struct mspi_dev_cfg cfg;
	int rc;

	for (size_t i = 0; i < ARRAY_SIZE(soft_reset_variants); i++) {
		const struct soft_reset_variant *var = &soft_reset_variants[i];

		cfg = dev_config->mspi_control_cfg;
		cfg.io_mode = var->io_mode;
		cfg.data_rate = var->data_rate;

		rc = soft_reset_set_cfg(dev, &cfg);

		/* cfg is local. don't keep pointer to it. */
		dev_data->last_applied_cfg = NULL;

		if (rc == -ENOTSUP) {
			/* The controller cannot drive this protocol - the chip cannot have
			 * been left in it on this bus.
			 */
			LOG_DBG("Soft reset %s: not supported by controller", var->name);
			continue;
		}
		if (rc < 0) {
			LOG_ERR("%s: dev_config() failed: %d", __func__, rc);
			return rc;
		}

		/* Reset Enable - 66h */
		rc = soft_reset_send(dev, var, SPI_NOR_CMD_RESET_EN);
		if (rc == 0) {
			/* Reset Memory - 99h */
			rc = soft_reset_send(dev, var, SPI_NOR_CMD_RESET_MEM);
		}
		if (rc < 0) {
			LOG_ERR("Soft reset %s failed: %d", var->name, rc);
			return rc;
		}

		/* Back to 1-1-1 SDR - successful soft reset should leave chip in that mode. */
		rc = soft_reset_set_cfg(dev, &dev_config->mspi_control_cfg);
		if (rc < 0) {
			LOG_ERR("%s: dev_config() failed: %d", __func__, rc);
			return rc;
		}

		dev_data->last_applied_cfg = &dev_config->mspi_control_cfg;

		/* Wait flash chip to apply configuration - time specified in the devicetree */
		k_busy_wait(dev_config->reset_recovery_us);

		if (soft_reset_verify(dev) == 0) {
			if (i > 0) {
				LOG_INF("Flash recovered by %s soft reset", var->name);
			}
			return 0;
		}

		LOG_DBG("Soft reset %s: no valid response", var->name);
	}

	LOG_ERR("Flash does not respond after soft reset in any protocol");
	return -ENODEV;
}
#endif /* WITH_SOFT_RESET */

static int flash_chip_init(const struct device *dev)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	struct flash_mspi_nor_data *dev_data = dev->data;
	struct mspi_dev_cfg mspi_nor_init_cfg;
	uint16_t dts_cmd = 0;
	uint32_t sfdp_signature;
	bool flash_reset = false;
	int rc;

	/* Do initial checks at max 50MHz required to be supported by JEDEC */
	memcpy(&mspi_nor_init_cfg, &dev_config->mspi_control_cfg, sizeof(mspi_nor_init_cfg));
	mspi_nor_init_cfg.freq = MIN(dev_config->mspi_control_cfg.freq, MHZ(50));
	rc = mspi_dev_config(dev_config->bus, &dev_config->mspi_id,
			     NON_XIP_DEV_CFG_MASK,
			     &mspi_nor_init_cfg);
	if (rc < 0) {
		LOG_ERR("%s: dev_config() failed: %d", __func__, rc);
		return rc;
	}

#if defined(WITH_SUPPLY_GPIO)
	if (dev_config->supply.port) {
		rc = power_supply(dev);
		if (rc < 0) {
			return rc;
		}

		flash_reset = true;
	}
#endif

#if defined(WITH_RESET_GPIO)
	if (dev_config->reset.port) {
		rc = gpio_reset(dev);
		if (rc < 0) {
			return rc;
		}

		flash_reset = true;
	}
#endif

#if defined(WITH_SOFT_RESET)
	if (dev_config->initial_soft_reset) {
		rc = soft_reset(dev);
		if (rc < 0) {
			return rc;
		}

		flash_reset = true;
	}
#endif

	if (flash_reset && dev_config->reset_recovery_us != 0) {
		k_busy_wait(dev_config->reset_recovery_us);
	}

#if defined(WITH_DPD)
	/* If the flash chip was not reset, it may remain in DPD mode.
	 * Make sure to bring it to normal operation.
	 */
	dev_data->enter_dpd_cycle = k_cycle_get_32();
	rc = exit_dpd(dev);
	if (rc < 0) {
		LOG_ERR("Failed to exit DPD (%d)", rc);
		return -EIO;
	}
#endif

#if defined(WITH_RUNTIME_SFDP)
	if (dev_config->uses_runtime_sfdp) {
		rc = sfdp_process(dev);
		if (rc < 0) {
			LOG_ERR("Failed to read SFDP (%d)", rc);
			return -EIO;
		}

#if defined(CONFIG_FLASH_PAGE_LAYOUT)
		dev_data->layout.pages_size = CONFIG_FLASH_MSPI_NOR_LAYOUT_PAGE_SIZE;
		dev_data->layout.pages_count = dev_flash_size(dev)
					     / CONFIG_FLASH_MSPI_NOR_LAYOUT_PAGE_SIZE;
#endif
	}
#endif /* WITH_RUNTIME_SFDP */

	if (dev_config->quirks != NULL &&
	    dev_config->quirks->pre_init != NULL) {
		rc = dev_config->quirks->pre_init(dev);
	}

	/* Allow users to specify commands for Read and Page Program operations
	 * through dts to override what was taken from SFDP and perhaps altered
	 * in the pre_init quirk. Also the number of dummy cycles for the Read
	 * operation can be overridden this way, see get_rx_dummy().
	 */
	if (dev_config->mspi_nor_cfg.read_cmd != 0) {
		dts_cmd = (uint16_t)dev_config->mspi_nor_cfg.read_cmd;
		if (dev_config->mspi_nor_cfg.cmd_length > 1) {
			dev_data->cmd_info.read_cmd = (uint8_t)(dts_cmd >> 8);
		} else {
			dev_data->cmd_info.read_cmd = (uint8_t)dts_cmd;
		}
	}
	if (dev_config->mspi_nor_cfg.write_cmd != 0) {
		dts_cmd = (uint16_t)dev_config->mspi_nor_cfg.write_cmd;
		if (dev_config->mspi_nor_cfg.cmd_length > 1) {
			dev_data->cmd_info.pp_cmd = (uint8_t)(dts_cmd >> 8);
		} else {
			dev_data->cmd_info.pp_cmd = (uint8_t)dts_cmd;
		}
	}
	if (dts_cmd != 0) {
		if (dev_config->mspi_nor_cfg.cmd_length <= 1) {
			dev_data->cmd_info.cmd_extension = CMD_EXTENSION_NONE;
		} else if ((dts_cmd & 0xFF) == ((dts_cmd >> 8) & 0xFF)) {
			dev_data->cmd_info.cmd_extension = CMD_EXTENSION_SAME;
		} else {
			dev_data->cmd_info.cmd_extension = CMD_EXTENSION_INVERSE;
		}
	}

	/* If read/write commands and frequency do not match the default
	 * MSPI device configuration, store new ones for those commands
	 * specifically.
	 */
	if (dev_config->read_io_mode == dev_config->mspi_nor_cfg.io_mode &&
		dev_config->read_freq == dev_config->mspi_nor_cfg.freq) {
		dev_data->read_cfg = &dev_config->mspi_nor_cfg;
	} else {
		memcpy(&dev_data->mspi_dev_read_cfg, &dev_config->mspi_nor_cfg,
			sizeof(dev_config->mspi_nor_cfg));
		dev_data->mspi_dev_read_cfg.io_mode = dev_config->read_io_mode;
		dev_data->mspi_dev_read_cfg.freq = dev_config->read_freq;
		dev_data->read_cfg = &dev_data->mspi_dev_read_cfg;
	}

	if (dev_config->write_io_mode == dev_config->mspi_nor_cfg.io_mode &&
		dev_config->write_freq == dev_config->mspi_nor_cfg.freq) {
		dev_data->write_cfg = &dev_config->mspi_nor_cfg;
	} else {
		memcpy(&dev_data->mspi_dev_write_cfg, &dev_config->mspi_nor_cfg,
			sizeof(dev_config->mspi_nor_cfg));
		dev_data->mspi_dev_write_cfg.io_mode = dev_config->write_io_mode;
		dev_data->mspi_dev_write_cfg.freq = dev_config->write_freq;
		dev_data->write_cfg = &dev_data->mspi_dev_write_cfg;
	}


	rc = verify_jedec_id(dev);
	if (rc < 0) {
		return rc;
	}

	rc = switch_to_target_io_mode(dev);
	if (rc < 0) {
		LOG_ERR("Failed to switch to target io mode: %d", rc);
		return rc;
	}
	dev_data->chip_initialized = true;

	if (IS_ENABLED(CONFIG_FLASH_MSPI_NOR_USE_SFDP)) {
		/* Read the SFDP signature to test if communication with
		 * the flash chip can be successfully performed after switching
		 * to target IO mode.
		 */
		rc = sfdp_read(dev, 0, &sfdp_signature, sizeof(sfdp_signature));
		if (rc < 0) {
			LOG_ERR("Failed to read SFDP signature: %d", rc);
			return rc;
		}

		if (sfdp_signature != JESD216_SFDP_MAGIC) {
			LOG_ERR("SFDP signature mismatch: %08x, expected: %08x",
				sfdp_signature, JESD216_SFDP_MAGIC);
			return -ENODEV;
		}
	} else {
		/* Verify the JEDEC ID after switching to target IO mode since SFDP is disabled */
		rc = verify_jedec_id(dev);
		if (rc < 0) {
			return rc;
		}
	}

#if defined(CONFIG_MSPI_MEMMAP)
	/* Enable XIP access for this chip if specified so in DT. */
	if (dev_config->memmap_cfg.enable) {
		struct mspi_dev_cfg mspi_cfg = {
			.io_mode = dev_config->read_io_mode,
			.addr_length = dev_data->cmd_info.uses_4byte_addr
				     ? 4 : 3,
			.rx_dummy = get_rx_dummy(dev),
		};

		if (dev_data->cmd_info.cmd_extension != CMD_EXTENSION_NONE) {
			mspi_cfg.cmd_length = 2;
			mspi_cfg.read_cmd = get_extended_command(dev,
				dev_data->cmd_info.read_cmd);
			mspi_cfg.write_cmd = get_extended_command(dev,
				dev_data->cmd_info.pp_cmd);
		} else {
			mspi_cfg.cmd_length = 1;
			mspi_cfg.read_cmd = dev_data->cmd_info.read_cmd;
			mspi_cfg.write_cmd = dev_data->cmd_info.pp_cmd;
		}

		rc = mspi_dev_config(dev_config->bus, &dev_config->mspi_id,
				     XIP_DEV_CFG_MASK, &mspi_cfg);
		if (rc < 0) {
			LOG_ERR("Failed to configure controller for XIP: %d",
				rc);
			return rc;
		}

		rc = mspi_memmap_config(dev_config->bus, &dev_config->mspi_id,
					&dev_config->memmap_cfg);
		if (rc < 0) {
			LOG_ERR("Failed to enable XIP: %d", rc);
			return rc;
		}
	}
#endif

	return 0;
}

static int drv_init(const struct device *dev)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	struct flash_mspi_nor_data *dev_data = dev->data;
	int rc;

	if (!device_is_ready(dev_config->bus)) {
		LOG_ERR("Device %s is not ready", dev_config->bus->name);
		return -ENODEV;
	}

	memcpy(dev_data->erase_types, dev_config->default_erase_types,
	       sizeof(dev_data->erase_types));
	dev_data->cmd_info = dev_config->default_cmd_info;
	dev_data->switch_info = dev_config->default_switch_info;
#if defined(WITH_RUNTIME_SFDP)
	if (dev_config->uses_runtime_sfdp) {
		dev_data->flash_size = dev_config->flash_size;
		dev_data->page_size = dev_config->page_size;
	}
#endif

	rc = pm_device_runtime_get(dev_config->bus);
	if (rc < 0) {
		LOG_ERR_PM_DEVICE_RUNTIME_GET(dev_config->bus, rc);
		return rc;
	}

	rc = flash_chip_init(dev);

	/* Release the MSPI controller - it was acquired by the call to
	 * mspi_dev_config() in flash_chip_init().
	 */
	(void)mspi_get_channel_status(dev_config->bus, 0);

	(void)pm_device_runtime_put(dev_config->bus);

	if (rc < 0) {
		return rc;
	}

	if (dev_data->cmd_info.read_cmd == 0) {
		LOG_ERR("Read command not defined for %s, "
			"use \"read-command\" property to specify it.",
			dev->name);
		return -EINVAL;
	}

	if (dev_data->cmd_info.pp_cmd == 0) {
		LOG_ERR("Page Program command not defined for %s, "
			"use \"write-command\" property to specify it.",
			dev->name);
		return -EINVAL;
	}

	rc = validate_erase_block_size(dev);
	if (rc < 0) {
		return rc;
	}

	LOG_DBG("%s - size: %u, page %u%s",
		dev->name, dev_flash_size(dev), dev_page_size(dev),
		dev_data->cmd_info.uses_4byte_addr ? ", 4-byte addressing" : "");
	LOG_DBG("- read command: 0x%02X with %u mode bit and %u dummy cycles",
		dev_data->cmd_info.read_cmd,
		dev_data->cmd_info.read_mode_bit_cycles,
		dev_data->cmd_info.read_dummy_cycles);
	LOG_DBG("- page program command: 0x%02X",
		dev_data->cmd_info.pp_cmd);
	LOG_DBG("- erase types:");
	for (int i = 0; i < JESD216_NUM_ERASE_TYPES; ++i) {
		const struct jesd216_erase_type *et = &dev_erase_types(dev)[i];

		if (et->exp != 0) {
			LOG_DBG("  - command: 0x%02X, size: %lu",
				et->cmd, BIT(et->exp));
		}
	}

#if defined(CONFIG_MULTITHREADING)
	k_sem_init(&dev_data->acquired, 1, K_SEM_MAX_LIMIT);
#endif

	return pm_device_driver_init(dev, dev_pm_action_cb);
}

static DEVICE_API(flash, drv_api) = {
	.read = api_read,
	.write = api_write,
	.erase = api_erase,
	.get_size = api_get_size,
	.get_parameters = api_get_parameters,
#if defined(CONFIG_FLASH_PAGE_LAYOUT)
	.page_layout = api_page_layout,
#endif
#if defined(CONFIG_FLASH_JESD216_API)
	.sfdp_read = api_sfdp_read,
	.read_jedec_id = api_read_jedec_id,
#endif
#if defined(CONFIG_FLASH_EX_OP_ENABLED)
	.ex_op = api_ex_op,
#endif
};

#define FLASH_MSPI_MAX_FREQ(inst) DT_INST_PROP(inst, mspi_max_frequency)

#define FLASH_CONTROL_CMD_CONFIG(inst)					\
{									\
	.ce_num = DT_INST_PROP_OR(inst, mspi_hardware_ce_num, 0),	\
	.freq = FLASH_MSPI_MAX_FREQ(inst),				\
	.io_mode = MSPI_IO_MODE_SINGLE,					\
	.data_rate = MSPI_DATA_RATE_SINGLE,				\
	.cpp = MSPI_CPP_MODE_0,						\
	.endian = DT_INST_ENUM_IDX_OR(inst, mspi_endian, MSPI_XFER_BIG_ENDIAN),	\
	.ce_polarity = MSPI_CE_ACTIVE_LOW,				\
	.dqs_enable = false,						\
}

#define FLASH_QUIRKS(inst) FLASH_MSPI_QUIRKS_GET(DT_DRV_INST(inst))

#define IO_MODE_FLAGS(io_mode) \
	.multi_io_cmd = (io_mode == MSPI_IO_MODE_DUAL || \
			 io_mode == MSPI_IO_MODE_QUAD || \
			 io_mode == MSPI_IO_MODE_OCTAL || \
			 io_mode == MSPI_IO_MODE_HEX || \
			 io_mode == MSPI_IO_MODE_HEX_8_8_16 || \
			 io_mode == MSPI_IO_MODE_HEX_8_16_16), \
	.single_io_addr = (io_mode == MSPI_IO_MODE_DUAL_1_1_2 || \
			   io_mode == MSPI_IO_MODE_QUAD_1_1_4 || \
			   io_mode == MSPI_IO_MODE_OCTAL_1_1_8)

#if defined(CONFIG_FLASH_PAGE_LAYOUT)
BUILD_ASSERT((CONFIG_FLASH_MSPI_NOR_LAYOUT_PAGE_SIZE % 4096) == 0,
	"FLASH_MSPI_NOR_LAYOUT_PAGE_SIZE must be multiple of 4096");
#define FLASH_PAGE_LAYOUT_DEFINE(inst) \
	.layout = { \
		.pages_size = CONFIG_FLASH_MSPI_NOR_LAYOUT_PAGE_SIZE, \
		.pages_count = FLASH_SIZE_INST(inst) \
			     / CONFIG_FLASH_MSPI_NOR_LAYOUT_PAGE_SIZE, \
	},
#define FLASH_PAGE_LAYOUT_CHECK(inst) \
BUILD_ASSERT((FLASH_SIZE_INST(inst) % CONFIG_FLASH_MSPI_NOR_LAYOUT_PAGE_SIZE) == 0, \
	"FLASH_MSPI_NOR_LAYOUT_PAGE_SIZE incompatible with flash size, instance " #inst);
#else
#define FLASH_PAGE_LAYOUT_DEFINE(inst)
#define FLASH_PAGE_LAYOUT_CHECK(inst)
#endif

/* MSPI bus must be initialized before this device. */
#if (CONFIG_MSPI_INIT_PRIORITY < CONFIG_FLASH_INIT_PRIORITY)
#define INIT_PRIORITY CONFIG_FLASH_INIT_PRIORITY
#else
#define INIT_PRIORITY UTIL_INC(CONFIG_MSPI_INIT_PRIORITY)
#endif

#define PACKET_DATA_LIMIT(inst) \
	DT_PROP_OR(DT_INST_BUS(inst), packet_data_limit, 0)

#define INIT_DPD_TIMES(inst) \
	.t_enter_dpd_us = DT_INST_PROP_OR(inst, t_enter_dpd, 0) \
			/ NSEC_PER_USEC, \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, dpd_wakeup_sequence), \
		(.t_dpdd_us = DT_INST_PROP_BY_IDX(inst, dpd_wakeup_sequence, 0) \
			    / NSEC_PER_USEC, \
		 .t_exit_dpd_us = DT_INST_PROP_BY_IDX(inst, dpd_wakeup_sequence, 2) \
				/ NSEC_PER_USEC,), \
		(.t_exit_dpd_us = DT_INST_PROP_OR(inst, t_exit_dpd, 0) \
				/ NSEC_PER_USEC,))

#if CONFIG_FLASH_MSPI_NOR_DMA_CONTROL_XFER
#define FLASH_MSPI_NOR_CONTROL_XFER_MODE MSPI_DMA
#else
#define FLASH_MSPI_NOR_CONTROL_XFER_MODE MSPI_PIO
#endif

#if CONFIG_FLASH_MSPI_NOR_DMA_DATA_XFER
#define FLASH_MSPI_NOR_DATA_XFER_MODE MSPI_DMA
#else
#define FLASH_MSPI_NOR_DATA_XFER_MODE MSPI_PIO
#endif

#ifdef CONFIG_FLASH_MSPI_NOR_USE_SFDP
#define USES_DTS_SFDP(inst) UTIL_NOT(DT_INST_PROP(inst, use_runtime_sfdp))
#else
#define USES_DTS_SFDP(inst) 0
#endif

#define FLASH_MSPI_NOR_INST(inst)						\
	BUILD_ASSERT(!PACKET_DATA_LIMIT(inst) ||				\
		     DT_INST_PROP(inst, use_runtime_sfdp) ||			\
		     FLASH_PAGE_SIZE_INST(inst) <= PACKET_DATA_LIMIT(inst),	\
		"Page size for " DT_NODE_FULL_NAME(DT_DRV_INST(inst))		\
		" exceeds controller packet data limit");			\
	BUILD_ASSERT(IS_POWER_OF_TWO(DT_INST_PROP(inst, erase_block_size)),	\
		"Erase block size for " DT_NODE_FULL_NAME(DT_DRV_INST(inst))	\
		" must be a power of 2");					\
	COND_CODE_1(USES_DTS_SFDP(inst),					\
		(SFDP_BUILD_ASSERTS(inst);					\
		 SFDP_DTS_DEFAULT_ERASE_TYPES_DEFINE(inst);),			\
		(DEFAULT_ERASE_TYPES_DEFINE(inst);))				\
	PM_DEVICE_DT_INST_DEFINE(inst, dev_pm_action_cb);			\
	static struct flash_mspi_nor_data dev##inst##_data;			\
	static const struct flash_mspi_nor_config dev##inst##_config = {	\
		.bus = DEVICE_DT_GET(DT_INST_BUS(inst)),			\
		.packet_data_limit = DT_PROP_OR(DT_INST_BUS(inst),		\
						packet_data_limit, 0),		\
		.erase_block_size = DT_INST_PROP(inst, erase_block_size),	\
	COND_CODE_1(USES_DTS_SFDP(inst),					\
		(.flash_size = SFDP_DTS_FLASH_SIZE_INST(inst),			\
		 .page_size = SFDP_DTS_FLASH_PAGE_SIZE_INST(inst),),		\
		(.flash_size = FLASH_SIZE_INST(inst),				\
		 .page_size = FLASH_PAGE_SIZE_INST(inst),))			\
		.mspi_id = MSPI_DEVICE_ID_DT_INST(inst),			\
		.mspi_nor_cfg = MSPI_DEVICE_CONFIG_DT_INST(inst),		\
		.mspi_control_cfg = FLASH_CONTROL_CMD_CONFIG(inst),		\
	IF_ENABLED(CONFIG_MSPI_MEMMAP,						\
		(.memmap_cfg = MSPI_MEMMAP_CONFIG_DT_INST(inst),))		\
	IF_ENABLED(WITH_SUPPLY_GPIO,						\
		(.supply = GPIO_DT_SPEC_INST_GET_OR(inst, supply_gpios, {0}),))	\
	IF_ENABLED(WITH_RESET_GPIO,						\
		(.reset = GPIO_DT_SPEC_INST_GET_OR(inst, reset_gpios, {0}),	\
		 .reset_pulse_us = DT_INST_PROP_OR(inst, t_reset_pulse, 0)	\
				 / NSEC_PER_USEC,))				\
		.reset_recovery_us = DT_INST_PROP_OR(inst, t_reset_recovery, 0)	\
				   / NSEC_PER_USEC,				\
		.transfer_timeout = DT_INST_PROP(inst, transfer_timeout),	\
		IF_ENABLED(WITH_DPD, (INIT_DPD_TIMES(inst)))			\
	IF_DISABLED(DT_INST_PROP(inst, use_runtime_sfdp),			\
		(FLASH_PAGE_LAYOUT_DEFINE(inst)))				\
		.jedec_id = DT_INST_PROP_OR(inst, jedec_id, {0}),		\
		.quirks = FLASH_QUIRKS(inst),					\
	COND_CODE_1(USES_DTS_SFDP(inst),					\
		(.default_erase_types = SFDP_DTS_DEFAULT_ERASE_TYPES(inst),	\
		 .default_cmd_info = SFDP_DTS_DEFAULT_CMD_INFO(inst),		\
		 .default_switch_info = SFDP_DTS_DEFAULT_SWITCH_INFO(inst),),	\
		(.default_erase_types = DEFAULT_ERASE_TYPES(inst),		\
		 .default_cmd_info = DEFAULT_CMD_INFO(inst),			\
		 .default_switch_info = DEFAULT_SWITCH_INFO(inst),))		\
		.read_freq = DT_INST_PROP_OR(inst, read_frequency,		\
			FLASH_MSPI_MAX_FREQ(inst)),				\
		.read_io_mode = DT_INST_ENUM_IDX_OR(inst, read_io_mode,		\
			DT_INST_ENUM_IDX(inst, mspi_io_mode)),			\
		.write_freq = DT_INST_PROP_OR(inst, write_frequency,		\
			FLASH_MSPI_MAX_FREQ(inst)),				\
		.write_io_mode = DT_INST_ENUM_IDX_OR(inst, write_io_mode,	\
			DT_INST_ENUM_IDX(inst, mspi_io_mode)),			\
		.jedec_id_specified = DT_INST_NODE_HAS_PROP(inst, jedec_id),    \
		.rx_dummy_specified = DT_INST_NODE_HAS_PROP(inst, rx_dummy),    \
		.multiperipheral_bus = DT_PROP(DT_INST_BUS(inst),		\
					       software_multiperipheral),	\
		IO_MODE_FLAGS(DT_INST_ENUM_IDX(inst, mspi_io_mode)),		\
		.initial_soft_reset = DT_INST_PROP(inst, initial_soft_reset),	\
		.has_dpd = DT_INST_PROP(inst, has_dpd),				\
		.uses_runtime_sfdp = DT_INST_PROP(inst, use_runtime_sfdp),	\
		.control_xfer_mode = FLASH_MSPI_NOR_CONTROL_XFER_MODE,		\
		.data_xfer_mode = FLASH_MSPI_NOR_DATA_XFER_MODE,		\
	};									\
	IF_DISABLED(DT_INST_PROP(inst, use_runtime_sfdp),			\
		(FLASH_PAGE_LAYOUT_CHECK(inst)))				\
	DEVICE_DT_INST_DEFINE(inst,						\
		drv_init, PM_DEVICE_DT_INST_GET(inst),				\
		&dev##inst##_data, &dev##inst##_config,				\
		POST_KERNEL, INIT_PRIORITY,					\
		&drv_api);

DT_INST_FOREACH_STATUS_OKAY(FLASH_MSPI_NOR_INST)
