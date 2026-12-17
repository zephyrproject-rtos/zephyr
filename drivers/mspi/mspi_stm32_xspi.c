/*
 * Copyright (c) 2025 EXALT Technologies.
 * Copyright (c) 2026 Filip Stojanovic <filipembedded@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 *
 * MSPI flash controller driver for stm32 series with multi-SPI peripherals
 * This driver is based on the stm32Cube HAL XSPI driver, either the legacy
 * STM32Cube generation or the STM32Cube2 (HAL2) one (CONFIG_STM32_HAL2,
 * e.g. STM32C5). The HAL-specific code is confined to the HAL adapter
 * functions at the top of this file; the shared logic never touches a HAL
 * name.
 *
 */

#define DT_DRV_COMPAT st_stm32_xspi_controller

#include <zephyr/cache.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/clock_control/stm32_clock_control.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/drivers/mspi.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/dma/dma_stm32.h>
#include <zephyr/drivers/dma.h>
#include <stm32_ll_dma.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/pm/policy.h>
#include <zephyr/irq.h>
#ifndef CONFIG_STM32_HAL2
#include <stm32_bitops.h>
#endif
#include "mspi_stm32.h"

LOG_MODULE_REGISTER(mspi_stm32_xspi, CONFIG_MSPI_LOG_LEVEL);

/* HAL2 I/O functions take an explicit timeout; same value the legacy HAL
 * uses for HAL_XSPI_TIMEOUT_DEFAULT_VALUE.
 */
#define MSPI_STM32_XSPI_TIMEOUT_MS 5000U

enum mspi_stm32_xspi_cmd_type {
	MSPI_STM32_XSPI_CMD_COMMON_CFG,
	MSPI_STM32_XSPI_CMD_READ_CFG,
	MSPI_STM32_XSPI_CMD_WRITE_CFG,
};

/*
 * HAL-neutral description of a regular command: the shared logic fills this
 * structure and mspi_stm32_xspi_send_cmd() translates it to the HAL command
 * type, so the HAL structure fields never leak into the shared code.
 */
struct mspi_stm32_xspi_cmd {
	enum mspi_stm32_xspi_cmd_type op_type;
	uint32_t instruction;
	uint32_t addr;
	/* Address bytes; 0 = no address phase */
	uint8_t addr_length;
	uint32_t dummy_cycles;
	uint32_t num_bytes;
	/* true = no data phase; num_bytes == 0 alone keeps an active
	 * zero-length data phase (required by the autopolling path).
	 */
	bool data_none;
};

static void xspi_lock_thread(const struct device *dev)
{
	struct mspi_stm32_data *dev_data = dev->data;

	k_sem_take(&dev_data->thread_sem, K_FOREVER);
}

static void xspi_unlock_thread(const struct device *dev)
{
	struct mspi_stm32_data *dev_data = dev->data;

	k_sem_give(&dev_data->thread_sem);
}

static uint32_t mspi_stm32_xspi_compute_prescaler(const struct mspi_stm32_conf *dev_cfg,
						  struct mspi_stm32_data *dev_data,
						  uint32_t ahb_clock_freq)
{
	uint32_t prescaler = MSPI_STM32_CLOCK_PRESCALER_MIN;

	for (; prescaler <= MSPI_STM32_CLOCK_PRESCALER_MAX; prescaler++) {
		dev_data->dev_cfg.freq = MSPI_STM32_CLOCK_COMPUTE(ahb_clock_freq, prescaler);
		if (dev_data->dev_cfg.freq <= dev_cfg->mspicfg.max_freq) {
			break;
		}
	}
	__ASSERT_NO_MSG(prescaler <= MSPI_STM32_CLOCK_PRESCALER_MAX);

	return prescaler;
}

/* Zephyr-side DMA channel setup, common to both HAL generations */
static int mspi_stm32_xspi_dma_stream_setup(void *hdma, struct stm32_stream *dma_stream)
{
	int ret;

	if (!device_is_ready(dma_stream->dev)) {
		LOG_ERR("DMA %s device not ready", dma_stream->dev->name);
		return -ENODEV;
	}

	dma_stream->cfg.user_data = hdma;
	/* This field is used to inform driver that it is overridden */
	dma_stream->cfg.linked_channel = STM32_DMA_HAL_OVERRIDE;
	ret = dma_config(dma_stream->dev, dma_stream->channel, &dma_stream->cfg);
	if (ret != 0) {
		LOG_ERR("Failed to configure DMA channel %d", dma_stream->channel);
		return ret;
	}

	if (dma_stream->cfg.source_data_size != dma_stream->cfg.dest_data_size) {
		LOG_ERR("DMA Source and destination data sizes not aligned");
		return -EINVAL;
	}

	return 0;
}

#if defined(CONFIG_STM32_HAL2)

/**
 * @brief Gives hal_xspi_regular_cmd_t with all parameters set except instruction, addr, size_byte
 */
static hal_xspi_regular_cmd_t mspi_stm32_xspi_prepare_cmd(uint8_t cfg_mode, uint8_t cfg_rate)
{
	/* Command empty structure: all-zero fields are valid HAL2 enum values
	 * (NONE / 8BIT / DISABLED).
	 */
	hal_xspi_regular_cmd_t cmd_tmp = {0};

	cmd_tmp.operation_type = HAL_XSPI_OPERATION_COMMON_CFG;
	cmd_tmp.instruction_width =
		((cfg_mode == MSPI_IO_MODE_OCTAL) && (cfg_rate != MSPI_DATA_RATE_S_D_D))
			? HAL_XSPI_INSTRUCTION_16BIT
			: HAL_XSPI_INSTRUCTION_8BIT;
	cmd_tmp.instruction_dtr_mode_status = (cfg_rate == MSPI_DATA_RATE_DUAL)
						      ? HAL_XSPI_INSTRUCTION_DTR_ENABLED
						      : HAL_XSPI_INSTRUCTION_DTR_DISABLED;

	cmd_tmp.alternate_bytes_mode = HAL_XSPI_ALTERNATE_BYTES_NONE;
	cmd_tmp.addr_dtr_mode_status =
		((cfg_rate == MSPI_DATA_RATE_DUAL) || (cfg_rate == MSPI_DATA_RATE_S_D_D)) ?
		HAL_XSPI_ADDR_DTR_ENABLED : HAL_XSPI_ADDR_DTR_DISABLED;
	/* addr_width must be set to 32bits for init and mem config phase */
	cmd_tmp.addr_width = HAL_XSPI_ADDR_32BIT;
	cmd_tmp.data_dtr_mode_status =
		((cfg_rate == MSPI_DATA_RATE_DUAL) || (cfg_rate == MSPI_DATA_RATE_S_D_D)) ?
		HAL_XSPI_DATA_DTR_ENABLED : HAL_XSPI_DATA_DTR_DISABLED;
	cmd_tmp.dqs_mode_status =
		((cfg_rate == MSPI_DATA_RATE_DUAL) || (cfg_rate == MSPI_DATA_RATE_S_D_D)) ?
		HAL_XSPI_DQS_ENABLED : HAL_XSPI_DQS_DISABLED;

	switch (cfg_mode) {
	case MSPI_IO_MODE_HEX_8_8_16:
		/* No 16-line data phase on this XSPI generation: use 8 lines,
		 * matching the legacy driver fallback.
		 */
	case MSPI_IO_MODE_OCTAL:
		cmd_tmp.instruction_mode = HAL_XSPI_INSTRUCTION_8LINES;
		cmd_tmp.addr_mode = HAL_XSPI_ADDR_8LINES;
		cmd_tmp.data_mode = HAL_XSPI_REGULAR_DATA_8LINES;
		break;

	case MSPI_IO_MODE_QUAD:
		cmd_tmp.instruction_mode = HAL_XSPI_INSTRUCTION_4LINES;
		cmd_tmp.addr_mode = HAL_XSPI_ADDR_4LINES;
		cmd_tmp.data_mode = HAL_XSPI_REGULAR_DATA_4LINES;
		break;

	case MSPI_IO_MODE_QUAD_1_4_4:
		cmd_tmp.instruction_mode = HAL_XSPI_INSTRUCTION_1LINE;
		cmd_tmp.addr_mode = HAL_XSPI_ADDR_4LINES;
		cmd_tmp.data_mode = HAL_XSPI_REGULAR_DATA_4LINES;
		break;

	case MSPI_IO_MODE_QUAD_1_1_4:
		cmd_tmp.instruction_mode = HAL_XSPI_INSTRUCTION_1LINE;
		cmd_tmp.addr_mode = HAL_XSPI_ADDR_1LINE;
		cmd_tmp.data_mode = HAL_XSPI_REGULAR_DATA_4LINES;
		break;

	case MSPI_IO_MODE_DUAL:
		cmd_tmp.instruction_mode = HAL_XSPI_INSTRUCTION_2LINES;
		cmd_tmp.addr_mode = HAL_XSPI_ADDR_2LINES;
		cmd_tmp.data_mode = HAL_XSPI_REGULAR_DATA_2LINES;
		break;

	case MSPI_IO_MODE_DUAL_1_2_2:
		cmd_tmp.instruction_mode = HAL_XSPI_INSTRUCTION_1LINE;
		cmd_tmp.addr_mode = HAL_XSPI_ADDR_2LINES;
		cmd_tmp.data_mode = HAL_XSPI_REGULAR_DATA_2LINES;
		break;

	case MSPI_IO_MODE_DUAL_1_1_2:
		cmd_tmp.instruction_mode = HAL_XSPI_INSTRUCTION_1LINE;
		cmd_tmp.addr_mode = HAL_XSPI_ADDR_1LINE;
		cmd_tmp.data_mode = HAL_XSPI_REGULAR_DATA_2LINES;
		break;

	default:
		cmd_tmp.instruction_mode = HAL_XSPI_INSTRUCTION_1LINE;
		cmd_tmp.addr_mode = HAL_XSPI_ADDR_1LINE;
		cmd_tmp.data_mode = HAL_XSPI_REGULAR_DATA_1LINE;
		break;
	}

	return cmd_tmp;
}

static int mspi_stm32_xspi_send_cmd(const struct device *dev, uint8_t io_mode, uint8_t data_rate,
				    const struct mspi_stm32_xspi_cmd *cmd)
{
	struct mspi_stm32_data *dev_data = dev->data;
	hal_xspi_regular_cmd_t hal_cmd = mspi_stm32_xspi_prepare_cmd(io_mode, data_rate);

	switch (cmd->op_type) {
	case MSPI_STM32_XSPI_CMD_READ_CFG:
		hal_cmd.operation_type = HAL_XSPI_OPERATION_READ_CFG;
		break;
	case MSPI_STM32_XSPI_CMD_WRITE_CFG:
		hal_cmd.operation_type = HAL_XSPI_OPERATION_WRITE_CFG;
		break;
	default:
		/* prepare_cmd already selected the common configuration */
		break;
	}

	hal_cmd.instruction = cmd->instruction;
	hal_cmd.addr = cmd->addr;
	hal_cmd.dummy_cycle = cmd->dummy_cycles;
	hal_cmd.size_byte = cmd->num_bytes;

	if (cmd->addr_length == 0U) {
		hal_cmd.addr_mode = HAL_XSPI_ADDR_NONE;
	} else if ((cmd->op_type == MSPI_STM32_XSPI_CMD_COMMON_CFG) ||
		   (data_rate == MSPI_DATA_RATE_SINGLE)) {
		/* READ_CFG/WRITE_CFG at DTR rates keep the 32-bit width
		 * set by prepare_cmd.
		 */
		hal_cmd.addr_width = (cmd->addr_length == 4U) ? HAL_XSPI_ADDR_32BIT
							      : HAL_XSPI_ADDR_24BIT;
	}

	if (cmd->data_none) {
		hal_cmd.data_mode = HAL_XSPI_REGULAR_DATA_NONE;
	}

	if (HAL_XSPI_SendRegularCmd(&dev_data->hmspi.xspi, &hal_cmd,
				    MSPI_STM32_XSPI_TIMEOUT_MS) != HAL_OK) {
		return -EIO;
	}

	return 0;
}

