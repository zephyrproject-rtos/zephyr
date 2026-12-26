/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_USB_UDC_DWC3_RK3588_H
#define ZEPHYR_DRIVERS_USB_UDC_DWC3_RK3588_H

#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/drivers/syscon.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

/* RK3588 USB2PHY GRF. Each low-half field has a matching write strobe. */
enum rk_phy_register {
	RK_PHY_CON0 = 0x00,
	RK_PHY_CON1 = 0x04,
	RK_PHY_CON2 = 0x08,
	RK_PHY_CON3 = 0x0c,
	RK_PHY_CON4 = 0x10,
};

#define RK_PHY_COMMON_ON_N      BIT(0)
#define RK_PHY_TX_VREF          GENMASK(11, 8)
#define RK_PHY_IDDQ             BIT(13)
#define RK_PHY_TX_PREEMPH       GENMASK(4, 3)
#define RK_PHY_SUSPEND_OVERRIDE BIT(11)
#define RK_PHY_TERMSEL          BIT(4)
#define RK_PHY_XCVRSEL          GENMASK(3, 2)
#define RK_PHY_OPMODE           GENMASK(1, 0)
#define RK_PHY_ID_PULLUP        GENMASK(1, 0)

struct rk_phy_runtime {
	bool clock_owned;
};

struct dwc3_rk3588_u2phy {
	const struct device *grf;
	struct reset_dt_spec phy_rst;
	struct dwc3_clk phyclk;
	bool usb3otg;
	struct rk_phy_runtime *runtime;
};

static int rk_phy_update(const struct dwc3_rk3588_u2phy *phy, uint16_t offset, uint32_t mask,
			 uint32_t bits)
{
	return syscon_write_reg(phy->grf, offset, (mask << 16) | (bits & mask));
}

/* Keep the reset pulse and post-reset settling interval separate. */
static int rk_phy_pulse(const struct reset_dt_spec *line)
{
	int err;

	if (line->dev == NULL) {
		return 0;
	}

	err = reset_line_assert_dt(line);
	if (err != 0) {
		return err;
	}

	k_busy_wait(10U);
	err = reset_line_deassert_dt(line);
	if (err == 0) {
		k_busy_wait(200U);
	}

	return err;
}

static int rk_phy_init(const struct device *dev)
{
	const struct dwc3_rk3588_u2phy *phy = DEV_CFG(dev)->quirk_data;
	uint32_t suspend = RK_PHY_TERMSEL | FIELD_PREP(RK_PHY_XCVRSEL, 1U);
	int err;

	if (!device_is_ready(phy->grf)) {
		LOG_ERR_DEVICE_NOT_READY(phy->grf);
		return -ENODEV;
	}

	if (phy->phy_rst.dev != NULL && !device_is_ready(phy->phy_rst.dev)) {
		LOG_ERR_DEVICE_NOT_READY(phy->phy_rst.dev);
		return -ENODEV;
	}

	if (phy->phyclk.dev != NULL && !phy->runtime->clock_owned) {
		err = dwc3_clock_acquire(&phy->phyclk, &phy->runtime->clock_owned);
		if (err != 0) {
			return err;
		}
	}

	err = rk_phy_update(phy, RK_PHY_CON2, RK_PHY_IDDQ, 0U);
	if (err != 0) {
		goto release_clock;
	}

	err = rk_phy_pulse(&phy->phy_rst);
	if (err != 0) {
		goto release_clock;
	}

	if (phy->usb3otg) {
		/* Non-driving mode on the OTG port during suspend. */
		suspend |= FIELD_PREP(RK_PHY_OPMODE, 1U);
	}

	err = rk_phy_update(phy, RK_PHY_CON3, RK_PHY_TERMSEL | RK_PHY_XCVRSEL | RK_PHY_OPMODE,
			    suspend);
	if (err != 0) {
		goto release_clock;
	}

	/* Preserve the HS transmitter settings used on RK3588. */
	err = rk_phy_update(phy, RK_PHY_CON1, RK_PHY_TX_VREF, FIELD_PREP(RK_PHY_TX_VREF, 9U));
	if (err != 0) {
		goto release_clock;
	}

	err = rk_phy_update(phy, RK_PHY_CON2, RK_PHY_TX_PREEMPH, FIELD_PREP(RK_PHY_TX_PREEMPH, 2U));
	if (err == 0 && phy->usb3otg) {
		err = rk_phy_update(phy, RK_PHY_CON4, RK_PHY_ID_PULLUP, RK_PHY_ID_PULLUP);
	}

	if (err == 0) {
		return 0;
	}

release_clock:
	(void)dwc3_clock_release(&phy->phyclk, &phy->runtime->clock_owned);
	return err;
}

static int rk_phy_power_off(const struct device *dev)
{
	const struct dwc3_rk3588_u2phy *phy = DEV_CFG(dev)->quirk_data;
	int err;

	err = rk_phy_update(phy, RK_PHY_CON3, RK_PHY_SUSPEND_OVERRIDE, RK_PHY_SUSPEND_OVERRIDE);
	if (err != 0) {
		return err;
	}

	return rk_phy_update(phy, RK_PHY_CON0, RK_PHY_COMMON_ON_N, RK_PHY_COMMON_ON_N);
}

