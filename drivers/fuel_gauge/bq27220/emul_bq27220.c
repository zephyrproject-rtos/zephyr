/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Emulator for the BQ27220 fuel gauge
 */

#define DT_DRV_COMPAT ti_bq27220

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/i2c_emul.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>

#include "bq27220.h"
#include "emul_bq27220.h"

LOG_MODULE_REGISTER(EMUL_BQ27220, CONFIG_FUEL_GAUGE_LOG_LEVEL);

/* ROM default of Design Capacity and Learned Full Charge Capacity */
#define BQ27220_EMUL_DEFAULT_CAPACITY 3000

/* Unsealed access in OperationStatus()[SEC] */
#define BQ27220_EMUL_SEC_UNSEALED 0x2

/* Learned Full Charge Capacity and Design Capacity, the only emulated data memory */
#define BQ27220_EMUL_DM_ADDR BQ27220_DM_FULL_CHARGE_CAPACITY
#define BQ27220_EMUL_DM_SIZE 4

struct bq27220_emul_data {
	uint8_t regs[BQ27220_NUM_REGS];
	uint16_t device_number;
	/* Transfers after a subcommand during which it has not been executed yet */
	unsigned int subcmd_delay;
	unsigned int subcmd_pending;
	/* Subcommand being written, the registers hold the response of the previous one */
	uint16_t subcmd;
	uint8_t dm[BQ27220_EMUL_DM_SIZE];
	unsigned int dm_writes;
};

static void bq27220_emul_reset(const struct emul *target)
{
	struct bq27220_emul_data *data = target->data;

	memset(data->regs, 0, sizeof(data->regs));
	data->device_number = BQ27220_DEVICE_NUMBER;
	data->subcmd_delay = 0;
	data->subcmd_pending = 0;
	data->dm_writes = 0;

	sys_put_be16(BQ27220_EMUL_DEFAULT_CAPACITY, &data->dm[0]);
	sys_put_be16(BQ27220_EMUL_DEFAULT_CAPACITY, &data->dm[2]);
	sys_put_le16(BQ27220_EMUL_DEFAULT_CAPACITY, &data->regs[BQ27220_FULL_CHARGE_CAPACITY]);
	sys_put_le16(BQ27220_EMUL_DEFAULT_CAPACITY, &data->regs[BQ27220_DESIGN_CAPACITY]);
	sys_put_le16(FIELD_PREP(BQ27220_OPERATION_STATUS_SEC_MASK, BQ27220_EMUL_SEC_UNSEALED),
		     &data->regs[BQ27220_OPERATION_STATUS]);
}

void bq27220_emul_set_reg16(const struct emul *target, uint8_t cmd, uint16_t val)
{
	struct bq27220_emul_data *data = target->data;

	__ASSERT_NO_MSG(cmd < BQ27220_NUM_REGS - 1);
	sys_put_le16(val, &data->regs[cmd]);
}

uint16_t bq27220_emul_get_reg16(const struct emul *target, uint8_t cmd)
{
	struct bq27220_emul_data *data = target->data;

	__ASSERT_NO_MSG(cmd < BQ27220_NUM_REGS - 1);

	return sys_get_le16(&data->regs[cmd]);
}

void bq27220_emul_set_device_number(const struct emul *target, uint16_t device_number)
{
	struct bq27220_emul_data *data = target->data;

	data->device_number = device_number;
}

void bq27220_emul_set_subcmd_delay(const struct emul *target, unsigned int transfers)
{
	struct bq27220_emul_data *data = target->data;

	data->subcmd_delay = transfers;
}

void bq27220_emul_set_sealed(const struct emul *target, bool sealed)
{
	struct bq27220_emul_data *data = target->data;
	uint16_t status = sys_get_le16(&data->regs[BQ27220_OPERATION_STATUS]);
	uint16_t sec = sealed ? BQ27220_OPERATION_STATUS_SEC_SEALED : BQ27220_EMUL_SEC_UNSEALED;

	status &= ~BQ27220_OPERATION_STATUS_SEC_MASK;
	status |= FIELD_PREP(BQ27220_OPERATION_STATUS_SEC_MASK, sec);
	sys_put_le16(status, &data->regs[BQ27220_OPERATION_STATUS]);
}

unsigned int bq27220_emul_get_dm_writes(const struct emul *target)
{
	struct bq27220_emul_data *data = target->data;

	return data->dm_writes;
}

static bool bq27220_emul_is_sealed(struct bq27220_emul_data *data)
{
	uint16_t status = sys_get_le16(&data->regs[BQ27220_OPERATION_STATUS]);

	return FIELD_GET(BQ27220_OPERATION_STATUS_SEC_MASK, status) ==
	       BQ27220_OPERATION_STATUS_SEC_SEALED;
}

