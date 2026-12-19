/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Swarovski Optik AG & Co. KG
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_ads7142

#include <string.h>
#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/i2c_emul.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "ads7142_emul.h"

LOG_MODULE_REGISTER(ads7142_emul, LOG_LEVEL_INF);

/* I2C opcodes */
#define OP_SINGLE_READ  0x10
#define OP_SINGLE_WRITE 0x08
#define OP_SET_BIT      0x18
#define OP_CLEAR_BIT    0x20
#define OP_BLOCK_READ   0x30
#define OP_BLOCK_WRITE  0x28

#define WKEY_UNLOCK 0x0A

struct ads7142_emul_data {
	uint8_t regs[ADS7142_EMUL_NUM_REGS];
	uint8_t low_flags;
	uint8_t high_flags;
	uint16_t input[2];
	bool running;
	bool alert_pin_active;
	bool read_pending;
	uint8_t read_ptr;
	struct ads7142_emul_counters cnt;
};

struct ads7142_emul_cfg {
	struct gpio_dt_spec alert;
};

static void update_alert_pin(const struct emul *target)
{
	const struct ads7142_emul_cfg *cfg = target->cfg;
	struct ads7142_emul_data *d = target->data;
	bool active = (d->low_flags | d->high_flags) != 0;

	if (active == d->alert_pin_active) {
		return;
	}
	d->alert_pin_active = active;

	if (cfg->alert.port == NULL) {
		return;
	}

	/* ALERT is active low, open drain: physical 0 while a flag is latched */
	if (gpio_emul_input_set(cfg->alert.port, cfg->alert.pin, active ? 0 : 1) < 0) {
		LOG_WRN("Could not drive ALERT pin (not configured as input yet?)");
	}
}

static void reset_regs(struct ads7142_emul_data *d)
{
	/* Soft reset does not clear the latched DWC flags (datasheet) */
	memset(d->regs, 0, sizeof(d->regs));
	d->running = false;
}

static uint8_t reg_read(struct ads7142_emul_data *d, uint8_t reg)
{
	switch (reg) {
	case ADS7142_EMUL_REG_ALERT_LOW_FLAGS:
		return d->low_flags;
	case ADS7142_EMUL_REG_ALERT_HIGH_FLAGS:
		return d->high_flags;
	default:
		return (reg < ADS7142_EMUL_NUM_REGS) ? d->regs[reg] : 0;
	}
}

static void reg_write(const struct emul *target, uint8_t reg, uint8_t val)
{
	struct ads7142_emul_data *d = target->data;

	if (reg >= ADS7142_EMUL_NUM_REGS) {
		LOG_WRN("Write to unknown register 0x%02x", reg);
		return;
	}

	switch (reg) {
	case ADS7142_EMUL_REG_ALERT_LOW_FLAGS:
		d->low_flags &= ~val; /* write 1 to clear */
		update_alert_pin(target);
		break;
	case ADS7142_EMUL_REG_ALERT_HIGH_FLAGS:
		d->high_flags &= ~val;
		update_alert_pin(target);
		break;
	case ADS7142_EMUL_REG_START_SEQUENCE:
		if (val & BIT(0)) {
			d->running = true;
			d->cnt.seq_starts++;
		}
		break;
	case ADS7142_EMUL_REG_ABORT_SEQUENCE:
		if (val & BIT(0)) {
			d->running = false;
			d->cnt.seq_aborts++;
		}
		break;
	case ADS7142_EMUL_REG_OFFSET_CAL:
		if (val & BIT(0)) {
			d->cnt.offcals++;
		}
		break;
	case ADS7142_EMUL_REG_DEVICE_RESET:
		if ((val & BIT(0)) && d->regs[ADS7142_EMUL_REG_WKEY] == WKEY_UNLOCK) {
			reset_regs(d);
			d->cnt.resets++;
		}
		break;
	default:
		d->regs[reg] = val;
		break;
	}
}

static void data_read(struct ads7142_emul_data *d, uint8_t *buf, uint32_t len)
{
	uint8_t opmode = d->regs[ADS7142_EMUL_REG_OPMODE_SEL];
	bool auto_seq = (opmode == ADS7142_EMUL_OPMODE_MANUAL_AUTO_SEQ);
	/* Manual auto-sequence only converts after SEQ_START */
	bool valid = (opmode == ADS7142_EMUL_OPMODE_MANUAL_CH0) || (auto_seq && d->running);

	for (uint32_t i = 0; i + 1 < len; i += 2) {
		uint16_t code = auto_seq ? d->input[(i / 2) % 2] : d->input[0];

		/* 12-bit result, left aligned, MSB first */
		sys_put_be16(valid ? (uint16_t)(code << 4) : 0, &buf[i]);
	}
	d->cnt.data_reads++;
}