/**
 * @brief Checks if the flash is currently operating in memory-mapped mode.
 */
static bool mspi_stm32_xspi_is_memorymap(const struct device *dev)
{
	struct mspi_stm32_data *dev_data = dev->data;

	return HAL_XSPI_GetState(&dev_data->hmspi.xspi) == HAL_XSPI_STATE_MEMORY_MAPPED_ACTIVE;
}

/**
 * @brief Sets the device back in indirect mode.
 */
static int mspi_stm32_xspi_memmap_off(const struct device *controller)
{
	struct mspi_stm32_data *dev_data = controller->data;
	hal_status_t hal_ret;

	hal_ret = HAL_XSPI_StopMemoryMappedMode(&dev_data->hmspi.xspi);
	if (hal_ret != HAL_OK) {
		LOG_ERR("MemMapped stop failed: %x", hal_ret);
		return -EIO;
	}
	return 0;
}

/* Enables the memory-mapping */
static int mspi_stm32_xspi_memmap_start(const struct device *controller)
{
	struct mspi_stm32_data *dev_data = controller->data;
	hal_xspi_memory_mapped_config_t s_mem_mapped_cfg;

	s_mem_mapped_cfg.timeout_activation = HAL_XSPI_TIMEOUT_DISABLE;
	s_mem_mapped_cfg.timeout_period_cycle = 0U;
	if (HAL_XSPI_StartMemoryMappedMode(&dev_data->hmspi.xspi, &s_mem_mapped_cfg) != HAL_OK) {
		return -EIO;
	}

	return 0;
}

static int mspi_stm32_xspi_autopoll_start(const struct device *dev, uint8_t match_value,
					  uint8_t match_mask)
{
	struct mspi_stm32_data *dev_data = dev->data;
	hal_xspi_auto_polling_config_t s_config = {0};

	/* Set the match to check if the bit is Reset */
	s_config.match_value = match_value;
	s_config.match_mask = match_mask;

	s_config.match_mode = HAL_XSPI_MATCH_MODE_AND;
	s_config.interval_cycle = MSPI_NOR_AUTO_POLLING_INTERVAL;
	s_config.automatic_stop_status = HAL_XSPI_AUTOMATIC_STOP_ENABLED;

	if (HAL_XSPI_ExecRegularAutoPoll_IT(&dev_data->hmspi.xspi, &s_config) != HAL_OK) {
		return -EIO;
	}

	return 0;
}

static int mspi_stm32_xspi_abort(const struct device *dev)
{
	struct mspi_stm32_data *dev_data = dev->data;

	if (HAL_XSPI_Abort(&dev_data->hmspi.xspi, MSPI_STM32_XSPI_TIMEOUT_MS) != HAL_OK) {
		return -EIO;
	}

	return 0;
}

static bool mspi_stm32_xspi_is_busy(const struct device *dev)
{
	struct mspi_stm32_data *dev_data = dev->data;

	return HAL_XSPI_IsActiveFlag(&dev_data->hmspi.xspi, HAL_XSPI_FLAG_BUSY) ==
	       HAL_XSPI_FLAG_ACTIVE;
}

static int mspi_hal_init(const struct mspi_stm32_conf *dev_cfg, struct mspi_stm32_data *dev_data,
			 uint32_t ahb_clock_freq)
{
	hal_xspi_config_t hal_cfg = {0};
	uint32_t prescaler =
		mspi_stm32_xspi_compute_prescaler(dev_cfg, dev_data, ahb_clock_freq);

	/* The hal_xspi_t instance values are the XSPI register base addresses */
	if (HAL_XSPI_Init(&dev_data->hmspi.xspi, (hal_xspi_t)(uintptr_t)dev_cfg->base) !=
	    HAL_OK) {
		LOG_ERR("MSPI Init failed");
		return -EIO;
	}

	hal_cfg.memory.mode = HAL_XSPI_MEMORY_SINGLE;
	hal_cfg.memory.type = (hal_xspi_memory_type_t)dev_cfg->mem_type;
	/* The HAL2 memory size values are the DCR1 DEVSIZE field content,
	 * while mem_size holds the raw DEVSIZE value.
	 */
	hal_cfg.memory.size_bit =
		(hal_xspi_memory_size_t)(dev_cfg->mem_size << XSPI_DCR1_DEVSIZE_Pos);
	hal_cfg.memory.wrap_size_byte = HAL_XSPI_WRAP_NOT_SUPPORTED;
	hal_cfg.memory.cs_boundary = (hal_xspi_cs_boundary_t)dev_cfg->cs_boundary;
	hal_cfg.timing.clk_prescaler = prescaler;
	hal_cfg.timing.shift = dev_cfg->ssht_enable ? HAL_XSPI_SAMPLE_SHIFT_HALFCYCLE
						    : HAL_XSPI_SAMPLE_SHIFT_NONE;
	hal_cfg.timing.hold = HAL_XSPI_DELAY_HOLD_NONE;
	hal_cfg.timing.cs_high_time_cycle = 1U;
	hal_cfg.timing.cs_refresh_time_cycle = dev_cfg->refresh;
	hal_cfg.timing.dlyb_state = HAL_XSPI_DLYB_ON;

	if (HAL_XSPI_SetConfig(&dev_data->hmspi.xspi, &hal_cfg) != HAL_OK) {
		LOG_ERR("MSPI SetConfig failed");
		return -EIO;
	}

	if (HAL_XSPI_SetFifoThreshold(&dev_data->hmspi.xspi, MSPI_STM32_FIFO_THRESHOLD) !=
	    HAL_OK) {
		LOG_ERR("MSPI FIFO threshold config failed");
		return -EIO;
	}

	LOG_DBG("MSPI Init'd");
	return 0;
}

static int mspi_configure_delay_block(struct mspi_stm32_data *dev_data)
{
#if defined(DLYB_XSPI1) || defined(DLYB_XSPI2)
	uint32_t max_clock_phase;

	/* Delay the sampling clock by a quarter of the output clock period,
	 * as the legacy HAL does with PhaseSel = period / 4.
	 */
	if (HAL_XSPI_DLYB_CalculateMaxClockPhase(&dev_data->hmspi.xspi, &max_clock_phase) !=
	    HAL_OK) {
		LOG_ERR("XSPI DelayBlock failed");
		return -EIO;
	}

	if (HAL_XSPI_DLYB_SetConfigDelay(&dev_data->hmspi.xspi, max_clock_phase / 4U) != HAL_OK) {
		LOG_ERR("XSPI DelayBlock failed");
		return -EIO;
	}

	/* The calls above restore the delay block to the state they found it
	 * in, which is disabled out of reset, so enable it explicitly.
	 */
	if (HAL_XSPI_DLYB_Enable(&dev_data->hmspi.xspi) != HAL_OK) {
		LOG_ERR("XSPI DelayBlock enable failed");
		return -EIO;
	}

	LOG_DBG("Delay Block Init");
#endif
	return 0;
}

static int mspi_stm32_xspi_dma_init(hal_dma_handle_t *hdma, struct stm32_stream *dma_stream)
{
	hal_dma_src_addr_increment_t source_addr_adj;
	hal_dma_dest_addr_increment_t dest_addr_adj;
	int ret;

	/*
	 * DMA configuration
	 * Due to use of XSPI HAL API in current driver,
	 * both HAL and Zephyr DMA drivers should be configured.
	 * The required configuration for Zephyr DMA driver should only provide
	 * the minimum information to inform the DMA slot will be in used and
	 * how to route callbacks.
	 */
	ret = mspi_stm32_xspi_dma_stream_setup(hdma, dma_stream);
	if (ret != 0) {
		return ret;
	}

	/*
	 * HAL expects a valid DMA channel.
	 * The channel is from 0 to 7 because of the STM32_DMA_STREAM_OFFSET
	 * in the dma_stm32 driver. The hal_dma_channel_t values are the DMA
	 * channel register base addresses.
	 */
	if (HAL_DMA_Init(hdma, (hal_dma_channel_t)(uint32_t)LL_DMA_GET_CHANNEL_INSTANCE(
					 dma_stream->reg, dma_stream->channel)) != HAL_OK) {
		LOG_ERR("XSPI DMA Init failed");
		return -EIO;
	}

	source_addr_adj = dma_stream->src_addr_increment ?
		HAL_DMA_SRC_ADDR_INCREMENTED : HAL_DMA_SRC_ADDR_FIXED;
	dest_addr_adj = dma_stream->dst_addr_increment ?
		HAL_DMA_DEST_ADDR_INCREMENTED : HAL_DMA_DEST_ADDR_FIXED;

	ret = dma_stm32_configure_zcfg(dma_stream->dev, &dma_stream->cfg, hdma,
				       source_addr_adj, dest_addr_adj);
	if (ret < 0) {
		return ret;
	}

	LOG_DBG("XSPI with DMA transfer");
	return 0;
}

static int mspi_stm32_xspi_dma_link_tx(struct mspi_stm32_data *dev_data)
{
	if (HAL_XSPI_SetTxDMA(&dev_data->hmspi.xspi, &dev_data->hdma_tx) != HAL_OK) {
		return -EIO;
	}

	return 0;
}

static int mspi_stm32_xspi_dma_link_rx(struct mspi_stm32_data *dev_data)
{
	if (HAL_XSPI_SetRxDMA(&dev_data->hmspi.xspi, &dev_data->hdma_rx) != HAL_OK) {
		return -EIO;
	}

	return 0;
}

#else /* CONFIG_STM32_HAL2 */

/**
 * @brief Gives XSPI_RegularCmdTypeDef with all parameters set except Instruction, Address, NbData
 */
