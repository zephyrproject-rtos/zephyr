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
#include <zephyr/irq.h>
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

/* Configuration registers (DRP addresses) */
#define XADC_REG_CONF1 0x41
#define XADC_REG_SEQ0  0x48
#define XADC_REG_SEQ1  0x49

#define XADC_CONF1_SEQ_MASK       GENMASK(15, 12)
#define XADC_CONF1_SEQ_CONTINUOUS 2U
/* Alarm disable bits of the seven channels; bit 0 (over-temperature) is left alone */
#define XADC_CONF1_ALM_DIS_MASK   (GENMASK(11, 8) | GENMASK(3, 1))
/* Apply the ADC and supply sensor calibration, which the default mode does by itself */
#define XADC_CONF1_CAL_MASK       GENMASK(7, 4)
/* CONF1 fields the driver sets up */
#define XADC_CONF1_SETUP_MASK (XADC_CONF1_SEQ_MASK | XADC_CONF1_ALM_DIS_MASK | XADC_CONF1_CAL_MASK)

/*
 * Sequencer channels: calibration, VCCPINT, VCCPAUX, VCCO_DDR, temperature,
 * VCCINT, VCCAUX and VCCBRAM
 */
#define XADC_SEQ0_CHANNELS (BIT(0) | GENMASK(10, 5) | BIT(14))

/* Alarms stay masked after they fired until they are inactive, checked at this period */
#define XADC_ALARM_REARM_MS 500

/* While a trigger is set, the setup is checked at this period */
#define XADC_SETUP_CHECK_MS 1000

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
#define XADC_REG_ALARM0     0x50
#define XADC_NUM_ALARM_REGS 16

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

#ifdef CONFIG_ZYNQ7000_XADC_TRIGGER
/* CONF1 alarm disable bit per channel; alarm status bit n belongs to XADC_IDX n */
static const uint16_t xadc_alarm_disable[XADC_IDX_COUNT] = {
	[XADC_IDX_TEMP] = BIT(1),
	[XADC_IDX_VCCINT] = BIT(2),
	[XADC_IDX_VCCAUX] = BIT(3),
	[XADC_IDX_VCCBRAM] = BIT(8),
	[XADC_IDX_VCCPINT] = BIT(9),
	[XADC_IDX_VCCPAUX] = BIT(10),
	[XADC_IDX_VCCO_DDR] = BIT(11),
};
#endif

struct zynq_xadc_config {
	DEVICE_MMIO_ROM;
	const struct device *slcr;
};