static bool bq27220_emul_in_cfg_update(struct bq27220_emul_data *data)
{
	uint16_t status = sys_get_le16(&data->regs[BQ27220_OPERATION_STATUS]);

	return (status & BQ27220_OPERATION_STATUS_CFGUPDATE) != 0U;
}

static void bq27220_emul_set_cfg_update(struct bq27220_emul_data *data, bool active)
{
	uint16_t status = sys_get_le16(&data->regs[BQ27220_OPERATION_STATUS]);

	if (active) {
		status |= BQ27220_OPERATION_STATUS_CFGUPDATE;
	} else {
		status &= ~BQ27220_OPERATION_STATUS_CFGUPDATE;
	}

	sys_put_le16(status, &data->regs[BQ27220_OPERATION_STATUS]);
}

/* Stores the block in MACData() once its length has been written, like the gauge */
static void bq27220_emul_write_block(struct bq27220_emul_data *data)
{
	const uint16_t addr = sys_get_le16(&data->regs[BQ27220_MAC]);
	const uint8_t len = data->regs[BQ27220_MAC_DATA_LEN] - BQ27220_MAC_DATA_LEN_EXTRA;
	uint8_t sum = (addr & 0xFFU) + (addr >> 8);

	if (len > BQ27220_MAC_DATA_SUM - BQ27220_MAC_DATA) {
		LOG_ERR("Invalid block length %u", data->regs[BQ27220_MAC_DATA_LEN]);
		return;
	}

	for (uint8_t i = 0; i < len; i++) {
		sum += data->regs[BQ27220_MAC_DATA + i];
	}

	if ((uint8_t)~sum != data->regs[BQ27220_MAC_DATA_SUM]) {
		LOG_ERR("Wrong checksum 0x%02x for block 0x%04x", data->regs[BQ27220_MAC_DATA_SUM],
			addr);
		return;
	}

	if (!bq27220_emul_in_cfg_update(data)) {
		LOG_ERR("Data memory write outside of CONFIG UPDATE mode");
		return;
	}

	if (addr != BQ27220_EMUL_DM_ADDR || len != BQ27220_EMUL_DM_SIZE) {
		LOG_ERR("Data memory block 0x%04x of %u bytes is not emulated", addr, len);
		return;
	}

	memcpy(data->dm, &data->regs[BQ27220_MAC_DATA], len);
	data->dm_writes++;
}

static bool bq27220_emul_is_writable(uint8_t cmd)
{
	if (cmd >= BQ27220_MAC_DATA && cmd <= BQ27220_MAC_DATA_LEN) {
		return true;
	}

	switch (cmd) {
	case BQ27220_CONTROL:
	case BQ27220_CONTROL + 1:
	case BQ27220_AT_RATE:
	case BQ27220_AT_RATE + 1:
	case BQ27220_MAC:
	case BQ27220_MAC + 1:
		return true;
	default:
		return false;
	}
}

static void bq27220_emul_run_subcmd(struct bq27220_emul_data *data)
{
	const uint16_t subcmd = data->subcmd;

	sys_put_le16(subcmd, &data->regs[BQ27220_MAC]);

	switch (subcmd) {
	case BQ27220_SUBCMD_DEVICE_NUMBER:
		sys_put_le16(data->device_number, &data->regs[BQ27220_MAC_DATA]);
		break;
	case BQ27220_SUBCMD_ENTER_CFG_UPDATE:
		if (!bq27220_emul_is_sealed(data)) {
			bq27220_emul_set_cfg_update(data, true);
		}
		break;
	case BQ27220_SUBCMD_EXIT_CFG_UPDATE_REINIT:
		bq27220_emul_set_cfg_update(data, false);
		sys_put_le16(sys_get_be16(&data->dm[0]), &data->regs[BQ27220_FULL_CHARGE_CAPACITY]);
		sys_put_le16(sys_get_be16(&data->dm[2]), &data->regs[BQ27220_DESIGN_CAPACITY]);
		break;
	case BQ27220_EMUL_DM_ADDR: {
		/* The gauge reads the whole block, only its start is emulated */
		const uint8_t len = BQ27220_MAC_DATA_SUM - BQ27220_MAC_DATA;
		uint8_t sum = (subcmd & 0xFFU) + (subcmd >> 8);

		memset(&data->regs[BQ27220_MAC_DATA], 0, len);
		memcpy(&data->regs[BQ27220_MAC_DATA], data->dm, sizeof(data->dm));
		for (uint8_t i = 0; i < sizeof(data->dm); i++) {
			sum += data->dm[i];
		}

		data->regs[BQ27220_MAC_DATA_SUM] = ~sum;
		data->regs[BQ27220_MAC_DATA_LEN] = len + BQ27220_MAC_DATA_LEN_EXTRA;
		break;
	}
	default:
		LOG_WRN("Subcommand 0x%04x is not emulated", subcmd);
		break;
	}
}

