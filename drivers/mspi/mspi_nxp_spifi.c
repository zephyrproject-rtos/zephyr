/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nxp_spifi

#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/mspi.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "fsl_spifi.h"

#define MSPI_NXP_SPIFI_ADDRESS_SWAP(address, length, endian) \
	(((endian) == MSPI_XFER_BIG_ENDIAN) ? (address) : \
	 (((length) == 0U) ? 0U : (BSWAP_32(address) >> ((4U - (length)) * 8U))))

LOG_MODULE_REGISTER(mspi_nxp_spifi, CONFIG_MSPI_LOG_LEVEL);

struct mspi_nxp_spifi_config {
	SPIFI_Type *base;
	const struct pinctrl_dev_config *pinctrl;
	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;
	uint32_t max_freq;
	uint32_t num_periph;
	bool disable_speculative_prefetch;
	bool disable_cache_prefetch;
#if defined(CONFIG_MSPI_MEMMAP)
	uintptr_t memmap_base;
	uint32_t memmap_size;
#endif
};

struct mspi_nxp_spifi_data {
	struct k_mutex lock;
	const struct mspi_dev_id *dev_id;
	uint32_t max_freq;
	enum mspi_io_mode io_mode;
	enum mspi_cpp_mode cpp;
	enum mspi_endian endian;
#if defined(CONFIG_MSPI_MEMMAP)
	struct mspi_dev_cfg mem_cmd_cfg;
	struct mspi_memmap_cfg memmap_cfg;
	spifi_command_t mem_cmd;
#endif
};

struct mspi_nxp_spifi_mode {
	spifi_command_format_t format;
	spifi_dual_mode_t dual_mode;
	uint8_t dummy_cycles_per_byte;
};

static const struct mspi_nxp_spifi_mode spifi_modes[] = {
	[MSPI_IO_MODE_SINGLE] = {kSPIFI_CommandAllSerial, kSPIFI_QuadMode, 8U},
	[MSPI_IO_MODE_DUAL] = {kSPIFI_CommandAllQuad, kSPIFI_DualMode, 4U},
	[MSPI_IO_MODE_DUAL_1_1_2] = {kSPIFI_CommandDataQuad, kSPIFI_DualMode, 8U},
	[MSPI_IO_MODE_DUAL_1_2_2] = {kSPIFI_CommandOpcodeSerial, kSPIFI_DualMode, 4U},
	[MSPI_IO_MODE_QUAD] = {kSPIFI_CommandAllQuad, kSPIFI_QuadMode, 2U},
	[MSPI_IO_MODE_QUAD_1_1_4] = {kSPIFI_CommandDataQuad, kSPIFI_QuadMode, 8U},
	[MSPI_IO_MODE_QUAD_1_4_4] = {kSPIFI_CommandOpcodeSerial, kSPIFI_QuadMode, 2U},
};

static void mspi_nxp_spifi_hw_init(const struct device *dev)
{
	const struct mspi_nxp_spifi_config *config = dev->config;
	const struct mspi_nxp_spifi_data *data = dev->data;
	spifi_config_t spifi_config;

	SPIFI_GetDefaultConfig(&spifi_config);
	spifi_config.dualMode = spifi_modes[data->io_mode].dual_mode;
	spifi_config.spiMode = data->cpp == MSPI_CPP_MODE_3 ? kSPIFI_SPISckHigh :
							      kSPIFI_SPISckLow;
	spifi_config.isReadFullClockCycle = data->cpp != MSPI_CPP_MODE_3;
	spifi_config.disablePrefetch = config->disable_speculative_prefetch;
	spifi_config.disableCachePrefech = config->disable_cache_prefetch;
	SPIFI_Init(config->base, &spifi_config);
}

#if defined(CONFIG_MSPI_MEMMAP)
static void mspi_nxp_spifi_memmap_enable(const struct device *dev, bool enable)
{
	const struct mspi_nxp_spifi_config *config = dev->config;
	struct mspi_nxp_spifi_data *data = dev->data;
	SPIFI_Type *base = config->base;

	SPIFI_ResetCommand(base);
	if (enable) {
		SPIFI_SetMemoryCommand(base, &data->mem_cmd);
	}
}
#endif

