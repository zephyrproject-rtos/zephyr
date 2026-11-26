/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Linumiz
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/clock_control_ifx.h>
#include <zephyr/drivers/mspi.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(mspi_infineon_smif, CONFIG_MSPI_LOG_LEVEL);

#define IFX_SMIF_CTL                    0x000U
#define IFX_SMIF_CTL_XIP_MODE           BIT(0)
#define IFX_SMIF_CTL_DESELECT_DELAY     GENMASK(18, 16)
#define IFX_SMIF_CTL_SELECT_SETUP_DELAY GENMASK(21, 20)
#define IFX_SMIF_CTL_SELECT_HOLD_DELAY  GENMASK(23, 22)
#define IFX_SMIF_CTL_ENABLED            BIT(31)

#define IFX_SMIF_STATUS            0x004U
#define IFX_SMIF_STATUS_DLL_LOCKED BIT(0)
#define IFX_SMIF_STATUS_BUSY       BIT(31)

#define IFX_SMIF_CTL2                    0x008U
#define IFX_SMIF_CTL2_DLL_SPEED_MODE     GENMASK(1, 0)
#define IFX_SMIF_CTL2_CLKOUT_DIV         GENMASK(5, 4)
#define IFX_SMIF_CTL2_MDL_TAP_SEL        GENMASK(11, 8)
#define IFX_SMIF_CTL2_RX_CAPTURE_MODE    GENMASK(21, 20)
#define IFX_SMIF_CTL2_RX_CHASE_MARGIN    GENMASK(23, 22)
#define IFX_SMIF_CTL2_TX_SDR_EXTRA_SETUP BIT(31)

#define IFX_SMIF_TX_CMD_FIFO_STATUS  0x048U
#define IFX_SMIF_TX_CMD_FIFO_WR      0x050U
#define IFX_SMIF_TX_DATA_FIFO_CTL    0x080U
#define IFX_SMIF_TX_DATA_FIFO_STATUS 0x088U
#define IFX_SMIF_TX_DATA_FIFO_WR1    0x090U
#define IFX_SMIF_TX_DATA_FIFO_WR2    0x094U
#define IFX_SMIF_TX_DATA_FIFO_WR4    0x098U
#define IFX_SMIF_RX_DATA_FIFO_CTL    0x0C0U
#define IFX_SMIF_RX_DATA_FIFO_STATUS 0x0C4U
#define IFX_SMIF_RX_DATA_FIFO_RD1    0x0D0U
#define IFX_SMIF_RX_DATA_FIFO_RD2    0x0D4U
#define IFX_SMIF_RX_DATA_FIFO_RD4    0x0D8U
#define IFX_SMIF_FIFO_USED           GENMASK(3, 0)
#define IFX_SMIF_FIFO_TRIGGER_LEVEL  GENMASK(2, 0)
#define IFX_SMIF_FIFO_DEPTH          8U
#define IFX_SMIF_FIFO_BURST          4U

#define IFX_SMIF_SLOW_CA_CTL         0x100U
#define IFX_SMIF_SLOW_CA_CTL_ENABLED BIT(31)
#define IFX_SMIF_SLOW_CA_CMD         0x108U
#define IFX_SMIF_SLOW_CA_CMD_INV     BIT(0)

#define IFX_SMIF_INTR           0x7C0U
#define IFX_SMIF_INTR_MASK      0x7C8U
#define IFX_SMIF_INTR_TR_TX_REQ BIT(0)
#define IFX_SMIF_INTR_TR_RX_REQ BIT(1)

#define IFX_SMIF_BRIDGE_CTL_ENABLED BIT(31)
#define IFX_SMIF_BRIDGE_CORE(n)     (0x20000U + ((n) * 0x10000U))
#define IFX_SMIF_BRIDGE_CORE_NUM    2U

#define IFX_SMIF_CMD_TYPE         GENMASK(26, 24)
#define IFX_SMIF_CMD_RWDS_CAPTURE BIT(23)
#define IFX_SMIF_CMD_SEL          GENMASK(23, 20)
#define IFX_SMIF_CMD_LAST         BIT(19)
#define IFX_SMIF_CMD_DDR          BIT(18)
#define IFX_SMIF_CMD_WIDTH        GENMASK(17, 16)
#define IFX_SMIF_CMD_PAYLOAD      GENMASK(15, 0)

#define IFX_SMIF_CMD_TX          0U
#define IFX_SMIF_CMD_TX_COUNT    1U
#define IFX_SMIF_CMD_RX_COUNT    2U
#define IFX_SMIF_CMD_DUMMY_COUNT 3U

#define IFX_SMIF_WIDTH_OCTAL 3U
#define IFX_SMIF_COUNT_MAX   0x10000U
#define IFX_SMIF_CS_NUM      4U

#define IFX_SMIF_DEVICE(cs)                   (0x800U + ((cs) * 0x80U))
#define IFX_SMIF_DEVICE_CTL(cs)               (IFX_SMIF_DEVICE(cs) + 0x00U)
#define IFX_SMIF_DEVICE_ADDR(cs)              (IFX_SMIF_DEVICE(cs) + 0x08U)
#define IFX_SMIF_DEVICE_MASK(cs)              (IFX_SMIF_DEVICE(cs) + 0x0CU)
#define IFX_SMIF_DEVICE_ADDR_CTL(cs)          (IFX_SMIF_DEVICE(cs) + 0x20U)
#define IFX_SMIF_DEVICE_RX_CAPTURE_CONFIG(cs) (IFX_SMIF_DEVICE(cs) + 0x28U)
#define IFX_SMIF_DEVICE_RD(cs)                (IFX_SMIF_DEVICE(cs) + 0x40U)
#define IFX_SMIF_DEVICE_WR(cs)                (IFX_SMIF_DEVICE(cs) + 0x60U)
#define IFX_SMIF_DEVICE_CTL_WR_EN             BIT(0)
#define IFX_SMIF_DEVICE_CTL_DATA_SEL          GENMASK(9, 8)
#define IFX_SMIF_DEVICE_CTL_MERGE_TIMEOUT     GENMASK(14, 12)
#define IFX_SMIF_DEVICE_CTL_MERGE_EN          BIT(15)
#define IFX_SMIF_DEVICE_CTL_ENABLED           BIT(31)
#define IFX_SMIF_DEVICE_ADDR_CTL_SIZE3        GENMASK(2, 0)
#define IFX_SMIF_DEVICE_ADDR_CTL_SIZE3_HB     7U
#define IFX_SMIF_RX_CAPTURE_NEG_SDL_TAP_SEL   GENMASK(3, 0)
#define IFX_SMIF_RX_CAPTURE_POS_SDL_TAP_SEL   GENMASK(7, 4)
#define IFX_SMIF_RX_CAPTURE_DDR_PIPELINE_POS  BIT(24)
#define IFX_SMIF_RX_CAPTURE_DDR_SWAP_BYTES    BIT(25)

