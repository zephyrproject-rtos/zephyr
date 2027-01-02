/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Linumiz
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT infineon_trigmux

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/mux.h>
#include <zephyr/dt-bindings/mux/infineon-trigmux.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#define TR_GROUPS     32U
#define TR_OUTPUTS    256U
#define TR_GROUP_SIZE 0x400U

/* TR_CTL fields written by a state: TR_SEL [7:0], TR_INV [8], TR_EDGE [9] */
#define TR_CTL_SEL  GENMASK(7, 0)
#define TR_CTL_MASK (TR_CTL_SEL | IFX_TRIGMUX_INV | IFX_TRIGMUX_EDGE)

struct ifx_trigmux_config {
	mm_reg_t base;
};

struct ifx_trigmux_data {
	struct k_spinlock lock;
};

static int ifx_trigmux_set(const struct device *dev, const struct mux_control *control,
			   uint32_t state)
{
	const struct ifx_trigmux_config *config = dev->config;
	struct ifx_trigmux_data *data = dev->data;
	mm_reg_t tr_ctl;
	k_spinlock_key_t key;

	if ((control->len != 2U) || (control->cells[0] >= TR_GROUPS) ||
	    (control->cells[1] >= TR_OUTPUTS) || ((state & ~TR_CTL_MASK) != 0U)) {
		return -EINVAL;
	}

	/* A one-to-one output only switches its fixed input on or off */
	if ((control->cells[0] >= IFX_TRIGMUX_1TO1_GROUP(0)) &&
	    ((state & TR_CTL_SEL) > IFX_TRIGMUX_1TO1_ON)) {
		return -EINVAL;
	}

	tr_ctl = config->base + (control->cells[0] * TR_GROUP_SIZE) +
		 (control->cells[1] * sizeof(uint32_t));

	key = k_spin_lock(&data->lock);
	sys_write32((sys_read32(tr_ctl) & ~TR_CTL_MASK) | state, tr_ctl);
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int ifx_trigmux_disconnect(const struct device *dev, const struct mux_control *control)
{
	return ifx_trigmux_set(dev, control, 0U);
}

static DEVICE_API(mux_control, ifx_trigmux_api) = {
	.set = ifx_trigmux_set,
	.disconnect = ifx_trigmux_disconnect,
};

#define IFX_TRIGMUX_INIT(n)                                                                        \
	static struct ifx_trigmux_data ifx_trigmux_data_##n;                                       \
                                                                                                   \
	static const struct ifx_trigmux_config ifx_trigmux_config_##n = {                          \
		.base = DT_INST_REG_ADDR(n),                                                       \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, NULL, NULL, &ifx_trigmux_data_##n, &ifx_trigmux_config_##n,       \
			      PRE_KERNEL_1, CONFIG_MUX_INIT_PRIORITY, &ifx_trigmux_api);

DT_INST_FOREACH_STATUS_OKAY(IFX_TRIGMUX_INIT)