static int mspi_nxp_spifi_configure(const struct mspi_dt_spec *spec)
{
	struct mspi_nxp_spifi_data *data = spec->bus->data;
	int ret = 0;

	if (spec->config.channel_num != 0U ||
	    spec->config.op_mode != MSPI_OP_MODE_CONTROLLER ||
	    spec->config.duplex != MSPI_HALF_DUPLEX ||
	    spec->config.num_periph > 1U || spec->config.sw_multi_periph ||
	    spec->config.dqs_support || spec->config.num_ce_gpios != 0U) {
		return -ENOTSUP;
	}

	if (IS_ENABLED(CONFIG_MULTITHREADING)) {
		ret = k_mutex_lock(&data->lock, K_NO_WAIT);
		if (ret != 0) {
			return -EBUSY;
		}
	}

	if (spec->config.re_init) {
		mspi_nxp_spifi_hw_init(spec->bus);
	}

	if (IS_ENABLED(CONFIG_MULTITHREADING)) {
		k_mutex_unlock(&data->lock);
	}

	return ret;
}

static int mspi_nxp_spifi_dev_config(const struct device *dev,
				     const struct mspi_dev_id *dev_id,
				     const enum mspi_dev_cfg_mask mask,
				     const struct mspi_dev_cfg *cfg)
{
	const struct mspi_nxp_spifi_config *config = dev->config;
	struct mspi_nxp_spifi_data *data = dev->data;
	bool locked = false;
	int ret;

	if (dev_id->dev_idx != 0U || dev_id->ce.port != NULL) {
		LOG_ERR("Invalid SPIFI device configuration");
		return -EINVAL;
	}
	if ((((mask & MSPI_DEVICE_CONFIG_CE_NUM) != 0U) && cfg->ce_num != 0U) ||
	    (((mask & MSPI_DEVICE_CONFIG_CE_POL) != 0U) &&
	     cfg->ce_polarity != MSPI_CE_ACTIVE_LOW) ||
	    (((mask & MSPI_DEVICE_CONFIG_DATA_RATE) != 0U) &&
	     cfg->data_rate != MSPI_DATA_RATE_SINGLE) ||
	    (((mask & MSPI_DEVICE_CONFIG_CPP) != 0U) &&
	     cfg->cpp != MSPI_CPP_MODE_0 && cfg->cpp != MSPI_CPP_MODE_3) ||
	    (((mask & MSPI_DEVICE_CONFIG_DQS) != 0U) && cfg->dqs_enable) ||
	    (((mask & MSPI_DEVICE_CONFIG_MEM_BOUND) != 0U) && cfg->mem_boundary != 0U) ||
	    (((mask & MSPI_DEVICE_CONFIG_BREAK_TIME) != 0U) && cfg->time_to_break != 0U)) {
		return -ENOTSUP;
	}
	if (((mask & MSPI_DEVICE_CONFIG_IO_MODE) != 0U) &&
	    (unsigned int)cfg->io_mode >= ARRAY_SIZE(spifi_modes)) {
		return -ENOTSUP;
	}
	if (((mask & MSPI_DEVICE_CONFIG_CMD_LEN) != 0U) && cfg->cmd_length > 1U) {
		return -ENOTSUP;
	}
	if (((mask & MSPI_DEVICE_CONFIG_ADDR_LEN) != 0U) && cfg->addr_length > 4U) {
		return -ENOTSUP;
	}
	if (data->dev_id != dev_id) {
		if (IS_ENABLED(CONFIG_MULTITHREADING)) {
			ret = k_mutex_lock(&data->lock,
					   K_MSEC(CONFIG_MSPI_COMPLETION_TIMEOUT_TOLERANCE));
			if (ret != 0) {
				return -EBUSY;
			}
		}
		data->dev_id = dev_id;
		locked = true;
	}

	if ((mask & MSPI_DEVICE_CONFIG_FREQUENCY) != 0U) {
		if (cfg->freq == 0U || cfg->freq > data->max_freq) {
			ret = -EINVAL;
		} else {
			ret = clock_control_set_rate(config->clock_dev, config->clock_subsys,
				(clock_control_subsys_rate_t)(uintptr_t)cfg->freq);
		}
		if (ret != 0) {
			LOG_ERR("Failed to configure SPIFI peripheral frequency: %d", ret);
			if (locked) {
				data->dev_id = NULL;
				if (IS_ENABLED(CONFIG_MULTITHREADING)) {
					k_mutex_unlock(&data->lock);
				}
			}
			return ret;
		}
	}

	if ((mask & MSPI_DEVICE_CONFIG_IO_MODE) != 0U) {
		config->base->CTRL = (config->base->CTRL & ~SPIFI_CTRL_DUAL_MASK) |
				     SPIFI_CTRL_DUAL(spifi_modes[cfg->io_mode].dual_mode);
		data->io_mode = cfg->io_mode;
	}
	if ((mask & MSPI_DEVICE_CONFIG_CPP) != 0U) {
		uint32_t ctrl = config->base->CTRL &
				~(SPIFI_CTRL_MODE3_MASK | SPIFI_CTRL_RFCLK_MASK);

		/* Mode 3 with the feedback clock requires rising-edge sampling. */
		if (cfg->cpp == MSPI_CPP_MODE_3) {
			ctrl |= SPIFI_CTRL_MODE3_MASK;
		} else {
			ctrl |= SPIFI_CTRL_RFCLK_MASK;
		}
		config->base->CTRL = ctrl;
		data->cpp = cfg->cpp;
	}
	if ((mask & MSPI_DEVICE_CONFIG_ENDIAN) != 0U) {
		data->endian = cfg->endian;
	}
#if defined(CONFIG_MSPI_MEMMAP)
	if ((mask & MSPI_DEVICE_CONFIG_READ_CMD) != 0U) {
		data->mem_cmd_cfg.read_cmd = cfg->read_cmd;
	}
	if ((mask & MSPI_DEVICE_CONFIG_CMD_LEN) != 0U) {
		data->mem_cmd_cfg.cmd_length = cfg->cmd_length;
	}
	if ((mask & MSPI_DEVICE_CONFIG_ADDR_LEN) != 0U) {
		data->mem_cmd_cfg.addr_length = cfg->addr_length;
	}
	if ((mask & MSPI_DEVICE_CONFIG_RX_DUMMY) != 0U) {
		data->mem_cmd_cfg.rx_dummy = cfg->rx_dummy;
	}
#endif

	return 0;
}