static XSPI_RegularCmdTypeDef mspi_stm32_xspi_prepare_cmd(uint8_t cfg_mode, uint8_t cfg_rate)
{
	/* Command empty structure */
	XSPI_RegularCmdTypeDef cmd_tmp = {0};

	cmd_tmp.OperationType = HAL_XSPI_OPTYPE_COMMON_CFG;
	cmd_tmp.InstructionWidth =
		((cfg_mode == MSPI_IO_MODE_OCTAL) && (cfg_rate != MSPI_DATA_RATE_S_D_D))
			? HAL_XSPI_INSTRUCTION_16_BITS
			: HAL_XSPI_INSTRUCTION_8_BITS;
	cmd_tmp.InstructionDTRMode = (cfg_rate == MSPI_DATA_RATE_DUAL)
					     ? HAL_XSPI_INSTRUCTION_DTR_ENABLE
					     : HAL_XSPI_INSTRUCTION_DTR_DISABLE;

	cmd_tmp.AlternateBytesMode = HAL_XSPI_ALT_BYTES_NONE;
	cmd_tmp.AddressDTRMode =
		((cfg_rate == MSPI_DATA_RATE_DUAL) || (cfg_rate == MSPI_DATA_RATE_S_D_D)) ?
		HAL_XSPI_ADDRESS_DTR_ENABLE : HAL_XSPI_ADDRESS_DTR_DISABLE;
	cmd_tmp.DataDTRMode = ((cfg_rate == MSPI_DATA_RATE_DUAL) ||
				(cfg_rate == MSPI_DATA_RATE_S_D_D)) ?
				HAL_XSPI_DATA_DTR_ENABLE
				: HAL_XSPI_DATA_DTR_DISABLE;
	/* AddressWidth must be set to 32bits for init and mem config phase */
	cmd_tmp.AddressWidth = HAL_XSPI_ADDRESS_32_BITS;
	cmd_tmp.DataDTRMode =
		((cfg_rate == MSPI_DATA_RATE_DUAL) || (cfg_rate == MSPI_DATA_RATE_S_D_D)) ?
		HAL_XSPI_DATA_DTR_ENABLE : HAL_XSPI_DATA_DTR_DISABLE;
	cmd_tmp.DQSMode =
		((cfg_rate == MSPI_DATA_RATE_DUAL) || (cfg_rate == MSPI_DATA_RATE_S_D_D)) ?
		HAL_XSPI_DQS_ENABLE : HAL_XSPI_DQS_DISABLE;

#ifdef XSPI_CCR_SIOO
	cmd_tmp.SIOOMode = HAL_XSPI_SIOO_INST_EVERY_CMD;
#endif /* XSPI_CCR_SIOO */

	switch (cfg_mode) {
	case MSPI_IO_MODE_HEX_8_8_16:
		cmd_tmp.InstructionMode = HAL_XSPI_INSTRUCTION_8_LINES;
		cmd_tmp.AddressMode = HAL_XSPI_ADDRESS_8_LINES;
#ifdef HAL_XSPI_DATA_16_LINES
		cmd_tmp.DataMode = HAL_XSPI_DATA_16_LINES;
#else
		cmd_tmp.DataMode = HAL_XSPI_DATA_8_LINES;
#endif
		break;

	case MSPI_IO_MODE_OCTAL:
		cmd_tmp.InstructionMode = HAL_XSPI_INSTRUCTION_8_LINES;
		cmd_tmp.AddressMode = HAL_XSPI_ADDRESS_8_LINES;
		cmd_tmp.DataMode = HAL_XSPI_DATA_8_LINES;
		break;

	case MSPI_IO_MODE_QUAD:
		cmd_tmp.InstructionMode = HAL_XSPI_INSTRUCTION_4_LINES;
		cmd_tmp.AddressMode = HAL_XSPI_ADDRESS_4_LINES;
		cmd_tmp.DataMode = HAL_XSPI_DATA_4_LINES;
		break;

	case MSPI_IO_MODE_QUAD_1_4_4:
		cmd_tmp.InstructionMode = HAL_XSPI_INSTRUCTION_1_LINE;
		cmd_tmp.AddressMode = HAL_XSPI_ADDRESS_4_LINES;
		cmd_tmp.DataMode = HAL_XSPI_DATA_4_LINES;
		break;

	case MSPI_IO_MODE_QUAD_1_1_4:
		cmd_tmp.InstructionMode = HAL_XSPI_INSTRUCTION_1_LINE;
		cmd_tmp.AddressMode = HAL_XSPI_ADDRESS_1_LINE;
		cmd_tmp.DataMode = HAL_XSPI_DATA_4_LINES;
		break;

	case MSPI_IO_MODE_DUAL:
		cmd_tmp.InstructionMode = HAL_XSPI_INSTRUCTION_2_LINES;
		cmd_tmp.AddressMode = HAL_XSPI_ADDRESS_2_LINES;
		cmd_tmp.DataMode = HAL_XSPI_DATA_2_LINES;
		break;

	case MSPI_IO_MODE_DUAL_1_2_2:
		cmd_tmp.InstructionMode = HAL_XSPI_INSTRUCTION_1_LINE;
		cmd_tmp.AddressMode = HAL_XSPI_ADDRESS_2_LINES;
		cmd_tmp.DataMode = HAL_XSPI_DATA_2_LINES;
		break;

	case MSPI_IO_MODE_DUAL_1_1_2:
		cmd_tmp.InstructionMode = HAL_XSPI_INSTRUCTION_1_LINE;
		cmd_tmp.AddressMode = HAL_XSPI_ADDRESS_1_LINE;
		cmd_tmp.DataMode = HAL_XSPI_DATA_2_LINES;
		break;

	default:
		cmd_tmp.InstructionMode = HAL_XSPI_INSTRUCTION_1_LINE;
		cmd_tmp.AddressMode = HAL_XSPI_ADDRESS_1_LINE;
		cmd_tmp.DataMode = HAL_XSPI_DATA_1_LINE;
		break;
	}

	return cmd_tmp;
}

static int mspi_stm32_xspi_send_cmd(const struct device *dev, uint8_t io_mode, uint8_t data_rate,
				    const struct mspi_stm32_xspi_cmd *cmd)
{
	struct mspi_stm32_data *dev_data = dev->data;
	XSPI_RegularCmdTypeDef hal_cmd = mspi_stm32_xspi_prepare_cmd(io_mode, data_rate);

	switch (cmd->op_type) {
	case MSPI_STM32_XSPI_CMD_READ_CFG:
		hal_cmd.OperationType = HAL_XSPI_OPTYPE_READ_CFG;
		break;
	case MSPI_STM32_XSPI_CMD_WRITE_CFG:
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32wba_xspi_controller)
		return -ENOTSUP;
#else
		hal_cmd.OperationType = HAL_XSPI_OPTYPE_WRITE_CFG;
		break;
#endif
	default:
		/* prepare_cmd already selected the common configuration */
		break;
	}

	hal_cmd.Instruction = cmd->instruction;
	hal_cmd.Address = cmd->addr;
	hal_cmd.DummyCycles = cmd->dummy_cycles;
	hal_cmd.DataLength = cmd->num_bytes;

	if (cmd->addr_length == 0U) {
		hal_cmd.AddressMode = HAL_XSPI_ADDRESS_NONE;
	} else if ((cmd->op_type == MSPI_STM32_XSPI_CMD_COMMON_CFG) ||
		   (data_rate == MSPI_DATA_RATE_SINGLE)) {
		/* READ_CFG/WRITE_CFG at DTR rates keep the 32-bit width
		 * set by prepare_cmd.
		 */
		hal_cmd.AddressWidth = (cmd->addr_length == 4U) ? HAL_XSPI_ADDRESS_32_BITS
								: HAL_XSPI_ADDRESS_24_BITS;
	}

	if (cmd->data_none) {
		hal_cmd.DataMode = HAL_XSPI_DATA_NONE;
	}

	if (HAL_XSPI_Command(&dev_data->hmspi.xspi, &hal_cmd,
			     MSPI_STM32_XSPI_TIMEOUT_MS) != HAL_OK) {
		return -EIO;
	}

	return 0;
}

/**
 * @brief Checks if the flash is currently operating in memory-mapped mode.
 */
static bool mspi_stm32_xspi_is_memorymap(const struct device *dev)
{
	struct mspi_stm32_data *dev_data = dev->data;

	return stm32_reg_read_bits(&dev_data->hmspi.xspi.Instance->CR, XSPI_CR_FMODE) ==
	       XSPI_CR_FMODE;
}

/**
 * @brief Sets the device back in indirect mode.
 */
static int mspi_stm32_xspi_memmap_off(const struct device *controller)
{
	struct mspi_stm32_data *dev_data = controller->data;

	if (HAL_XSPI_Abort(&dev_data->hmspi.xspi) != HAL_OK) {
		LOG_ERR("MemMapped abort failed: %x", dev_data->hmspi.xspi.ErrorCode);
		return -EIO;
	}
	return 0;
}

/* Enables the memory-mapping */
static int mspi_stm32_xspi_memmap_start(const struct device *controller)
{
	struct mspi_stm32_data *dev_data = controller->data;
	XSPI_MemoryMappedTypeDef s_MemMappedCfg;

#ifdef XSPI_CR_NOPREF
	s_MemMappedCfg.NoPrefetchData = HAL_XSPI_AUTOMATIC_PREFETCH_ENABLE;
#ifdef XSPI_CR_NOPREF_AXI
	s_MemMappedCfg.NoPrefetchAXI = HAL_XSPI_AXI_PREFETCH_DISABLE;
#endif /* XSPI_CR_NOPREF_AXI */
#endif /* XSPI_CR_NOPREF */

	s_MemMappedCfg.TimeOutActivation = HAL_XSPI_TIMEOUT_COUNTER_DISABLE;
	if (HAL_XSPI_MemoryMapped(&dev_data->hmspi.xspi, &s_MemMappedCfg) != HAL_OK) {
		return -EIO;
	}

	return 0;
}

#if !DT_HAS_COMPAT_STATUS_OKAY(st_stm32wba_xspi_controller)
static int mspi_stm32_xspi_autopoll_start(const struct device *dev, uint8_t match_value,
					  uint8_t match_mask)
{
	struct mspi_stm32_data *dev_data = dev->data;
	XSPI_AutoPollingTypeDef s_config = {0};

	/* Set the match to check if the bit is Reset */
	s_config.MatchValue = match_value;
	s_config.MatchMask = match_mask;

	s_config.MatchMode = HAL_XSPI_MATCH_MODE_AND;
	s_config.IntervalTime = MSPI_NOR_AUTO_POLLING_INTERVAL;
	s_config.AutomaticStop = HAL_XSPI_AUTOMATIC_STOP_ENABLE;

	if (HAL_XSPI_AutoPolling_IT(&dev_data->hmspi.xspi, &s_config) != HAL_OK) {
		return -EIO;
	}

	return 0;
}

static int mspi_stm32_xspi_abort(const struct device *dev)
{
	struct mspi_stm32_data *dev_data = dev->data;

	if (HAL_XSPI_Abort(&dev_data->hmspi.xspi) != HAL_OK) {
		return -EIO;
	}

	return 0;
}
#endif /* !DT_HAS_COMPAT_STATUS_OKAY(st_stm32wba_xspi_controller) */

static bool mspi_stm32_xspi_is_busy(const struct device *dev)
{
	struct mspi_stm32_data *dev_data = dev->data;

	return HAL_XSPI_GET_FLAG(&dev_data->hmspi.xspi, HAL_XSPI_FLAG_BUSY) == SET;
}

