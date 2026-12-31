/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Xilinx Zynq-7000 XADC sensor driver (PS-XADC interface)
 *
 * Reads the on-die temperature, the internal supply monitors and the external
 * analog inputs through the XADCIF command/data FIFOs located in the DevCfg
 * block (UG585 chapter 30, UG480). Transfers are polled.
 */

#define DT_DRV_COMPAT xlnx_zynq_xadc_1_00_a

#include <errno.h>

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

/* XADC status and control registers (DRP addresses) */
#define XADC_REG_TEMP     0x00
#define XADC_REG_VCCINT   0x01
#define XADC_REG_VCCAUX   0x02
#define XADC_REG_VCCBRAM  0x06
#define XADC_REG_VCCPINT  0x0d
#define XADC_REG_VCCPAUX  0x0e
#define XADC_REG_VCCO_DDR 0x0f
#define XADC_REG_VPVN     0x03
#define XADC_REG_VAUX0    0x10
#define XADC_REG_CONF1    0x41
#define XADC_REG_CONF2    0x42
#define XADC_REG_SEQ0     0x48
#define XADC_REG_SEQ1     0x49
#define XADC_REG_INMODE0  0x4c
#define XADC_REG_INMODE1  0x4d

#define XADC_CONF1_SEQ_MASK         GENMASK(15, 12)
#define XADC_CONF1_SEQ_DEFAULT      0U
#define XADC_CONF1_SEQ_CONTINUOUS   2U
#define XADC_CONF1_SEQ_SIMULTANEOUS 4U
/* Apply the ADC and supply sensor calibration, which only the default mode does by itself */
#define XADC_CONF1_CAL_MASK         GENMASK(7, 4)
#define XADC_CONF1_MODE_MASK        (XADC_CONF1_SEQ_MASK | XADC_CONF1_CAL_MASK)
#define XADC_CONF2_PD_MASK          GENMASK(5, 4)
#define XADC_CONF2_PD_ADC_B         2U

/* Channel selection bits of SEQ0 and INMODE0 */
#define XADC_SEQ0_CALIBRATION BIT(0)
#define XADC_SEQ0_VCCPINT     BIT(5)
#define XADC_SEQ0_VCCPAUX     BIT(6)
#define XADC_SEQ0_VCCO_DDR    BIT(7)
#define XADC_SEQ0_TEMP        BIT(8)
#define XADC_SEQ0_VCCINT      BIT(9)
#define XADC_SEQ0_VCCAUX      BIT(10)
#define XADC_SEQ0_VPVN        BIT(11)
#define XADC_SEQ0_VCCBRAM     BIT(14)
#define XADC_SEQ0_INTERNAL                                                                         \
	(XADC_SEQ0_CALIBRATION | XADC_SEQ0_VCCPINT | XADC_SEQ0_VCCPAUX | XADC_SEQ0_VCCO_DDR |      \
	 XADC_SEQ0_TEMP | XADC_SEQ0_VCCINT | XADC_SEQ0_VCCAUX | XADC_SEQ0_VCCBRAM)

/* Devicetree channel numbers: 0 to 15 are VAUXn, 16 is VP/VN */
#define XADC_DT_CHAN_VPVN 16
/* Time for the sequencer to convert every enabled channel after it is restarted */
#define XADC_SETTLE_MS    10

/* 12-bit result left-aligned in the 16-bit register */
#define XADC_RAW_SHIFT       4
#define XADC_RESOLUTION_BITS 12
/* External inputs: 1 V full scale, two's complement in bipolar mode */
#define XADC_AUX_FS_UV       1000000LL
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
	/* External inputs, in the order of the driver specific sensor channels */
	XADC_IDX_VPVN,
	XADC_IDX_VAUX0,
	XADC_IDX_COUNT = XADC_IDX_VAUX0 + 16,
};

#define XADC_INTERNAL_MASK BIT_MASK(XADC_IDX_VPVN)

/* Result registers of the internal channels */
static const uint8_t xadc_regs[XADC_IDX_VPVN] = {
	[XADC_IDX_TEMP] = XADC_REG_TEMP,
	[XADC_IDX_VCCINT] = XADC_REG_VCCINT,
	[XADC_IDX_VCCAUX] = XADC_REG_VCCAUX,
	[XADC_IDX_VCCBRAM] = XADC_REG_VCCBRAM,
	[XADC_IDX_VCCPINT] = XADC_REG_VCCPINT,
	[XADC_IDX_VCCPAUX] = XADC_REG_VCCPAUX,
	[XADC_IDX_VCCO_DDR] = XADC_REG_VCCO_DDR,
};

