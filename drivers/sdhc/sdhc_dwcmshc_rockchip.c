/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Rockchip DWC MSHC SDHCI platform support, based on U-Boot
 * drivers/mmc/rockchip_sdhci.c and Linux sdhci-of-dwcmshc.c.
 */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "sdhc_dwcmshc.h"

LOG_MODULE_REGISTER(sdhc_dwcmshc_rockchip, CONFIG_SDHC_LOG_LEVEL);

#define DWCMSHC_P_VENDOR_AREA1    0xe8U
#define DWCMSHC_AREA1_MASK        GENMASK(11, 0)
#define DWCMSHC_AREA1_DEFAULT     0x500U
#define DWCMSHC_HOST_CTRL3        0x8U
#define DWCMSHC_EMMC_CONTROL      0x2cU
#define DWCMSHC_CARD_IS_EMMC      BIT(0)
#define DWCMSHC_ENHANCED_STROBE   BIT(8)
#define DWCMSHC_EMMC_ATCTRL       0x40U
#define DWCMSHC_ATCTRL_TUNE_STOP  BIT(16)
#define DWCMSHC_ATCTRL_PRE_DELAY  (0x2U << 17U)
#define DWCMSHC_ATCTRL_POST_DELAY (0x3U << 19U)

#define DWCMSHC_EMMC_DLL_CTRL          0x800U
#define DWCMSHC_EMMC_DLL_RXCLK         0x804U
#define DWCMSHC_EMMC_DLL_TXCLK         0x808U
#define DWCMSHC_EMMC_DLL_STRBIN        0x80cU
#define DWCMSHC_EMMC_DLL_CMDOUT        0x810U
#define DWCMSHC_EMMC_MISC_CON          0x81cU
#define DWCMSHC_EMMC_DLL_STATUS0       0x840U
#define DWCMSHC_EMMC_DLL_START         BIT(0)
#define DWCMSHC_EMMC_DLL_CTRL_RESET    BIT(1)
#define DWCMSHC_EMMC_DLL_START_POINT   16U
#define DWCMSHC_EMMC_DLL_START_DEFAULT 5U
#define DWCMSHC_EMMC_DLL_INC_VALUE     2U
#define DWCMSHC_EMMC_DLL_INC           8U
#define DWCMSHC_EMMC_DLL_BYPASS        BIT(24)
#define DWCMSHC_EMMC_DLL_DLYENA        BIT(27)
#define DWCMSHC_EMMC_DLL_LOCKED        BIT(8)
#define DWCMSHC_EMMC_DLL_TIMEOUT       BIT(9)
#define DWCMSHC_MISC_INTCLK_EN         BIT(1)

#define ROCKCHIP_CLOCK_INHIBIT_TIMEOUT_MS 20U
#define ROCKCHIP_DLL_LOCK_TIMEOUT_US      500U

#define DLL_STRBIN_DELAY_NUM_OFFSET 16U
#define DLL_STRBIN_TAPNUM_FROM_SW   BIT(24)
#define DLL_STRBIN_DELAY_NUM_SEL    BIT(26)
#define DLL_TXCLK_TAPNUM_FROM_SW    BIT(24)
#define DLL_TXCLK_NO_INVERTER       BIT(29)
#define DLL_TAP_VALUE_SEL           BIT(25)
#define DLL_TAP_VALUE_OFFSET        8U
#define DLL_RXCLK_ORI_GATE          BIT(31)
#define DLL_CMDOUT_TAPNUM_FROM_SW   BIT(24)
#define DLL_CMDOUT_SRC_CLK_NEG      BIT(28)
#define DLL_CMDOUT_BOTH_CLK_EDGE    BIT(30)

#define DLL_LOCK_WO_TMOUT(x)                                                                       \
	((((x) & DWCMSHC_EMMC_DLL_LOCKED) != 0U) && (((x) & DWCMSHC_EMMC_DLL_TIMEOUT) == 0U))

#define RK_DLL_CMD_OUT       BIT(1)
#define RK_RXCLK_NO_INVERTER BIT(2)
#define RK_TAP_VALUE_SEL     BIT(3)

#define ROCKCHIP_DWCMSHC_NUM_CLOCKS 5U
#define ROCKCHIP_DWCMSHC_NUM_RESETS 5U
#define ROCKCHIP_DWCMSHC_BLOCK_HZ   MHZ(200)
#define ROCKCHIP_DWCMSHC_TIMER_HZ   MHZ(24)