/* A delayed subcommand is executed after a number of further transfers, like by the gauge */
static void bq27220_emul_count_transfer(struct bq27220_emul_data *data)
{
	if (data->subcmd_pending > 0U && --data->subcmd_pending == 0U) {
		bq27220_emul_run_subcmd(data);
	}
}

static int bq27220_emul_transfer_i2c(const struct emul *target, struct i2c_msg *msgs, int num_msgs,
				     int addr)
{
	struct bq27220_emul_data *data = target->data;

	ARG_UNUSED(addr);
	__ASSERT_NO_MSG(msgs != NULL && num_msgs > 0);
	i2c_dump_msgs_rw(target->dev, msgs, num_msgs, addr, false);

	if ((msgs[0].flags & I2C_MSG_READ) != 0U || msgs[0].len < 1U) {
		LOG_ERR("The first message must write the command code");
		return -EIO;
	}

	const uint8_t cmd = msgs[0].buf[0];

	if (num_msgs == 1) {
		/* Above 100 kHz the gauge only takes one data byte per write */
		if (msgs[0].len != 2U) {
			LOG_ERR("A write must be the command code and one data byte");
			return -EIO;
		}

		if (!bq27220_emul_is_writable(cmd)) {
			LOG_ERR("Write to read-only or unknown command 0x%02x", cmd);
			return -EIO;
		}

		if (cmd == BQ27220_MAC) {
			data->subcmd = (data->subcmd & 0xFF00U) | msgs[0].buf[1];
			return 0;
		}

		/* A subcommand runs once both of its bytes have been written */
		if (cmd == BQ27220_MAC + 1) {
			data->subcmd = (data->subcmd & 0x00FFU) | ((uint16_t)msgs[0].buf[1] << 8);
			data->subcmd_pending = data->subcmd_delay;
			if (data->subcmd_pending == 0U) {
				bq27220_emul_run_subcmd(data);
			}
			return 0;
		}

		data->regs[cmd] = msgs[0].buf[1];

		if (cmd == BQ27220_MAC_DATA_LEN) {
			bq27220_emul_write_block(data);
		}

		bq27220_emul_count_transfer(data);

		return 0;
	}

	if (num_msgs == 2 && (msgs[1].flags & I2C_MSG_READ) != 0U) {
		if (cmd + msgs[1].len > BQ27220_NUM_REGS) {
			LOG_ERR("Read of %u bytes from 0x%02x is out of range", msgs[1].len, cmd);
			return -EIO;
		}

		memcpy(msgs[1].buf, &data->regs[cmd], msgs[1].len);
		bq27220_emul_count_transfer(data);

		return 0;
	}

	LOG_ERR("Unsupported transfer of %d messages", num_msgs);

	return -EIO;
}

static const struct i2c_emul_api bq27220_emul_api_i2c = {
	.transfer = bq27220_emul_transfer_i2c,
};

#ifdef CONFIG_ZTEST
#include <zephyr/ztest.h>

#define BQ27220_EMUL_RESET(inst) bq27220_emul_reset(EMUL_DT_GET(DT_DRV_INST(inst)));

static void bq27220_emul_reset_rule_after(const struct ztest_unit_test *test, void *data)
{
	ARG_UNUSED(test);
	ARG_UNUSED(data);

	DT_INST_FOREACH_STATUS_OKAY(BQ27220_EMUL_RESET)
}
ZTEST_RULE(bq27220_emul_reset, NULL, bq27220_emul_reset_rule_after);
#endif /* CONFIG_ZTEST */

static int bq27220_emul_init(const struct emul *target, const struct device *parent)
{
	ARG_UNUSED(parent);
	bq27220_emul_reset(target);

	return 0;
}

#define BQ27220_EMUL_DEFINE(inst)                                                                  \
	static struct bq27220_emul_data bq27220_emul_data_##inst;                                  \
	EMUL_DT_INST_DEFINE(inst, bq27220_emul_init, &bq27220_emul_data_##inst, NULL,              \
			    &bq27220_emul_api_i2c, NULL)

DT_INST_FOREACH_STATUS_OKAY(BQ27220_EMUL_DEFINE)
