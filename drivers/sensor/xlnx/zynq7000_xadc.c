/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-FileCopyrightText: Copyright (c) 2026 David Paul-Beier
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Xilinx Zynq-7000 XADC sensor driver (PS-XADC interface)
 *
 * Reads the on-die temperature and the internal supply monitors and sets their
 * alarm thresholds through the XADCIF command/data FIFOs located in the DevCfg
 * block (UG585 chapter 30, UG480). Transfers are polled.
 */

#define DT_DRV_COMPAT xlnx_zynq_xadc_1_00_a

#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/zynq7000_xadc.h>
#include <zephyr/drivers/syscon.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(zynq7000_xadc, CONFIG_SENSOR_LOG_LEVEL);

/* XADCIF registers (offsets from 0xF8007100) */
#define XADCIF_CFG     0x00
#define XADCIF_INTSTS  0x04
#define XADCIF_INTMSK  0x08
#define XADCIF_MSTS    0x0c
#define XADCIF_CMDFIFO 0x10
#define XADCIF_RDFIFO  0x14
#define XADCIF_MCTL    0x18

#define XADC_CFG_ENABLE        BIT(31)
#define XADC_CFG_WEDGE         BIT(13)
#define XADC_CFG_REDGE         BIT(12)
#define XADC_CFG_TCKRATE_MASK  GENMASK(9, 8)
#define XADC_CFG_TCKRATE_DIV16 3U
#define XADC_CFG_IGAP_MASK     GENMASK(4, 0)
#define XADC_CFG_IGAP_CYCLES   20U

#define XADC_MSTS_DFIFO_LVL_MASK GENMASK(15, 12)
#define XADC_MSTS_DFIFOE         BIT(8)

#define XADC_MCTL_RESET BIT(4)

/* Command word written to XADCIF_CMDFIFO; the data field is zero for reads */
#define XADC_CMD_OPCODE_MASK  GENMASK(29, 26)
#define XADC_CMD_ADDR_MASK    GENMASK(25, 16)
#define XADC_CMD_DATA_MASK    GENMASK(15, 0)
#define XADC_CMD_OPCODE_NOP   0U
#define XADC_CMD_OPCODE_READ  1U
#define XADC_CMD_OPCODE_WRITE 2U

/* XADC status registers (DRP addresses) */
#define XADC_REG_TEMP     0x00
#define XADC_REG_VCCINT   0x01
#define XADC_REG_VCCAUX   0x02
#define XADC_REG_VCCBRAM  0x06
#define XADC_REG_VCCPINT  0x0d
#define XADC_REG_VCCPAUX  0x0e
#define XADC_REG_VCCO_DDR 0x0f

/* 12-bit result left-aligned in the 16-bit register */
#define XADC_RAW_SHIFT       4
#define XADC_RESOLUTION_BITS 12
/* Transfer function from UG480: T[C] = raw * 503.975 / 4096 - 273.15 */
#define XADC_TEMP_SCALE_MC   503975LL
#define XADC_TEMP_OFFSET_MC  273150LL
/* Supply monitors: V = raw * 3.0 / 4096 */
#define XADC_SUPPLY_FS_UV    3000000LL

#define XADC_SLCR_PCAP_CLK_CTRL 0x168
#define XADC_SLCR_PCAP_CLKACT   BIT(0)

#define XADC_TIMEOUT_US 5000
#define XADC_POLL_US    5

enum xadc_sample_idx {
	XADC_IDX_TEMP,
	XADC_IDX_VCCINT,
	XADC_IDX_VCCAUX,
	XADC_IDX_VCCBRAM,
	XADC_IDX_VCCPINT,
	XADC_IDX_VCCPAUX,
	XADC_IDX_VCCO_DDR,
	XADC_IDX_COUNT,
};

static const uint8_t xadc_regs[XADC_IDX_COUNT] = {
	[XADC_IDX_TEMP] = XADC_REG_TEMP,
	[XADC_IDX_VCCINT] = XADC_REG_VCCINT,
	[XADC_IDX_VCCAUX] = XADC_REG_VCCAUX,
	[XADC_IDX_VCCBRAM] = XADC_REG_VCCBRAM,
	[XADC_IDX_VCCPINT] = XADC_REG_VCCPINT,
	[XADC_IDX_VCCPAUX] = XADC_REG_VCCPAUX,
	[XADC_IDX_VCCO_DDR] = XADC_REG_VCCO_DDR,
};