#define IFX_SMIF_PATH_CMD_CTL       0x00U
#define IFX_SMIF_PATH_ADDR_CTL      0x04U
#define IFX_SMIF_PATH_MODE_CTL      0x08U
#define IFX_SMIF_PATH_DUMMY_CTL     0x0CU
#define IFX_SMIF_PATH_DATA_CTL      0x10U
#define IFX_SMIF_PATH_CODE          GENMASK(15, 0)
#define IFX_SMIF_PATH_SIZE5         GENMASK(4, 0)
#define IFX_SMIF_PATH_RWDS_EN       BIT(17)
#define IFX_SMIF_PATH_PRESENT2      GENMASK(31, 30)
#define IFX_SMIF_PATH_DUMMY_MAX     32U

#define IFX_SMIF_HB_ADDR_LEN 5U

#define IFX_SMIF_SELECT_DELAY_RESET  1U

#define IFX_SMIF_DLL_LOCK_US   8U
#define IFX_SMIF_DLL_SETTLE_US 4U

#define IFX_SMIF_RX_CAPTURE_SPI      0U
#define IFX_SMIF_RX_CAPTURE_DQS      2U
#define IFX_SMIF_RX_CHASE_MARGIN_DEF 2U
#define IFX_SMIF_CLKOUT_DIV_MAX      3U
#define IFX_SMIF_DLL_MIN_HZ          MHZ(160)

#define IFX_SMIF_MEM_CLK_MIN_MHZ    (IFX_SMIF_DLL_MIN_HZ / MHZ(1) >> (IFX_SMIF_CLKOUT_DIV_MAX + 1U))
#define IFX_SMIF_DESELECT_CYCLES    (FIELD_GET(IFX_SMIF_CTL_DESELECT_DELAY, UINT32_MAX) + 1U)
#define IFX_SMIF_DRAIN_CYCLES       (IFX_SMIF_FIFO_DEPTH * BITS_PER_BYTE + IFX_SMIF_DESELECT_CYCLES)
#define IFX_SMIF_MERGE_TIMEOUT_MAX  65536U
#define IFX_SMIF_XIP_BUFFER         576U
#define IFX_SMIF_XIP_BUSY_CYCLES    (IFX_SMIF_MERGE_TIMEOUT_MAX + IFX_SMIF_DRAIN_CYCLES +       \
				     IFX_SMIF_XIP_BUFFER * BITS_PER_BYTE)

enum smif_phase {
	IFX_SMIF_PHASE_CMD,
	IFX_SMIF_PHASE_ADDR,
	IFX_SMIF_PHASE_DATA,
	IFX_SMIF_PHASES,
};

struct smif_config {
	mem_addr_t base;
	mem_addr_t memmap_base;
	uint32_t memmap_size;
	mem_addr_t bridge;
	const struct pinctrl_dev_config *pcfg;
	const struct device *clock_dev;
	void (*irq_config)(void);
	uint8_t clock_id;
	uint8_t deselect_cycles;
	uint8_t mdl_tap;
	uint8_t cs_mask;
	uint8_t sdl_tap[IFX_SMIF_CS_NUM];
	uint8_t data_select[IFX_SMIF_CS_NUM];
	uint32_t merge_timeout[IFX_SMIF_CS_NUM];
	uint8_t ddr_byte_order[IFX_SMIF_CS_NUM];
	uint16_t read_cmd[IFX_SMIF_CS_NUM];
};

struct smif_data {
	struct k_mutex lock;
	struct k_mutex ctx_lock;
	struct k_sem done;
	const struct mspi_dev_id *dev_id;
	struct mspi_dev_cfg dev_cfg;
	const struct mspi_xfer_packet *packet;
	uint32_t pos;
	uint32_t len;
	bool swap;
};

static int smif_wait_idle(const struct device *dev, uint32_t cycles)
{
	const struct smif_config *config = dev->config;

	if (!WAIT_FOR((sys_read32(config->base + IFX_SMIF_STATUS) & IFX_SMIF_STATUS_BUSY) == 0U,
		      DIV_ROUND_UP(cycles, IFX_SMIF_MEM_CLK_MIN_MHZ), NULL)) {
		LOG_ERR("Busy wait timed out");
		return -ETIMEDOUT;
	}

	return 0;
}

static uint8_t smif_fifo_used(const struct device *dev, mem_addr_t status)
{
	const struct smif_config *config = dev->config;

	return FIELD_GET(IFX_SMIF_FIFO_USED, sys_read32(config->base + status));
}

static bool smif_is_word(uint32_t phase)
{
	return (phase & (IFX_SMIF_CMD_WIDTH | IFX_SMIF_CMD_DDR)) ==
	       (FIELD_PREP(IFX_SMIF_CMD_WIDTH, IFX_SMIF_WIDTH_OCTAL) | IFX_SMIF_CMD_DDR);
}