struct zynq_xadc_config {
	DEVICE_MMIO_ROM;
	const struct device *slcr;
	/* Bit n: external input XADC_IDX_n is converted */
	uint32_t ext_mask;
	/* Bit n: external input XADC_IDX_n is bipolar */
	uint32_t bipolar_mask;
};

struct zynq_xadc_seq {
	uint16_t seq0;
	uint16_t seq1;
	uint16_t inmode0;
	uint16_t inmode1;
	uint16_t mode; /* CONF1 sequencer mode and calibration fields */
	uint16_t pd;   /* CONF2 power down field */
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
	if (!WAIT_FOR((xadc_read32(dev, XADCIF_MSTS) & XADC_MSTS_DFIFOE) != 0U, XADC_TIMEOUT_US,
		      (void)xadc_read32(dev, XADCIF_RDFIFO))) {
		return -ETIMEDOUT;
	}

	xadc_write32(dev, XADCIF_CMDFIFO,
		     FIELD_PREP(XADC_CMD_OPCODE_MASK, XADC_CMD_OPCODE_WRITE) |
			     FIELD_PREP(XADC_CMD_ADDR_MASK, reg) |
			     FIELD_PREP(XADC_CMD_DATA_MASK, val));

	if (!WAIT_FOR(FIELD_GET(XADC_MSTS_DFIFO_LVL_MASK, xadc_read32(dev, XADCIF_MSTS)) >= 1U,
		      XADC_TIMEOUT_US, k_busy_wait(XADC_POLL_US))) {
		return -ETIMEDOUT;
	}

	(void)xadc_read32(dev, XADCIF_RDFIFO);

	return 0;
}

static int xadc_update_reg(const struct device *dev, uint8_t reg, uint16_t mask, uint16_t val)
{
	uint16_t old;
	int err;

	err = xadc_read_reg(dev, reg, &old);
	if (err != 0) {
		return err;
	}

	return xadc_write_reg(dev, reg, (uint16_t)((old & ~(uint32_t)mask) | val));
}

/* Register values needed for the configured external inputs */
static struct zynq_xadc_seq xadc_sequence(const struct device *dev)
{
	const struct zynq_xadc_config *cfg = dev->config;
	uint16_t aux = (uint16_t)(cfg->ext_mask >> XADC_IDX_VAUX0);
	struct zynq_xadc_seq seq = {
		.seq0 = XADC_SEQ0_INTERNAL,
		.seq1 = aux,
		.inmode1 = (uint16_t)(cfg->bipolar_mask >> XADC_IDX_VAUX0),
		.mode = FIELD_PREP(XADC_CONF1_SEQ_MASK, XADC_CONF1_SEQ_CONTINUOUS) |
			XADC_CONF1_CAL_MASK,
		.pd = FIELD_PREP(XADC_CONF2_PD_MASK, XADC_CONF2_PD_ADC_B),
	};

	if ((cfg->ext_mask & BIT(XADC_IDX_VPVN)) != 0U) {
		seq.seq0 |= XADC_SEQ0_VPVN;
	}
	if ((cfg->bipolar_mask & BIT(XADC_IDX_VPVN)) != 0U) {
		seq.inmode0 = XADC_SEQ0_VPVN;
	}

	/*
	 * Inputs from both halves need simultaneous sampling, where ADC A converts VAUXn and
	 * ADC B converts VAUXn+8, both selected by the sequencer bit of VAUXn. ADC B is
	 * powered down otherwise.
	 */
	if ((aux & 0xff00U) != 0U && (aux & 0x00ffU) != 0U) {
		seq.seq1 = (uint16_t)((aux | (aux >> 8)) & 0x00ffU);
		seq.mode = FIELD_PREP(XADC_CONF1_SEQ_MASK, XADC_CONF1_SEQ_SIMULTANEOUS) |
			   XADC_CONF1_CAL_MASK;
		seq.pd = 0U;
	}

	return seq;
}

