/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Xilinx Zynq-7000 XADC sensor driver (PS-XADC interface)
 *
 * Reads the on-die temperature and the internal supply monitors through the
 * XADCIF command/data FIFOs located in the DevCfg block (UG585 chapter 30,
 * UG480). The register sequence follows mainline Linux
 * drivers/iio/adc/xilinx-xadc-core.c. Transfers are polled.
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

#define CFG_ENABLE        BIT(31)
#define CFG_WEDGE         BIT(13)
#define CFG_REDGE         BIT(12)
#define CFG_TCKRATE_DIV16 (0x3U << 8)
#define CFG_IGAP(x)       ((x) & 0x1f)
#define CFG_IGAP_DEFAULT  20

#define MSTS_DFIFO_LVL_MASK  GENMASK(15, 12)
#define MSTS_DFIFOE          BIT(8)

#define MCTL_RESET BIT(4)

#define CMD_NOP   0x00U
#define CMD_READ  0x01U
#define XADC_CMD(cmd, addr, data) (((cmd) << 26) | ((addr) << 16) | (data))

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

#define SLCR_PCAP_CLK_CTRL 0x168
#define PCAP_CLKACT        BIT(0)

#define XADC_TIMEOUT_US 5000
#define XADC_POLL_US    5

enum xadc_sample_idx {
	IDX_TEMP,
	IDX_VCCINT,
	IDX_VCCAUX,
	IDX_VCCBRAM,
	IDX_VCCPINT,
	IDX_VCCPAUX,
	IDX_VCCO_DDR,
	IDX_COUNT,
};

static const uint8_t xadc_regs[IDX_COUNT] = {
	[IDX_TEMP] = XADC_REG_TEMP,
	[IDX_VCCINT] = XADC_REG_VCCINT,
	[IDX_VCCAUX] = XADC_REG_VCCAUX,
	[IDX_VCCBRAM] = XADC_REG_VCCBRAM,
	[IDX_VCCPINT] = XADC_REG_VCCPINT,
	[IDX_VCCPAUX] = XADC_REG_VCCPAUX,
	[IDX_VCCO_DDR] = XADC_REG_VCCO_DDR,
};

struct zynq_xadc_config {
	DEVICE_MMIO_ROM;
	const struct device *slcr;
};

struct zynq_xadc_data {
	DEVICE_MMIO_RAM;
	struct k_mutex lock;
	uint16_t raw[IDX_COUNT];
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
	if (!WAIT_FOR(xadc_read32(dev, XADCIF_MSTS) & MSTS_DFIFOE, XADC_TIMEOUT_US,
		      (void)xadc_read32(dev, XADCIF_RDFIFO))) {
		return -ETIMEDOUT;
	}

	xadc_write32(dev, XADCIF_CMDFIFO, XADC_CMD(CMD_READ, reg, 0));
	xadc_write32(dev, XADCIF_CMDFIFO, XADC_CMD(CMD_NOP, 0, 0));

	/* The first response belongs to the READ command slot, the second one has the data */
	if (!WAIT_FOR(FIELD_GET(MSTS_DFIFO_LVL_MASK, xadc_read32(dev, XADCIF_MSTS)) >= 2U,
		      XADC_TIMEOUT_US, k_busy_wait(XADC_POLL_US))) {
		return -ETIMEDOUT;
	}

	(void)xadc_read32(dev, XADCIF_RDFIFO);
	*val = xadc_read32(dev, XADCIF_RDFIFO) & 0xffffU;

	return 0;
}

static int channel_index(int chan)
{
	if (chan == SENSOR_CHAN_DIE_TEMP) {
		return IDX_TEMP;
	}
	if (chan >= SENSOR_CHAN_XADC_VCCINT && chan <= SENSOR_CHAN_XADC_VCCO_DDR) {
		return IDX_VCCINT + chan - SENSOR_CHAN_XADC_VCCINT;
	}
	return -ENOTSUP;
}

static int zynq_xadc_sample_fetch(const struct device *dev, enum sensor_channel chan)
{
	struct zynq_xadc_data *data = dev->data;
	uint16_t raw[IDX_COUNT];
	int first = 0;
	int end = IDX_COUNT;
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

static int zynq_xadc_channel_get(const struct device *dev, enum sensor_channel chan,
				 struct sensor_value *val)
{
	struct zynq_xadc_data *data = dev->data;
	int idx = channel_index(chan);
	int64_t raw;

	if (idx < 0) {
		return idx;
	}
	k_mutex_lock(&data->lock, K_FOREVER);
	raw = data->raw[idx] >> XADC_RAW_SHIFT;
	k_mutex_unlock(&data->lock);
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
	err = syscon_update_bits(cfg->slcr, SLCR_PCAP_CLK_CTRL, PCAP_CLKACT, PCAP_CLKACT);
	if (err) {
		return err;
	}

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);
	xadc_write32(dev, XADCIF_MCTL, MCTL_RESET);
	xadc_write32(dev, XADCIF_MCTL, 0);
	xadc_write32(dev, XADCIF_INTSTS, UINT32_MAX);
	/* All interrupts masked, results are polled */
	xadc_write32(dev, XADCIF_INTMSK, UINT32_MAX);
	/*
	 * Slowest TCK divider (PCAP clock / 16, at most 12.5 MHz), well below the 50 MHz
	 * limit and independent of the PCAP clock configuration chosen by U-Boot/Linux.
	 */
	xadc_write32(dev, XADCIF_CFG,
		     CFG_ENABLE | CFG_REDGE | CFG_WEDGE | CFG_TCKRATE_DIV16 |
			     CFG_IGAP(CFG_IGAP_DEFAULT));

	return 0;
}

static DEVICE_API(sensor, zynq_xadc_api) = {
	.sample_fetch = zynq_xadc_sample_fetch,
	.channel_get = zynq_xadc_channel_get,
};

static struct zynq_xadc_data zynq_xadc_data_0;

static const struct zynq_xadc_config zynq_xadc_config_0 = {
	DEVICE_MMIO_ROM_INIT(DT_DRV_INST(0)),
	.slcr = DEVICE_DT_GET(DT_INST_PHANDLE(0, syscon)),
};

SENSOR_DEVICE_DT_INST_DEFINE(0, zynq_xadc_init, NULL, &zynq_xadc_data_0, &zynq_xadc_config_0,
			     POST_KERNEL, CONFIG_SENSOR_INIT_PRIORITY, &zynq_xadc_api);