static void smif_push_value(const struct device *dev, uint32_t phase, uint32_t value, uint8_t len,
			    bool last)
{
	const struct smif_config *config = dev->config;
	uint8_t step = smif_is_word(phase) ? 2U : 1U;
	uint32_t mask = BIT_MASK(BITS_PER_BYTE * step);

	for (uint8_t i = step; i <= len; i += step) {
		uint32_t word = phase | FIELD_PREP(IFX_SMIF_CMD_PAYLOAD,
						   (value >> (8U * (len - i))) & mask);

		if ((i == len) && last) {
			word |= IFX_SMIF_CMD_LAST;
		}

		sys_write32(word, config->base + IFX_SMIF_TX_CMD_FIFO_WR);
	}
}

static uint32_t smif_phase(const struct smif_data *data, enum smif_phase phase)
{
	const uint8_t widths[][IFX_SMIF_PHASES] = {
		[MSPI_IO_MODE_SINGLE] = {0U, 0U, 0U},
		[MSPI_IO_MODE_DUAL] = {1U, 1U, 1U},
		[MSPI_IO_MODE_DUAL_1_1_2] = {0U, 0U, 1U},
		[MSPI_IO_MODE_DUAL_1_2_2] = {0U, 1U, 1U},
		[MSPI_IO_MODE_QUAD] = {2U, 2U, 2U},
		[MSPI_IO_MODE_QUAD_1_1_4] = {0U, 0U, 2U},
		[MSPI_IO_MODE_QUAD_1_4_4] = {0U, 2U, 2U},
		[MSPI_IO_MODE_OCTAL] = {3U, 3U, 3U},
		[MSPI_IO_MODE_OCTAL_1_1_8] = {0U, 0U, 3U},
		[MSPI_IO_MODE_OCTAL_1_8_8] = {0U, 3U, 3U},
	};
	const enum mspi_data_rate ddr_from[IFX_SMIF_PHASES] = {
		[IFX_SMIF_PHASE_CMD] = MSPI_DATA_RATE_DUAL,
		[IFX_SMIF_PHASE_ADDR] = MSPI_DATA_RATE_S_D_D,
		[IFX_SMIF_PHASE_DATA] = MSPI_DATA_RATE_S_S_D,
	};
	uint32_t bits = FIELD_PREP(IFX_SMIF_CMD_WIDTH, widths[data->dev_cfg.io_mode][phase]);

	if (data->dev_cfg.data_rate >= ddr_from[phase]) {
		bits |= IFX_SMIF_CMD_DDR;
	}

	return bits;
}

static void smif_rx_fifo(const struct device *dev)
{
	const struct smif_config *config = dev->config;
	struct smif_data *data = dev->data;
	uint8_t *buf = data->packet->data_buf;
	uint32_t num_bytes = data->packet->num_bytes;
	uint8_t used = smif_fifo_used(dev, IFX_SMIF_RX_DATA_FIFO_STATUS);

	while (data->pos < data->len) {
		uint8_t step = 1U;
		mem_addr_t fifo = IFX_SMIF_RX_DATA_FIFO_RD1;
		uint32_t value;

		if ((num_bytes - data->pos) >= 4U) {
			step = 4U;
			fifo = IFX_SMIF_RX_DATA_FIFO_RD4;
		} else if (data->swap) {
			step = 2U;
			fifo = IFX_SMIF_RX_DATA_FIFO_RD2;
		}

		if (used < step) {
			return;
		}

		value = sys_read32(config->base + fifo);

		if (data->swap) {
			value = ((value >> 8) & 0x00FF00FFU) | ((value & 0x00FF00FFU) << 8);
		}

		if (step == 4U) {
			sys_put_le32(value, &buf[data->pos]);
		} else if ((step == 2U) && ((num_bytes - data->pos) >= 2U)) {
			sys_put_le16(value, &buf[data->pos]);
		} else if (data->pos < num_bytes) {
			buf[data->pos] = (uint8_t)value;
		}

		data->pos += step;
		used -= step;
	}
}

static void smif_tx_fifo(const struct device *dev)
{
	const struct smif_config *config = dev->config;
	struct smif_data *data = dev->data;
	const uint8_t *buf = data->packet->data_buf;
	uint8_t unit = smif_is_word(smif_phase(data, IFX_SMIF_PHASE_DATA)) ? 2U : 1U;
	uint8_t room = IFX_SMIF_FIFO_DEPTH - smif_fifo_used(dev, IFX_SMIF_TX_DATA_FIFO_STATUS);

	while (data->pos < data->len) {
		uint8_t step = unit;
		mem_addr_t fifo = IFX_SMIF_TX_DATA_FIFO_WR1;
		uint32_t value;

		if ((data->len - data->pos) >= 4U) {
			step = 4U;
			fifo = IFX_SMIF_TX_DATA_FIFO_WR4;
			value = sys_get_le32(&buf[data->pos]);
		} else if (unit == 2U) {
			fifo = IFX_SMIF_TX_DATA_FIFO_WR2;
			value = sys_get_le16(&buf[data->pos]);
		} else {
			value = buf[data->pos];
		}

		if (room < (step >> (unit - 1U))) {
			return;
		}

		sys_write32(value, config->base + fifo);
		data->pos += step;
		room -= step >> (unit - 1U);
	}
}

static void smif_arm(const struct device *dev)
{
	const struct smif_config *config = dev->config;
	struct smif_data *data = dev->data;
	uint32_t left = data->len - data->pos;

	if ((left == 0U) && ((data->packet->dir == MSPI_RX) ||
			     (smif_fifo_used(dev, IFX_SMIF_TX_DATA_FIFO_STATUS) == 0U))) {
		sys_write32(0U, config->base + IFX_SMIF_INTR_MASK);
		k_sem_give(&data->done);
		return;
	}

	if (data->packet->dir == MSPI_RX) {
		sys_write32(FIELD_PREP(IFX_SMIF_FIFO_TRIGGER_LEVEL,
				       MIN(left, IFX_SMIF_FIFO_DEPTH) - 1U),
			    config->base + IFX_SMIF_RX_DATA_FIFO_CTL);
		sys_write32(IFX_SMIF_INTR_TR_RX_REQ, config->base + IFX_SMIF_INTR_MASK);
		return;
	}

	sys_write32(FIELD_PREP(IFX_SMIF_FIFO_TRIGGER_LEVEL,
			       (left == 0U) ? 0U : (IFX_SMIF_FIFO_DEPTH - IFX_SMIF_FIFO_BURST)),
		    config->base + IFX_SMIF_TX_DATA_FIFO_CTL);
	sys_write32(IFX_SMIF_INTR_TR_TX_REQ, config->base + IFX_SMIF_INTR_MASK);
}