static int mspi_hal_init(const struct mspi_stm32_conf *dev_cfg, struct mspi_stm32_data *dev_data,
			 uint32_t ahb_clock_freq)
{
	XSPI_HandleTypeDef *hxspi = &dev_data->hmspi.xspi;

	hxspi->Instance = dev_cfg->base;
	hxspi->Init.FifoThresholdByte = MSPI_STM32_FIFO_THRESHOLD;
	hxspi->Init.SampleShifting = dev_cfg->ssht_enable ? HAL_XSPI_SAMPLE_SHIFT_HALFCYCLE
							  : HAL_XSPI_SAMPLE_SHIFT_NONE;
	hxspi->Init.ChipSelectHighTimeCycle = 1;
	hxspi->Init.ClockMode = HAL_XSPI_CLOCK_MODE_0;
#if !DT_HAS_COMPAT_STATUS_OKAY(st_stm32wba_xspi_controller)
	hxspi->Init.ChipSelectBoundary = dev_cfg->cs_boundary;
#else
	hxspi->Init.MemorySelect = HAL_XSPI_CSSEL_NCS1;
#endif
#if defined(XSPI_DCR4_REFRESH)
	hxspi->Init.Refresh = dev_cfg->refresh;
#endif /* XSPI_DCR4_REFRESH */
	hxspi->Init.MemoryMode = HAL_XSPI_SINGLE_MEM;
	hxspi->Init.MemorySize = dev_cfg->mem_size;
	hxspi->Init.MemoryType = dev_cfg->mem_type;
	hxspi->Init.FreeRunningClock = HAL_XSPI_FREERUNCLK_DISABLE;
	hxspi->Init.ClockPrescaler =
		mspi_stm32_xspi_compute_prescaler(dev_cfg, dev_data, ahb_clock_freq);

#if defined(XSPI_DCR2_WRAPSIZE)
	hxspi->Init.WrapSize = HAL_XSPI_WRAP_NOT_SUPPORTED;
#endif

#if defined(CONFIG_SOC_SERIES_STM32WBAX)
	hxspi->Init.DelayBlockBypass = HAL_XSPI_DELAY_BLOCK_BYPASS;
#elif defined(XSPI_DCR1_DLYBYP)
	hxspi->Init.DelayBlockBypass = HAL_XSPI_DELAY_BLOCK_ON;
#endif /* CONFIG_SOC_SERIES_STM32WBAX */

	if (HAL_XSPI_Init(hxspi) != HAL_OK) {
		LOG_ERR("MSPI Init failed");
		return -EIO;
	}

	LOG_DBG("MSPI Init'd");
	return 0;
}

static int mspi_configure_delay_block(struct mspi_stm32_data *dev_data)
{
#if (defined(DLYB_XSPI1) || defined(DLYB_XSPI2) || defined(DLYB_OCTOSPI1) || \
	defined(DLYB_OCTOSPI2)) && !defined(CONFIG_SOC_SERIES_STM32WBAX)
	HAL_XSPI_DLYB_CfgTypeDef cfg = {0};

	(void)HAL_XSPI_DLYB_GetClockPeriod(&dev_data->hmspi.xspi, &cfg);
	cfg.PhaseSel /= 4;

	if (HAL_XSPI_DLYB_SetConfig(&dev_data->hmspi.xspi, &cfg) != HAL_OK) {
		LOG_ERR("XSPI DelayBlock failed");
		return -EIO;
	}

	LOG_DBG("Delay Block Init");
#endif
	return 0;
}

static int mspi_stm32_xspi_dma_init(DMA_HandleTypeDef *hdma, struct stm32_stream *dma_stream)
{
	int ret;
	struct dma_config hal_dma_cfg;
	uint16_t source_addr_adj, dest_addr_adj;

	/*
	 * DMA configuration
	 * Due to use of XSPI HAL API in current driver,
	 * both HAL and Zephyr DMA drivers should be configured.
	 * The required configuration for Zephyr DMA driver should only provide
	 * the minimum information to inform the DMA slot will be in used and
	 * how to route callbacks.
	 */
	ret = mspi_stm32_xspi_dma_stream_setup(hdma, dma_stream);
	if (ret != 0) {
		return ret;
	}

	hal_dma_cfg = dma_stream->cfg;
	hal_dma_cfg.source_data_size = 1U;
	hal_dma_cfg.dest_data_size = 1U;

	source_addr_adj = dma_stream->src_addr_increment ?
		DMA_ADDR_ADJ_INCREMENT : DMA_ADDR_ADJ_NO_CHANGE;
	dest_addr_adj = dma_stream->dst_addr_increment ?
		DMA_ADDR_ADJ_INCREMENT : DMA_ADDR_ADJ_NO_CHANGE;

	ret = dma_stm32_zcfg_to_halcfg(dma_stream->dev, &hal_dma_cfg, &hdma->Init,
				       source_addr_adj, dest_addr_adj);
	if (ret < 0) {
		return ret;
	}

#if defined(CONFIG_SOC_SERIES_STM32H7RSX)
	/*
	 * Assume the DMA is HPDMA because GPDMA does not have request line from XSPI.
	 * Allocate source/destination port based on transfer direction:
	 *  - XSPI is only accessible by HPDMA port 1
	 *  - SRAM is only accessible by HPDMA port 0
	 */
	if (dma_stream->cfg.channel_direction == PERIPHERAL_TO_MEMORY) {
		hdma->Init.TransferAllocatedPort = DMA_SRC_ALLOCATED_PORT1 |
						   DMA_DEST_ALLOCATED_PORT0;
	} else if (dma_stream->cfg.channel_direction == MEMORY_TO_PERIPHERAL) {
		hdma->Init.TransferAllocatedPort = DMA_SRC_ALLOCATED_PORT0 |
						   DMA_DEST_ALLOCATED_PORT1;
	} else {
		LOG_ERR("DMA direction %d is not valid", dma_stream->cfg.channel_direction);
		return -EINVAL;
	}
#else /* CONFIG_SOC_SERIES_STM32H7RSX */
	hdma->Init.TransferAllocatedPort = DMA_SRC_ALLOCATED_PORT0 |
		DMA_DEST_ALLOCATED_PORT0;
#endif /* CONFIG_SOC_SERIES_STM32H7RSX */
	/*
	 * HAL expects a valid DMA channel.
	 * The channel is from 0 to 7 because of the STM32_DMA_STREAM_OFFSET
	 * in the dma_stm32 driver
	 */
	hdma->Instance = LL_DMA_GET_CHANNEL_INSTANCE(dma_stream->reg, dma_stream->channel);

	/* Initialize DMA HAL */
	if (HAL_DMA_Init(hdma) != HAL_OK) {
		LOG_ERR("XSPI DMA Init failed");
		return -EIO;
	}

	if (HAL_DMA_ConfigChannelAttributes(hdma, DMA_CHANNEL_NPRIV) != HAL_OK) {
		LOG_ERR("XSPI DMA Init failed");
		return -EIO;
	}

	LOG_DBG("XSPI with DMA transfer");
	return 0;
}

static int mspi_stm32_xspi_dma_link_tx(struct mspi_stm32_data *dev_data)
{
	__HAL_LINKDMA(&dev_data->hmspi.xspi, hdmatx, dev_data->hdma_tx);

	return 0;
}

static int mspi_stm32_xspi_dma_link_rx(struct mspi_stm32_data *dev_data)
{
	__HAL_LINKDMA(&dev_data->hmspi.xspi, hdmarx, dev_data->hdma_rx);

	return 0;
}

#if !defined(CONFIG_SOC_SERIES_STM32H7X)
/* weak function required for HAL compilation */
__weak HAL_StatusTypeDef HAL_DMA_Abort_IT(DMA_HandleTypeDef *hdma)
{
	ARG_UNUSED(hdma);
	return HAL_OK;
}

/* weak function required for HAL compilation */
__weak HAL_StatusTypeDef HAL_DMA_Abort(DMA_HandleTypeDef *hdma)
{
	ARG_UNUSED(hdma);
	return HAL_OK;
}
#endif /* !CONFIG_SOC_SERIES_STM32H7X */

#endif /* CONFIG_STM32_HAL2 */

/**
 * @brief Sets the device in Memory-Mapped mode.
 */
static int mspi_stm32_xspi_memmap_on(const struct device *controller)
{
	struct mspi_stm32_data *dev_data = controller->data;
	int ret;

	if (mspi_stm32_xspi_is_memorymap(controller)) {
		return 0;
	}

	/* Configure in MemoryMapped mode */
	if ((dev_data->dev_cfg.io_mode == MSPI_IO_MODE_SINGLE) &&
	    (dev_data->dev_cfg.addr_length != 4U)) {
		/* OPI mode and 3-bytes address size not supported by memory */
		LOG_ERR("MSPI_IO_MODE_SINGLE in 3Bytes addressing is not supported");
		return -EIO;
	}

	struct mspi_stm32_xspi_cmd cmd = {
		.op_type = MSPI_STM32_XSPI_CMD_READ_CFG,
		.instruction = dev_data->dev_cfg.read_cmd,
		.addr_length = (dev_data->ctx.xfer.addr_length == 4U) ? 4U : 3U,
		.dummy_cycles = dev_data->dev_cfg.rx_dummy,
	};

	/* Initialize the read command */
	ret = mspi_stm32_xspi_send_cmd(controller, dev_data->dev_cfg.io_mode,
				       dev_data->dev_cfg.data_rate, &cmd);
	if (ret != 0) {
		LOG_ERR("Failed to set memory mapped mode");
		return ret;
	}

	/* Initializes the program command */
#if !DT_HAS_COMPAT_STATUS_OKAY(st_stm32wba_xspi_controller)
	cmd.op_type = MSPI_STM32_XSPI_CMD_WRITE_CFG;
	cmd.instruction = dev_data->dev_cfg.write_cmd;
	cmd.dummy_cycles = dev_data->dev_cfg.tx_dummy;
	ret = mspi_stm32_xspi_send_cmd(controller, dev_data->dev_cfg.io_mode,
				       dev_data->dev_cfg.data_rate, &cmd);
	if (ret != 0) {
		LOG_ERR("Failed to set memory mapped mode");
		return ret;
	}
#endif /* !DT_HAS_COMPAT_STATUS_OKAY(st_stm32wba_xspi_controller) */

	ret = mspi_stm32_xspi_memmap_start(controller);
	if (ret != 0) {
		LOG_ERR("Failed to enable memory mapped mode");
		return ret;
	}

	LOG_DBG("Memory mapped mode enabled");

	return ret;
}

static int mspi_stm32_xspi_context_lock(struct mspi_stm32_context *ctx,
					const struct mspi_xfer *xfer)
{
	if (k_sem_take(&ctx->lock, K_MSEC(xfer->timeout)) < 0) {
		return -EBUSY;
	}

	ctx->xfer = *xfer;
	ctx->packets_left = ctx->xfer.num_packet;
	return 0;
}

static void mspi_stm32_xspi_context_unlock(struct mspi_stm32_context *ctx)
{
	k_sem_give(&ctx->lock);
}

/**
 * Check if the MSPI bus is busy.
 *
 * @param controller MSPI controller device.
 * @return true The MSPI bus is busy.
 * @return false The MSPI bus is idle.
 */
static bool mspi_stm32_xspi_is_inp(const struct device *controller)
{
	struct mspi_stm32_data *dev_data = controller->data;

	return k_sem_count_get(&dev_data->ctx.lock) == 0;
}

