/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include "tlv320aic3104_emul.h"

#include <errno.h>
#include <stdbool.h>
#include <string.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/i2c_emul.h>

#define EMUL_PAGES     2U
#define EMUL_PAGE_REGS 128U
#define EMUL_REG_MASK  0x7FU

#define REG_PAGE_SELECT      0x00U
#define REG_SOFT_RESET       0x01U
#define SOFT_RESET_BIT       0x80U
#define REG_STICKY_FLAGS     0x60U
#define STICKY_FLAGS_RW_BITS 0x01U

struct tlv320aic3104_emul_data {
	uint8_t page;
	uint8_t regs[EMUL_PAGES][EMUL_PAGE_REGS];
	uint8_t pending_reg;

	bool fail_write_armed;
	bool fail_write_once;
	uint8_t fail_write_page;
	uint8_t fail_write_addr;

	bool fail_read_armed;
	uint8_t fail_read_page;
	uint8_t fail_read_addr;

	bool r96_latched;

	unsigned int reserved_writes;

	/* Position of the last write to each page 0 register, 0 without one */
	unsigned int write_seq[128];
	unsigned int writes;
};

struct tlv320aic3104_emul_cfg {
	bool is_aic3106;
};

static const struct {
	uint8_t addr;
	uint8_t val;
} k_page0_reset[] = {
	{0x03U, 0x10U}, {0x04U, 0x04U}, {0x0BU, 0x01U}, {0x0FU, 0x80U}, {0x10U, 0x80U},
	{0x11U, 0xFFU}, {0x12U, 0xFFU}, {0x13U, 0x78U}, {0x16U, 0x78U}, {0x18U, 0x78U},
	{0x1BU, 0xFEU}, {0x1EU, 0xFEU}, {0x2BU, 0x80U}, {0x2CU, 0x80U}, {0x33U, 0x04U},
	{0x41U, 0x04U}, {0x48U, 0x04U}, {0x66U, 0x02U},
};

/* Page 0 registers that SLAS510G calls reserved. The TLV320AIC3106 has functions there. */
static const uint8_t k_aic3104_reserved[] = {20, 23, 39, 45, 48, 52, 55, 59, 62, 66, 69, 73, 74,
					     75, 76, 77, 78, 79, 80, 83, 87, 90, 98, 99, 100};

#define AIC3106_LINE2L_TO_LADC 0x14U
#define AIC3106_LINE2R_TO_RADC 0x17U
#define ADC_LEVEL_DISCONNECTED 0x78U

static bool is_reserved(const struct emul *target, uint8_t reg)
{
	const struct tlv320aic3104_emul_cfg *cfg = target->cfg;

	if (cfg->is_aic3106) {
		return false;
	}
	for (size_t i = 0; i < ARRAY_SIZE(k_aic3104_reserved); i++) {
		if (reg == k_aic3104_reserved[i]) {
			return true;
		}
	}

	return reg >= 110U;
}

static void load_reset_values(const struct emul *target)
{
	const struct tlv320aic3104_emul_cfg *cfg = target->cfg;
	struct tlv320aic3104_emul_data *data = target->data;

	memset(data->regs, 0, sizeof(data->regs));
	for (size_t i = 0; i < ARRAY_SIZE(k_page0_reset); i++) {
		data->regs[0][k_page0_reset[i].addr] = k_page0_reset[i].val;
	}
	if (cfg->is_aic3106) {
		data->regs[0][AIC3106_LINE2L_TO_LADC] = ADC_LEVEL_DISCONNECTED;
		data->regs[0][AIC3106_LINE2R_TO_RADC] = ADC_LEVEL_DISCONNECTED;
	}
	data->page = 0;
}

unsigned int tlv320aic3104_emul_write_seq(const struct emul *target, uint8_t reg)
{
	const struct tlv320aic3104_emul_data *data = target->data;

	return data->write_seq[reg];
}

unsigned int tlv320aic3104_emul_reserved_writes(const struct emul *target)
{
	const struct tlv320aic3104_emul_data *data = target->data;

	return data->reserved_writes;
}

void tlv320aic3104_emul_set_val(const struct emul *target, uint8_t page, uint8_t addr, uint8_t val)
{
	struct tlv320aic3104_emul_data *data = target->data;

	data->regs[page & 1U][addr & EMUL_REG_MASK] = val;
}

uint8_t tlv320aic3104_emul_last_val(const struct emul *target, uint8_t page, uint8_t addr)
{
	const struct tlv320aic3104_emul_data *data = target->data;

	return data->regs[page & 1U][addr & EMUL_REG_MASK];
}

void tlv320aic3104_emul_fail_write_at(const struct emul *target, uint8_t page, uint8_t addr)
{
	struct tlv320aic3104_emul_data *data = target->data;

	data->fail_write_page = page & 1U;
	data->fail_write_addr = addr & EMUL_REG_MASK;
	data->fail_write_armed = true;
	data->fail_write_once = false;
}