/*
 * Alarm threshold registers. 0x53 and 0x57 belong to the over-temperature
 * alarm and are left alone. For the temperature the lower threshold is the
 * level at which the alarm resets.
 */
static const uint8_t xadc_upper_regs[XADC_IDX_COUNT] = {
	[XADC_IDX_TEMP] = 0x50,
	[XADC_IDX_VCCINT] = 0x51,
	[XADC_IDX_VCCAUX] = 0x52,
	[XADC_IDX_VCCBRAM] = 0x58,
	[XADC_IDX_VCCPINT] = 0x59,
	[XADC_IDX_VCCPAUX] = 0x5a,
	[XADC_IDX_VCCO_DDR] = 0x5b,
};

static const uint8_t xadc_lower_regs[XADC_IDX_COUNT] = {
	[XADC_IDX_TEMP] = 0x54,
	[XADC_IDX_VCCINT] = 0x55,
	[XADC_IDX_VCCAUX] = 0x56,
	[XADC_IDX_VCCBRAM] = 0x5c,
	[XADC_IDX_VCCPINT] = 0x5d,
	[XADC_IDX_VCCPAUX] = 0x5e,
	[XADC_IDX_VCCO_DDR] = 0x5f,
};

struct zynq_xadc_config {
	DEVICE_MMIO_ROM;
	const struct device *slcr;
};

struct zynq_xadc_data {
	DEVICE_MMIO_RAM;
	struct k_mutex lock;
	uint16_t raw[XADC_IDX_COUNT];
};

static inline uint32_t xadc_read32(const struct device *dev, uint32_t off)
{
	return sys_read32(DEVICE_MMIO_GET(dev) + off);
}

static inline void xadc_write32(const struct device *dev, uint32_t off, uint32_t val)
{
	sys_write32(val, DEVICE_MMIO_GET(dev) + off);
}

/* Read one XADC register; the caller holds the lock. */
static int xadc_read_reg(const struct device *dev, uint8_t reg, uint16_t *val)
{
	if (!WAIT_FOR(xadc_read32(dev, XADCIF_MSTS) & XADC_MSTS_DFIFOE, XADC_TIMEOUT_US,
		      (void)xadc_read32(dev, XADCIF_RDFIFO))) {
		return -ETIMEDOUT;
	}

	xadc_write32(dev, XADCIF_CMDFIFO,
		     FIELD_PREP(XADC_CMD_OPCODE_MASK, XADC_CMD_OPCODE_READ) |
			     FIELD_PREP(XADC_CMD_ADDR_MASK, reg));
	xadc_write32(dev, XADCIF_CMDFIFO, FIELD_PREP(XADC_CMD_OPCODE_MASK, XADC_CMD_OPCODE_NOP));

	/* The first response belongs to the READ command slot, the second one has the data */
	if (!WAIT_FOR(FIELD_GET(XADC_MSTS_DFIFO_LVL_MASK, xadc_read32(dev, XADCIF_MSTS)) >= 2U,
		      XADC_TIMEOUT_US, k_busy_wait(XADC_POLL_US))) {
		return -ETIMEDOUT;
	}

	(void)xadc_read32(dev, XADCIF_RDFIFO);
	*val = xadc_read32(dev, XADCIF_RDFIFO) & 0xffffU;

	return 0;
}

/* Write one XADC register; the caller holds the lock. */
static int xadc_write_reg(const struct device *dev, uint8_t reg, uint16_t val)
{
	if (!WAIT_FOR(xadc_read32(dev, XADCIF_MSTS) & XADC_MSTS_DFIFOE, XADC_TIMEOUT_US,
		      (void)xadc_read32(dev, XADCIF_RDFIFO))) {
		return -ETIMEDOUT;
	}

	xadc_write32(dev, XADCIF_CMDFIFO,
		     FIELD_PREP(XADC_CMD_OPCODE_MASK, XADC_CMD_OPCODE_WRITE) |
			     FIELD_PREP(XADC_CMD_ADDR_MASK, reg) |
			     FIELD_PREP(XADC_CMD_DATA_MASK, val));

	/* A write also returns one word, which carries no data */
	if (!WAIT_FOR(FIELD_GET(XADC_MSTS_DFIFO_LVL_MASK, xadc_read32(dev, XADCIF_MSTS)) >= 1U,
		      XADC_TIMEOUT_US, k_busy_wait(XADC_POLL_US))) {
		return -ETIMEDOUT;
	}

	(void)xadc_read32(dev, XADCIF_RDFIFO);

	return 0;
}

