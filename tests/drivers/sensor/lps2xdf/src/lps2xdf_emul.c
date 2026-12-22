/*
 * Copyright (c) 2027 STMicroelectronics
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/i2c_emul.h>
#include <zephyr/sys/util.h>

#include "lps22df_reg.h"
#include "ilps22qs_reg.h"

/*
 * Minimal register model for initialization and attribute tests.
 * Sampling, FIFO production and interrupt generation are not modeled.
 */
#define TEST_REG_COUNT 256
#define TEST_WHO_AM_I  0x0f
#define TEST_CTRL_REG2 0x11
#define TEST_SWRESET   BIT(2)

struct lps2xdf_emul_config {
	uint8_t whoami;
};

struct lps2xdf_emul_data {
	uint8_t regs[TEST_REG_COUNT];
};

static void lps2xdf_emul_reset(const struct emul *target)
{
	const struct lps2xdf_emul_config *cfg = target->cfg;
	struct lps2xdf_emul_data *data = target->data;

	memset(data->regs, 0, sizeof(data->regs));
	data->regs[TEST_WHO_AM_I] = cfg->whoami;
}

static int lps2xdf_emul_init(const struct emul *target,
			    const struct device *parent)
{
	ARG_UNUSED(parent);

	lps2xdf_emul_reset(target);
	return 0;
}

static int lps2xdf_emul_transfer(const struct emul *target,
				struct i2c_msg *msgs,
				int num_msgs, int addr)
{
	struct lps2xdf_emul_data *data = target->data;
	const uint8_t *payload;
	size_t len;
	uint8_t reg;
	bool read;

	ARG_UNUSED(addr);

	if (msgs == NULL || num_msgs < 1 || num_msgs > 2 ||
	    (msgs[0].flags & I2C_MSG_READ) != 0 ||
	    msgs[0].len == 0) {
		return -EIO;
	}

	reg = msgs[0].buf[0];

	if (num_msgs == 2) {
		if (msgs[0].len != 1) {
			return -EIO;
		}

		read = (msgs[1].flags & I2C_MSG_READ) != 0;
		payload = msgs[1].buf;
		len = msgs[1].len;
	} else {
		read = false;
		payload = msgs[0].buf + 1;
		len = msgs[0].len - 1;
	}

	if (len > TEST_REG_COUNT - (size_t)reg) {
		return -EIO;
	}

	if (read) {
		memcpy(msgs[1].buf, &data->regs[reg], len);
		return 0;
	}

	for (size_t i = 0; i < len; ++i) {
		uint8_t current = (uint8_t)(reg + i);

		/* WHO_AM_I is read-only. */
		if (current == TEST_WHO_AM_I) {
			continue;
		}

		if (current == TEST_CTRL_REG2 &&
		    (payload[i] & TEST_SWRESET) != 0) {
			/*
			 * Complete reset immediately so initialization can
			 * observe the self-clearing reset bit.
			 */
			lps2xdf_emul_reset(target);
			continue;
		}

		data->regs[current] = payload[i];
	}

	return 0;
}

static const struct i2c_emul_api lps2xdf_emul_bus_api = {
	.transfer = lps2xdf_emul_transfer,
};

#define LPS2XDF_EMUL_DEFINE(inst, prefix, chip_id)                            \
	static const struct lps2xdf_emul_config                              \
		lps2xdf_emul_cfg_##prefix##_##inst = {                        \
			.whoami = chip_id,                                   \
		};                                                                  \
	static struct lps2xdf_emul_data                                      \
		lps2xdf_emul_data_##prefix##_##inst;                          \
	EMUL_DT_INST_DEFINE(inst, lps2xdf_emul_init,                          \
			    &lps2xdf_emul_data_##prefix##_##inst,            \
			    &lps2xdf_emul_cfg_##prefix##_##inst,             \
			    &lps2xdf_emul_bus_api, NULL)

#define DT_DRV_COMPAT st_lps22df
DT_INST_FOREACH_STATUS_OKAY_VARGS(LPS2XDF_EMUL_DEFINE,
				 lps22df, LPS22DF_ID)
#undef DT_DRV_COMPAT

#define DT_DRV_COMPAT st_ilps22qs
DT_INST_FOREACH_STATUS_OKAY_VARGS(LPS2XDF_EMUL_DEFINE,
				 ilps22qs, ILPS22QS_ID)
#undef DT_DRV_COMPAT