static int mspi_stm32_xspi_abort_memmap_if_enabled(const struct device *dev)
{
	int ret = 0;

	if (mspi_stm32_xspi_is_memorymap(dev)) {
		ret = mspi_stm32_xspi_memmap_off(dev);
		if (ret != 0) {
			LOG_ERR("Failed to abort memory-mapped mode.");
			return ret;
		}
	}

	return ret;
}

/**
 * @brief Reads/Writes in memory mapped mode.
 *
 */
static int read_write_in_memory_map_mode(const struct device *dev,
					 const struct mspi_xfer_packet *packet)
{
	int ret;
	struct mspi_stm32_data *dev_data = dev->data;

	if (packet->data_buf == NULL) {
		LOG_ERR("data buf is null : 0x%x", packet->cmd);
		return -EIO;
	}

	xspi_lock_thread(dev);
	if (!mspi_stm32_xspi_is_memorymap(dev)) {
		ret = mspi_stm32_xspi_memmap_on(dev);
		if (ret != 0) {
			LOG_ERR("Failed to set memory mapped");
			xspi_unlock_thread(dev);
			return ret;
		}
	}
	xspi_unlock_thread(dev);

	/* The address of the Memory Mapped area includes the offset hold by the memmap-config */
	uintptr_t mmap_addr = dev_data->memmap_base_addr +
		dev_data->memmap_cfg.address_offset +
		packet->address;

	/* TODO :
	 * - check this mmap_addr does not exceed the max_mmap_addr = dev_data->memmap_base_addr +
	 * dev_data->memmap_cfg.address_offset + dev_data->memmap_cfg.size
	 * - check that the mmap_addr + packet->num_bytes does not exceed the max_mmap_addr
	 */

	if (packet->dir == MSPI_RX) {
#ifdef CONFIG_DCACHE
		/* Invalidating an un-aligned cache line is safe as data cache cannot be more
		 * recent than flash memory when reading. Compute aligned address to be safe
		 * against possibles sanity tests in data cache management functions.
		 */
		uintptr_t base = ROUND_DOWN(mmap_addr, CONFIG_DCACHE_LINE_SIZE);
		uintptr_t end = ROUND_UP(mmap_addr + packet->num_bytes, CONFIG_DCACHE_LINE_SIZE);

		sys_cache_data_invd_range((void *)base, end - base);
#endif
		LOG_INF("Memory-mapped read from 0x%08lx, len %u", mmap_addr, packet->num_bytes);
		memcpy(packet->data_buf, (void *)mmap_addr, packet->num_bytes);
		k_sleep(K_MSEC(1));
		return 0;
	}

	if (!dev_data->memmap_cfg.permission) {
		LOG_INF("Memory-mapped write from 0x%08lx, len %u", mmap_addr, packet->num_bytes);
		memcpy((void *)mmap_addr, packet->data_buf, packet->num_bytes);
		k_sleep(K_MSEC(1));
		return 0;
	}

	xspi_lock_thread(dev);
	ret = mspi_stm32_xspi_abort_memmap_if_enabled(dev);
	xspi_unlock_thread(dev);
	if (ret != 0) {
		return ret;
	}

	return -EPROTONOSUPPORT;
}

static int read_write_in_indirect_mode(const struct device *dev,
				       const struct mspi_xfer_packet *packet,
				       uint8_t access_mode)
{
	int hal_ret;
	struct mspi_stm32_data *dev_data = dev->data;

	if (packet->dir == MSPI_RX) {
		/* Receive the data */
		switch (access_mode) {
		case MSPI_ACCESS_SYNC:
			hal_ret = HAL_XSPI_Receive(&dev_data->hmspi.xspi, packet->data_buf,
						   MSPI_STM32_XSPI_TIMEOUT_MS);
			goto end;
		case MSPI_ACCESS_ASYNC:
			hal_ret = HAL_XSPI_Receive_IT(&dev_data->hmspi.xspi, packet->data_buf);
			break;
#ifdef CONFIG_MSPI_DMA
		case MSPI_ACCESS_DMA:
			uint8_t *dma_buf = k_aligned_alloc(CONFIG_MSPI_STM32_BUFFER_ALIGNMENT,
							   packet->num_bytes);

			if (dma_buf == NULL) {
				LOG_ERR("DMA buffer allocation failed");
				return -EIO;
			}

			hal_ret = HAL_XSPI_Receive_DMA(&dev_data->hmspi.xspi, dma_buf);
			if (hal_ret == HAL_OK) {
				if (k_sem_take(&dev_data->sync, K_FOREVER) < 0) {
					LOG_ERR("Failed to take sem");
					k_free(dma_buf);
					return -EIO;
				}
				memcpy(packet->data_buf, dma_buf, packet->num_bytes);
			}

			k_free(dma_buf);
			goto end;
#endif
		default:
			/* Not correct */
			hal_ret = HAL_BUSY;
			break;
		}
	} else {
		/* Transmit the data */
		switch (access_mode) {
		case MSPI_ACCESS_SYNC:
			hal_ret = HAL_XSPI_Transmit(&dev_data->hmspi.xspi, packet->data_buf,
						    MSPI_STM32_XSPI_TIMEOUT_MS);
			goto end;
		case MSPI_ACCESS_ASYNC:
			hal_ret = HAL_XSPI_Transmit_IT(&dev_data->hmspi.xspi, packet->data_buf);
			break;
#ifdef CONFIG_MSPI_DMA
		case MSPI_ACCESS_DMA:
			hal_ret = HAL_XSPI_Transmit_DMA(&dev_data->hmspi.xspi, packet->data_buf);
			break;
#endif
		default:
			/* Not correct */
			hal_ret = HAL_BUSY;
			break;
		}
	}

	if (hal_ret != HAL_OK) {
		goto end;
	}

	/* Lock again expecting the IRQ for end of Tx or Rx */
	if (k_sem_take(&dev_data->sync, K_FOREVER) < 0) {
		LOG_ERR("Failed to take sem");
		return -EIO;
	}

end:
	if (hal_ret != HAL_OK) {
		LOG_ERR("Failed to access data");
		return -EIO;
	}

	return 0;
}
/**
 * @brief Sends a Command to the NOR and Receive/Transceive data if relevant in IT or DMA mode.
 *
 */
