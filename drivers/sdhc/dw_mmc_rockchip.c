/*
 * SPDX-FileCopyrightText: 2026 Seunghoon Park
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Rockchip RK3568/RK3566 glue for the DesignWare MSHC core (dw_mmc.c).
 *
 * Written from the CRU description in the RK3568 TRM Part 1 and the Mobile
 * Storage Host Controller chapter in the TRM Part 2.
 *
 * Pin muxing, the card power supply, the controller bus clock gate and the
 * card clock phase are assumed to have been set up by the boot loader.
 */

#define DT_DRV_COMPAT rockchip_rk3568_dw_mshc

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/syscon.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include "dw_mmc.h"

LOG_MODULE_REGISTER(sdhc_dw_mmc_rockchip, CONFIG_SDHC_LOG_LEVEL);

/* The data FIFO of this controller is at offset 0x200 (TRM "Register Summary"). */
#define RK_MSHC_FIFO_OFFSET 0x200

/*
 * Each controller has its own 3-bit card clock source select field in the
 * CRU, with the same choices: CRU_CLKSEL_CON30 bits [10:8] for SDMMC0 and
 * bits [14:12] for SDMMC1, CRU_CLKSEL_CON32 bits [10:8] for SDMMC2. The upper
 * 16 bits of a register are write enables for the lower 16 bits.
 */
#define CRU_CLKSEL_CON30      0x178
#define CRU_CLKSEL_CON32      0x180
#define CRU_SDMMC_SEL_MASK    0x7U
#define CRU_HIWORD(mask, val) (((mask) << 16) | (val))

/* The controllers are told apart by their register address. */
#define RK3568_SDMMC0_BASE 0xfe2b0000U
#define RK3568_SDMMC1_BASE 0xfe2c0000U
#define RK3568_SDMMC2_BASE 0xfe000000U

/*
 * Card clock choices. The CRU only offers fixed source frequencies. The
 * "card clock" column assumes that the controller divides the CRU clock by
 * two before it reaches the card clock domain, with SDMMC_CLKDIV left at
 * 0 (bypass). That divide-by-two is an assumption: the TRM does not state
 * it. It fits the TRM's use_hold_reg table (50 MHz card clock with a divider
 * of 0).
 *
 * No rate has been measured directly. 50 MHz is inferred from a throughput
 * of about 22 MiB/s, which a 4-bit bus cannot carry at 25 MHz. The 25 MHz
 * choice is used at every card initialisation (reading the SCR and the switch
 * status) and works. The 12 MHz choice has never been used on hardware.
 * 375 kHz works during card identification.
 */
struct dw_mmc_rockchip_clk_choice {
	uint32_t freq;
	uint8_t sel;
};

static const struct dw_mmc_rockchip_clk_choice dw_mmc_rockchip_clk_choices[] = {
	{375000, 5},   /* 750 kHz oscillator divider */
	{12000000, 0}, /* 24 MHz oscillator */
	{25000000, 4}, /* 50 MHz PLL branch */
	{50000000, 3}, /* 100 MHz PLL branch */
};

struct dw_mmc_rockchip_config {
	struct dw_mmc_config core; /* must be first */
	const struct device *cru;
	uint16_t clksel_reg;
	uint8_t clksel_shift;
};

static int dw_mmc_rockchip_init(const struct device *dev)
{
	const struct dw_mmc_rockchip_config *cfg = dev->config;

	if (!device_is_ready(cfg->cru)) {
		LOG_ERR("CRU syscon device is not ready");
		return -ENODEV;
	}

	return 0;
}