enum rockchip_dwcmshc_clock_index {
	ROCKCHIP_DWCMSHC_CLK_CORE,
	ROCKCHIP_DWCMSHC_CLK_BUS,
	ROCKCHIP_DWCMSHC_CLK_AXI,
	ROCKCHIP_DWCMSHC_CLK_BLOCK,
	ROCKCHIP_DWCMSHC_CLK_TIMER,
};

struct rockchip_dwcmshc_clock {
	const struct device *dev;
	clock_control_subsys_t id;
};

struct rockchip_dwcmshc_taps {
	uint32_t flags;
	uint8_t hs200_tx_tap;
	uint8_t hs400_tx_tap;
	uint8_t hs400_cmd_tap;
	uint8_t hs400_strbin_tap;
	uint8_t ddr50_strbin_delay_num;
};

struct rockchip_dwcmshc_variant {
	uint32_t quirks;
	struct sdhc_dwcmshc_ops ops;
	struct rockchip_dwcmshc_taps taps;
};

struct rockchip_dwcmshc_config {
	struct rockchip_dwcmshc_clock clocks[ROCKCHIP_DWCMSHC_NUM_CLOCKS];
	struct reset_dt_spec resets[ROCKCHIP_DWCMSHC_NUM_RESETS];
	const struct pinctrl_dev_config *pincfg;
	const struct rockchip_dwcmshc_variant *variant;
};

struct rockchip_dwcmshc_data {
	uint32_t vendor_area1;
};

static const struct rockchip_dwcmshc_config *rockchip_dwcmshc_get_config(const struct device *dev)
{
	return sdhc_dwcmshc_get_config(dev)->platform_config;
}

static struct rockchip_dwcmshc_data *rockchip_dwcmshc_get_data(const struct device *dev)
{
	return sdhc_dwcmshc_get_host(dev)->platform_data;
}

static uint32_t rockchip_dwcmshc_vendor_area1(const struct device *dev)
{
	struct rockchip_dwcmshc_data *data = rockchip_dwcmshc_get_data(dev);

	if (data->vendor_area1 == 0U) {
		mm_reg_t base = DEVICE_MMIO_GET(dev);

		data->vendor_area1 =
			sdhc_dwcmshc_read16(base, DWCMSHC_P_VENDOR_AREA1) & DWCMSHC_AREA1_MASK;
		if (data->vendor_area1 == 0U) {
			data->vendor_area1 = DWCMSHC_AREA1_DEFAULT;
		}
	}

	return data->vendor_area1;
}

static void rockchip_dwcmshc_dump_regs(const struct device *dev, const char *reason)
{
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t vendor = rockchip_dwcmshc_vendor_area1(dev);

	LOG_ERR("RK3588 diagnostic dump (%s): base=%p vendor_area1=0x%03x", reason,
		(void *)(uintptr_t)base, vendor);
	LOG_ERR("RK3588 SDHCI: present=0x%08x clk=0x%04x hc=0x%02x hc2=0x%04x "
		"vendor_ptr=0x%04x",
		sdhc_dwcmshc_read32(base, SDHCI_PRESENT_STATE),
		sdhc_dwcmshc_read16(base, SDHCI_CLOCK_CONTROL),
		sdhc_dwcmshc_read8(base, SDHCI_HOST_CONTROL),
		sdhc_dwcmshc_read16(base, SDHCI_HOST_CONTROL2),
		sdhc_dwcmshc_read16(base, DWCMSHC_P_VENDOR_AREA1));
	LOG_ERR("RK3588 vendor: host_ctrl3=0x%08x emmc_ctrl=0x%08x atctrl=0x%08x",
		sdhc_dwcmshc_read32(base, vendor + DWCMSHC_HOST_CTRL3),
		sdhc_dwcmshc_read32(base, vendor + DWCMSHC_EMMC_CONTROL),
		sdhc_dwcmshc_read32(base, vendor + DWCMSHC_EMMC_ATCTRL));
	LOG_ERR("RK3588 DLL: ctrl=0x%08x rx=0x%08x tx=0x%08x strbin=0x%08x "
		"cmdout=0x%08x status0=0x%08x",
		sdhc_dwcmshc_read32(base, DWCMSHC_EMMC_DLL_CTRL),
		sdhc_dwcmshc_read32(base, DWCMSHC_EMMC_DLL_RXCLK),
		sdhc_dwcmshc_read32(base, DWCMSHC_EMMC_DLL_TXCLK),
		sdhc_dwcmshc_read32(base, DWCMSHC_EMMC_DLL_STRBIN),
		sdhc_dwcmshc_read32(base, DWCMSHC_EMMC_DLL_CMDOUT),
		sdhc_dwcmshc_read32(base, DWCMSHC_EMMC_DLL_STATUS0));
	LOG_ERR("RK3588 MISC: emmc_misc_con=0x%08x",
		sdhc_dwcmshc_read32(base, DWCMSHC_EMMC_MISC_CON));
}