static int mspi_stm32_xspi_access(const struct device *dev, const struct mspi_xfer_packet *packet,
				  uint8_t access_mode)
{
	int ret;
	struct mspi_stm32_data *dev_data = dev->data;

	if (access_mode == MSPI_ACCESS_MEMMAP) {
		return read_write_in_memory_map_mode(dev, packet);
	}

	if (dev_data->memmap_cfg.enable) {
		if ((packet->cmd == MSPI_NOR_CMD_WREN) || (packet->cmd == MSPI_NOR_OCMD_WREN) ||
		    (packet->cmd == MSPI_NOR_CMD_SE_4B) || (packet->cmd == MSPI_NOR_OCMD_SE) ||
		    (packet->cmd == MSPI_NOR_CMD_SE) ||
		    ((dev_data->dev_cfg.addr_length != 4U) &&
		     (dev_data->dev_cfg.io_mode == MSPI_IO_MODE_SINGLE))) {
			LOG_DBG(" MSPI_IO_MODE_SINGLE in 3Bytes addressing is not supported in "
				"memory map mode, switching to indirect mode");

			xspi_lock_thread(dev);

			ret = mspi_stm32_xspi_abort_memmap_if_enabled(dev);

			xspi_unlock_thread(dev);
			if (ret != 0) {
				return ret;
			}

			goto indirect;
		}

		if (read_write_in_memory_map_mode(dev, packet) == -EPROTONOSUPPORT) {
			goto indirect;
		}
		return 0;
	}

indirect:
	(void)pm_device_runtime_get(dev);
	/* Prevent the clocks to be stopped during the request */
	pm_policy_state_lock_get(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);

	struct mspi_stm32_xspi_cmd cmd = {
		.op_type = MSPI_STM32_XSPI_CMD_COMMON_CFG,
		.instruction = packet->cmd,
		.addr = packet->address,
		.addr_length = (dev_data->ctx.xfer.addr_length == 4U) ? 4U : 3U,
		.dummy_cycles = (packet->dir == MSPI_TX) ? dev_data->ctx.xfer.tx_dummy
							 : dev_data->ctx.xfer.rx_dummy,
		.num_bytes = packet->num_bytes,
		.data_none = (packet->num_bytes == 0U),
	};

	if (dev_data->ctx.xfer.addr_length == 0) {
		/* Commands without an address phase, e.g. RDID or WREN */
		cmd.addr_length = 0;
	}

	LOG_DBG("MSPI access Instruction 0x%x", packet->cmd);

	ret = mspi_stm32_xspi_send_cmd(dev, dev_data->dev_cfg.io_mode,
				       dev_data->dev_cfg.data_rate, &cmd);
	if ((ret != 0) || (packet->num_bytes == 0)) {
		pm_policy_state_lock_put(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
		(void)pm_device_runtime_put(dev);
		if (ret != 0) {
			LOG_ERR("Failed to send XSPI instruction");
			return -EIO;
		}
		return 0;
	}

	ret = read_write_in_indirect_mode(dev, packet, access_mode);

	/* Async path: handled in ISR callback, so skip PM release here. */
	if ((ret == 0) && (access_mode == MSPI_ACCESS_ASYNC)) {
		return 0;
	}

	pm_policy_state_lock_put(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
	(void)pm_device_runtime_put(dev);

	if (ret != 0) {
		LOG_ERR("Failed to access data");
		return -EIO;
	}

	return 0;
}

#if !DT_HAS_COMPAT_STATUS_OKAY(st_stm32wba_xspi_controller)
/* Start Automatic-Polling mode to wait until the memory is setting mask/value bit */
static int mspi_stm32_xspi_wait_auto_polling(const struct device *dev, uint8_t match_value,
					     uint8_t match_mask, uint32_t timeout_ms)
{
	struct mspi_stm32_data *dev_data = dev->data;

	(void)pm_device_runtime_get(dev);
	/* Prevent the clocks to be stopped during the request */
	pm_policy_state_lock_get(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);

	if (mspi_stm32_xspi_autopoll_start(dev, match_value, match_mask) != 0) {
		LOG_ERR("XSPI AutoPoll failed");
		pm_policy_state_lock_put(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
		(void)pm_device_runtime_put(dev);
		return -EIO;
	}

	if (k_sem_take(&dev_data->sync, K_MSEC(timeout_ms)) < 0) {
		LOG_ERR("XSPI AutoPoll wait failed");
		/* Best-effort cleanup: -EIO is returned either way, but a failed
		 * abort likely leaves the controller stuck, so make it visible.
		 */
		if (mspi_stm32_xspi_abort(dev) != 0) {
			LOG_WRN("XSPI abort after autopoll timeout failed");
		}
		k_sem_reset(&dev_data->sync);
		pm_policy_state_lock_put(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
		(void)pm_device_runtime_put(dev);
		return -EIO;
	}

	return 0;
}
#endif /* !DT_HAS_COMPAT_STATUS_OKAY(st_stm32wba_xspi_controller) */

/*
 * Reads the status reg of the device
 * Send the RDSR command (according to io_mode/data_rate)
 * Then sets the Autopolling mode with match mask/value bit.
 */
static int mspi_stm32_xspi_status_reg(const struct device *controller, const struct mspi_xfer *xfer)
{
	int ret = 0;
	struct mspi_stm32_data *dev_data = controller->data;
	struct mspi_stm32_context *ctx = &dev_data->ctx;
	uint8_t io_mode = dev_data->dev_cfg.io_mode;

	if (xfer->num_packet == 0 || xfer->packets == NULL) {
		LOG_ERR("Status Reg.: wrong parameters");
		return -EFAULT;
	}

	ret = mspi_stm32_xspi_context_lock(ctx, xfer);
	if (ret != 0) {
		return ret;
	}

	(void)pm_device_runtime_get(controller);
	/* Prevent the clocks to be stopped during the request */
	pm_policy_state_lock_get(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);

	struct mspi_stm32_xspi_cmd cmd = {
		.op_type = MSPI_STM32_XSPI_CMD_COMMON_CFG,
		.addr = 0U,
	};

	if (io_mode == MSPI_IO_MODE_OCTAL) {
		cmd.instruction = MSPI_NOR_OCMD_RDSR;
		cmd.addr_length = 4U;
		cmd.dummy_cycles = (dev_data->dev_cfg.data_rate == MSPI_DATA_RATE_DUAL)
					  ? MSPI_NOR_DUMMY_REG_OCTAL_DTR
					  : MSPI_NOR_DUMMY_REG_OCTAL;
	} else {
		/* Plain RDSR: single-line command without an address phase */
		cmd.instruction = MSPI_NOR_CMD_RDSR;
		cmd.addr_length = 0U;
		cmd.dummy_cycles = 0U;
		io_mode = MSPI_IO_MODE_SINGLE;
	}
	if (DT_HAS_COMPAT_STATUS_OKAY(st_stm32wba_xspi_controller)) {
		/* Software polling needs a nonempty buffer for the status read. */
		if (xfer->packets[0].data_buf == NULL || xfer->packets[0].num_bytes == 0U) {
			ret = -EINVAL;
			goto status_end;
		}
		/* Read as many status bytes as requested for STR or DTR. */
		cmd.num_bytes = xfer->packets[0].num_bytes;
	}

	LOG_DBG("MSPI poll status reg");

	xspi_lock_thread(controller);
	ret = mspi_stm32_xspi_abort_memmap_if_enabled(controller);
	xspi_unlock_thread(controller);
	if (ret != 0) {
		goto status_end;
	}

	ret = mspi_stm32_xspi_send_cmd(controller, io_mode, dev_data->dev_cfg.data_rate, &cmd);
	if (ret != 0) {
		LOG_ERR("Failed to send XSPI instruction");
		goto status_end;
	}

#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32wba_xspi_controller)
	/* WBA XSPI has no hardware auto-polling; return the status byte(s) so
	 * the flash driver can poll the ready bit in software. HAL_XSPI_Receive
	 * reads back the data length configured on cmd.num_bytes above.
	 */
	if (HAL_XSPI_Receive(&dev_data->hmspi.xspi, xfer->packets[0].data_buf,
			     MSPI_STM32_XSPI_TIMEOUT_MS) != HAL_OK) {
		ret = -EIO;
	}
#else /* DT_HAS_COMPAT_STATUS_OKAY(st_stm32wba_xspi_controller) */
	ret = mspi_stm32_xspi_wait_auto_polling(controller, MSPI_NOR_MEM_RDY_MATCH,
						MSPI_NOR_MEM_RDY_MASK,
						MSPI_STM32_XSPI_TIMEOUT_MS);
#endif /* DT_HAS_COMPAT_STATUS_OKAY(st_stm32wba_xspi_controller) */

status_end:
	pm_policy_state_lock_put(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
	(void)pm_device_runtime_put(controller);

	mspi_stm32_xspi_context_unlock(ctx);
	return ret;
}

static void mspi_stm32_xspi_isr(const struct device *dev)
{
	struct mspi_stm32_data *dev_data = dev->data;

	HAL_XSPI_IRQHandler(&dev_data->hmspi.xspi);

	k_sem_give(&dev_data->sync);
	pm_policy_state_lock_put(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
	(void)pm_device_runtime_put(dev);
}

#ifdef CONFIG_MSPI_DMA
static __maybe_unused void mspi_stm32_xspi_dma_callback(const struct device *dev, void *arg,
							uint32_t channel, int status)
{
	ARG_UNUSED(dev);

	if (status < 0) {
		LOG_ERR("DMA callback error with channel %d", channel);
	}

	HAL_DMA_IRQHandler(arg);
}
#endif

static int mspi_stm32_xspi_validate_freq(uint32_t freq, uint32_t max_freq)
{
	if (freq > max_freq) {
		LOG_ERR("%u, freq is too large", __LINE__);
		return -ENOTSUP;
	}
	return 0;
}

static int mspi_stm32_xspi_validate_io_mode(uint32_t io_mode)
{
	if (io_mode >= MSPI_IO_MODE_MAX) {
		LOG_ERR("%u, Invalid io_mode", __LINE__);
		return -EINVAL;
	}
	return 0;
}

static int mspi_stm32_xspi_validate_data_rate(uint32_t data_rate)
{
	if (data_rate >= MSPI_DATA_RATE_MAX) {
		LOG_ERR("%u, Invalid data_rate", __LINE__);
		return -EINVAL;
	}
	return 0;
}

static int mspi_stm32_xspi_validate_cpp(uint32_t cpp)
{
	if (cpp > MSPI_CPP_MODE_3) {
		LOG_ERR("%u, Invalid cpp", __LINE__);
		return -EINVAL;
	}
	return 0;
}

static int mspi_stm32_xspi_validate_endian(uint32_t endian)
{
	if (endian > MSPI_XFER_BIG_ENDIAN) {
		LOG_ERR("%u, Invalid endian", __LINE__);
		return -EINVAL;
	}
	return 0;
}

static int mspi_stm32_xspi_validate_ce_polarity(uint32_t ce_polarity)
{
	if (ce_polarity > MSPI_CE_ACTIVE_HIGH) {
		LOG_ERR("%u, Invalid ce_polarity", __LINE__);
		return -EINVAL;
	}
	return 0;
}

static int mspi_stm32_xspi_validate_dqs(bool dqs_enable, bool dqs_support)
{
	if (dqs_enable && !dqs_support) {
		LOG_ERR("%u, DQS mode not supported", __LINE__);
		return -ENOTSUP;
	}
	return 0;
}

static int mspi_stm32_assign_cfg(struct mspi_stm32_data *data,
				 const enum mspi_dev_cfg_mask param_mask,
				 const struct mspi_dev_cfg *dev_cfg,
				 const struct mspi_stm32_conf *cfg)
{
	int ret = 0;

	if ((param_mask & MSPI_DEVICE_CONFIG_RX_DUMMY) != 0) {
		data->dev_cfg.rx_dummy = dev_cfg->rx_dummy;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_TX_DUMMY) != 0) {
		data->dev_cfg.tx_dummy = dev_cfg->tx_dummy;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_READ_CMD) != 0) {
		data->dev_cfg.read_cmd = dev_cfg->read_cmd;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_WRITE_CMD) != 0) {
		data->dev_cfg.write_cmd = dev_cfg->write_cmd;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_CMD_LEN) != 0) {
		data->dev_cfg.cmd_length = dev_cfg->cmd_length;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_ADDR_LEN) != 0) {
		data->dev_cfg.addr_length = dev_cfg->addr_length;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_MEM_BOUND) != 0) {
		data->dev_cfg.mem_boundary = dev_cfg->mem_boundary;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_BREAK_TIME) != 0) {
		data->dev_cfg.time_to_break = dev_cfg->time_to_break;
	}
	if ((param_mask & MSPI_DEVICE_CONFIG_CE_POL) != 0) {
		ret = mspi_stm32_xspi_validate_ce_polarity(dev_cfg->ce_polarity);
		if (ret != 0) {
			goto end;
		}
		data->dev_cfg.ce_polarity = dev_cfg->ce_polarity;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_DQS) != 0) {
		ret = mspi_stm32_xspi_validate_dqs(dev_cfg->dqs_enable, cfg->mspicfg.dqs_support);
		if (ret != 0) {
			goto end;
		}
		data->dev_cfg.dqs_enable = dev_cfg->dqs_enable;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_ENDIAN) != 0) {
		ret = mspi_stm32_xspi_validate_endian(dev_cfg->endian);
		if (ret != 0) {
			goto end;
		}
		data->dev_cfg.endian = dev_cfg->endian;
	}
end:
	return ret;
}

/**
 * Check and save dev_cfg to controller data->dev_cfg.
 *
 * @param controller Pointer to the device structure for the driver instance.
 * @param param_mask Macro definition of what to be configured in cfg.
 * @param dev_cfg The device runtime configuration for the MSPI controller.
 * @return 0 MSPI device configuration successful.
 * @return A negative errno value upon MSPI device configuration failure.
 */
static int mspi_stm32_xspi_dev_cfg_save(const struct device *controller,
					const enum mspi_dev_cfg_mask param_mask,
					const struct mspi_dev_cfg *dev_cfg)
{
	const struct mspi_stm32_conf *cfg = controller->config;
	struct mspi_stm32_data *data = controller->data;
	int ret = 0;

	if ((param_mask & MSPI_DEVICE_CONFIG_CE_NUM) != 0) {
		data->dev_cfg.ce_num = dev_cfg->ce_num;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_FREQUENCY) != 0) {
		ret = mspi_stm32_xspi_validate_freq(dev_cfg->freq, cfg->mspicfg.max_freq);
		if (ret != 0) {
			goto end;
		}
		data->dev_cfg.freq = dev_cfg->freq;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_IO_MODE) != 0) {
		ret = mspi_stm32_xspi_validate_io_mode(dev_cfg->io_mode);
		if (ret != 0) {
			goto end;
		}
		data->dev_cfg.io_mode = dev_cfg->io_mode;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_DATA_RATE) != 0) {
		ret = mspi_stm32_xspi_validate_data_rate(dev_cfg->data_rate);
		if (ret != 0) {
			goto end;
		}
		data->dev_cfg.data_rate = dev_cfg->data_rate;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_CPP) != 0) {
		ret = mspi_stm32_xspi_validate_cpp(dev_cfg->cpp);
		if (ret != 0) {
			goto end;
		}
		data->dev_cfg.cpp = dev_cfg->cpp;
	}

	mspi_stm32_assign_cfg(data, param_mask, dev_cfg, cfg);
end:
	return ret;
}

/**
 * API implementation of mspi_dev_config : controller device specific configuration
 *
 * @param controller Pointer to the device structure for the driver instance.
 * @param dev_id Pointer to the device ID structure from a device.
 * @param param_mask Macro definition of what to be configured in cfg.
 * @param dev_cfg The device runtime configuration for the MSPI controller.
 *
 * @retval 0 if successful.
 * @retval A negative errno value upon failure.
 */