static int mspi_nxp_spifi_check_xfer(const struct mspi_xfer *xfer,
				     const struct mspi_nxp_spifi_mode *mode)
{
	if (xfer->packets == NULL) {
		LOG_ERR("Invalid SPIFI transfer");
		return -EINVAL;
	}

	if (xfer->xfer_mode != MSPI_PIO || xfer->async || xfer->hold_ce ||
	    xfer->ce_sw_ctrl.gpio.port != NULL) {
		return -ENOTSUP;
	}

	for (uint32_t i = 0; i < xfer->num_packet; i++) {
		const struct mspi_xfer_packet *packet = &xfer->packets[i];
		uint16_t dummy;

		__ASSERT(packet->num_bytes == 0U || packet->data_buf != NULL,
			 "MSPI transfer data is invalid");

		if (packet->cb_mask != MSPI_BUS_NO_CB) {
			return -ENOTSUP;
		}
		if (xfer->cmd_length > 1U || xfer->addr_length > 4U ||
		    (xfer->cmd_length == 1U && packet->cmd > UINT8_MAX) ||
		    packet->num_bytes > SPIFI_CMD_DATALEN_MASK) {
			LOG_ERR("Invalid SPIFI packet");
			return -EINVAL;
		}

		dummy = (packet->dir == MSPI_RX) ? xfer->rx_dummy : xfer->tx_dummy;
		if ((dummy % mode->dummy_cycles_per_byte) != 0U ||
		    dummy / mode->dummy_cycles_per_byte > 7U) {
			return -ENOTSUP;
		}
		if (xfer->cmd_length == 0U && xfer->addr_length != 3U &&
		    xfer->addr_length != 4U) {
			return -ENOTSUP;
		}
	}

	return 0;
}

static spifi_command_type_t mspi_nxp_spifi_command_type(uint8_t cmd_length, uint8_t addr_length)
{
	if (cmd_length == 1U) {
		return (spifi_command_type_t)(kSPIFI_CommandOpcodeOnly + addr_length);
	}

	return addr_length == 3U ? kSPIFI_CommandNoOpcodeAddrThreeBytes :
				   kSPIFI_CommandNoOpcodeAddrFourBytes;
}

static void mspi_nxp_spifi_prepare_cmd(const struct mspi_xfer *xfer,
				       const struct mspi_xfer_packet *packet,
				       const struct mspi_nxp_spifi_mode *mode,
				       spifi_command_t *command)
{
	uint16_t dummy = packet->dir == MSPI_RX ? xfer->rx_dummy : xfer->tx_dummy;

	command->type = mspi_nxp_spifi_command_type(xfer->cmd_length, xfer->addr_length);
	command->opcode = (uint8_t)packet->cmd;
	command->dataLen = (uint16_t)packet->num_bytes;
	command->direction = packet->dir == MSPI_RX ? kSPIFI_DataInput : kSPIFI_DataOutput;
	command->intermediateBytes = (uint8_t)(dummy / mode->dummy_cycles_per_byte);
	command->format = mode->format;
	command->isPollMode = false;
}