/* Program the sequencer; the caller holds the lock. */
static int xadc_setup_sequencer(const struct device *dev)
{
	const struct zynq_xadc_seq seq = xadc_sequence(dev);
	int err;

	/* The channel selection may only be changed in the default sequencer mode */
	err = xadc_update_reg(dev, XADC_REG_CONF1, XADC_CONF1_SEQ_MASK,
			      FIELD_PREP(XADC_CONF1_SEQ_MASK, XADC_CONF1_SEQ_DEFAULT));
	if (err != 0) {
		return err;
	}
	err = xadc_write_reg(dev, XADC_REG_INMODE0, seq.inmode0);
	if (err != 0) {
		return err;
	}
	err = xadc_write_reg(dev, XADC_REG_INMODE1, seq.inmode1);
	if (err != 0) {
		return err;
	}
	err = xadc_write_reg(dev, XADC_REG_SEQ0, seq.seq0);
	if (err != 0) {
		return err;
	}
	err = xadc_write_reg(dev, XADC_REG_SEQ1, seq.seq1);
	if (err != 0) {
		return err;
	}
	err = xadc_update_reg(dev, XADC_REG_CONF2, XADC_CONF2_PD_MASK, seq.pd);
	if (err != 0) {
		return err;
	}
	err = xadc_update_reg(dev, XADC_REG_CONF1, XADC_CONF1_MODE_MASK, seq.mode);
	if (err != 0) {
		return err;
	}

	k_msleep(XADC_SETTLE_MS);

	return 0;
}

/*
 * Configuring the PL reloads the XADC control registers from the bitstream, so
 * program the sequencer again if it no longer matches. The caller holds the lock.
 */
static int xadc_check_sequencer(const struct device *dev)
{
	const struct zynq_xadc_seq seq = xadc_sequence(dev);
	const struct {
		uint8_t reg;
		uint16_t mask;
		uint16_t val;
	} expected[] = {
		{XADC_REG_CONF1, XADC_CONF1_MODE_MASK, seq.mode},
		{XADC_REG_SEQ0, UINT16_MAX, seq.seq0},
		{XADC_REG_SEQ1, UINT16_MAX, seq.seq1},
		{XADC_REG_INMODE0, UINT16_MAX, seq.inmode0},
		{XADC_REG_INMODE1, UINT16_MAX, seq.inmode1},
	};
	uint16_t val;
	int err;

	ARRAY_FOR_EACH(expected, i) {
		err = xadc_read_reg(dev, expected[i].reg, &val);
		if (err != 0) {
			return err;
		}
		if ((val & expected[i].mask) != expected[i].val) {
			return xadc_setup_sequencer(dev);
		}
	}

	return 0;
}

static uint8_t channel_reg(int idx)
{
	if (idx < XADC_IDX_VPVN) {
		return xadc_regs[idx];
	}
	if (idx == XADC_IDX_VPVN) {
		return XADC_REG_VPVN;
	}
	return (uint8_t)(XADC_REG_VAUX0 + (idx - XADC_IDX_VAUX0));
}

static int channel_index(const struct device *dev, enum sensor_channel chan)
{
	const struct zynq_xadc_config *cfg = dev->config;
	int idx;

	if (chan == SENSOR_CHAN_DIE_TEMP) {
		return XADC_IDX_TEMP;
	}
	if (chan < (enum sensor_channel)SENSOR_CHAN_XADC_VCCINT ||
	    chan > (enum sensor_channel)SENSOR_CHAN_XADC_VAUX15) {
		return -ENOTSUP;
	}

	idx = XADC_IDX_VCCINT + (int)chan - (int)SENSOR_CHAN_XADC_VCCINT;
	if (((XADC_INTERNAL_MASK | cfg->ext_mask) & BIT(idx)) == 0U) {
		return -ENOTSUP;
	}

	return idx;
}