static int mspi_stm32_xspi_dev_config(const struct device *controller,
				      const struct mspi_dev_id *dev_id,
				      const enum mspi_dev_cfg_mask param_mask,
				      const struct mspi_dev_cfg *dev_cfg)
{
	int ret = 0;
	bool locked = false;
	const struct mspi_stm32_conf *cfg = controller->config;
	struct mspi_stm32_data *data = controller->data;

	if (data->dev_id != dev_id) {
		/* The controller lock is taken here and kept for the whole
		 * session, until the device releases it through
		 * mspi_get_channel_status().
		 */
		if (k_mutex_lock(&data->lock, K_MSEC(CONFIG_MSPI_COMPLETION_TIMEOUT_TOLERANCE))) {
			LOG_ERR("MSPI config failed to access controller");
			return -EBUSY;
		}

		locked = true;
	}

	if (mspi_stm32_xspi_is_inp(controller)) {
		ret = -EBUSY;
		goto e_return;
	}

	data->dev_id = dev_id;

	if (param_mask == MSPI_DEVICE_CONFIG_NONE && !cfg->mspicfg.sw_multi_periph) {
		return 0;
	}

	/* Go on with other parameters if supported */
	if (mspi_stm32_xspi_dev_cfg_save(controller, param_mask, dev_cfg) != 0) {
		LOG_ERR("failed to change device cfg");
		ret = -EIO;
		goto e_return;
	}

	return 0;

e_return:
	if (locked) {
		data->dev_id = NULL;
		k_mutex_unlock(&data->lock);
	}
	return ret;
}

/**
 * API implementation of mspi_memmap_config : XIP configuration
 *
 * @param controller Pointer to the device structure for the driver instance.
 * @param dev_id Pointer to the device ID structure from a device.
 * @param memmap_cfg The controller XIP configuration for MSPI.
 *
 * @retval 0 if successful.
 * @retval A negative errno value upon failure.
 */
static int mspi_stm32_xspi_memmap_config(const struct device *controller,
					 const struct mspi_dev_id *dev_id,
					 const struct mspi_memmap_cfg *memmap_cfg)
{
	int ret = 0;
	struct mspi_stm32_data *dev_data = controller->data;

	if (dev_id != dev_data->dev_id) {
		LOG_ERR("dev_id don't match");
		return -ESTALE;
	}

	if (DT_HAS_COMPAT_STATUS_OKAY(st_stm32wba_xspi_controller)) {
		if (memmap_cfg->enable && memmap_cfg->permission == MSPI_MEMMAP_READ_WRITE) {
			return -ENOTSUP;
		}
	}

	(void)pm_device_runtime_get(controller);
	/* Prevent the clocks to be stopped during the request */
	pm_policy_state_lock_get(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
	xspi_lock_thread(controller);

	if (!memmap_cfg->enable) {
		/* Abort memory-mapped mode only if it was enabled. This avoids
		 * a possible assert when USE_ASSERT_DBG_STATE is enabled on
		 * devices using the HAL2 XSPI driver underneath.
		 */
		ret = mspi_stm32_xspi_abort_memmap_if_enabled(controller);
	} else {
		ret = mspi_stm32_xspi_memmap_on(controller);
	}

	if (ret == 0) {
		dev_data->memmap_cfg = *memmap_cfg;
		LOG_INF("XIP configured %d", memmap_cfg->enable);
	}

	xspi_unlock_thread(controller);
	pm_policy_state_lock_put(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
	(void)pm_device_runtime_put(controller);
	return ret;
}

/**
 * API implementation of mspi_get_channel_status.
 *
 * @param controller Pointer to the device structure for the driver instance.
 * @param ch Not used.
 *
 * @retval 0 if successful.
 * @retval A negative errno value upon failure.
 */
static int mspi_stm32_xspi_get_channel_status(const struct device *controller, uint8_t ch)
{
	struct mspi_stm32_data *dev_data = controller->data;

	ARG_UNUSED(ch);

	if (mspi_stm32_xspi_is_inp(controller) || mspi_stm32_xspi_is_busy(controller)) {
		return -EBUSY;
	}

	/* The controller is idle: end the session started by
	 * mspi_dev_config() and release the controller lock.
	 */
	dev_data->dev_id = NULL;
	k_mutex_unlock(&dev_data->lock);

	return 0;
}

/**
 * Check that a MSPI_MEMMAP transfer can be serviced through the memory
 * mapped region with the current configuration.
 */
static bool mspi_stm32_xspi_memmap_xfer_possible(const struct device *controller,
						 const struct mspi_xfer *xfer)
{
	const struct mspi_stm32_data *dev_data = controller->data;

	/* The memory mapped access completes synchronously, no callback is raised */
	if (!dev_data->memmap_cfg.enable || xfer->async) {
		return false;
	}

	/* Same restriction as mspi_stm32_xspi_memmap_on() */
	if ((dev_data->dev_cfg.io_mode == MSPI_IO_MODE_SINGLE) &&
	    (dev_data->dev_cfg.addr_length != 4U)) {
		return false;
	}

	for (uint32_t i = 0U; i < xfer->num_packet; i++) {
		if ((xfer->packets[i].dir == MSPI_TX) &&
		    (dev_data->memmap_cfg.permission != MSPI_MEMMAP_READ_WRITE)) {
			return false;
		}
	}

	return true;
}

static int mspi_stm32_xspi_pio_dma_transceive(const struct device *controller,
					      const struct mspi_xfer *xfer)
{
	int ret = 0;
	uint32_t packet_idx;
	struct mspi_stm32_data *dev_data = controller->data;
	struct mspi_stm32_context *ctx = &dev_data->ctx;
	const struct mspi_xfer_packet *packet;

	if (xfer->num_packet == 0 || xfer->packets == NULL ||
	    xfer->timeout > CONFIG_MSPI_COMPLETION_TIMEOUT_TOLERANCE) {
		LOG_ERR("Transfer: wrong parameters");
		return -EFAULT;
	}

	ret = mspi_stm32_xspi_context_lock(ctx, xfer);
	if (ret != 0) {
		LOG_ERR("Failed to lock MSPI context");
		return ret;
	}

	while (ctx->packets_left > 0) {
		packet_idx = ctx->xfer.num_packet - ctx->packets_left;
		packet = &ctx->xfer.packets[packet_idx];
		if (ctx->xfer.xfer_mode == MSPI_MEMMAP) {
			ret = mspi_stm32_xspi_access(controller, packet, MSPI_ACCESS_MEMMAP);
		} else {
#ifdef CONFIG_MSPI_DMA
			const struct mspi_stm32_conf *dev_cfg = controller->config;

			if (dev_cfg->dma_specified) {
				ret = mspi_stm32_xspi_access(controller, packet, MSPI_ACCESS_DMA);
			} else {
				LOG_ERR("DMA configuration is missing from the device tree");
				ret = -EIO;
				goto end;
			}
#else
			ret = mspi_stm32_xspi_access(controller, packet,
						     ctx->xfer.async ? MSPI_ACCESS_ASYNC
								     : MSPI_ACCESS_SYNC);
#endif
		}

		ctx->packets_left--;
		if (ret != 0) {
			ret = -EIO;
			goto end;
		}
	}

end:
	mspi_stm32_xspi_context_unlock(ctx);
	return ret;
}

/**
 * API implementation of mspi_transceive.
 *
 * @param controller Pointer to the device structure for the driver instance.
 * @param dev_id Pointer to the device ID structure from a device.
 * @param xfer Pointer to the MSPI transfer started by dev_id.
 *
 * @retval 0 if successful.
 * @retval A negative errno value upon failure.
 */
static int mspi_stm32_xspi_transceive(const struct device *controller,
				      const struct mspi_dev_id *dev_id,
				      const struct mspi_xfer *xfer)
{
	int ret = 0;
	struct mspi_stm32_data *dev_data = controller->data;

	if (dev_id != dev_data->dev_id) {
		LOG_ERR("transceive : dev_id don't match");
		return -ESTALE;
	}

	if ((xfer->xfer_mode == MSPI_MEMMAP) &&
	    !mspi_stm32_xspi_memmap_xfer_possible(controller, xfer)) {
		LOG_DBG("transceive : memory mapped transfer not possible");
		return -ENOTSUP;
	}

	/* Need to map the xfer to the data context */
	dev_data->ctx.xfer = *xfer;

	if ((xfer->packets->cmd == MSPI_NOR_OCMD_RDSR) ||
	    (xfer->packets->cmd == MSPI_NOR_CMD_RDSR)) {
		ret = mspi_stm32_xspi_status_reg(controller, xfer);
	} else {
		ret = mspi_stm32_xspi_pio_dma_transceive(controller, xfer);
	}

	return ret;
}

static int mspi_validate_config(const struct mspi_cfg *config, uint32_t max_frequency)
{
	if (config->op_mode != MSPI_OP_MODE_CONTROLLER) {
		LOG_ERR("Only support MSPI controller mode");
		return -ENOTSUP;
	}

	if (config->max_freq > max_frequency) {
		LOG_ERR("Max_freq %d too large", config->max_freq);
		return -ENOTSUP;
	}

	if (config->duplex != MSPI_HALF_DUPLEX) {
		LOG_ERR("Only support half duplex mode");
		return -ENOTSUP;
	}

	if (config->sw_multi_periph && config->num_periph > MSPI_MAX_DEVICE) {
		LOG_ERR("Invalid MSPI peripheral number");
		return -ENOTSUP;
	}

	return 0;
}

static int mspi_stm32_xspi_activate(const struct device *dev)
{
	int ret;
	const struct mspi_stm32_conf *config = (struct mspi_stm32_conf *)dev->config;
	const struct device *const clk = DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE);

	ret = pinctrl_apply_state(config->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		return ret;
	}

	if (clock_control_on(clk, (clock_control_subsys_t)(uintptr_t)&config->pclken[0]) != 0) {
		return -EIO;
	}

	return 0;
}

static __maybe_unused int mspi_dma_setup(const struct mspi_stm32_conf *dev_cfg,
					 struct mspi_stm32_data *dev_data)
{
	if (!dev_cfg->dma_specified) {
		LOG_ERR("DMA configuration is missing from the device tree");
		return -EIO;
	}

	if (mspi_stm32_xspi_dma_init(&dev_data->hdma_tx, &dev_data->dma_tx) != 0) {
		LOG_ERR("XSPI DMA Tx init failed");
		return -EIO;
	}
	if (mspi_stm32_xspi_dma_link_tx(dev_data) != 0) {
		LOG_ERR("XSPI DMA Tx link failed");
		return -EIO;
	}

	if (mspi_stm32_xspi_dma_init(&dev_data->hdma_rx, &dev_data->dma_rx) != 0) {
		LOG_ERR("XSPI DMA Rx init failed");
		return -EIO;
	}
	if (mspi_stm32_xspi_dma_link_rx(dev_data) != 0) {
		LOG_ERR("XSPI DMA Rx link failed");
		return -EIO;
	}

	return 0;
}

/**
 * API implementation of mspi_config : controller configuration.
 *
 * @param spec Pointer to MSPI device tree spec.
 * @return 0 if successful.
 * @return A negative errno value upon failure.
 */
static int mspi_stm32_xspi_config(const struct mspi_dt_spec *spec)
{
	int ret;
	const struct mspi_cfg *config = &spec->config;
	const struct mspi_stm32_conf *dev_cfg = spec->bus->config;
	struct mspi_stm32_data *dev_data = spec->bus->data;
	uint32_t ahb_clock_freq;

	ret = mspi_validate_config(config, dev_cfg->mspicfg.max_freq);
	if (ret != 0) {
		return ret;
	}

	(void)pm_device_runtime_get(spec->bus);
	/* Prevent the clocks to be stopped during the request */
	pm_policy_state_lock_get(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);

	/* pinctrl */
	ret = pinctrl_apply_state(dev_cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		LOG_ERR("MSPI pinctrl setup failed");
		goto end;
	}

	if (dev_data->dev_cfg.dqs_enable && !dev_cfg->mspicfg.dqs_support) {
		LOG_ERR("MSPI dqs mismatch (not supported but enabled)");
		ret = -ENOTSUP;
		goto end;
	}

	dev_cfg->irq_config();

	ret = mspi_stm32_xspi_activate(spec->bus);
	if (ret != 0) {
		goto end;
	}

	if (clock_control_get_rate(DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE),
				   (clock_control_subsys_t)&dev_cfg->pclken[0],
				   &ahb_clock_freq) < 0) {
		LOG_ERR("Failed call clock_control_get_rate(pclken)");
		ret = -EIO;
		goto end;
	}

#ifdef CONFIG_MSPI_DMA
	if (dev_cfg->dma_specified) {
		dev_data->dma_tx.reg = (DMA_TypeDef *)dev_data->dma_tx.phys_addr;
		dev_data->dma_rx.reg = (DMA_TypeDef *)dev_data->dma_rx.phys_addr;
	}
#endif

	ret = mspi_hal_init(dev_cfg, dev_data, ahb_clock_freq);
	if (ret != 0) {
		goto end;
	}

	ret = mspi_configure_delay_block(dev_data);
	if (ret != 0) {
		goto end;
	}

#ifdef CONFIG_MSPI_DMA
	ret = mspi_dma_setup(dev_cfg, dev_data);
	if (ret != 0) {
		goto end;
	}
#endif

	if (k_sem_count_get(&dev_data->ctx.lock) == 0) {
		k_sem_give(&dev_data->ctx.lock);
	}
	if (config->re_init) {
		/* Force-release a session that may still hold the lock */
		dev_data->dev_id = NULL;
		k_mutex_unlock(&dev_data->lock);
	}

	k_sem_init(&dev_data->thread_sem, 1, 1);

end:
	pm_policy_state_lock_put(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
	(void)pm_device_runtime_put(spec->bus);

	if (ret == 0) {
		LOG_INF("MSPI configured");
	}

	return ret;
}

/**
 * Set up and config a new controller.
 *
 * @param dev MSPI controller.
 *
 * @retval 0 if successful.
 */
static int mspi_stm32_init(const struct device *controller)
{
	const struct mspi_stm32_conf *cfg = controller->config;
	const struct mspi_dt_spec spec = {
		.bus = controller,
		.config = cfg->mspicfg,
	};

	return mspi_stm32_xspi_config(&spec);
}

#if defined(CONFIG_MSPI_TIMING)
static int mspi_stm32_timing_config(const struct device *dev,
				    const struct mspi_dev_id *dev_id,
				    const uint32_t param_mask, void *cfg)
{
	struct mspi_stm32_data *dev_data = dev->data;
	struct mspi_stm32_timing_cfg *config = cfg;

	if (config->turnaround_cycles != 0) {
		/* Required for PSRAM where tx_dummy = total latency (WLC),
		 * while STM32 XSPI expects dummy cycles excluding turnaround.
		 */
		dev_data->dev_cfg.tx_dummy = dev_data->dev_cfg.tx_dummy - config->turnaround_cycles;
	}

	return 0;
}
#endif /* defined(CONFIG_MSPI_TIMING) */

static DEVICE_API(mspi, mspi_stm32_driver_api) = {
	.config = mspi_stm32_xspi_config,
	.dev_config = mspi_stm32_xspi_dev_config,
	.memmap_config = mspi_stm32_xspi_memmap_config,
	.get_channel_status = mspi_stm32_xspi_get_channel_status,
	.transceive = mspi_stm32_xspi_transceive,
#if defined(CONFIG_MSPI_TIMING)
	.timing_config = mspi_stm32_timing_config,
#endif
};

#ifdef CONFIG_PM_DEVICE
static int mspi_stm32_xspi_suspend(const struct device *dev)
{
	int ret;
	const struct mspi_stm32_conf *cfg = (struct mspi_stm32_conf *)dev->config;
	const struct device *const clk = DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE);

	/* Disable device clock. */
	ret = clock_control_off(clk, (clock_control_subsys_t)(uintptr_t)&cfg->pclken[0]);
	if (ret < 0) {
		LOG_ERR("Failed to disable MSPI clock during PM suspend process");
		return ret;
	}

	/* Move pins to sleep state */
	ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_SLEEP);
	if (ret == -ENOENT) {
		/* Warn but don't block suspend */
		LOG_WRN_ONCE("MSPI pinctrl sleep state not available");
		return 0;
	}

	return ret;
}