struct zynq_xadc_data {
	DEVICE_MMIO_RAM;
	struct k_mutex lock;
	uint16_t raw[XADC_IDX_COUNT];
#ifdef CONFIG_ZYNQ7000_XADC_TRIGGER
	const struct device *dev;
	/* Protects the alarm state below against the ISR */
	struct k_spinlock irq_lock;
	struct k_work alarm_work;
	struct k_work_delayable rearm_work;
	struct k_work_delayable check_work;
	/* Alarm bits in XADC_IDX order */
	uint8_t enabled;
	uint8_t masked;
	uint8_t pending;
	sensor_trigger_handler_t handler[XADC_IDX_COUNT];
	struct sensor_trigger trig[XADC_IDX_COUNT];
	/* Threshold registers set through attr_set(), bit n for register 0x50 + n */
	uint16_t thresh_set;
	uint16_t thresh[XADC_NUM_ALARM_REGS];
#endif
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

#ifdef CONFIG_ZYNQ7000_XADC_TRIGGER
/* CONF1 setup fields with the alarms in enabled turned on */
static uint16_t xadc_conf1_setup(uint8_t enabled)
{
	uint16_t conf1 = FIELD_PREP(XADC_CONF1_SEQ_MASK, XADC_CONF1_SEQ_CONTINUOUS) |
			 XADC_CONF1_CAL_MASK | XADC_CONF1_ALM_DIS_MASK;

	for (int i = 0; i < XADC_IDX_COUNT; i++) {
		if ((enabled & BIT(i)) != 0U) {
			conf1 &= ~xadc_alarm_disable[i];
		}
	}

	return conf1;
}

/* Set the CONF1 bits in mask to val; the caller holds the lock */
static int xadc_update_conf1(const struct device *dev, uint16_t mask, uint16_t val)
{
	uint16_t conf1;
	int err;

	err = xadc_read_reg(dev, XADC_REG_CONF1, &conf1);
	if (err) {
		return err;
	}

	val |= conf1 & ~mask;
	if (val == conf1) {
		return 0;
	}

	return xadc_write_reg(dev, XADC_REG_CONF1, val);
}

/*
 * Program the setup: the sequencer runs continuously over all channels, with
 * the thresholds set through attr_set() and the enabled alarms. The caller
 * holds the lock.
 */
static int xadc_apply_setup(const struct device *dev)
{
	struct zynq_xadc_data *data = dev->data;
	int err;

	/* The channel selection is written in the default sequencer mode, as Linux does */
	err = xadc_update_conf1(dev, XADC_CONF1_SEQ_MASK, 0U);
	if (err == 0) {
		err = xadc_write_reg(dev, XADC_REG_SEQ0, XADC_SEQ0_CHANNELS);
	}
	if (err == 0) {
		err = xadc_write_reg(dev, XADC_REG_SEQ1, 0U);
	}
	for (int i = 0; err == 0 && i < XADC_NUM_ALARM_REGS; i++) {
		if ((data->thresh_set & BIT(i)) != 0U) {
			err = xadc_write_reg(dev, XADC_REG_ALARM0 + i, data->thresh[i]);
		}
	}
	if (err == 0) {
		err = xadc_update_conf1(dev, XADC_CONF1_SETUP_MASK,
					xadc_conf1_setup(data->enabled));
	}

	return err;
}

/*
 * Configuring the PL reloads the XADC registers from the bitstream. Program the
 * setup again when the sequencer registers differ from it; the caller holds the
 * lock.
 */
static int xadc_check_setup(const struct device *dev)
{
	struct zynq_xadc_data *data = dev->data;
	uint16_t conf1;
	uint16_t seq0;
	uint16_t seq1;
	int err;

	err = xadc_read_reg(dev, XADC_REG_CONF1, &conf1);
	if (err == 0) {
		err = xadc_read_reg(dev, XADC_REG_SEQ0, &seq0);
	}
	if (err == 0) {
		err = xadc_read_reg(dev, XADC_REG_SEQ1, &seq1);
	}
	if (err) {
		return err;
	}

	if ((conf1 & XADC_CONF1_SETUP_MASK) == xadc_conf1_setup(data->enabled) &&
	    seq0 == XADC_SEQ0_CHANNELS && seq1 == 0U) {
		return 0;
	}

	LOG_INF("XADC setup changed, programming it again");

	return xadc_apply_setup(dev);
}

/* Keep a threshold for xadc_apply_setup(); the caller holds the lock */
static void xadc_save_thresh(const struct device *dev, uint8_t reg, uint16_t val)
{
	struct zynq_xadc_data *data = dev->data;

	data->thresh[reg - XADC_REG_ALARM0] = val;
	data->thresh_set |= (uint16_t)BIT(reg - XADC_REG_ALARM0);
}
#else
/* Without the trigger the driver leaves the sequencer alone */
static inline int xadc_check_setup(const struct device *dev)
{
	ARG_UNUSED(dev);

	return 0;
}

static inline void xadc_save_thresh(const struct device *dev, uint8_t reg, uint16_t val)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(reg);
	ARG_UNUSED(val);
}
#endif /* CONFIG_ZYNQ7000_XADC_TRIGGER */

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
	err = xadc_check_setup(dev);
	for (int i = first; err == 0 && i < end; i++) {
		err = xadc_read_reg(dev, xadc_regs[i], &raw[i]);
		if (err) {
			LOG_ERR("XADC register 0x%02x read timed out", xadc_regs[i]);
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
	err = xadc_check_setup(dev);
	if (err == 0) {
		err = xadc_write_reg(dev, reg, reg_val);
	}
	if (err == 0) {
		xadc_save_thresh(dev, reg, reg_val);
	}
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
	err = xadc_check_setup(dev);
	if (err == 0) {
		err = xadc_read_reg(dev, reg, &reg_val);
	}
	k_mutex_unlock(&data->lock);
	if (err) {
		return err;
	}

	return xadc_reg_to_value(idx, reg_val, val);
}

#ifdef CONFIG_ZYNQ7000_XADC_TRIGGER
/* Unmask the alarms that are enabled and not masked; the caller holds irq_lock */
static void xadc_update_intmsk(const struct device *dev)
{
	struct zynq_xadc_data *data = dev->data;

	xadc_write32(dev, XADCIF_INTMSK, ~(uint32_t)(data->enabled & ~data->masked));
}

static void zynq_xadc_isr(const struct device *dev)
{
	struct zynq_xadc_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->irq_lock);
	uint32_t sts = xadc_read32(dev, XADCIF_INTSTS) & data->enabled & ~data->masked;

	if (sts != 0U) {
		/* The alarms are levels: keep them masked until they are inactive */
		xadc_write32(dev, XADCIF_INTSTS, sts);
		data->masked |= sts;
		data->pending |= sts;
		xadc_update_intmsk(dev);
		k_work_submit(&data->alarm_work);
	}
	k_spin_unlock(&data->irq_lock, key);
}