void tlv320aic3104_emul_fail_next_write_at(const struct emul *target, uint8_t page, uint8_t addr)
{
	struct tlv320aic3104_emul_data *data = target->data;

	tlv320aic3104_emul_fail_write_at(target, page, addr);
	data->fail_write_once = true;
}

void tlv320aic3104_emul_fail_read_at(const struct emul *target, uint8_t page, uint8_t addr)
{
	struct tlv320aic3104_emul_data *data = target->data;

	data->fail_read_page = page & 1U;
	data->fail_read_addr = addr & EMUL_REG_MASK;
	data->fail_read_armed = true;
}

void tlv320aic3104_emul_set_r96_latched(const struct emul *target)
{
	struct tlv320aic3104_emul_data *data = target->data;

	data->r96_latched = true;
}

void tlv320aic3104_emul_reset(const struct emul *target)
{
	struct tlv320aic3104_emul_data *data = target->data;

	load_reset_values(target);
	data->pending_reg = 0;
	data->reserved_writes = 0;
	(void)memset(data->write_seq, 0, sizeof(data->write_seq));
	data->writes = 0;
	data->fail_write_armed = false;
	data->fail_read_armed = false;
	data->r96_latched = false;
}

static int emul_read(struct tlv320aic3104_emul_data *data, struct i2c_msg *m)
{
	const uint8_t reg = data->pending_reg & EMUL_REG_MASK;

	if (data->fail_read_armed && (data->page == data->fail_read_page) &&
	    (reg == data->fail_read_addr)) {
		return -EIO;
	}

	if (m->len >= 1U) {
		m->buf[0] = data->regs[data->page][reg];
	}
	if ((data->page == 0U) && (reg == REG_STICKY_FLAGS) && !data->r96_latched) {
		data->regs[0][reg] &= STICKY_FLAGS_RW_BITS;
	}

	return 0;
}

static int emul_write(const struct emul *target, uint8_t reg, uint8_t val)
{
	struct tlv320aic3104_emul_data *data = target->data;

	if (reg == REG_PAGE_SELECT) {
		data->page = val & 1U;
		return 0;
	}
	if (data->fail_write_armed && (data->page == data->fail_write_page) &&
	    (reg == data->fail_write_addr)) {
		data->fail_write_armed = !data->fail_write_once;
		return -EIO;
	}
	if ((data->page == 0U) && (reg == REG_SOFT_RESET) && ((val & SOFT_RESET_BIT) != 0U)) {
		load_reset_values(target);
		return 0;
	}
	if (data->page == 0U) {
		data->writes++;
		data->write_seq[reg] = data->writes;
		if (is_reserved(target, reg)) {
			data->reserved_writes++;
		}
	}

	data->regs[data->page][reg] = val;
	return 0;
}

static int tlv320aic3104_emul_transfer(const struct emul *target, struct i2c_msg *msgs,
				       int num_msgs, int addr)
{
	struct tlv320aic3104_emul_data *data = target->data;
	int ret;

	ARG_UNUSED(addr);

	for (int i = 0; i < num_msgs; i++) {
		struct i2c_msg *m = &msgs[i];

		if ((m->flags & I2C_MSG_READ) != 0U) {
			ret = emul_read(data, m);
			if (ret < 0) {
				return ret;
			}
			continue;
		}

		if (m->len == 0U) {
			continue;
		}

		data->pending_reg = m->buf[0] & EMUL_REG_MASK;
		if (m->len == 1U) {
			continue;
		}

		ret = emul_write(target, data->pending_reg, m->buf[1]);
		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}

static const struct i2c_emul_api tlv320aic3104_emul_api = {.transfer = tlv320aic3104_emul_transfer};

static int tlv320aic3104_emul_init(const struct emul *target, const struct device *parent)
{
	ARG_UNUSED(parent);

	tlv320aic3104_emul_reset(target);
	return 0;
}

#define TLV320AIC3104_EMUL(n, part, aic3106)                                                       \
	static struct tlv320aic3104_emul_data part##_emul_data_##n;                                \
	static const struct tlv320aic3104_emul_cfg part##_emul_cfg_##n = {.is_aic3106 = aic3106};  \
	EMUL_DT_INST_DEFINE(n, tlv320aic3104_emul_init, &part##_emul_data_##n,                     \
			    &part##_emul_cfg_##n, &tlv320aic3104_emul_api, NULL);

#define DT_DRV_COMPAT ti_tlv320aic3104
DT_INST_FOREACH_STATUS_OKAY_VARGS(TLV320AIC3104_EMUL, aic3104, false)

#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT ti_tlv320aic3106
DT_INST_FOREACH_STATUS_OKAY_VARGS(TLV320AIC3104_EMUL, aic3106, true)