static int mspi_stm32_xspi_pm_action(const struct device *dev, enum pm_device_action action)
{
	switch (action) {
	case PM_DEVICE_ACTION_RESUME:
		return mspi_stm32_xspi_activate(dev);
	case PM_DEVICE_ACTION_SUSPEND:
		return mspi_stm32_xspi_suspend(dev);
	default:
		return -ENOTSUP;
	}
}
#endif /* CONFIG_PM_DEVICE */

#ifdef CONFIG_MSPI_DMA
#define DMA_CHANNEL_CONFIG(node, dir) DT_DMAS_CELL_BY_NAME(node, dir, channel_config)

#define XSPI_DMA_CHANNEL_INIT(node, dir, src_dev, dest_dev)                                       \
	.dev = DEVICE_DT_GET(DT_DMAS_CTLR(node)),                                                 \
	.channel = DT_DMAS_CELL_BY_NAME(node, dir, channel),                                      \
	.phys_addr = DT_REG_ADDR(DT_DMAS_CTLR(node)),                                             \
	.cfg = {                                                                                  \
		.dma_slot = DT_DMAS_CELL_BY_NAME(node, dir, slot),                                \
		.channel_direction = src_dev##_TO_##dest_dev,                                     \
		.channel_priority = STM32_DMA_CONFIG_PRIORITY(DMA_CHANNEL_CONFIG(node, dir)),     \
		.dma_callback = mspi_stm32_xspi_dma_callback,                                     \
	},                                                                                        \
	.src_addr_increment = STM32_DMA_ADDR_INC_##src_dev,                                       \
	.dst_addr_increment = STM32_DMA_ADDR_INC_##dest_dev,

#define XSPI_DMA_CHANNEL(node, dir, src, dest)                                                    \
	.dma_##dir = {                                                                            \
		COND_CODE_1(DT_DMAS_HAS_NAME(node, dir),                                          \
			(XSPI_DMA_CHANNEL_INIT(node, dir, src, dest)),                            \
			(NULL))                                                                   \
	},
#else
#define XSPI_DMA_CHANNEL(node, dir, src, dest)
#endif /* CONFIG_MSPI_DMA */

/* MSPI control config */
#define MSPI_CONFIG(index)                                                                        \
	{                                                                                         \
		.channel_num = 0,                                                                 \
		.op_mode = DT_INST_ENUM_IDX_OR(index, op_mode, MSPI_OP_MODE_CONTROLLER),          \
		.duplex = DT_INST_ENUM_IDX_OR(index, duplex, MSPI_HALF_DUPLEX),                   \
		.max_freq = DT_INST_PROP(index, clock_frequency),                                 \
		.dqs_support = DT_INST_PROP(index, dqs_support),                                  \
		.num_periph = DT_INST_CHILD_NUM(index),                                           \
		.sw_multi_periph = DT_INST_PROP(index, software_multiperipheral),                 \
	}

#define STM32_SMPI_IRQ_HANDLER(index)                                                             \
	static void mspi_stm32_irq_config_func_##index(void)                                      \
	{                                                                                         \
		IRQ_CONNECT(DT_INST_IRQN(index), DT_INST_IRQ(index, priority),                    \
			    mspi_stm32_xspi_isr, DEVICE_DT_INST_GET(index), 0);                   \
		irq_enable(DT_INST_IRQN(index));                                                  \
	}

#define MSPI_STM32_INIT(index)                                                                    \
	static const struct stm32_pclken pclken_##index[] = STM32_DT_INST_CLOCKS(index);          \
	                                                                                          \
	PINCTRL_DT_INST_DEFINE(index);                                                            \
	                                                                                          \
	static struct gpio_dt_spec ce_gpios##index[] = MSPI_CE_GPIOS_DT_SPEC_INST_GET(index);     \
	                                                                                          \
	STM32_SMPI_IRQ_HANDLER(index)                                                             \
	                                                                                          \
	static const struct mspi_stm32_conf mspi_stm32_dev_conf_##index = {                       \
		.base = (void *)DT_INST_REG_ADDR(index),					  \
		.pclken = pclken_##index,                                                         \
		.pclk_len = DT_INST_NUM_CLOCKS(index),                                            \
		.irq_config = mspi_stm32_irq_config_func_##index,                                 \
		.mspicfg = MSPI_CONFIG(index),                                                    \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(index),                                    \
		.mspicfg.num_ce_gpios = ARRAY_SIZE(ce_gpios##index),                              \
		.dma_specified = DT_INST_NODE_HAS_PROP(index, dmas),                              \
		.cs_boundary = DT_INST_PROP(index, st_csbound),                                   \
		.refresh = DT_INST_PROP(index, st_refresh),                                       \
		.ssht_enable = DT_INST_PROP(index, st_ssht_enable),                               \
		.mem_size = MSPI_STM32_INST_MEM_ADDR_BITS(index, 26) - 1,                         \
		.mem_type = MSPI_STM32_HAL_MEMTYPE(index),                                        \
	};                                                                                        \
	static struct mspi_stm32_data mspi_stm32_dev_data_##index = {                             \
		.memmap_base_addr = DT_INST_REG_ADDR_BY_IDX(index, 1),                            \
		.lock = Z_MUTEX_INITIALIZER(mspi_stm32_dev_data_##index.lock),                    \
		.sync = Z_SEM_INITIALIZER(mspi_stm32_dev_data_##index.sync, 0, 1),                \
		.dev_cfg = {0},                                                                   \
		.memmap_cfg = {0},                                                                \
		.ctx.lock = Z_SEM_INITIALIZER(mspi_stm32_dev_data_##index.ctx.lock, 0, 1),        \
		XSPI_DMA_CHANNEL(DT_DRV_INST(index), tx, MEMORY, PERIPHERAL)                      \
		XSPI_DMA_CHANNEL(DT_DRV_INST(index), rx, PERIPHERAL, MEMORY)                      \
	};                                                                                        \
                                                                                                  \
	PM_DEVICE_DT_INST_DEFINE(index, mspi_stm32_xspi_pm_action);                               \
	DEVICE_DT_INST_DEFINE(index, &mspi_stm32_init, PM_DEVICE_DT_INST_GET(index),              \
			      &mspi_stm32_dev_data_##index, &mspi_stm32_dev_conf_##index,         \
			      POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEVICE,                    \
			      &mspi_stm32_driver_api);

DT_INST_FOREACH_STATUS_OKAY(MSPI_STM32_INIT)