static int mspi_nxp_spifi_wait_idle(SPIFI_Type *base, uint32_t timeout)
{
	int64_t end_time = k_uptime_get() + timeout;

	while ((SPIFI_GetStatusFlag(base) & SPIFI_STAT_CMD_MASK) != 0U) {
		if (k_uptime_get() >= end_time) {
			return -ETIMEDOUT;
		}
		k_busy_wait(1);
	}

	return 0;
}

#if defined(CONFIG_MSPI_MEMMAP)
static int mspi_nxp_spifi_memmap_config(const struct device *dev,
					const struct mspi_dev_id *dev_id,
					const struct mspi_memmap_cfg *cfg)
{
	const struct mspi_nxp_spifi_config *config = dev->config;
	struct mspi_nxp_spifi_data *data = dev->data;
	const struct mspi_nxp_spifi_mode *mode = &spifi_modes[data->io_mode];
	const struct mspi_dev_cfg *cmd_cfg = &data->mem_cmd_cfg;

	if (data->dev_id != dev_id) {
		return -ESTALE;
	}
	if (!cfg->enable) {
		mspi_nxp_spifi_memmap_enable(dev, false);
		data->memmap_cfg.enable = false;
		return 0;
	}
	if (cfg->permission != MSPI_MEMMAP_READ_ONLY) {
		return -ENOTSUP;
	}
	if (cfg->size == 0U || cfg->address_offset >= config->memmap_size ||
	    cfg->size > config->memmap_size - cfg->address_offset) {
		return -EINVAL;
	}
	if (data->endian != MSPI_XFER_BIG_ENDIAN || cmd_cfg->cmd_length > 1U ||
	    cmd_cfg->addr_length > 4U ||
	    (cmd_cfg->cmd_length == 0U && cmd_cfg->addr_length < 3U) ||
	    (cmd_cfg->cmd_length == 1U && cmd_cfg->read_cmd > UINT8_MAX) ||
	    cmd_cfg->rx_dummy % mode->dummy_cycles_per_byte != 0U ||
	    cmd_cfg->rx_dummy / mode->dummy_cycles_per_byte > 7U) {
		return -ENOTSUP;
	}
	if (cmd_cfg->addr_length < 4U) {
		uint32_t addr_limit = BIT(cmd_cfg->addr_length * 8U);

		if (cfg->address_offset >= addr_limit ||
		    cfg->size > addr_limit - cfg->address_offset) {
			return -ENOTSUP;
		}
	}

	data->mem_cmd = (spifi_command_t) {
		.type = mspi_nxp_spifi_command_type(cmd_cfg->cmd_length, cmd_cfg->addr_length),
		.opcode = (uint8_t)cmd_cfg->read_cmd,
		.direction = kSPIFI_DataInput,
		.intermediateBytes = (uint8_t)(cmd_cfg->rx_dummy / mode->dummy_cycles_per_byte),
		.format = mode->format,
	};
	mspi_nxp_spifi_memmap_enable(dev, true);
	data->memmap_cfg = *cfg;

	return 0;
}
#endif

static int mspi_nxp_spifi_transceive(const struct device *dev,
				     const struct mspi_dev_id *dev_id,
				     const struct mspi_xfer *xfer)
{
	const struct mspi_nxp_spifi_config *config = dev->config;
	struct mspi_nxp_spifi_data *data = dev->data;
	const struct mspi_nxp_spifi_mode *mode = &spifi_modes[data->io_mode];
	SPIFI_Type *base = config->base;
	spifi_command_t command;
	int ret;

	if (data->dev_id != dev_id) {
		return -ESTALE;
	}

	ret = mspi_nxp_spifi_check_xfer(xfer, mode);
	if (ret != 0) {
		return ret;
	}

	for (uint32_t i = 0; i < xfer->num_packet; i++) {
		const struct mspi_xfer_packet *packet = &xfer->packets[i];

		mspi_nxp_spifi_prepare_cmd(xfer, packet, mode, &command);
		SPIFI_SetCommandAddress(base, MSPI_NXP_SPIFI_ADDRESS_SWAP(packet->address,
									  xfer->addr_length,
									  data->endian));
		SPIFI_SetCommand(base, &command);

		for (uint32_t j = 0; j < packet->num_bytes; j++) {
			if (packet->dir == MSPI_RX) {
				packet->data_buf[j] = SPIFI_ReadDataByte(base);
			} else {
				SPIFI_WriteDataByte(base, packet->data_buf[j]);
			}
		}

		ret = mspi_nxp_spifi_wait_idle(base, xfer->timeout);
		if (ret != 0) {
			LOG_ERR("SPIFI transfer timed out");
			return ret;
		}
	}

	return 0;
}