static void zynq_xadc_alarm_work(struct k_work *work)
{
	struct zynq_xadc_data *data = CONTAINER_OF(work, struct zynq_xadc_data, alarm_work);
	sensor_trigger_handler_t handler[XADC_IDX_COUNT];
	k_spinlock_key_t key = k_spin_lock(&data->irq_lock);
	uint8_t pending = data->pending;

	data->pending = 0U;
	memcpy(handler, data->handler, sizeof(handler));
	k_spin_unlock(&data->irq_lock, key);

	for (int i = 0; i < XADC_IDX_COUNT; i++) {
		if ((pending & BIT(i)) != 0U && handler[i] != NULL) {
			handler[i](data->dev, &data->trig[i]);
		}
	}

	/* Keeps a pending check, so that later alarms do not delay earlier ones */
	k_work_schedule(&data->rearm_work, K_MSEC(XADC_ALARM_REARM_MS));
}

static void zynq_xadc_rearm_work(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct zynq_xadc_data *data = CONTAINER_OF(dwork, struct zynq_xadc_data, rearm_work);
	const struct device *dev = data->dev;
	k_spinlock_key_t key = k_spin_lock(&data->irq_lock);
	uint8_t inactive = data->masked & ~xadc_read32(dev, XADCIF_MSTS);
	bool still_masked;

	/* Clear the latched status before unmasking */
	xadc_write32(dev, XADCIF_INTSTS, inactive);
	data->masked &= ~inactive;
	xadc_update_intmsk(dev);
	still_masked = data->masked != 0U;
	k_spin_unlock(&data->irq_lock, key);

	if (still_masked) {
		k_work_reschedule(dwork, K_MSEC(XADC_ALARM_REARM_MS));
	}
}

/* An application that only uses triggers does not call the driver otherwise */
static void zynq_xadc_check_work(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct zynq_xadc_data *data = CONTAINER_OF(dwork, struct zynq_xadc_data, check_work);
	int err;

	k_mutex_lock(&data->lock, K_FOREVER);
	err = xadc_check_setup(data->dev);
	if (data->enabled != 0U) {
		k_work_reschedule(dwork, K_MSEC(XADC_SETUP_CHECK_MS));
	}
	k_mutex_unlock(&data->lock);

	if (err) {
		LOG_ERR("XADC setup check failed: %d", err);
	}
}