static int rockchip_dwcmshc_set_sdhci_clock(const struct device *dev, uint32_t clock,
					    uint32_t *actual_clk)
{
	const struct rockchip_dwcmshc_config *cfg = rockchip_dwcmshc_get_config(dev);
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t input_clk = clock;
	uint32_t clk_div;
	uint16_t clk;
	int enable_ret;
	int ret;

	if (sdhc_dwcmshc_wait_inhibit_clear(base, SDHCI_CMD_INHIBIT | SDHCI_DATA_INHIBIT,
					    K_MSEC(ROCKCHIP_CLOCK_INHIBIT_TIMEOUT_MS)) != 0) {
		LOG_ERR("clock change to %u blocked, present=0x%08x", clock,
			sdhc_dwcmshc_read32(base, SDHCI_PRESENT_STATE));
		return -EBUSY;
	}

	sdhc_dwcmshc_write16(base, 0U, SDHCI_CLOCK_CONTROL);
	if (clock == 0U) {
		return 0;
	}

	ret = clock_control_set_rate(cfg->clocks[ROCKCHIP_DWCMSHC_CLK_CORE].dev,
				     cfg->clocks[ROCKCHIP_DWCMSHC_CLK_CORE].id,
				     (clock_control_subsys_rate_t)(uintptr_t)clock);
	if (ret != 0) {
		LOG_WRN("failed to set eMMC core clock %u: %d, using max clock %u", clock, ret,
			host->max_clk);
		input_clk = host->max_clk;
	} else if (clock_control_get_rate(cfg->clocks[ROCKCHIP_DWCMSHC_CLK_CORE].dev,
					  cfg->clocks[ROCKCHIP_DWCMSHC_CLK_CORE].id,
					  &input_clk) != 0) {
		LOG_WRN("failed to get eMMC core clock, using max clock %u", host->max_clk);
		input_clk = host->max_clk;
	} else {
		/* input_clk holds the programmed core clock rate. */
	}
	*actual_clk = input_clk;

	/* Match rockchip_emmc_set_clock(): program and briefly enable the SDHCI divider. */
	clk = sdhc_dwcmshc_calc_clk(host, input_clk, clock, &clk_div);
	enable_ret = sdhc_dwcmshc_enable_clk(base, clk);
	if (enable_ret != 0) {
		LOG_ERR("temporary clock failed to stabilize: %d", enable_ret);
		return enable_ret;
	}
	LOG_DBG("temporary clock: request=%u input=%u div=%u ctrl=0x%04x", clock, input_clk,
		clk_div, sdhc_dwcmshc_read16(base, SDHCI_CLOCK_CONTROL));

	return 0;
}