static void smif_isr(const struct device *dev)
{
	const struct smif_config *config = dev->config;
	struct smif_data *data = dev->data;

	sys_write32(IFX_SMIF_INTR_TR_TX_REQ | IFX_SMIF_INTR_TR_RX_REQ,
		    config->base + IFX_SMIF_INTR);

	if (data->packet->dir == MSPI_RX) {
		smif_rx_fifo(dev);
	} else {
		smif_tx_fifo(dev);
	}

	smif_arm(dev);
}

static int smif_data_phase(const struct device *dev, const struct mspi_xfer *xfer,
			   const struct mspi_xfer_packet *packet)
{
	const struct smif_config *config = dev->config;
	struct smif_data *data = dev->data;
	uint32_t word = FIELD_PREP(IFX_SMIF_CMD_TYPE, (packet->dir == MSPI_RX) ?
							      IFX_SMIF_CMD_RX_COUNT :
							      IFX_SMIF_CMD_TX_COUNT) |
			smif_phase(data, IFX_SMIF_PHASE_DATA);
	uint8_t unit = smif_is_word(word) ? 2U : 1U;
	uint32_t len = ROUND_UP(packet->num_bytes, unit);

	word |= FIELD_PREP(IFX_SMIF_CMD_PAYLOAD, (len / unit) - 1U);

	if (!xfer->hold_ce) {
		word |= IFX_SMIF_CMD_LAST;
	}

	data->packet = packet;
	data->pos = 0U;
	data->len = len;
	data->swap = (packet->dir == MSPI_RX) && (unit == 2U) &&
		     (config->ddr_byte_order[data->dev_cfg.ce_num] != 0U) &&
		     (packet->cmd != config->read_cmd[data->dev_cfg.ce_num]);
	k_sem_reset(&data->done);

	sys_write32(IFX_SMIF_INTR_TR_TX_REQ | IFX_SMIF_INTR_TR_RX_REQ,
		    config->base + IFX_SMIF_INTR);
	sys_write32(word, config->base + IFX_SMIF_TX_CMD_FIFO_WR);
	smif_arm(dev);

	if (k_sem_take(&data->done, K_MSEC(xfer->timeout)) != 0) {
		LOG_ERR("Data phase timed out");
		return -ETIMEDOUT;
	}

	return 0;
}

static int smif_check_packet(const struct smif_data *data, const struct mspi_xfer *xfer,
			     const struct mspi_xfer_packet *packet, uint16_t dummy)
{
	if ((packet->num_bytes > IFX_SMIF_COUNT_MAX) ||
	    ((dummy != 0U) && (packet->num_bytes == 0U))) {
		return -EINVAL;
	}

	if (smif_is_word(smif_phase(data, IFX_SMIF_PHASE_CMD)) && ((xfer->cmd_length % 2U) != 0U)) {
		return -EINVAL;
	}

	if (smif_is_word(smif_phase(data, IFX_SMIF_PHASE_ADDR)) &&
	    ((xfer->addr_length % 2U) != 0U)) {
		return -EINVAL;
	}

	if (smif_is_word(smif_phase(data, IFX_SMIF_PHASE_DATA)) && (packet->dir == MSPI_TX) &&
	    ((packet->num_bytes % 2U) != 0U)) {
		return -EINVAL;
	}

	return 0;
}

static int smif_packet(const struct device *dev, const struct mspi_xfer *xfer,
		       const struct mspi_xfer_packet *packet)
{
	const struct smif_config *config = dev->config;
	struct smif_data *data = dev->data;
	uint32_t select = FIELD_PREP(IFX_SMIF_CMD_TYPE, IFX_SMIF_CMD_TX) |
			  FIELD_PREP(IFX_SMIF_CMD_SEL, BIT(data->dev_cfg.ce_num));
	uint16_t dummy = (packet->dir == MSPI_RX) ? xfer->rx_dummy : xfer->tx_dummy;
	bool header_last = (packet->num_bytes == 0U) && !xfer->hold_ce;
	int rc;

	rc = smif_check_packet(data, xfer, packet, dummy);
	if (rc != 0) {
		return rc;
	}

	if (!WAIT_FOR(smif_fifo_used(dev, IFX_SMIF_TX_CMD_FIFO_STATUS) == 0U,
		      DIV_ROUND_UP(IFX_SMIF_DRAIN_CYCLES, IFX_SMIF_MEM_CLK_MIN_MHZ), NULL)) {
		LOG_ERR("Command FIFO did not drain");
		return -ETIMEDOUT;
	}

	smif_push_value(dev, select | smif_phase(data, IFX_SMIF_PHASE_CMD), packet->cmd,
			xfer->cmd_length, header_last && (xfer->addr_length == 0U));
	smif_push_value(dev, select | smif_phase(data, IFX_SMIF_PHASE_ADDR), packet->address,
			xfer->addr_length, header_last);

	if (dummy != 0U) {
		uint32_t word = FIELD_PREP(IFX_SMIF_CMD_TYPE, IFX_SMIF_CMD_DUMMY_COUNT) |
				smif_phase(data, IFX_SMIF_PHASE_DATA) |
				FIELD_PREP(IFX_SMIF_CMD_PAYLOAD, dummy - 1U);

		if (data->dev_cfg.dqs_enable && (packet->dir == MSPI_RX)) {
			word |= IFX_SMIF_CMD_RWDS_CAPTURE;
		}

		sys_write32(word, config->base + IFX_SMIF_TX_CMD_FIFO_WR);
	}

	if (packet->num_bytes != 0U) {
		rc = smif_data_phase(dev, xfer, packet);
	}

	if ((rc != 0) || xfer->hold_ce) {
		return rc;
	}

	return smif_wait_idle(dev, IFX_SMIF_DRAIN_CYCLES);
}