static int zynq_xadc_trigger_set(const struct device *dev, const struct sensor_trigger *trig,
				 sensor_trigger_handler_t handler)
{
	struct zynq_xadc_data *data = dev->data;
	k_spinlock_key_t key;
	int first = 0;
	int end = XADC_IDX_COUNT;
	uint8_t enabled;
	uint8_t added;
	int err;

	if (trig->type != SENSOR_TRIG_THRESHOLD) {
		return -ENOTSUP;
	}
	if (trig->chan != SENSOR_CHAN_ALL) {
		first = channel_index(trig->chan);
		if (first < 0) {
			return first;
		}
		end = first + 1;
	}

	k_mutex_lock(&data->lock, K_FOREVER);

	err = xadc_check_setup(dev);
	if (err) {
		k_mutex_unlock(&data->lock);
		return err;
	}

	enabled = data->enabled;
	for (int i = first; i < end; i++) {
		WRITE_BIT(enabled, i, handler != NULL);
	}
	added = enabled & ~data->enabled;

	/* Disabled alarms stop here, enabled ones start once the XADC evaluates them */
	key = k_spin_lock(&data->irq_lock);
	data->enabled &= enabled;
	data->masked &= enabled;
	data->pending &= enabled;
	xadc_write32(dev, XADCIF_INTSTS, added);
	xadc_update_intmsk(dev);
	k_spin_unlock(&data->irq_lock, key);

	err = xadc_update_conf1(dev, XADC_CONF1_SETUP_MASK, xadc_conf1_setup(enabled));
	if (err == 0) {
		key = k_spin_lock(&data->irq_lock);
		for (int i = first; i < end; i++) {
			data->handler[i] = handler;
		}
		data->enabled = enabled;
		xadc_update_intmsk(dev);
		k_spin_unlock(&data->irq_lock, key);
	}

	if (data->enabled != 0U) {
		k_work_schedule(&data->check_work, K_MSEC(XADC_SETUP_CHECK_MS));
	} else {
		(void)k_work_cancel_delayable(&data->check_work);
	}

	k_mutex_unlock(&data->lock);

	return err;
}

BUILD_ASSERT(DT_INST_IRQ_HAS_IDX(0, 0), "The threshold trigger needs the XADC interrupt");

static int xadc_init_trigger(const struct device *dev)
{
	struct zynq_xadc_data *data = dev->data;
	int err;

	data->dev = dev;
	k_work_init(&data->alarm_work, zynq_xadc_alarm_work);
	k_work_init_delayable(&data->rearm_work, zynq_xadc_rearm_work);
	k_work_init_delayable(&data->check_work, zynq_xadc_check_work);
	for (int i = 0; i < XADC_IDX_COUNT; i++) {
		data->trig[i].type = SENSOR_TRIG_THRESHOLD;
		data->trig[i].chan = (i == XADC_IDX_TEMP)
					     ? SENSOR_CHAN_DIE_TEMP
					     : (enum sensor_channel)(SENSOR_CHAN_XADC_VCCINT + i -
								     XADC_IDX_VCCINT);
	}

	err = xadc_apply_setup(dev);
	if (err) {
		return err;
	}

	IRQ_CONNECT(DT_INST_IRQN(0), DT_INST_IRQ(0, priority), zynq_xadc_isr, DEVICE_DT_INST_GET(0),
		    DT_INST_IRQ(0, flags));
	irq_enable(DT_INST_IRQN(0));

	return 0;
}
#endif /* CONFIG_ZYNQ7000_XADC_TRIGGER */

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

#ifdef CONFIG_ZYNQ7000_XADC_TRIGGER
	return xadc_init_trigger(dev);
#else
	return 0;
#endif
}

static DEVICE_API(sensor, zynq_xadc_api) = {
	.sample_fetch = zynq_xadc_sample_fetch,
	.channel_get = zynq_xadc_channel_get,
	.attr_set = zynq_xadc_attr_set,
	.attr_get = zynq_xadc_attr_get,
#ifdef CONFIG_ZYNQ7000_XADC_TRIGGER
	.trigger_set = zynq_xadc_trigger_set,
#endif
};

static struct zynq_xadc_data zynq_xadc_data_0;

static const struct zynq_xadc_config zynq_xadc_config_0 = {
	DEVICE_MMIO_ROM_INIT(DT_DRV_INST(0)),
	.slcr = DEVICE_DT_GET(DT_INST_PHANDLE(0, syscon)),
};

SENSOR_DEVICE_DT_INST_DEFINE(0, zynq_xadc_init, NULL, &zynq_xadc_data_0, &zynq_xadc_config_0,
			     POST_KERNEL, CONFIG_SENSOR_INIT_PRIORITY, &zynq_xadc_api);