static int rockchip_dwcmshc_set_clock(const struct device *dev, uint32_t clock)
{
	const struct rockchip_dwcmshc_config *cfg = rockchip_dwcmshc_get_config(dev);
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	const struct rockchip_dwcmshc_taps *taps = &cfg->variant->taps;
	uint32_t actual_clk = clock;
	uint32_t extra;
	int enable_ret;
	int ret;

	ret = rockchip_dwcmshc_set_sdhci_clock(dev, clock, &actual_clk);
	if ((clock == 0U) || (ret != 0)) {
		/* A zero rate leaves the card clock stopped, as Linux dwcmshc does. */
		return ret;
	}
	LOG_DBG("platform clock: request=%u input=%u timing=%u", clock, actual_clk,
		host->ios.timing);

	/* Match U-Boot: discard the temporary divider before changing the DLL. */
	sdhc_dwcmshc_write16(base, 0U, SDHCI_CLOCK_CONTROL);
	LOG_DBG("DLL setup clock disabled: ctrl=0x%04x",
		sdhc_dwcmshc_read16(base, SDHCI_CLOCK_CONTROL));

	if (clock >= MHZ(100)) {
		uint32_t timeout = ROCKCHIP_DLL_LOCK_TIMEOUT_US;
		uint32_t dll_status = 0U;
		uint32_t dll_lock_value;
		uint32_t txclk_tapnum;

		/* Reset DLL. */
		sdhc_dwcmshc_write32(base, DWCMSHC_EMMC_DLL_CTRL_RESET, DWCMSHC_EMMC_DLL_CTRL);
		k_busy_wait(1U);
		sdhc_dwcmshc_write32(base, 0U, DWCMSHC_EMMC_DLL_CTRL);

		extra = DWCMSHC_ATCTRL_TUNE_STOP | DWCMSHC_ATCTRL_PRE_DELAY |
			DWCMSHC_ATCTRL_POST_DELAY;
		sdhc_dwcmshc_write32(base, extra,
				     rockchip_dwcmshc_vendor_area1(dev) + DWCMSHC_EMMC_ATCTRL);

		/* Initialize DLL settings. */
		extra = (DWCMSHC_EMMC_DLL_START_DEFAULT << DWCMSHC_EMMC_DLL_START_POINT) |
			(DWCMSHC_EMMC_DLL_INC_VALUE << DWCMSHC_EMMC_DLL_INC) |
			DWCMSHC_EMMC_DLL_START;
		sdhc_dwcmshc_write32(base, extra, DWCMSHC_EMMC_DLL_CTRL);

		while (true) {
			dll_status = sdhc_dwcmshc_read32(base, DWCMSHC_EMMC_DLL_STATUS0);
			if (DLL_LOCK_WO_TMOUT(dll_status)) {
				break;
			}
			if (timeout == 0U) {
				LOG_ERR("eMMC DLL lock timeout");
				ret = -ETIMEDOUT;
				goto exit;
			}
			timeout--;
			k_busy_wait(1U);
		}

		dll_lock_value = ((dll_status & 0xffU) * 2U) & 0xffU;
		extra = DWCMSHC_EMMC_DLL_DLYENA | DLL_RXCLK_ORI_GATE;
		if ((taps->flags & RK_RXCLK_NO_INVERTER) != 0U) {
			extra |= DLL_TXCLK_NO_INVERTER;
		}
		if ((taps->flags & RK_TAP_VALUE_SEL) != 0U) {
			extra |= DLL_TAP_VALUE_SEL | (dll_lock_value << DLL_TAP_VALUE_OFFSET);
		}
		sdhc_dwcmshc_write32(base, extra, DWCMSHC_EMMC_DLL_RXCLK);

		txclk_tapnum = taps->hs200_tx_tap;
		if (((taps->flags & RK_DLL_CMD_OUT) != 0U) &&
		    (host->ios.timing == SDHC_TIMING_HS400)) {
			txclk_tapnum = taps->hs400_tx_tap;

			extra = DLL_CMDOUT_SRC_CLK_NEG | DLL_CMDOUT_BOTH_CLK_EDGE |
				DWCMSHC_EMMC_DLL_DLYENA | taps->hs400_cmd_tap |
				DLL_CMDOUT_TAPNUM_FROM_SW;
			if ((taps->flags & RK_TAP_VALUE_SEL) != 0U) {
				extra |= DLL_TAP_VALUE_SEL |
					 (dll_lock_value << DLL_TAP_VALUE_OFFSET);
			}
			sdhc_dwcmshc_write32(base, extra, DWCMSHC_EMMC_DLL_CMDOUT);
		}

		extra = DWCMSHC_EMMC_DLL_DLYENA | DLL_TXCLK_TAPNUM_FROM_SW | DLL_TXCLK_NO_INVERTER |
			txclk_tapnum;
		if ((taps->flags & RK_TAP_VALUE_SEL) != 0U) {
			extra |= DLL_TAP_VALUE_SEL | (dll_lock_value << DLL_TAP_VALUE_OFFSET);
		}
		sdhc_dwcmshc_write32(base, extra, DWCMSHC_EMMC_DLL_TXCLK);

		extra = DWCMSHC_EMMC_DLL_DLYENA | taps->hs400_strbin_tap |
			DLL_STRBIN_TAPNUM_FROM_SW;
		if ((taps->flags & RK_TAP_VALUE_SEL) != 0U) {
			extra |= DLL_TAP_VALUE_SEL | (dll_lock_value << DLL_TAP_VALUE_OFFSET);
		}
		sdhc_dwcmshc_write32(base, extra, DWCMSHC_EMMC_DLL_STRBIN);

		if ((host->ios.timing == SDHC_TIMING_HS400) &&
		    ((taps->flags & RK_DLL_CMD_OUT) != 0U)) {
			LOG_DBG("DLL configured: clock=%u lock_value=%u timing=%u tx_tap=%u "
				"cmd_tap=%u strbin_tap=%u",
				actual_clk, dll_lock_value, host->ios.timing, txclk_tapnum,
				taps->hs400_cmd_tap, taps->hs400_strbin_tap);
		} else {
			LOG_DBG("DLL configured: clock=%u lock_value=%u timing=%u tx_tap=%u "
				"strbin_tap=%u",
				actual_clk, dll_lock_value, host->ios.timing, txclk_tapnum,
				taps->hs400_strbin_tap);
		}
	} else {
		uint32_t reg;

		/* Disable DLL. */
		sdhc_dwcmshc_write32(base, 0U, DWCMSHC_EMMC_DLL_CTRL);

		/* Disable command conflict checking. */
		reg = rockchip_dwcmshc_vendor_area1(dev) + DWCMSHC_HOST_CTRL3;
		extra = sdhc_dwcmshc_read32(base, reg);
		extra &= ~BIT(0);
		sdhc_dwcmshc_write32(base, extra, reg);

		/* Reset the clock phase when the frequency is lower than 100 MHz. */
		sdhc_dwcmshc_write32(base, DWCMSHC_EMMC_DLL_BYPASS | DWCMSHC_EMMC_DLL_START,
				     DWCMSHC_EMMC_DLL_CTRL);
		sdhc_dwcmshc_write32(base, DLL_RXCLK_ORI_GATE, DWCMSHC_EMMC_DLL_RXCLK);
		sdhc_dwcmshc_write32(base, 0U, DWCMSHC_EMMC_DLL_TXCLK);
		sdhc_dwcmshc_write32(base, 0U, DWCMSHC_EMMC_DLL_CMDOUT);
		/*
		 * Before switching to HS400 enhanced strobe mode, configure the PHY
		 * strobe input delay first.
		 */
		extra = DWCMSHC_EMMC_DLL_DLYENA | DLL_STRBIN_DELAY_NUM_SEL |
			((uint32_t)taps->ddr50_strbin_delay_num << DLL_STRBIN_DELAY_NUM_OFFSET);
		sdhc_dwcmshc_write32(base, extra, DWCMSHC_EMMC_DLL_STRBIN);
		LOG_DBG("DLL bypass: clock=%u strbin_delay=%u", actual_clk,
			taps->ddr50_strbin_delay_num);
	}

exit:
	/* Match U-Boot: always re-enable the output clock with the divider cleared. */
	enable_ret = sdhc_dwcmshc_enable_clk(base, 0U);
	if (enable_ret != 0) {
		LOG_ERR("final divider-zero clock failed to stabilize: %d", enable_ret);
		if (ret == 0) {
			ret = enable_ret;
		}
	}
	LOG_DBG("final clock: request=%u input=%u div=0 ctrl=0x%04x ret=%d", clock, actual_clk,
		sdhc_dwcmshc_read16(base, SDHCI_CLOCK_CONTROL), ret);

	return ret;
}

