/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/pinctrl.h>
#include <zephyr/dt-bindings/pinctrl/qcr373-pinctrl.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/sys_io.h>

#include <bflb_soc.h>
#include <ef_ctrl_reg.h>
#include <glb_reg.h>

#define SWJ_NODE DT_NODELABEL(swj_port)
#define SAMPLE_NODE DT_PATH(zephyr_user)
#define EFUSE_READY_TIMEOUT_US 1000U

PINCTRL_DT_DEFINE(SWJ_NODE);

static int release_efuse_jtag_pins(void)
{
	static const uint8_t jtag_pins[][DT_PROP_LEN(DT_NODELABEL(jtag_cfg_1), pins)] = {
		[1] = DT_PROP(DT_NODELABEL(jtag_cfg_1), pins),
		[2] = DT_PROP(DT_NODELABEL(jtag_cfg_2), pins),
		[3] = DT_PROP(DT_NODELABEL(jtag_cfg_3), pins),
	};
	const uintptr_t efuse_base = DT_REG_ADDR(DT_NODELABEL(efuse));
	const uint32_t ready_mask = EF_CTRL_EF_IF_0_AUTOLOAD_DONE_MSK | EF_CTRL_EF_IF_0_BUSY_MSK;
	const uint32_t jtag_cfg_mask = GENMASK(DT_PROP_BY_IDX(SAMPLE_NODE, jtag_cfg_bits, 0),
					      DT_PROP_BY_IDX(SAMPLE_NODE, jtag_cfg_bits, 1));
	uint32_t jtag_cfg;

	if (!WAIT_FOR((sys_read32(efuse_base + EF_CTRL_EF_IF_CTRL_0_OFFSET) & ready_mask) ==
			      EF_CTRL_EF_IF_0_AUTOLOAD_DONE_MSK,
		      EFUSE_READY_TIMEOUT_US, k_busy_wait(1))) {
		return -ETIMEDOUT;
	}

	jtag_cfg = sys_read32(efuse_base + DT_PROP(SAMPLE_NODE, jtag_cfg_offset));
	jtag_cfg = FIELD_GET(jtag_cfg_mask, jtag_cfg);
	if (jtag_cfg == 0U) {
		return 0;
	}

	if (jtag_cfg >= ARRAY_SIZE(jtag_pins)) {
		return -EINVAL;
	}

	for (size_t i = 0; i < ARRAY_SIZE(jtag_pins[jtag_cfg]); i++) {
		const uint8_t pin = jtag_pins[jtag_cfg][i];
		const uintptr_t addr = GLB_BASE + GLB_GPIO_CFG0_OFFSET + pin * sizeof(uint32_t);
		const uint32_t func = FIELD_GET(GLB_REG_GPIO_0_FUNC_SEL_MSK, sys_read32(addr));

		if (func != BFLB_PINMUX_FUN_INST_jtag_ap) {
			continue;
		}

		const pinctrl_soc_pin_t input = BFLB_PINMUX(pin, gpio, gpio, input) |
						BIT(BFLB_PINMUX_PULL_DOWN_POS) |
						BIT(BFLB_PINMUX_SMT_POS);
		const int ret = pinctrl_configure_pins(&input, 1, PINCTRL_REG_NONE);

		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}

int main(void)
{
	const struct pinctrl_dev_config *config = PINCTRL_DT_DEV_CONFIG_GET(SWJ_NODE);
	int ret = DT_NODE_HAS_PROP(SAMPLE_NODE, use_efuse_jtag) ? release_efuse_jtag_pins() : 0;

	if (ret == 0) {
		ret = pinctrl_apply_state(config, PINCTRL_STATE_DEFAULT);
	}
	if (ret != 0) {
		printk("JTAG pin configuration failed: %d\n", ret);
		return ret;
	}

	printk("JTAG pin configuration: PASS\n");
	return 0;
}