static int smif_clk_if_rate(const struct device *dev, uint32_t *rate)
{
	const struct smif_config *config = dev->config;
	struct ifx_clk clk = {
		.clk = IFX_CLK_HF,
		.clk_id = config->clock_id,
	};

	return clock_control_get_rate(config->clock_dev, (clock_control_subsys_t)&clk, rate);
}

static uint8_t smif_dll_speed_mode(uint32_t rate)
{
	if (rate <= MHZ(180)) {
		return 0U;
	} else if (rate <= MHZ(266)) {
		return 1U;
	} else if (rate <= MHZ(333)) {
		return 2U;
	}

	return 3U;
}

static void smif_bridge_bypass(const struct smif_config *config)
{
	for (uint8_t core = 0U; core < IFX_SMIF_BRIDGE_CORE_NUM; core++) {
		if ((sys_read32(config->bridge + IFX_SMIF_BRIDGE_CORE(core) + IFX_SMIF_CTL) &
		     IFX_SMIF_CTL_XIP_MODE) != 0U) {
			return;
		}
	}

	sys_clear_bits(config->bridge, IFX_SMIF_BRIDGE_CTL_ENABLED);
}

static int smif_enable(const struct device *dev, uint32_t ctl, uint32_t ctl2)
{
	const struct smif_config *config = dev->config;

	sys_write32(ctl, config->base + IFX_SMIF_CTL);

	sys_write32(ctl2, config->base + IFX_SMIF_CTL2);

	sys_write32(ctl | IFX_SMIF_CTL_ENABLED, config->base + IFX_SMIF_CTL);

	if (!WAIT_FOR((sys_read32(config->base + IFX_SMIF_STATUS) &
		       IFX_SMIF_STATUS_DLL_LOCKED) != 0U,
		      IFX_SMIF_DLL_LOCK_US, NULL)) {
		LOG_ERR("DLL did not lock");
		return -ETIMEDOUT;
	}

	k_busy_wait(IFX_SMIF_DLL_SETTLE_US);

	return 0;
}

static int smif_abort(const struct device *dev)
{
	const struct smif_config *config = dev->config;

	sys_write32(0U, config->base + IFX_SMIF_INTR_MASK);

	return smif_enable(dev, sys_read32(config->base + IFX_SMIF_CTL) & ~IFX_SMIF_CTL_ENABLED,
			   sys_read32(config->base + IFX_SMIF_CTL2));
}

static bool smif_xip_serves(const struct device *dev, uint8_t cs)
{
	const struct smif_config *config = dev->config;

	return (sys_read32(config->base + IFX_SMIF_DEVICE_CTL(cs)) &
		IFX_SMIF_DEVICE_CTL_ENABLED) != 0U;
}

static bool smif_xip_enabled(const struct device *dev)
{
	const struct smif_config *config = dev->config;

	for (uint8_t cs = 0U; cs < IFX_SMIF_CS_NUM; cs++) {
		if (((config->cs_mask & BIT(cs)) != 0U) && smif_xip_serves(dev, cs)) {
			return true;
		}
	}

	return false;
}

static int smif_set_clock(const struct device *dev)
{
	const struct smif_config *config = dev->config;
	struct smif_data *data = dev->data;
	uint32_t freq = data->dev_cfg.freq;
	uint32_t ctl2 = sys_read32(config->base + IFX_SMIF_CTL2);
	uint8_t cs = data->dev_cfg.ce_num;
	uint32_t capture = 0U;
	uint8_t clkout_div = 0U;
	uint32_t rate;
	int rc;

	rc = smif_clk_if_rate(dev, &rate);
	if (rc != 0) {
		return rc;
	}

	while ((clkout_div < IFX_SMIF_CLKOUT_DIV_MAX) && ((rate >> (clkout_div + 1U)) > freq)) {
		clkout_div++;
	}

	if ((rate >> (clkout_div + 1U)) > freq) {
		LOG_ERR("Cannot run the memory clock at or below %u Hz", freq);
		return -ENOTSUP;
	}

	ctl2 &= ~(IFX_SMIF_CTL2_CLKOUT_DIV | IFX_SMIF_CTL2_RX_CAPTURE_MODE);
	ctl2 |= FIELD_PREP(IFX_SMIF_CTL2_CLKOUT_DIV, clkout_div);

	if (data->dev_cfg.dqs_enable) {
		ctl2 |= FIELD_PREP(IFX_SMIF_CTL2_RX_CAPTURE_MODE, IFX_SMIF_RX_CAPTURE_DQS);
		capture = IFX_SMIF_RX_CAPTURE_DDR_PIPELINE_POS |
			  FIELD_PREP(IFX_SMIF_RX_CAPTURE_NEG_SDL_TAP_SEL, config->sdl_tap[cs]) |
			  FIELD_PREP(IFX_SMIF_RX_CAPTURE_POS_SDL_TAP_SEL, config->sdl_tap[cs]);
	} else if ((smif_phase(data, IFX_SMIF_PHASE_DATA) & IFX_SMIF_CMD_DDR) != 0U) {
		capture = IFX_SMIF_RX_CAPTURE_DDR_PIPELINE_POS | IFX_SMIF_RX_CAPTURE_DDR_SWAP_BYTES;
	}

	if (!smif_xip_serves(dev, cs)) {
		sys_write32(capture, config->base + IFX_SMIF_DEVICE_RX_CAPTURE_CONFIG(cs));
	}

	if (ctl2 == sys_read32(config->base + IFX_SMIF_CTL2)) {
		return 0;
	}

	if (smif_xip_enabled(dev)) {
		LOG_ERR("Cannot change the interface clock while XIP is enabled");
		return -EBUSY;
	}

	return smif_enable(dev, sys_read32(config->base + IFX_SMIF_CTL) & ~IFX_SMIF_CTL_ENABLED,
			   ctl2);
}