static void rockchip_dwcmshc_set_ios_post(const struct device *dev, struct sdhc_io *ios)
{
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t reg = rockchip_dwcmshc_vendor_area1(dev) + DWCMSHC_EMMC_CONTROL;
	uint32_t vendor = sdhc_dwcmshc_read32(base, reg);
	bool enhanced_strobe = (host->ios.timing == SDHC_TIMING_HS400) && host->ios.enhanced_strobe;

	ARG_UNUSED(ios);

	if (host->ios.timing == SDHC_TIMING_HS400) {
		vendor |= DWCMSHC_CARD_IS_EMMC;
	}

	if (enhanced_strobe) {
		vendor |= DWCMSHC_ENHANCED_STROBE;
	} else {
		vendor &= ~DWCMSHC_ENHANCED_STROBE;
	}
	sdhc_dwcmshc_write32(base, vendor, reg);
	if (enhanced_strobe) {
		k_busy_wait(100U);
	}
	LOG_DBG("enhanced strobe %s: emmc_ctrl=0x%08x", enhanced_strobe ? "enabled" : "disabled",
		vendor);
}

static const char *const rockchip_dwcmshc_clock_names[ROCKCHIP_DWCMSHC_NUM_CLOCKS] = {
	"core", "bus", "axi", "block", "timer",
};