static int channel_index(enum sensor_channel chan)
{
	if (chan == SENSOR_CHAN_DIE_TEMP) {
		return XADC_IDX_TEMP;
	}
	if (chan >= (enum sensor_channel)SENSOR_CHAN_XADC_VCCINT &&
	    chan <= (enum sensor_channel)SENSOR_CHAN_XADC_VCCO_DDR) {
		return XADC_IDX_VCCINT + (int)chan - (int)SENSOR_CHAN_XADC_VCCINT;
	}
	return -ENOTSUP;
}

static int zynq_xadc_sample_fetch(const struct device *dev, enum sensor_channel chan)
{
	struct zynq_xadc_data *data = dev->data;
	uint16_t raw[XADC_IDX_COUNT];
	int first = 0;
	int end = XADC_IDX_COUNT;
	int err = 0;

	if (chan != SENSOR_CHAN_ALL) {
		first = channel_index(chan);
		if (first < 0) {
			return first;
		}
		end = first + 1;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	for (int i = first; i < end; i++) {
		err = xadc_read_reg(dev, xadc_regs[i], &raw[i]);
		if (err) {
			LOG_ERR("XADC register 0x%02x read timed out", xadc_regs[i]);
			break;
		}
	}
	if (err == 0) {
		memcpy(&data->raw[first], &raw[first], (end - first) * sizeof(raw[0]));
	}
	k_mutex_unlock(&data->lock);

	return err;
}

/* Convert a register value (result or threshold) of channel idx */
static int xadc_reg_to_value(int idx, uint16_t reg_val, struct sensor_value *val)
{
	int64_t raw = reg_val >> XADC_RAW_SHIFT;

	if (idx == XADC_IDX_TEMP) {
		return sensor_value_from_micro(
			val, ((raw * XADC_TEMP_SCALE_MC * 1000LL) >> XADC_RESOLUTION_BITS) -
				     XADC_TEMP_OFFSET_MC * 1000LL);
	}

	/* volts */
	return sensor_value_from_micro(val, (raw * XADC_SUPPLY_FS_UV) >> XADC_RESOLUTION_BITS);
}

/* Inverse of xadc_reg_to_value(), rounded to the nearest code */
static int xadc_value_to_reg(int idx, const struct sensor_value *val, uint16_t *reg_val)
{
	int64_t micro = sensor_value_to_micro(val);
	int64_t full_scale = XADC_SUPPLY_FS_UV;
	int64_t raw;

	if (idx == XADC_IDX_TEMP) {
		micro += XADC_TEMP_OFFSET_MC * 1000LL;
		full_scale = XADC_TEMP_SCALE_MC * 1000LL;
	}
	if (micro < 0) {
		return -EINVAL;
	}

	raw = ((micro << XADC_RESOLUTION_BITS) + full_scale / 2) / full_scale;
	if (raw > BIT_MASK(XADC_RESOLUTION_BITS)) {
		return -EINVAL;
	}
	*reg_val = (uint16_t)(raw << XADC_RAW_SHIFT);

	return 0;
}

static int zynq_xadc_channel_get(const struct device *dev, enum sensor_channel chan,
				 struct sensor_value *val)
{
	struct zynq_xadc_data *data = dev->data;
	int idx = channel_index(chan);
	uint16_t reg_val;

	if (idx < 0) {
		return idx;
	}
	k_mutex_lock(&data->lock, K_FOREVER);
	reg_val = data->raw[idx];
	k_mutex_unlock(&data->lock);

	return xadc_reg_to_value(idx, reg_val, val);
}

static int threshold_reg(int idx, enum sensor_attribute attr)
{
	switch (attr) {
	case SENSOR_ATTR_UPPER_THRESH:
		return xadc_upper_regs[idx];
	case SENSOR_ATTR_LOWER_THRESH:
		return xadc_lower_regs[idx];
	default:
		return -ENOTSUP;
	}
}

static int zynq_xadc_attr_set(const struct device *dev, enum sensor_channel chan,
			      enum sensor_attribute attr, const struct sensor_value *val)
{
	struct zynq_xadc_data *data = dev->data;
	int idx = channel_index(chan);
	uint16_t reg_val;
	int reg;
	int err;

	if (idx < 0) {
		return idx;
	}
	reg = threshold_reg(idx, attr);
	if (reg < 0) {
		return reg;
	}
	err = xadc_value_to_reg(idx, val, &reg_val);
	if (err) {
		return err;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	err = xadc_write_reg(dev, reg, reg_val);
	k_mutex_unlock(&data->lock);

	return err;
}

static int zynq_xadc_attr_get(const struct device *dev, enum sensor_channel chan,
			      enum sensor_attribute attr, struct sensor_value *val)
{
	struct zynq_xadc_data *data = dev->data;
	int idx = channel_index(chan);
	uint16_t reg_val;
	int reg;
	int err;

	if (idx < 0) {
		return idx;
	}
	reg = threshold_reg(idx, attr);
	if (reg < 0) {
		return reg;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	err = xadc_read_reg(dev, reg, &reg_val);
	k_mutex_unlock(&data->lock);
	if (err) {
		return err;
	}

	return xadc_reg_to_value(idx, reg_val, val);
}

static int zynq_xadc_init(const struct device *dev)
{
	const struct zynq_xadc_config *cfg = dev->config;
	struct zynq_xadc_data *data = dev->data;
	int err;

	if (!device_is_ready(cfg->slcr)) {
		LOG_ERR("SLCR device not ready");
		return -ENODEV;
	}

	k_mutex_init(&data->lock);

	/* The XADC interface is clocked by the PCAP clock. */
	err = syscon_update_bits(cfg->slcr, XADC_SLCR_PCAP_CLK_CTRL, XADC_SLCR_PCAP_CLKACT,
				 XADC_SLCR_PCAP_CLKACT);
	if (err) {
		return err;
	}

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);
	xadc_write32(dev, XADCIF_MCTL, XADC_MCTL_RESET);
	xadc_write32(dev, XADCIF_MCTL, 0);
	xadc_write32(dev, XADCIF_INTSTS, UINT32_MAX);
	/* All interrupts masked, results are polled */
	xadc_write32(dev, XADCIF_INTMSK, UINT32_MAX);
	/*
	 * Slowest TCK divider (PCAP clock / 16, at most 12.5 MHz), well below the 50 MHz
	 * limit and independent of the PCAP clock configuration chosen by U-Boot/Linux.
	 */
	xadc_write32(dev, XADCIF_CFG,
		     XADC_CFG_ENABLE | XADC_CFG_REDGE | XADC_CFG_WEDGE |
			     FIELD_PREP(XADC_CFG_TCKRATE_MASK, XADC_CFG_TCKRATE_DIV16) |
			     FIELD_PREP(XADC_CFG_IGAP_MASK, XADC_CFG_IGAP_CYCLES));

	return 0;
}

static DEVICE_API(sensor, zynq_xadc_api) = {
	.sample_fetch = zynq_xadc_sample_fetch,
	.channel_get = zynq_xadc_channel_get,
	.attr_set = zynq_xadc_attr_set,
	.attr_get = zynq_xadc_attr_get,
};

static struct zynq_xadc_data zynq_xadc_data_0;

static const struct zynq_xadc_config zynq_xadc_config_0 = {
	DEVICE_MMIO_ROM_INIT(DT_DRV_INST(0)),
	.slcr = DEVICE_DT_GET(DT_INST_PHANDLE(0, syscon)),
};

SENSOR_DEVICE_DT_INST_DEFINE(0, zynq_xadc_init, NULL, &zynq_xadc_data_0, &zynq_xadc_config_0,
			     POST_KERNEL, CONFIG_SENSOR_INIT_PRIORITY, &zynq_xadc_api);