static int mspi_nxp_spifi_get_channel_status(const struct device *dev, uint8_t channel)
{
	const struct mspi_nxp_spifi_config *config = dev->config;
	struct mspi_nxp_spifi_data *data = dev->data;
	SPIFI_Type *base = config->base;

	ARG_UNUSED(channel);

	if ((SPIFI_GetStatusFlag(base) & SPIFI_STAT_CMD_MASK) != 0U) {
		return -EBUSY;
	}

	data->dev_id = NULL;
	if (IS_ENABLED(CONFIG_MULTITHREADING)) {
		k_mutex_unlock(&data->lock);
	}

	return 0;
}

static int mspi_nxp_spifi_init(const struct device *dev)
{
	const struct mspi_nxp_spifi_config *config = dev->config;
	struct mspi_nxp_spifi_data *data = dev->data;
	int ret;

	if (config->num_periph > 1U) {
		return -ENOTSUP;
	}
	if (IS_ENABLED(CONFIG_MULTITHREADING)) {
		k_mutex_init(&data->lock);
	}
	if (!device_is_ready(config->clock_dev)) {
		LOG_ERR("SPIFI clock controller is not ready");
		return -ENODEV;
	}
	ret = pinctrl_apply_state(config->pinctrl, PINCTRL_STATE_DEFAULT);
	if (ret != 0) {
		LOG_ERR("Failed to configure SPIFI pins: %d", ret);
		return ret;
	}
	ret = clock_control_set_rate(config->clock_dev, config->clock_subsys,
				     (clock_control_subsys_rate_t)(uintptr_t)config->max_freq);
	if (ret != 0) {
		LOG_ERR("Failed to configure SPIFI clock: %d", ret);
		return ret;
	}
	ret = clock_control_on(config->clock_dev, config->clock_subsys);
	if (ret != 0) {
		return ret;
	}
	data->max_freq = config->max_freq;
	data->io_mode = MSPI_IO_MODE_SINGLE;
	data->cpp = MSPI_CPP_MODE_0;
	data->endian = MSPI_XFER_BIG_ENDIAN;
	mspi_nxp_spifi_hw_init(dev);

	return 0;
}

static DEVICE_API(mspi, mspi_nxp_spifi_api) = {
	.config = mspi_nxp_spifi_configure,
	.dev_config = mspi_nxp_spifi_dev_config,
	.get_channel_status = mspi_nxp_spifi_get_channel_status,
	.transceive = mspi_nxp_spifi_transceive,
#if defined(CONFIG_MSPI_MEMMAP)
	.memmap_config = mspi_nxp_spifi_memmap_config,
#endif
};

#if defined(CONFIG_MSPI_MEMMAP)
#define MSPI_NXP_SPIFI_MEMMAP_INIT(inst)						\
	IF_ENABLED(DT_INST_REG_HAS_IDX(inst, 1),					\
		   (.memmap_base = DT_INST_REG_ADDR_BY_IDX(inst, 1),			\
		    .memmap_size = DT_INST_REG_SIZE_BY_IDX(inst, 1),))
#else
#define MSPI_NXP_SPIFI_MEMMAP_INIT(inst)
#endif

#define MSPI_NXP_SPIFI_INIT(inst)						\
	PINCTRL_DT_INST_DEFINE(inst);						\
	static const struct mspi_nxp_spifi_config spifi_config_##inst = {	\
		.base = (SPIFI_Type *)DT_INST_REG_ADDR(inst),			\
		.pinctrl = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),		\
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(inst)),		\
		.clock_subsys = (clock_control_subsys_t)(uintptr_t)		\
			DT_INST_CLOCKS_CELL(inst, name),				\
		.max_freq = DT_INST_PROP(inst, clock_frequency),		\
		.num_periph = DT_INST_CHILD_NUM(inst),				\
		.disable_speculative_prefetch =					\
			DT_INST_PROP_OR(inst, nxp_disable_speculative_prefetch, 0),	\
		.disable_cache_prefetch =					\
			DT_INST_PROP_OR(inst, nxp_disable_cache_prefetch, 0),	\
		MSPI_NXP_SPIFI_MEMMAP_INIT(inst)				\
	};									\
	static struct mspi_nxp_spifi_data spifi_data_##inst;			\
	DEVICE_DT_INST_DEFINE(inst, mspi_nxp_spifi_init, NULL,			\
			      &spifi_data_##inst, &spifi_config_##inst,		\
			      POST_KERNEL, CONFIG_MSPI_INIT_PRIORITY,		\
			      &mspi_nxp_spifi_api);

DT_INST_FOREACH_STATUS_OKAY(MSPI_NXP_SPIFI_INIT)