static const char *const rockchip_dwcmshc_reset_names[ROCKCHIP_DWCMSHC_NUM_RESETS] = {
	"core", "bus", "axi", "block", "timer",
};

static int rockchip_dwcmshc_enable_clocks(const struct device *dev)
{
	const struct rockchip_dwcmshc_config *cfg = rockchip_dwcmshc_get_config(dev);
	const struct sdhc_dwcmshc_host_config *host_cfg = sdhc_dwcmshc_get_config(dev);
	uint32_t timer_rate;
	int ret;

	for (size_t i = 0U; i < ARRAY_SIZE(cfg->clocks); i++) {
		if (!device_is_ready(cfg->clocks[i].dev)) {
			LOG_ERR("eMMC %s clock controller is not ready",
				rockchip_dwcmshc_clock_names[i]);
			return -ENODEV;
		}
	}

	ret = clock_control_set_rate(
		cfg->clocks[ROCKCHIP_DWCMSHC_CLK_CORE].dev,
		cfg->clocks[ROCKCHIP_DWCMSHC_CLK_CORE].id,
		(clock_control_subsys_rate_t)(uintptr_t)host_cfg->max_bus_freq);
	if (ret != 0) {
		LOG_ERR("failed to set eMMC core clock to %u Hz: %d", host_cfg->max_bus_freq, ret);
		return ret;
	}

	ret = clock_control_set_rate(
		cfg->clocks[ROCKCHIP_DWCMSHC_CLK_BLOCK].dev,
		cfg->clocks[ROCKCHIP_DWCMSHC_CLK_BLOCK].id,
		(clock_control_subsys_rate_t)(uintptr_t)ROCKCHIP_DWCMSHC_BLOCK_HZ);
	if (ret != 0) {
		LOG_ERR("failed to set eMMC block clock to %u Hz: %d", ROCKCHIP_DWCMSHC_BLOCK_HZ,
			ret);
		return ret;
	}

	ret = clock_control_get_rate(cfg->clocks[ROCKCHIP_DWCMSHC_CLK_TIMER].dev,
				     cfg->clocks[ROCKCHIP_DWCMSHC_CLK_TIMER].id, &timer_rate);
	if (ret != 0) {
		LOG_ERR("failed to get eMMC timer clock rate: %d", ret);
		return ret;
	}
	if (timer_rate != ROCKCHIP_DWCMSHC_TIMER_HZ) {
		LOG_ERR("invalid eMMC timer clock rate %u Hz, expected %u Hz", timer_rate,
			ROCKCHIP_DWCMSHC_TIMER_HZ);
		return -EINVAL;
	}

	for (size_t i = 0U; i < ARRAY_SIZE(cfg->clocks); i++) {
		ret = clock_control_on(cfg->clocks[i].dev, cfg->clocks[i].id);
		if (ret != 0) {
			LOG_ERR("failed to enable eMMC %s clock: %d",
				rockchip_dwcmshc_clock_names[i], ret);
			while (i > 0U) {
				i--;
				(void)clock_control_off(cfg->clocks[i].dev, cfg->clocks[i].id);
			}
			return ret;
		}
	}
	return 0;
}

static int rockchip_dwcmshc_hw_reset(const struct device *dev)
{
	const struct rockchip_dwcmshc_config *cfg = rockchip_dwcmshc_get_config(dev);
	int first_error = 0;
	size_t asserted = 0U;

	for (size_t i = 0U; i < ARRAY_SIZE(cfg->resets); i++) {
		int ret = reset_line_assert_dt(&cfg->resets[i]);

		if (ret != 0) {
			LOG_ERR("failed to assert eMMC %s reset: %d",
				rockchip_dwcmshc_reset_names[i], ret);
			first_error = ret;
			break;
		}
		asserted++;
	}

	if (first_error == 0) {
		k_busy_wait(1U);
	}

	for (size_t i = 0U; i < asserted; i++) {
		int ret = reset_line_deassert_dt(&cfg->resets[i]);

		if (ret != 0) {
			LOG_ERR("failed to deassert eMMC %s reset: %d",
				rockchip_dwcmshc_reset_names[i], ret);
			if (first_error == 0) {
				first_error = ret;
			}
		}
	}

	return first_error;
}