static int smif_check_dev_cfg(const struct smif_config *config,
			      const enum mspi_dev_cfg_mask param_mask,
			      const struct mspi_dev_cfg *cfg)
{
	if (((param_mask & MSPI_DEVICE_CONFIG_CE_NUM) != 0U) &&
	    ((cfg->ce_num >= IFX_SMIF_CS_NUM) || ((config->cs_mask & BIT(cfg->ce_num)) == 0U))) {
		return -ENOTSUP;
	}

	if (((param_mask & MSPI_DEVICE_CONFIG_IO_MODE) != 0U) &&
	    (cfg->io_mode >= MSPI_IO_MODE_HEX)) {
		return -ENOTSUP;
	}

	if (((param_mask & MSPI_DEVICE_CONFIG_CPP) != 0U) && (cfg->cpp != MSPI_CPP_MODE_0)) {
		return -ENOTSUP;
	}

	if (((param_mask & MSPI_DEVICE_CONFIG_CE_POL) != 0U) &&
	    (cfg->ce_polarity != MSPI_CE_ACTIVE_LOW)) {
		return -ENOTSUP;
	}

	return 0;
}

static int smif_get_channel_status(const struct device *dev, uint8_t ch)
{
	const struct smif_config *config = dev->config;
	struct smif_data *data = dev->data;

	ARG_UNUSED(ch);

	(void)k_mutex_lock(&data->ctx_lock, K_FOREVER);

	if (smif_xip_enabled(dev)) {
		if (smif_wait_idle(dev, IFX_SMIF_DRAIN_CYCLES) != 0) {
			(void)smif_abort(dev);
		}

		sys_write32(IFX_SMIF_SLOW_CA_CMD_INV, config->base + IFX_SMIF_SLOW_CA_CMD);
		sys_set_bits(config->base + IFX_SMIF_CTL, IFX_SMIF_CTL_XIP_MODE);
	}

	data->dev_id = NULL;
	(void)k_mutex_unlock(&data->lock);
	(void)k_mutex_unlock(&data->ctx_lock);

	return 0;
}

static int smif_dev_config(const struct device *dev, const struct mspi_dev_id *dev_id,
			   const enum mspi_dev_cfg_mask param_mask, const struct mspi_dev_cfg *cfg)
{
	const struct smif_config *config = dev->config;
	struct smif_data *data = dev->data;
	int rc;

	if (dev_id != data->dev_id) {
		rc = k_mutex_lock(&data->lock, K_MSEC(CONFIG_MSPI_COMPLETION_TIMEOUT_TOLERANCE));
		if (rc != 0) {
			return -EBUSY;
		}

		data->dev_id = dev_id;

		rc = smif_wait_idle(dev, IFX_SMIF_XIP_BUSY_CYCLES);
		if (rc != 0) {
			(void)smif_get_channel_status(dev, 0U);
			return rc;
		}

		sys_clear_bits(config->base + IFX_SMIF_CTL, IFX_SMIF_CTL_XIP_MODE);
	}

	(void)k_mutex_lock(&data->ctx_lock, K_FOREVER);

	rc = smif_check_dev_cfg(config, param_mask, cfg);
	if (rc != 0) {
		(void)smif_get_channel_status(dev, 0U);
		(void)k_mutex_unlock(&data->ctx_lock);
		return rc;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_FREQUENCY) != 0U) {
		data->dev_cfg.freq = cfg->freq;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_CE_NUM) != 0U) {
		data->dev_cfg.ce_num = cfg->ce_num;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_IO_MODE) != 0U) {
		data->dev_cfg.io_mode = cfg->io_mode;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_DATA_RATE) != 0U) {
		data->dev_cfg.data_rate = cfg->data_rate;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_DQS) != 0U) {
		data->dev_cfg.dqs_enable = cfg->dqs_enable;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_RX_DUMMY) != 0U) {
		data->dev_cfg.rx_dummy = cfg->rx_dummy;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_TX_DUMMY) != 0U) {
		data->dev_cfg.tx_dummy = cfg->tx_dummy;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_READ_CMD) != 0U) {
		data->dev_cfg.read_cmd = cfg->read_cmd;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_WRITE_CMD) != 0U) {
		data->dev_cfg.write_cmd = cfg->write_cmd;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_CMD_LEN) != 0U) {
		data->dev_cfg.cmd_length = cfg->cmd_length;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_ADDR_LEN) != 0U) {
		data->dev_cfg.addr_length = cfg->addr_length;
	}

	if ((param_mask & (MSPI_DEVICE_CONFIG_FREQUENCY | MSPI_DEVICE_CONFIG_DQS |
			   MSPI_DEVICE_CONFIG_DATA_RATE)) == 0U) {
		(void)k_mutex_unlock(&data->ctx_lock);
		return 0;
	}

	rc = smif_set_clock(dev);
	if (rc != 0) {
		(void)smif_get_channel_status(dev, 0U);
	}

	(void)k_mutex_unlock(&data->ctx_lock);

	return rc;
}

static int smif_transceive(const struct device *dev, const struct mspi_dev_id *dev_id,
			   const struct mspi_xfer *xfer)
{
	struct smif_data *data = dev->data;
	int rc = 0;

	if (dev_id != data->dev_id) {
		return -EINVAL;
	}

	if (xfer->async || (xfer->xfer_mode != MSPI_PIO)) {
		return -ENOTSUP;
	}

	(void)k_mutex_lock(&data->ctx_lock, K_FOREVER);

	for (uint32_t i = 0U; (i < xfer->num_packet) && (rc == 0); i++) {
		rc = smif_packet(dev, xfer, &xfer->packets[i]);
	}

	if (rc == -ETIMEDOUT) {
		(void)smif_abort(dev);
	}

	(void)k_mutex_unlock(&data->ctx_lock);

	return rc;
}

