/*
 * Copyright (c) 2026 Texas Instruments Incorporated
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_unicomm

#include <stdint.h>
#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/sys/util.h>
#include <zephyr/arch/cpu.h>

#define UNICOMM_PWREN  0x800U
#define UNICOMM_RSTCTL 0x804U
#define UNICOMM_STAT   0x814U
#define UNICOMM_IPMODE 0x1100U

#define RSTCTL_KEY_UNLOCK       0xB1000000U
#define RSTCTL_STICKY_BIT_CLEAR 0x00000002U
#define RSTCTL_ASSERT_RESET     0x00000001U

#define PWREN_ENABLE  0x00000001U
#define PWREN_DISABLE 0x00000000U
#define PWREN_KEY     0x26000000U

enum IPMode {
	IPMODE_UART,
	IPMODE_SPI,
	IPMODE_I2CC,
	IPMODE_I2CT,
};

struct ti_unicomm_config {
	mem_addr_t inst_base;
	bool fixed_mode;
};

struct ti_unicomm_data {
	enum IPMode ip_mode;
};

static int ti_unicomm_init(const struct device *dev)
{
	const struct ti_unicomm_config *cfg = dev->config;
	const struct ti_unicomm_data *data = dev->data;

	sys_write32(RSTCTL_KEY_UNLOCK | RSTCTL_STICKY_BIT_CLEAR | RSTCTL_ASSERT_RESET,
		    cfg->inst_base + UNICOMM_RSTCTL);
	sys_write32(PWREN_KEY | PWREN_ENABLE, cfg->inst_base + UNICOMM_PWREN);
	msp_delay_peripheral_startup();
	if (!cfg->fixed_mode) {
		sys_write32(data->ip_mode, cfg->inst_base + UNICOMM_IPMODE);
	}

	return 0;
}

/*
 * Derive the IPMODE enum value at compile time from the active child node's
 * compatible string.
 */
#define TI_UNICOMM_CHILD_IPMODE_UART(node_id)                                                      \
	COND_CODE_1(DT_NODE_HAS_COMPAT(node_id, ti_unicomm_uart), (IPMODE_UART), ())

#define TI_UNICOMM_CHILD_IPMODE_I2C(node_id)                                                       \
	COND_CODE_1(DT_NODE_HAS_COMPAT(node_id, ti_unicomm_i2c), (IPMODE_I2CC), ())

#define TI_UNICOMM_CHILD_IPMODE(node_id)                                                           \
	TI_UNICOMM_CHILD_IPMODE_UART(node_id)                                                      \
	TI_UNICOMM_CHILD_IPMODE_I2C(node_id)

#define TI_UNICOMM_INIT(idx)                                                                       \
	BUILD_ASSERT(DT_INST_CHILD_NUM_STATUS_OKAY(idx) == 1,                                      \
		     "UNICOMM node should have one active child!");                                \
                                                                                                   \
	static const struct ti_unicomm_config ti_unicomm_cfg_##idx = {                             \
		.inst_base = DT_INST_REG_ADDR(idx),                                                \
		.fixed_mode = COND_CODE_1(                                                         \
				DT_INST_PROP(idx, unicomm_fixed_mode),                             \
				(true),                                                            \
				(false)) };                                                        \
                                                                                                   \
	static struct ti_unicomm_data ti_unicomm_data_##idx = {                                    \
		.ip_mode = DT_INST_FOREACH_CHILD_STATUS_OKAY(idx, TI_UNICOMM_CHILD_IPMODE)};       \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(idx, &ti_unicomm_init, NULL, &ti_unicomm_data_##idx,                 \
			      &ti_unicomm_cfg_##idx, PRE_KERNEL_1, 0, NULL);

/* Parent nodes are enabled by default; only instantiate those with an enabled child. */
#define TI_UNICOMM_INIT_IF_USED(idx)                                                               \
	COND_CODE_0(DT_INST_CHILD_NUM_STATUS_OKAY(idx), (), (TI_UNICOMM_INIT(idx)))

DT_INST_FOREACH_STATUS_OKAY(TI_UNICOMM_INIT_IF_USED)