static int rk_phy_power_on(const struct device *dev)
{
	const struct dwc3_rk3588_u2phy *phy = DEV_CFG(dev)->quirk_data;
	uint32_t common;
	int err;

	err = syscon_read_reg(phy->grf, RK_PHY_CON0, &common);
	if (err != 0) {
		return err;
	}

	if ((common & RK_PHY_COMMON_ON_N) != 0U) {
		err = rk_phy_update(phy, RK_PHY_CON0, RK_PHY_COMMON_ON_N, 0U);
		if (err != 0) {
			return err;
		}

		k_busy_wait(1300U);
	}

	err = rk_phy_update(phy, RK_PHY_CON3, RK_PHY_SUSPEND_OVERRIDE, 0U);
	if (err == 0) {
		err = rk_phy_pulse(&phy->phy_rst);
	}

	if (err != 0) {
		if (rk_phy_power_off(dev) != 0) {
			LOG_WRN("Failed to power off USB2 PHY during cleanup");
		}
		return err;
	}

	k_msleep(2);
	return 0;
}

static int rk_phy_exit(const struct device *dev)
{
	const struct dwc3_rk3588_u2phy *phy = DEV_CFG(dev)->quirk_data;

	return dwc3_clock_release(&phy->phyclk, &phy->runtime->clock_owned);
}

static const struct dwc3_vendor_quirks dwc3_rk3588_quirks = {
	.phy_init = rk_phy_init,
	.phy_power_on = rk_phy_power_on,
	.phy_power_off = rk_phy_power_off,
	.phy_exit = rk_phy_exit,
};

/* The USB 2.0 PHY port, "usb2-phy" in phys, or the first PHY without names */
#define DWC3_RK3588_U2PHY_PORT(n)                                                                  \
	COND_CODE_1(DT_INST_PROP_HAS_NAME(n, phys, usb2_phy),                                      \
		    (DT_INST_PHANDLE_BY_NAME(n, phys, usb2_phy)),                                  \
		    (DT_INST_PHANDLE_BY_IDX(n, phys, 0)))

#define DWC3_RK3588_U2PHY_RESET(node)                                                              \
	COND_CODE_1(DT_PROP_HAS_NAME(node, resets, phy),                                           \
		    (RESET_DT_SPEC_GET_BY_IDX(node, DT_PHA_ELEM_IDX_BY_NAME(node, resets, phy))),  \
		    ({0}))

#define DWC3_RK3588_U2PHY_CLK(node)                                                                \
	{                                                                                          \
		.dev = DEVICE_DT_GET(DT_CLOCKS_CTLR_BY_NAME(node, phyclk)),                        \
		.subsys = (clock_control_subsys_t)DT_CLOCKS_CELL_BY_NAME(node, phyclk, clkid),     \
	}

#define DWC3_RK3588_U2PHY_CLK_OR_NONE(node)                                                        \
	COND_CODE_1(DT_CLOCKS_HAS_NAME(node, phyclk), (DWC3_RK3588_U2PHY_CLK(node)), ({0}))

/* The PHYs at 0x0 and 0x4000 serve the USB 3.0 OTG controllers */
#define DWC3_RK3588_U2PHY_USB3OTG(node) (DT_REG_ADDR(node) == 0x0 || DT_REG_ADDR(node) == 0x4000)

#define DWC3_RK3588_U2PHY_DEFINE_NODE(n, node)                                                     \
	BUILD_ASSERT(DT_NODE_HAS_COMPAT(node, rockchip_rk3588_usb2phy),                            \
		     "RK3588 DWC3 needs a rockchip,rk3588-usb2phy USB 2.0 PHY");                   \
	static struct rk_phy_runtime rk_phy_runtime_##n;                                           \
	static const struct dwc3_rk3588_u2phy dwc3_rk3588_u2phy_##n = {                            \
		.runtime = &rk_phy_runtime_##n,                                                    \
		.grf = DEVICE_DT_GET(DT_PARENT(node)),                                             \
		.phy_rst = DWC3_RK3588_U2PHY_RESET(node),                                          \
		.phyclk = DWC3_RK3588_U2PHY_CLK_OR_NONE(node),                                     \
		.usb3otg = DWC3_RK3588_U2PHY_USB3OTG(node),                                        \
	};

#define DWC3_RK3588_U2PHY_DEFINE(n)                                                                \
	COND_CODE_1(DT_NODE_HAS_COMPAT(DT_DRV_INST(n), rockchip_rk3588_dwc3),                      \
		    (DWC3_RK3588_U2PHY_DEFINE_NODE(n, DT_PARENT(DWC3_RK3588_U2PHY_PORT(n)))), ())

DWC3_FOREACH_DEVICE(DWC3_RK3588_U2PHY_DEFINE)

#endif /* ZEPHYR_DRIVERS_USB_UDC_DWC3_RK3588_H */