static void smif_xip_path(const struct smif_data *data, mem_addr_t path, uint32_t cmd,
			  uint16_t dummy, uint32_t dummy_ctl)
{
	if (dummy != 0U) {
		dummy_ctl |= FIELD_PREP(IFX_SMIF_PATH_SIZE5, dummy - 1U) |
			     FIELD_PREP(IFX_SMIF_PATH_PRESENT2, 1U);
	}

	sys_write32(FIELD_PREP(IFX_SMIF_PATH_CODE, cmd) | smif_phase(data, IFX_SMIF_PHASE_CMD) |
			    FIELD_PREP(IFX_SMIF_PATH_PRESENT2, data->dev_cfg.cmd_length),
		    path + IFX_SMIF_PATH_CMD_CTL);
	sys_write32(smif_phase(data, IFX_SMIF_PHASE_ADDR), path + IFX_SMIF_PATH_ADDR_CTL);
	sys_write32(0U, path + IFX_SMIF_PATH_MODE_CTL);
	sys_write32(dummy_ctl, path + IFX_SMIF_PATH_DUMMY_CTL);
	sys_write32(smif_phase(data, IFX_SMIF_PHASE_DATA), path + IFX_SMIF_PATH_DATA_CTL);
}

static int smif_memmap_config(const struct device *dev, const struct mspi_dev_id *dev_id,
			      const struct mspi_memmap_cfg *cfg)
{
	const struct smif_config *config = dev->config;
	struct smif_data *data = dev->data;
	uint32_t device_ctl;
	uint8_t size3;
	bool hyperbus;
	uint8_t cs;

	if (dev_id != data->dev_id) {
		return -EINVAL;
	}

	if (cfg->enable && (!IS_POWER_OF_TWO(cfg->size) ||
			    ((cfg->address_offset % cfg->size) != 0U) ||
			    ((cfg->address_offset + cfg->size) > config->memmap_size))) {
		return -EINVAL;
	}

	(void)k_mutex_lock(&data->ctx_lock, K_FOREVER);

	cs = data->dev_cfg.ce_num;
	device_ctl = FIELD_PREP(IFX_SMIF_DEVICE_CTL_DATA_SEL, config->data_select[cs]);
	hyperbus = (data->dev_cfg.addr_length == IFX_SMIF_HB_ADDR_LEN);
	size3 = hyperbus ? IFX_SMIF_DEVICE_ADDR_CTL_SIZE3_HB : (data->dev_cfg.addr_length - 1U);

	if (smif_xip_serves(dev, cs)) {
		(void)k_mutex_unlock(&data->ctx_lock);
		return -EBUSY;
	}

	sys_write32(device_ctl, config->base + IFX_SMIF_DEVICE_CTL(cs));

	if (!cfg->enable) {
		(void)k_mutex_unlock(&data->ctx_lock);
		return 0;
	}

	if ((sys_read32(config->bridge) & IFX_SMIF_BRIDGE_CTL_ENABLED) != 0U) {
		LOG_ERR("Cannot map: AXI WRAP is supported only if the SMIF bridge is disabled");
		(void)k_mutex_unlock(&data->ctx_lock);
		return -ENOTSUP;
	}

	if ((data->dev_cfg.addr_length == 0U) ||
	    (data->dev_cfg.rx_dummy > IFX_SMIF_PATH_DUMMY_MAX) ||
	    (data->dev_cfg.tx_dummy > IFX_SMIF_PATH_DUMMY_MAX)) {
		(void)k_mutex_unlock(&data->ctx_lock);
		return -EINVAL;
	}

	sys_write32(config->memmap_base + cfg->address_offset,
		    config->base + IFX_SMIF_DEVICE_ADDR(cs));
	sys_write32(~(cfg->size - 1U), config->base + IFX_SMIF_DEVICE_MASK(cs));
	sys_write32(FIELD_PREP(IFX_SMIF_DEVICE_ADDR_CTL_SIZE3, size3),
		    config->base + IFX_SMIF_DEVICE_ADDR_CTL(cs));
	smif_xip_path(data, config->base + IFX_SMIF_DEVICE_RD(cs), data->dev_cfg.read_cmd,
		      data->dev_cfg.rx_dummy, 0U);

	if (cfg->permission == MSPI_MEMMAP_READ_WRITE) {
		smif_xip_path(data, config->base + IFX_SMIF_DEVICE_WR(cs), data->dev_cfg.write_cmd,
			      data->dev_cfg.tx_dummy, hyperbus ? IFX_SMIF_PATH_RWDS_EN : 0U);
		device_ctl |= IFX_SMIF_DEVICE_CTL_WR_EN;
		sys_clear_bits(config->base + IFX_SMIF_SLOW_CA_CTL, IFX_SMIF_SLOW_CA_CTL_ENABLED);
	}

	if (config->merge_timeout[cs] != 0U) {
		device_ctl |= IFX_SMIF_DEVICE_CTL_MERGE_EN |
			      FIELD_PREP(IFX_SMIF_DEVICE_CTL_MERGE_TIMEOUT,
					 LOG2(config->merge_timeout[cs]) / 4U);
	}

	sys_write32(device_ctl | IFX_SMIF_DEVICE_CTL_ENABLED,
		    config->base + IFX_SMIF_DEVICE_CTL(cs));

	(void)k_mutex_unlock(&data->ctx_lock);

	return 0;
}

static int smif_config(const struct mspi_dt_spec *spec)
{
	ARG_UNUSED(spec);

	return -ENOTSUP;
}