static int zynq_xadc_sample_fetch(const struct device *dev, enum sensor_channel chan)
{
	const struct zynq_xadc_config *cfg = dev->config;
	struct zynq_xadc_data *data = dev->data;
	uint32_t mask = XADC_INTERNAL_MASK | cfg->ext_mask;
	uint16_t raw[XADC_IDX_COUNT];
	int err = 0;

	if (chan != SENSOR_CHAN_ALL) {
		int idx = channel_index(dev, chan);

		if (idx < 0) {
			return idx;
		}
		mask = BIT(idx);
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	if ((mask & cfg->ext_mask) != 0U) {
		err = xadc_check_sequencer(dev);
		if (err != 0) {
			LOG_ERR("XADC sequencer setup failed: %d", err);
		}
	}
	for (int i = 0; err == 0 && i < XADC_IDX_COUNT; i++) {
		if ((mask & BIT(i)) != 0U) {
			err = xadc_read_reg(dev, channel_reg(i), &raw[i]);
			if (err != 0) {
				LOG_ERR("XADC register 0x%02x read timed out", channel_reg(i));
			}
		}
	}
	for (int i = 0; err == 0 && i < XADC_IDX_COUNT; i++) {
		if ((mask & BIT(i)) != 0U) {
			data->raw[i] = raw[i];
		}
	}
	k_mutex_unlock(&data->lock);

	return err;
}

static int zynq_xadc_channel_get(const struct device *dev, enum sensor_channel chan,
				 struct sensor_value *val)
{
	const struct zynq_xadc_config *cfg = dev->config;
	struct zynq_xadc_data *data = dev->data;
	int idx = channel_index(dev, chan);
	uint16_t reg;
	int64_t raw;

	if (idx < 0) {
		return idx;
	}
	k_mutex_lock(&data->lock, K_FOREVER);
	reg = data->raw[idx];
	k_mutex_unlock(&data->lock);
	raw = reg >> XADC_RAW_SHIFT;

	if ((cfg->ext_mask & BIT(idx)) != 0U) {
		if ((cfg->bipolar_mask & BIT(idx)) != 0U) {
			raw = sign_extend((uint32_t)reg >> XADC_RAW_SHIFT,
					  XADC_RESOLUTION_BITS - 1U);
		}
		return sensor_value_from_micro(val, (raw * XADC_AUX_FS_UV) /
							    (int64_t)BIT(XADC_RESOLUTION_BITS));
	}
	if (chan == SENSOR_CHAN_DIE_TEMP) {
		return sensor_value_from_micro(
			val, ((raw * XADC_TEMP_SCALE_MC * 1000LL) >> XADC_RESOLUTION_BITS) -
				     XADC_TEMP_OFFSET_MC * 1000LL);
	}

	/* volts */
	return sensor_value_from_micro(val, (raw * XADC_SUPPLY_FS_UV) >> XADC_RESOLUTION_BITS);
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

	if (cfg->ext_mask != 0U) {
		err = xadc_setup_sequencer(dev);
	}

	return err;
}

static DEVICE_API(sensor, zynq_xadc_api) = {
	.sample_fetch = zynq_xadc_sample_fetch,
	.channel_get = zynq_xadc_channel_get,
};

#define XADC_CHAN_BIT(node_id, prop, i)                                                            \
	BIT(DT_PROP_BY_IDX(node_id, prop, i) == XADC_DT_CHAN_VPVN                                  \
		    ? XADC_IDX_VPVN                                                                \
		    : XADC_IDX_VAUX0 + DT_PROP_BY_IDX(node_id, prop, i))
#define XADC_CHAN_MASK(prop)                                                                       \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(0, prop),                                                \
		    ((DT_INST_FOREACH_PROP_ELEM_SEP(0, prop, XADC_CHAN_BIT, (|)))), (0U))
#define XADC_CHECK_CHAN(node_id, prop, i)                                                          \
	BUILD_ASSERT(DT_PROP_BY_IDX(node_id, prop, i) <= XADC_DT_CHAN_VPVN,                        \
		     "XADC channels must be 0 to 15 (VAUX) or 16 (VP/VN)");

#if DT_INST_NODE_HAS_PROP(0, xlnx_channels)
DT_INST_FOREACH_PROP_ELEM(0, xlnx_channels, XADC_CHECK_CHAN)
#endif
BUILD_ASSERT((XADC_CHAN_MASK(xlnx_bipolar_channels) & ~XADC_CHAN_MASK(xlnx_channels)) == 0U,
	     "xlnx,bipolar-channels must be a subset of xlnx,channels");

static struct zynq_xadc_data zynq_xadc_data_0;

static const struct zynq_xadc_config zynq_xadc_config_0 = {
	DEVICE_MMIO_ROM_INIT(DT_DRV_INST(0)),
	.slcr = DEVICE_DT_GET(DT_INST_PHANDLE(0, syscon)),
	.ext_mask = XADC_CHAN_MASK(xlnx_channels),
	.bipolar_mask = XADC_CHAN_MASK(xlnx_bipolar_channels),
};

SENSOR_DEVICE_DT_INST_DEFINE(0, zynq_xadc_init, NULL, &zynq_xadc_data_0, &zynq_xadc_config_0,
			     POST_KERNEL, CONFIG_SENSOR_INIT_PRIORITY, &zynq_xadc_api);