static int rockchip_dwcmshc_reset(const struct device *dev, uint8_t mask)
{
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t misc = sdhc_dwcmshc_read32(base, DWCMSHC_EMMC_MISC_CON);
	int ret;

	if ((mask & SDHCI_RESET_ALL) != 0U) {
		ret = rockchip_dwcmshc_hw_reset(dev);
		if (ret != 0) {
			sdhc_dwcmshc_write32(base, misc | DWCMSHC_MISC_INTCLK_EN,
					     DWCMSHC_EMMC_MISC_CON);
			return ret;
		}
	}

	ret = sdhc_dwcmshc_sw_reset(dev, mask);
	sdhc_dwcmshc_write32(base, misc | DWCMSHC_MISC_INTCLK_EN, DWCMSHC_EMMC_MISC_CON);

	return ret;
}

static int rockchip_dwcmshc_init(const struct device *dev)
{
	const struct sdhc_dwcmshc_host_config *host_config = sdhc_dwcmshc_get_config(dev);
	const struct rockchip_dwcmshc_config *cfg = rockchip_dwcmshc_get_config(dev);
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);
	int ret;

	ret = pinctrl_apply_state(cfg->pincfg, PINCTRL_STATE_DEFAULT);
	if (ret != 0) {
		LOG_ERR("failed to apply eMMC pinctrl state: %d", ret);
		return ret;
	}
	for (size_t i = 0U; i < ARRAY_SIZE(cfg->resets); i++) {
		if (!device_is_ready(cfg->resets[i].dev)) {
			LOG_ERR("eMMC %s reset controller is not ready",
				rockchip_dwcmshc_reset_names[i]);
			return -ENODEV;
		}
	}

	host->max_clk = host_config->max_bus_freq;
	host->quirks = cfg->variant->quirks;
	ret = rockchip_dwcmshc_enable_clocks(dev);
	if (ret != 0) {
		return ret;
	}
	LOG_DBG("platform initialized: max_clk=%u", host->max_clk);

	return 0;
}

/* clang-format off */
static const struct rockchip_dwcmshc_variant rk3588_dwcmshc_variant = {
	.quirks = 0U,
	.ops = {
		.init = rockchip_dwcmshc_init,
		.reset = rockchip_dwcmshc_reset,
		.set_clock = rockchip_dwcmshc_set_clock,
		.set_ios_post = rockchip_dwcmshc_set_ios_post,
		.dump_regs = rockchip_dwcmshc_dump_regs,
	},
	.taps = {
		.flags = RK_DLL_CMD_OUT | RK_TAP_VALUE_SEL,
		.hs200_tx_tap = 16U,
		.hs400_tx_tap = 9U,
		.hs400_cmd_tap = 8U,
		.hs400_strbin_tap = 3U,
		.ddr50_strbin_delay_num = 16U,
	},
};
/* clang-format on */

static DEVICE_API(sdhc, rockchip_dwcmshc_api) = {
	.reset = sdhc_dwcmshc_reset,
	.request = sdhc_dwcmshc_request,
	.set_io = sdhc_dwcmshc_set_io,
	.get_card_present = sdhc_dwcmshc_get_card_present,
	.execute_tuning = sdhc_dwcmshc_execute_tuning,
	.card_busy = sdhc_dwcmshc_card_busy,
	.get_host_props = sdhc_dwcmshc_get_host_props,
};

#define ROCKCHIP_DWCMSHC_CLK_ID(node_id, name)                                                     \
	((clock_control_subsys_t)UINT_TO_POINTER(DT_CLOCKS_CELL_BY_NAME(node_id, name, clkid)))

#define ROCKCHIP_DWCMSHC_CLOCK(node_id, name)                                                      \
	{                                                                                          \
		.dev = DEVICE_DT_GET(DT_CLOCKS_CTLR_BY_NAME(node_id, name)),                       \
		.id = ROCKCHIP_DWCMSHC_CLK_ID(node_id, name),                                      \
	}

