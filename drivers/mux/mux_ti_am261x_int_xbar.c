/*
 * SPDX-FileCopyrightText: 2026 Texas Instruments Incorporated
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_am261x_int_xbar

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/mux.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(mux_ti_am261x_int_xbar, CONFIG_MUX_LOG_LEVEL);

#define INT_XBAR_NUM_OUTPUTS 32U
#define INT_XBAR_NUM_GROUPS  8U

/* Group register Gn of output m is at 0x100 + 0x40 * m + 0x4 * n */
#define INT_XBAR_OUT_STEP 0x40U
#define INT_XBAR_GROUP(output, group)                                                              \
	(0x100U + (INT_XBAR_OUT_STEP * (output)) + (sizeof(uint32_t) * (group)))

/* Implemented source bits of each group */
static const uint32_t int_xbar_group_mask[INT_XBAR_NUM_GROUPS] = {
	0x000003FFU, 0x000003FFU, 0x80007FFFU, 0x00000303U,
	0x000003FFU, 0x000000FFU, 0x00000003U, 0x0003FFFFU,
};

struct int_xbar_config {
	DEVICE_MMIO_ROM;
};

struct int_xbar_data {
	DEVICE_MMIO_RAM;
};

static int int_xbar_decode(const struct mux_control *control, uint32_t *offset)
{
	uint32_t output = control->cells[0];
	uint32_t group = control->cells[1];

	if ((output >= INT_XBAR_NUM_OUTPUTS) || (group >= INT_XBAR_NUM_GROUPS)) {
		return -EINVAL;
	}

	*offset = INT_XBAR_GROUP(output, group);

	return 0;
}

static int int_xbar_set(const struct device *dev, const struct mux_control *control, uint32_t state)
{
	uint32_t offset;
	int ret;

	ret = int_xbar_decode(control, &offset);
	if (ret != 0) {
		LOG_ERR("invalid output %u or group %u", control->cells[0], control->cells[1]);
		return ret;
	}

	if ((state & ~int_xbar_group_mask[control->cells[1]]) != 0U) {
		LOG_ERR("sources 0x%x not in group %u", state, control->cells[1]);
		return -EINVAL;
	}

	sys_write32(state, DEVICE_MMIO_GET(dev) + offset);

	return 0;
}

static int int_xbar_get_state(const struct device *dev, const struct mux_control *control,
			      uint32_t *state)
{
	uint32_t offset;
	int ret;

	ret = int_xbar_decode(control, &offset);
	if (ret != 0) {
		return ret;
	}

	*state = sys_read32(DEVICE_MMIO_GET(dev) + offset);

	return 0;
}

static int int_xbar_init(const struct device *dev)
{
	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	return 0;
}

static DEVICE_API(mux_control, int_xbar_api) = {
	.set = int_xbar_set,
	.get_state = int_xbar_get_state,
};

#define INT_XBAR_INIT(inst)                                                                        \
	static const struct int_xbar_config int_xbar_config_##inst = {                             \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(inst)),                                           \
	};                                                                                         \
                                                                                                   \
	static struct int_xbar_data int_xbar_data_##inst;                                          \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, int_xbar_init, NULL, &int_xbar_data_##inst,                    \
			      &int_xbar_config_##inst, POST_KERNEL, CONFIG_MUX_INIT_PRIORITY,      \
			      &int_xbar_api);

DT_INST_FOREACH_STATUS_OKAY(INT_XBAR_INIT)