static int dw_mmc_rockchip_set_clock(const struct device *dev, uint32_t freq)
{
	const struct dw_mmc_rockchip_config *cfg = dev->config;
	const struct dw_mmc_rockchip_clk_choice *pick = NULL;
	int ret;

	for (size_t i = 0; i < ARRAY_SIZE(dw_mmc_rockchip_clk_choices); i++) {
		const struct dw_mmc_rockchip_clk_choice *c = &dw_mmc_rockchip_clk_choices[i];

		if (c->freq <= freq && c->freq >= cfg->core.min_freq &&
		    c->freq <= cfg->core.max_freq) {
			pick = c;
		}
	}
	if (pick == NULL) {
		LOG_ERR("no card clock source for %u Hz", freq);
		return -EINVAL;
	}

	ret = syscon_write_reg(
		cfg->cru, cfg->clksel_reg,
		CRU_HIWORD(CRU_SDMMC_SEL_MASK << cfg->clksel_shift,
			   (uint32_t)pick->sel << cfg->clksel_shift));
	if (ret != 0) {
		LOG_ERR("CRU card clock select failed: %d", ret);
		return ret;
	}

	LOG_DBG("card clock %u Hz (CRU select %u)", pick->freq, pick->sel);

	return 0;
}

/* The card clock phase stays as the boot loader left it, so no set_phase(). */
static const struct dw_mmc_platform_ops dw_mmc_rockchip_ops = {
	.init = dw_mmc_rockchip_init,
	.set_clock = dw_mmc_rockchip_set_clock,
};

#define DW_MMC_ROCKCHIP_IS(n, x) (DT_INST_REG_ADDR(n) == RK3568_SDMMC##x##_BASE)

#define DW_MMC_ROCKCHIP_INIT(n)                                                                    \
	BUILD_ASSERT(DW_MMC_ROCKCHIP_IS(n, 0) || DW_MMC_ROCKCHIP_IS(n, 1) ||                       \
			     DW_MMC_ROCKCHIP_IS(n, 2),                                             \
		     "unknown controller address, no card clock select field");                    \
	BUILD_ASSERT(DT_INST_PROP(n, fifo_depth) >= 16, "fifo-depth is too small");                \
	BUILD_ASSERT(DT_INST_PROP(n, bus_width) == 1 ||                                            \
			     DT_INST_PROP(n, bus_width) == 4,                                      \
		     "bus-width must be 1 or 4");                                                  \
	DW_MMC_IDMAC_DEFINE(n)                                                                     \
	static const struct dw_mmc_rockchip_config dw_mmc_rockchip_cfg_##n = {                     \
		.core =                                                                            \
			{                                                                          \
				DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                              \
				.ops = &dw_mmc_rockchip_ops,                                       \
				.desc = DW_MMC_IDMAC_DESC(n),                                      \
				.fifo_depth = DT_INST_PROP(n, fifo_depth),                         \
				.min_freq = DT_INST_PROP(n, min_bus_freq),                         \
				.max_freq = DT_INST_PROP(n, max_bus_freq),                         \
				.power_delay_ms = DT_INST_PROP(n, power_delay_ms),                 \
				.max_current_330 = DT_INST_PROP(n, max_current_330),               \
				.fifo_offset = RK_MSHC_FIFO_OFFSET,                                \
				.bus_width = DT_INST_PROP(n, bus_width),                           \
			},                                                                         \
		.cru = DEVICE_DT_GET(DT_INST_PHANDLE(n, rockchip_cru)),                            \
		.clksel_reg = DW_MMC_ROCKCHIP_IS(n, 2) ? CRU_CLKSEL_CON32 : CRU_CLKSEL_CON30,      \
		.clksel_shift = DW_MMC_ROCKCHIP_IS(n, 1) ? 12 : 8,                                 \
	};                                                                                         \
	static struct dw_mmc_data dw_mmc_rockchip_data_##n;                                        \
	DEVICE_DT_INST_DEFINE(n, dw_mmc_init, NULL, &dw_mmc_rockchip_data_##n,                     \
			      &dw_mmc_rockchip_cfg_##n, POST_KERNEL, CONFIG_SDHC_INIT_PRIORITY,    \
			      &dw_mmc_api);

DT_INST_FOREACH_STATUS_OKAY(DW_MMC_ROCKCHIP_INIT)