#define ROCKCHIP_DWCMSHC_RESET(node_id, name)                                                      \
	{                                                                                          \
		.dev = DEVICE_DT_GET(DT_RESET_CTLR_BY_NAME(node_id, name)),                        \
		.id = DT_RESET_CELL_BY_NAME(node_id, name, id),                                    \
	}

#define ROCKCHIP_DWCMSHC_DEFINE(node_id, variant_data)                                             \
	PINCTRL_DT_DEFINE(node_id);                                                                \
                                                                                                   \
	static void rockchip_dwcmshc_irq_config_##node_id(const struct device *dev)                \
	{                                                                                          \
		ARG_UNUSED(dev);                                                                   \
		IRQ_CONNECT(DT_IRQN(node_id), DT_IRQ(node_id, priority), sdhc_dwcmshc_isr,         \
			    DEVICE_DT_GET(node_id), DT_IRQ(node_id, flags));                       \
		irq_enable(DT_IRQN(node_id));                                                      \
	}                                                                                          \
                                                                                                   \
	static struct rockchip_dwcmshc_data rockchip_dwcmshc_data_##node_id;                       \
                                                                                                   \
	static struct sdhc_dwcmshc_host rockchip_dwcmshc_host_##node_id = {                        \
		.platform_data = &rockchip_dwcmshc_data_##node_id,                                 \
	};                                                                                         \
                                                                                                   \
	static const struct rockchip_dwcmshc_config rockchip_dwcmshc_platform_config_##node_id = { \
		.clocks =                                                                          \
			{                                                                          \
				ROCKCHIP_DWCMSHC_CLOCK(node_id, core),                             \
				ROCKCHIP_DWCMSHC_CLOCK(node_id, bus),                              \
				ROCKCHIP_DWCMSHC_CLOCK(node_id, axi),                              \
				ROCKCHIP_DWCMSHC_CLOCK(node_id, block),                            \
				ROCKCHIP_DWCMSHC_CLOCK(node_id, timer),                            \
			},                                                                         \
		.resets =                                                                          \
			{                                                                          \
				ROCKCHIP_DWCMSHC_RESET(node_id, core),                             \
				ROCKCHIP_DWCMSHC_RESET(node_id, bus),                              \
				ROCKCHIP_DWCMSHC_RESET(node_id, axi),                              \
				ROCKCHIP_DWCMSHC_RESET(node_id, block),                            \
				ROCKCHIP_DWCMSHC_RESET(node_id, timer),                            \
			},                                                                         \
		.pincfg = PINCTRL_DT_DEV_CONFIG_GET(node_id),                                      \
		.variant = &(variant_data),                                                        \
	};                                                                                         \
                                                                                                   \
	static const struct sdhc_dwcmshc_host_config rockchip_dwcmshc_host_config_##node_id = {    \
		DEVICE_MMIO_ROM_INIT(node_id),                                                     \
		.max_bus_freq = DT_PROP(node_id, max_bus_freq),                                    \
		.min_bus_freq = DT_PROP(node_id, min_bus_freq),                                    \
		.power_delay_ms = DT_PROP(node_id, power_delay_ms),                                \
		.bus_width = DT_PROP(node_id, bus_width),                                          \
		.non_removable = DT_PROP(node_id, non_removable),                                  \
		.mmc_hs200_1_8v = DT_PROP(node_id, mmc_hs200_1_8v),                                \
		.mmc_hs400_1_8v = DT_PROP(node_id, mmc_hs400_1_8v),                                \
		.mmc_hs400_enhanced_strobe = DT_PROP(node_id, mmc_hs400_enhanced_strobe),          \
		.ops = &(variant_data).ops,                                                        \
		.platform_config = &rockchip_dwcmshc_platform_config_##node_id,                    \
		.irq_config_func = rockchip_dwcmshc_irq_config_##node_id,                          \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_DEFINE(node_id, sdhc_dwcmshc_init, NULL, &rockchip_dwcmshc_host_##node_id,       \
			 &rockchip_dwcmshc_host_config_##node_id, POST_KERNEL,                     \
			 CONFIG_SDHC_INIT_PRIORITY, &rockchip_dwcmshc_api);

DT_FOREACH_STATUS_OKAY_VARGS(rockchip_rk3588_dwcmshc, ROCKCHIP_DWCMSHC_DEFINE,
			     rk3588_dwcmshc_variant)