static int ads7142_emul_transfer(const struct emul *target, struct i2c_msg *msgs, int num_msgs,
				 int addr)
{
	struct ads7142_emul_data *d = target->data;

	ARG_UNUSED(addr);

	for (int i = 0; i < num_msgs; i++) {
		struct i2c_msg *m = &msgs[i];

		if (m->flags & I2C_MSG_READ) {
			if (d->read_pending) {
				for (uint32_t j = 0; j < m->len; j++) {
					m->buf[j] = reg_read(d, d->read_ptr + j);
				}
				d->read_pending = false;
			} else {
				data_read(d, m->buf, m->len);
			}
			continue;
		}

		if (m->len < 2) {
			LOG_ERR("Write too short: %u", m->len);
			return -EIO;
		}

		uint8_t op = m->buf[0];
		uint8_t reg = m->buf[1];

		switch (op) {
		case OP_SINGLE_WRITE:
			if (m->len != 3) {
				return -EIO;
			}
			reg_write(target, reg, m->buf[2]);
			break;
		case OP_BLOCK_WRITE:
			for (uint32_t j = 2; j < m->len; j++) {
				reg_write(target, reg + (j - 2), m->buf[j]);
			}
			break;
		case OP_SET_BIT:
			if (m->len != 3) {
				return -EIO;
			}
			reg_write(target, reg, reg_read(d, reg) | m->buf[2]);
			break;
		case OP_CLEAR_BIT:
			if (m->len != 3) {
				return -EIO;
			}
			reg_write(target, reg, reg_read(d, reg) & ~m->buf[2]);
			break;
		case OP_SINGLE_READ:
		case OP_BLOCK_READ:
			if (m->len != 2) {
				return -EIO;
			}
			d->read_ptr = reg;
			d->read_pending = true;
			break;
		default:
			LOG_ERR("Unknown opcode 0x%02x", op);
			return -EIO;
		}
	}

	return 0;
}

void ads7142_emul_set_input(const struct emul *target, uint8_t ch, uint16_t code)
{
	struct ads7142_emul_data *d = target->data;

	__ASSERT_NO_MSG(ch < 2);
	d->input[ch] = code & 0xFFF;
}

void ads7142_emul_convert(const struct emul *target)
{
	struct ads7142_emul_data *d = target->data;

	if (!d->running || d->regs[ADS7142_EMUL_REG_OPMODE_SEL] != ADS7142_EMUL_OPMODE_AUTONOMOUS ||
	    !(d->regs[ADS7142_EMUL_REG_ALERT_DWC_EN] & BIT(0))) {
		return;
	}

	/* Hysteresis and event counter are not modelled */
	for (uint8_t ch = 0; ch < 2; ch++) {
		const uint8_t *r = &d->regs[ADS7142_EMUL_REG_DWC_HTH_CH0_LSB + 4 * ch];
		uint16_t hth = r[0] | ((r[1] & 0x0F) << 8);
		uint16_t lth = r[2] | ((r[3] & 0x0F) << 8);

		if (!(d->regs[ADS7142_EMUL_REG_ALERT_CHEN] & BIT(ch))) {
			continue;
		}
		if (d->input[ch] > hth) {
			d->high_flags |= BIT(ch);
		}
		if (d->input[ch] < lth) {
			d->low_flags |= BIT(ch);
		}
	}

	if ((d->low_flags | d->high_flags) != 0 && (d->regs[ADS7142_EMUL_REG_DATA_BUFFER_OPMODE] &
						    0x07) == ADS7142_EMUL_BUFFER_PRE_ALERT) {
		/* Pre-alert mode: conversions stop on ALERT */
		d->running = false;
	}

	update_alert_pin(target);
}

uint8_t ads7142_emul_reg(const struct emul *target, uint8_t reg)
{
	return reg_read(target->data, reg);
}

bool ads7142_emul_running(const struct emul *target)
{
	return ((struct ads7142_emul_data *)target->data)->running;
}

bool ads7142_emul_alert_active(const struct emul *target)
{
	const struct ads7142_emul_data *d = target->data;

	return (d->low_flags | d->high_flags) != 0;
}

void ads7142_emul_get_counters(const struct emul *target, struct ads7142_emul_counters *cnt)
{
	*cnt = ((struct ads7142_emul_data *)target->data)->cnt;
}

void ads7142_emul_clear_counters(const struct emul *target)
{
	struct ads7142_emul_data *d = target->data;

	memset(&d->cnt, 0, sizeof(d->cnt));
}

static int ads7142_emul_init(const struct emul *target, const struct device *parent)
{
	struct ads7142_emul_data *d = target->data;

	ARG_UNUSED(parent);

	memset(d, 0, sizeof(*d));
	return 0;
}

static const struct i2c_emul_api ads7142_emul_api = {
	.transfer = ads7142_emul_transfer,
};

#define ADS7142_EMUL_DEFINE(inst)                                                                  \
	static struct ads7142_emul_data ads7142_emul_data_##inst;                                  \
	static const struct ads7142_emul_cfg ads7142_emul_cfg_##inst = {                           \
		.alert = GPIO_DT_SPEC_INST_GET_OR(inst, alert_gpios, {0}),                         \
	};                                                                                         \
	EMUL_DT_INST_DEFINE(inst, ads7142_emul_init, &ads7142_emul_data_##inst,                    \
			    &ads7142_emul_cfg_##inst, &ads7142_emul_api, NULL)

DT_INST_FOREACH_STATUS_OKAY(ADS7142_EMUL_DEFINE)