static int smif_init(const struct device *dev)
{
	const struct smif_config *config = dev->config;
	struct smif_data *data = dev->data;
	uint32_t ctl = FIELD_PREP(IFX_SMIF_CTL_DESELECT_DELAY, config->deselect_cycles - 1U) |
		       FIELD_PREP(IFX_SMIF_CTL_SELECT_SETUP_DELAY, IFX_SMIF_SELECT_DELAY_RESET) |
		       FIELD_PREP(IFX_SMIF_CTL_SELECT_HOLD_DELAY, IFX_SMIF_SELECT_DELAY_RESET);
	uint32_t ctl2 = 0U;
	uint32_t rate;
	int rc;

	k_mutex_init(&data->lock);
	k_mutex_init(&data->ctx_lock);
	k_sem_init(&data->done, 0, 1);
	config->irq_config();

	if ((sys_read32(config->base + IFX_SMIF_CTL) &
	     (IFX_SMIF_CTL_ENABLED | IFX_SMIF_CTL_XIP_MODE)) ==
	    (IFX_SMIF_CTL_ENABLED | IFX_SMIF_CTL_XIP_MODE)) {
		return 0;
	}

	rc = pinctrl_apply_state(config->pcfg, PINCTRL_STATE_DEFAULT);
	if (rc < 0) {
		return rc;
	}

	rc = smif_clk_if_rate(dev, &rate);
	if (rc != 0) {
		return rc;
	}

	if (rate < IFX_SMIF_DLL_MIN_HZ) {
		LOG_ERR("DLL needs at least %u Hz, clock is %u Hz", IFX_SMIF_DLL_MIN_HZ, rate);
		return -ENOTSUP;
	}

	ctl2 = FIELD_PREP(IFX_SMIF_CTL2_DLL_SPEED_MODE, smif_dll_speed_mode(rate)) |
	       FIELD_PREP(IFX_SMIF_CTL2_CLKOUT_DIV, IFX_SMIF_CLKOUT_DIV_MAX) |
	       FIELD_PREP(IFX_SMIF_CTL2_MDL_TAP_SEL, config->mdl_tap) |
	       FIELD_PREP(IFX_SMIF_CTL2_RX_CAPTURE_MODE, IFX_SMIF_RX_CAPTURE_SPI) |
	       FIELD_PREP(IFX_SMIF_CTL2_RX_CHASE_MARGIN, IFX_SMIF_RX_CHASE_MARGIN_DEF) |
	       IFX_SMIF_CTL2_TX_SDR_EXTRA_SETUP;

	for (uint8_t cs = 0U; cs < IFX_SMIF_CS_NUM; cs++) {
		if ((config->cs_mask & BIT(cs)) == 0U) {
			continue;
		}

		sys_write32(FIELD_PREP(IFX_SMIF_DEVICE_CTL_DATA_SEL, config->data_select[cs]),
			    config->base + IFX_SMIF_DEVICE_CTL(cs));
	}

	smif_bridge_bypass(config);

	return smif_enable(dev, ctl, ctl2);
}

static DEVICE_API(mspi, smif_api) = {
	.config = smif_config,
	.dev_config = smif_dev_config,
	.get_channel_status = smif_get_channel_status,
	.transceive = smif_transceive,
	.memmap_config = smif_memmap_config,
};

#define IFX_SMIF_CLOCK_ID(node)                                                                    \
	COND_CODE_1(DT_REG_HAS_IDX(DT_CLOCKS_CTLR(node), 0),                                       \
		    (DT_REG_ADDR(DT_CLOCKS_CTLR(node))), (0))

#define IFX_SMIF_CS(child)       DT_PROP_OR(child, mspi_hardware_ce_num, 0)
#define IFX_SMIF_CS_BIT(child)   BIT(IFX_SMIF_CS(child))
#define IFX_SMIF_READ_CMD(child) [IFX_SMIF_CS(child)] = DT_PROP_OR(child, read_command, 0),

#define IFX_SMIF_DEFINE(node)                                                                      \
	PINCTRL_DT_DEFINE(node);                                                                   \
	static void smif_irq_config_##node(void)                                                   \
	{                                                                                          \
		IRQ_CONNECT(DT_IRQN(node), DT_IRQ(node, priority), smif_isr, DEVICE_DT_GET(node),  \
			    0);                                                                    \
		irq_enable(DT_IRQN(node));                                                         \
	}                                                                                          \
	static struct smif_data smif_data_##node;                                                  \
	static const struct smif_config smif_config_##node = {                                     \
		.base = DT_REG_ADDR_BY_NAME(node, core),                                           \
		.memmap_base = DT_REG_ADDR_BY_NAME(node, memmap),                                  \
		.memmap_size = DT_REG_SIZE_BY_NAME(node, memmap),                                  \
		.bridge = DT_REG_ADDR_BY_NAME_OR(node, bridge, 0),                                 \
		.pcfg = PINCTRL_DT_DEV_CONFIG_GET(node),                                           \
		.clock_dev = DEVICE_DT_GET_OR_NULL(DT_NODELABEL(clocks)),                          \
		.irq_config = smif_irq_config_##node,                                              \
		.clock_id = IFX_SMIF_CLOCK_ID(node),                                               \
		.deselect_cycles = DT_PROP(node, infineon_deselect_cycles),                        \
		.mdl_tap = DT_PROP_OR(node, infineon_mdl_tap, 0),                                  \
		.cs_mask = DT_FOREACH_CHILD_STATUS_OKAY_SEP(node, IFX_SMIF_CS_BIT, (|)),           \
		.sdl_tap = DT_PROP_OR(node, infineon_sdl_tap, {0}),                                \
		.data_select = DT_PROP(node, infineon_data_select),                                \
		.merge_timeout = DT_PROP(node, infineon_merge_timeout),                            \
		.ddr_byte_order = DT_PROP(node, infineon_ddr_byte_order),                          \
		.read_cmd = {DT_FOREACH_CHILD_STATUS_OKAY(node, IFX_SMIF_READ_CMD)},               \
	};                                                                                         \
	DEVICE_DT_DEFINE(node, smif_init, NULL, &smif_data_##node, &smif_config_##node,            \
			 POST_KERNEL, CONFIG_MSPI_INIT_PRIORITY, &smif_api);

DT_FOREACH_STATUS_OKAY(infineon_smif_v4, IFX_SMIF_DEFINE)
