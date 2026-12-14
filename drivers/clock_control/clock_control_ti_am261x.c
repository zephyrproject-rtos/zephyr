/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Texas Instruments Incorporated
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_am261x_rcm

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/syscon.h>
#include <zephyr/dt-bindings/clock/ti_am261x_clock.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(clock_control_ti_am261x, CONFIG_CLOCK_CONTROL_LOG_LEVEL);

#define RCM_NODE DT_DRV_INST(0)

/* TOP_RCM */
#define TOP_CLK_LOSS_STATUS     0x094U
#define TOP_CRYSTAL_CLOCK_LOSS  BIT(0)
#define TOP_PLL_REF_CLK_SRC_SEL 0x104U
#define TOP_PLL_REF_MASK        0x7U
#define TOP_PLL_REF_EXT         0x7U
#define TOP_R5SS_CLK_SRC_SEL    0x500U
#define TOP_R5SS_CLK_STATUS     0x504U
#define TOP_SYS_CLK_DIV_VAL     0x520U
#define TOP_SYS_CLK_STATUS      0x528U

/* PLL registers, relative to the PLL block */
#define PLL_CLKCTRL         0x04U
#define PLL_TENABLE         0x08U
#define PLL_TENABLEDIV      0x0cU
#define PLL_M2NDIV          0x10U
#define PLL_MN2DIV          0x14U
#define PLL_FRACDIV         0x18U
#define PLL_STATUS          0x24U
#define PLL_HSDIVIDER       0x28U
#define PLL_HSDIV_CLKOUT(n) (0x2cU + ((n) * 4U))

#define PLL_CLKCTRL_TINTZ          BIT(0)
#define PLL_CLKCTRL_SELFREQDCO     GENMASK(12, 10)
#define PLL_CLKCTRL_CLKDCOLDOPWDNZ BIT(17)
#define PLL_CLKCTRL_IDLE           BIT(23)
#define PLL_CLKCTRL_CLKDCOLDOEN    BIT(29)
#define PLL_SELFREQDCO_HS2         0x2U /* DCOCLK from 500 MHz to 1000 MHz */
#define PLL_SELFREQDCO_HS1         0x4U /* DCOCLK from 1000 MHz to 2000 MHz */
#define PLL_M2NDIV_N               GENMASK(7, 0)
#define PLL_M2NDIV_M2              GENMASK(22, 16)
#define PLL_MN2DIV_M               GENMASK(11, 0)
#define PLL_FRACDIV_FRACM          GENMASK(17, 0)
#define PLL_FRACDIV_REGSD          GENMASK(31, 24)
#define PLL_STATUS_PHASELOCK       BIT(10)
#define PLL_HSDIVIDER_TENABLEDIV   BIT(2)
#define PLL_HSDIV_DIV              GENMASK(4, 0)
#define PLL_HSDIV_GATE_CTRL        BIT(8)
#define PLL_NUM_HSDIV              4U
#define PLL_FRACM_BITS             18U

/* MSS_RCM: <IP>_CLK_DIV_VAL and <IP>_CLK_STATUS relative to <IP>_CLK_SRC_SEL */
#define RCM_DIV_OFFSET    0x200U
#define RCM_STATUS_OFFSET 0x800U

/* GCM and GCD status */
#define RCM_STATUS_CLKINUSE    GENMASK(7, 0)
#define RCM_STATUS_CURRDIVIDER GENMASK(15, 8)

/* Source select and divider registers hold their value repeated in three nibbles */
#define RCM_MULTIBIT(val) (((uint32_t)(val) & 0xFU) * 0x111U)
#define RCM_SRC_MASK      0x7U
#define RCM_DIV_MASK      0xFU

#define RCM_GATED   0x7U
#define RCM_UNGATED 0x0U

/* R5SS_CLK_SRC_SEL values */
#define R5SS_SRC_WUCPUCLK   0U
#define R5SS_SRC_EXT_REFCLK 1U
#define R5SS_SRC_CORE       2U
#define R5SS_SRC_ETH        3U
#define R5SS_SRC_XTALCLK    6U

/*
 * Status bits follow a register write within a few cycles of the slowest clock,
 * the PLL locks within a few hundred reference clock cycles.
 */
#define POLL_TIMEOUT_US 10000U
#define POLL_RETRIES    100000U

#define AM261X_SRC_NUM (AM261X_SRC_CPTS_GENF0 + 1U)
#define AM261X_CLK_NUM (AM261X_CLK_ICSSM1_UART + 1U)

/* Oscillators */
#define RCM_CLK(name) DT_CLOCKS_CTLR_BY_NAME(RCM_NODE, name)
#define XTAL_HZ       DT_PROP(RCM_CLK(xtal), clock_frequency)
#define RCCLK10M_HZ   DT_PROP(RCM_CLK(rc10m), clock_frequency)
#define RCCLK32K_HZ   DT_PROP(RCM_CLK(rc32k), clock_frequency)
#define EXT_REFCLK_HZ                                                                              \
	COND_CODE_1(DT_NODE_HAS_STATUS_OKAY(RCM_CLK(ext_ref)),                                     \
		    (DT_PROP(RCM_CLK(ext_ref), clock_frequency)), (0))

enum am261x_pll {
	PLL_CORE,
	PLL_PER,
	PLL_ETH,
	PLL_NUM,
};

/* PLL block offsets in TOP_RCM */
#define PLL_CORE_BASE 0x400U
#define PLL_PER_BASE  0x800U
#define PLL_ETH_BASE  0x900U

static const uint16_t am261x_pll_base[PLL_NUM] = {PLL_CORE_BASE, PLL_PER_BASE, PLL_ETH_BASE};

/* Field shift in PLL_REF_CLK_SRC_SEL */
#define PLL_REF_SHIFT(pll) ((uint32_t)(pll) * 4U)

struct am261x_pll_config {
	/* Multiplier M, 0 if the PLL is not programmed by this driver */
	uint16_t mult;
	/* Input divider, N + 1 */
	uint16_t prediv;
	/* HSDIVIDER CLKOUTn divide values, 0 for outputs left unchanged */
	uint8_t hsdiv[PLL_NUM_HSDIV];
	bool ext_ref;
};

/* MSS_RCM registers of a peripheral clock */
struct am261x_clk {
	/* <IP>_CLK_SRC_SEL offset, the same for clocks that share a source */
	uint16_t src_sel;
	/* <IP>_CLK_GATE offset */
	uint16_t gate;
};

#define AM261X_CLK_REGS(name, src_off, gate_off)                                                   \
	[AM261X_CLK_##name] = {.src_sel = (src_off), .gate = (gate_off)}

static const struct am261x_clk am261x_clks[AM261X_CLK_NUM] = {
	AM261X_CLK_REGS(MCAN0, 0x100, 0x500),         AM261X_CLK_REGS(MCAN1, 0x104, 0x504),
	AM261X_CLK_REGS(RTI0, 0x140, 0x540),          AM261X_CLK_REGS(RTI1, 0x144, 0x544),
	AM261X_CLK_REGS(RTI2, 0x148, 0x548),          AM261X_CLK_REGS(RTI3, 0x14c, 0x54c),
	AM261X_CLK_REGS(MCSPI0, 0x180, 0x580),        AM261X_CLK_REGS(MCSPI1, 0x184, 0x584),
	AM261X_CLK_REGS(MCSPI2, 0x188, 0x588),        AM261X_CLK_REGS(MCSPI3, 0x18c, 0x58c),
	AM261X_CLK_REGS(WDT0, 0x1c0, 0x5c0),          AM261X_CLK_REGS(WDT1, 0x1c4, 0x5c4),
	AM261X_CLK_REGS(OSPI0, 0x1f0, 0x5f0),         AM261X_CLK_REGS(OSPI1, 0x1f4, 0x5f4),
	AM261X_CLK_REGS(GPMC, 0x200, 0x600),          AM261X_CLK_REGS(MMC0, 0x204, 0x604),
	AM261X_CLK_REGS(I2C0, 0x224, 0x624),          AM261X_CLK_REGS(I2C1, 0x224, 0x628),
	AM261X_CLK_REGS(I2C2, 0x224, 0x62c),          AM261X_CLK_REGS(LIN0, 0x264, 0x664),
	AM261X_CLK_REGS(LIN1, 0x268, 0x668),          AM261X_CLK_REGS(LIN2, 0x26c, 0x66c),
	AM261X_CLK_REGS(UART0, 0x264, 0x6a4),         AM261X_CLK_REGS(UART1, 0x268, 0x6a8),
	AM261X_CLK_REGS(UART2, 0x26c, 0x6ac),         AM261X_CLK_REGS(UART3, 0x270, 0x6b0),
	AM261X_CLK_REGS(UART4, 0x274, 0x6b4),         AM261X_CLK_REGS(UART5, 0x278, 0x6b8),
	AM261X_CLK_REGS(CONTROLSS_PLL, 0x1f8, 0x5f8), AM261X_CLK_REGS(CPTS, 0x1fc, 0x5fc),
	AM261X_CLK_REGS(ICSSM0_CORE, 0x2e4, 0x6e4),   AM261X_CLK_REGS(ICSSM1_CORE, 0x2e8, 0x6e8),
	AM261X_CLK_REGS(ICSSM0_UART, 0x1e0, 0x5e0),   AM261X_CLK_REGS(ICSSM1_UART, 0x1e4, 0x5e4),
};

/* Fields of an AM261X_CLK() specifier */
struct am261x_clk_spec {
	const struct am261x_clk *clk;
	uint32_t id;
	/* Source select value */
	uint32_t sel;
	/* Source clock */
	uint32_t src;
	/* Divide value - 1 */
	uint32_t divider;
};

struct am261x_rcm_config {
	const struct device *top;
	const struct device *mss;
	struct am261x_pll_config pll[PLL_NUM];
	/* R5SS_CLK_SRC_SEL value, UINT8_MAX if not programmed by this driver */
	uint8_t r5ss_sel;
	/* SYS_CLK divide value, 0 if not programmed by this driver */
	uint8_t sys_clk_div;
};

struct am261x_rcm_data {
	struct k_spinlock lock;
	/* Clocks turned on through this driver */
	uint64_t on;
};

static uint32_t am261x_read(const struct device *syscon, uint32_t reg)
{
	uint32_t val = 0U;

	(void)syscon_read_reg(syscon, reg, &val);

	return val;
}

static void am261x_write(const struct device *syscon, uint32_t reg, uint32_t val)
{
	(void)syscon_write_reg(syscon, reg, val);
}

static void am261x_update(const struct device *syscon, uint32_t reg, uint32_t mask, uint32_t val)
{
	(void)syscon_update_bits(syscon, reg, mask, val);
}

static int am261x_poll(const struct device *syscon, uint32_t reg, uint32_t mask, uint32_t val)
{
	if (k_is_pre_kernel()) {
		for (uint32_t i = 0U; i < POLL_RETRIES; i++) {
			if ((am261x_read(syscon, reg) & mask) == val) {
				return 0;
			}
		}

		return -ETIMEDOUT;
	}

	if (WAIT_FOR((am261x_read(syscon, reg) & mask) == val, POLL_TIMEOUT_US, NULL)) {
		return 0;
	}

	return -ETIMEDOUT;
}

static uint32_t am261x_pll_reg(enum am261x_pll pll, uint32_t reg)
{
	return am261x_pll_base[pll] + reg;
}

static bool am261x_pll_ext_ref(const struct device *top, enum am261x_pll pll)
{
	uint32_t val = am261x_read(top, TOP_PLL_REF_CLK_SRC_SEL);

	return ((val >> PLL_REF_SHIFT(pll)) & TOP_PLL_REF_MASK) == TOP_PLL_REF_EXT;
}

/* PLL lock frequency CLKINP * M / (N + 1), which feeds the HSDIVIDER */
static uint32_t am261x_pll_rate(const struct device *top, enum am261x_pll pll)
{
	uint64_t ref_hz;
	uint64_t mult;
	uint32_t n;

	if ((am261x_read(top, am261x_pll_reg(pll, PLL_STATUS)) & PLL_STATUS_PHASELOCK) == 0U) {
		return 0U;
	}

	ref_hz = am261x_pll_ext_ref(top, pll) ? EXT_REFCLK_HZ : XTAL_HZ;
	n = FIELD_GET(PLL_M2NDIV_N, am261x_read(top, am261x_pll_reg(pll, PLL_M2NDIV)));
	mult = ((uint64_t)FIELD_GET(PLL_MN2DIV_M, am261x_read(top, am261x_pll_reg(pll, PLL_MN2DIV)))
		<< PLL_FRACM_BITS) |
	       FIELD_GET(PLL_FRACDIV_FRACM, am261x_read(top, am261x_pll_reg(pll, PLL_FRACDIV)));

	return (uint32_t)(((ref_hz * mult) >> PLL_FRACM_BITS) / (n + 1U));
}

/* HSDIVIDER output rate, 0 if the output is gated */
static uint32_t am261x_hsdiv_rate(const struct device *top, enum am261x_pll pll, uint32_t out)
{
	uint32_t val = am261x_read(top, am261x_pll_reg(pll, PLL_HSDIV_CLKOUT(out)));

	if ((val & PLL_HSDIV_GATE_CTRL) == 0U) {
		return 0U;
	}

	return am261x_pll_rate(top, pll) / (FIELD_GET(PLL_HSDIV_DIV, val) + 1U);
}

static uint32_t am261x_r5ss_rate(const struct device *top);

static uint32_t am261x_src_rate(const struct device *top, uint32_t src)
{
	switch (src) {
	case AM261X_SRC_WUCPUCLK:
	case AM261X_SRC_XTALCLK:
		return XTAL_HZ;
	case AM261X_SRC_EXT_REFCLK:
		return EXT_REFCLK_HZ;
	case AM261X_SRC_RCCLK10M:
		return RCCLK10M_HZ;
	case AM261X_SRC_RCCLK32K:
		return RCCLK32K_HZ;
	case AM261X_SRC_SYS_CLK:
		return am261x_r5ss_rate(top) /
		       ((am261x_read(top, TOP_SYS_CLK_DIV_VAL) & RCM_DIV_MASK) + 1U);
	case AM261X_SRC_CORE_CLKOUT0:
	case AM261X_SRC_CORE_CLKOUT1:
	case AM261X_SRC_CORE_CLKOUT2:
	case AM261X_SRC_CORE_CLKOUT3:
		return am261x_hsdiv_rate(top, PLL_CORE, src - AM261X_SRC_CORE_CLKOUT0);
	case AM261X_SRC_PER_CLKOUT0:
	case AM261X_SRC_PER_CLKOUT1:
	case AM261X_SRC_PER_CLKOUT2:
	case AM261X_SRC_PER_CLKOUT3:
		return am261x_hsdiv_rate(top, PLL_PER, src - AM261X_SRC_PER_CLKOUT0);
	case AM261X_SRC_ETH_CLKOUT0:
		return am261x_hsdiv_rate(top, PLL_ETH, 0U);
	case AM261X_SRC_ETH_CLKOUT2:
		return am261x_hsdiv_rate(top, PLL_ETH, 2U);
	default:
		/* CPTS_GENF0 is generated by CPSW */
		return 0U;
	}
}

/* Source clock selected by an R5SS_CLK_SRC_SEL value */
static uint32_t am261x_r5ss_src(uint32_t sel)
{
	switch (sel) {
	case R5SS_SRC_WUCPUCLK:
		return AM261X_SRC_WUCPUCLK;
	case R5SS_SRC_EXT_REFCLK:
		return AM261X_SRC_EXT_REFCLK;
	case R5SS_SRC_CORE:
		return AM261X_SRC_CORE_CLKOUT0;
	case R5SS_SRC_ETH:
		return AM261X_SRC_ETH_CLKOUT0;
	case R5SS_SRC_XTALCLK:
		return AM261X_SRC_XTALCLK;
	default:
		return AM261X_SRC_RCCLK10M;
	}
}

static uint32_t am261x_r5ss_rate(const struct device *top)
{
	uint32_t sel = am261x_read(top, TOP_R5SS_CLK_SRC_SEL) & RCM_SRC_MASK;

	return am261x_src_rate(top, am261x_r5ss_src(sel));
}

/* Switch the R5SS and SYS_CLK source (TRM 6.4.7.1.2.1 steps 4 and 5) */
static int am261x_r5ss_select(const struct device *top, uint32_t sel)
{
	am261x_write(top, TOP_R5SS_CLK_SRC_SEL, RCM_MULTIBIT(sel));

	return am261x_poll(top, TOP_R5SS_CLK_STATUS, RCM_STATUS_CLKINUSE, BIT(sel));
}

static bool am261x_pll_matches(const struct am261x_rcm_config *config, enum am261x_pll pll)
{
	const struct device *top = config->top;
	const struct am261x_pll_config *cfg = &config->pll[pll];
	uint32_t m2n = am261x_read(top, am261x_pll_reg(pll, PLL_M2NDIV));
	uint32_t mult = FIELD_GET(PLL_MN2DIV_M, am261x_read(top, am261x_pll_reg(pll, PLL_MN2DIV)));
	uint32_t frac =
		FIELD_GET(PLL_FRACDIV_FRACM, am261x_read(top, am261x_pll_reg(pll, PLL_FRACDIV)));

	return ((am261x_read(top, am261x_pll_reg(pll, PLL_STATUS)) & PLL_STATUS_PHASELOCK) != 0U) &&
	       (am261x_pll_ext_ref(top, pll) == cfg->ext_ref) &&
	       (FIELD_GET(PLL_M2NDIV_N, m2n) == (cfg->prediv - 1U)) &&
	       (FIELD_GET(PLL_M2NDIV_M2, m2n) == 1U) && (mult == cfg->mult) && (frac == 0U);
}

static bool am261x_hsdiv_matches(const struct am261x_rcm_config *config, enum am261x_pll pll)
{
	const struct device *top = config->top;
	const struct am261x_pll_config *cfg = &config->pll[pll];

	for (uint32_t i = 0U; i < PLL_NUM_HSDIV; i++) {
		uint32_t val;

		if (cfg->hsdiv[i] == 0U) {
			continue;
		}

		val = am261x_read(top, am261x_pll_reg(pll, PLL_HSDIV_CLKOUT(i)));
		if ((FIELD_GET(PLL_HSDIV_DIV, val) != (cfg->hsdiv[i] - 1U)) ||
		    ((val & PLL_HSDIV_GATE_CTRL) == 0U)) {
			return false;
		}
	}

	return true;
}

/* Lock a PLL (TRM 6.4.7.1.1.3 steps 1 to 13 and 6.4.7.1.1.6 step 3) */
static int am261x_pll_lock(const struct am261x_rcm_config *config, enum am261x_pll pll)
{
	const struct device *top = config->top;
	const struct am261x_pll_config *cfg = &config->pll[pll];
	uint32_t ref_hz = cfg->ext_ref ? EXT_REFCLK_HZ : XTAL_HZ;
	uint32_t shift = PLL_REF_SHIFT(pll);
	uint32_t lock_mhz;
	uint32_t val;

	if (!cfg->ext_ref &&
	    ((am261x_read(top, TOP_CLK_LOSS_STATUS) & TOP_CRYSTAL_CLOCK_LOSS) != 0U)) {
		return -EIO;
	}

	lock_mhz = (uint32_t)(((uint64_t)ref_hz * cfg->mult) / cfg->prediv / 1000000U);

	/* Hold the PLL FSM in reset while it is reprogrammed */
	am261x_update(top, am261x_pll_reg(pll, PLL_CLKCTRL), PLL_CLKCTRL_TINTZ, 0U);

	am261x_update(top, TOP_PLL_REF_CLK_SRC_SEL, TOP_PLL_REF_MASK << shift,
		      (cfg->ext_ref ? TOP_PLL_REF_EXT : 0U) << shift);

	am261x_update(top, am261x_pll_reg(pll, PLL_M2NDIV), PLL_M2NDIV_N | PLL_M2NDIV_M2,
		      FIELD_PREP(PLL_M2NDIV_N, cfg->prediv - 1U) | FIELD_PREP(PLL_M2NDIV_M2, 1U));

	am261x_update(top, am261x_pll_reg(pll, PLL_MN2DIV), PLL_MN2DIV_M,
		      FIELD_PREP(PLL_MN2DIV_M, cfg->mult));

	/* Sigma-delta divider CEILING(M / (N + 1) * CLKINP / 250), integer M only */
	am261x_write(top, am261x_pll_reg(pll, PLL_FRACDIV),
		     FIELD_PREP(PLL_FRACDIV_REGSD, DIV_ROUND_UP(lock_mhz, 250U)));

	/*
	 * The HSDIVIDER runs from CLKDCOLDO. The TRM sequence does not enable it, but
	 * it is disabled and powered down out of reset.
	 */
	val = FIELD_PREP(PLL_CLKCTRL_SELFREQDCO,
			 (lock_mhz > 1000U) ? PLL_SELFREQDCO_HS1 : PLL_SELFREQDCO_HS2);
	val |= PLL_CLKCTRL_CLKDCOLDOEN | PLL_CLKCTRL_CLKDCOLDOPWDNZ;
	am261x_update(top, am261x_pll_reg(pll, PLL_CLKCTRL),
		      PLL_CLKCTRL_SELFREQDCO | PLL_CLKCTRL_IDLE | PLL_CLKCTRL_CLKDCOLDOEN |
			      PLL_CLKCTRL_CLKDCOLDOPWDNZ,
		      val);

	am261x_write(top, am261x_pll_reg(pll, PLL_TENABLE), 1U);
	am261x_update(top, am261x_pll_reg(pll, PLL_CLKCTRL), PLL_CLKCTRL_TINTZ, PLL_CLKCTRL_TINTZ);
	am261x_write(top, am261x_pll_reg(pll, PLL_TENABLE), 0U);
	am261x_write(top, am261x_pll_reg(pll, PLL_TENABLEDIV), 1U);
	am261x_write(top, am261x_pll_reg(pll, PLL_TENABLEDIV), 0U);

	return am261x_poll(top, am261x_pll_reg(pll, PLL_STATUS), PLL_STATUS_PHASELOCK,
			   PLL_STATUS_PHASELOCK);
}

/* Program the HSDIVIDER outputs (TRM 6.4.7.1.1.3 steps 14 to 16) */
static void am261x_hsdiv_set(const struct am261x_rcm_config *config, enum am261x_pll pll)
{
	const struct device *top = config->top;
	const struct am261x_pll_config *cfg = &config->pll[pll];

	for (uint32_t i = 0U; i < PLL_NUM_HSDIV; i++) {
		if (cfg->hsdiv[i] != 0U) {
			am261x_update(top, am261x_pll_reg(pll, PLL_HSDIV_CLKOUT(i)), PLL_HSDIV_DIV,
				      FIELD_PREP(PLL_HSDIV_DIV, cfg->hsdiv[i] - 1U));
		}
	}

	am261x_update(top, am261x_pll_reg(pll, PLL_HSDIVIDER), PLL_HSDIVIDER_TENABLEDIV,
		      PLL_HSDIVIDER_TENABLEDIV);
	am261x_update(top, am261x_pll_reg(pll, PLL_HSDIVIDER), PLL_HSDIVIDER_TENABLEDIV, 0U);

	for (uint32_t i = 0U; i < PLL_NUM_HSDIV; i++) {
		if (cfg->hsdiv[i] != 0U) {
			am261x_update(top, am261x_pll_reg(pll, PLL_HSDIV_CLKOUT(i)),
				      PLL_HSDIV_GATE_CTRL, PLL_HSDIV_GATE_CTRL);
		}
	}
}

/* Program the SYS_CLK divider (TRM 6.4.7.1.2.1 steps 1 and 2) */
static int am261x_sys_clk_div_set(const struct device *top, uint32_t divider)
{
	am261x_write(top, TOP_SYS_CLK_DIV_VAL, RCM_MULTIBIT(divider - 1U));

	return am261x_poll(top, TOP_SYS_CLK_STATUS, RCM_STATUS_CURRDIVIDER,
			   FIELD_PREP(RCM_STATUS_CURRDIVIDER, divider - 1U));
}

static int am261x_clocks_init(const struct am261x_rcm_config *config)
{
	const struct device *top = config->top;
	uint32_t r5ss_sel = am261x_read(top, TOP_R5SS_CLK_SRC_SEL) & RCM_SRC_MASK;
	bool on_wucpuclk = false;
	int ret;

	for (enum am261x_pll pll = PLL_CORE; pll < PLL_NUM; pll++) {
		bool relock;

		if (config->pll[pll].mult == 0U) {
			continue;
		}

		relock = !am261x_pll_matches(config, pll);
		if (!relock && am261x_hsdiv_matches(config, pll)) {
			continue;
		}

		/*
		 * Run the R5SS and SYS_CLK from WUCPUCLK while the PLL that feeds them
		 * changes (TRM 6.4.7.1.1.6 step 2). Step 1 does not apply: no peripheral
		 * clock has been turned on through this driver yet.
		 */
		if (!on_wucpuclk && (((pll == PLL_CORE) && (r5ss_sel == R5SS_SRC_CORE)) ||
				     ((pll == PLL_ETH) && (r5ss_sel == R5SS_SRC_ETH)))) {
			ret = am261x_r5ss_select(top, R5SS_SRC_WUCPUCLK);
			if (ret != 0) {
				return ret;
			}
			on_wucpuclk = true;
		}

		if (relock) {
			ret = am261x_pll_lock(config, pll);
			if (ret != 0) {
				LOG_ERR("PLL %d failed to lock (%d)", pll, ret);
				return ret;
			}
		}

		am261x_hsdiv_set(config, pll);
	}

	if (config->sys_clk_div != 0U) {
		ret = am261x_sys_clk_div_set(top, config->sys_clk_div);
		if (ret != 0) {
			return ret;
		}
	}

	if (config->r5ss_sel != UINT8_MAX) {
		return am261x_r5ss_select(top, config->r5ss_sel);
	}

	return on_wucpuclk ? am261x_r5ss_select(top, r5ss_sel) : 0;
}

static int am261x_clk_decode(clock_control_subsys_t sys, struct am261x_clk_spec *spec)
{
	uintptr_t val = (uintptr_t)sys;

	spec->id = val & AM261X_CLK_ID_MASK;
	spec->sel = (val >> AM261X_CLK_SEL_SHIFT) & AM261X_CLK_SEL_MASK;
	spec->src = (val >> AM261X_CLK_SRC_SHIFT) & AM261X_CLK_SRC_MASK;
	spec->divider = (val >> AM261X_CLK_DIV_SHIFT) & AM261X_CLK_DIV_MASK;

	if ((spec->id >= AM261X_CLK_NUM) || (spec->src >= AM261X_SRC_NUM) ||
	    ((val >> AM261X_CLK_DIV_SHIFT) > AM261X_CLK_DIV_MASK)) {
		return -EINVAL;
	}

	spec->clk = &am261x_clks[spec->id];

	return 0;
}

/* Program the divider and the source of an ungated peripheral clock (TRM 6.4.7.2) */
static int am261x_clk_set(const struct device *mss, const struct am261x_clk_spec *spec)
{
	uint32_t src_sel = spec->clk->src_sel;
	int ret;

	am261x_write(mss, src_sel + RCM_DIV_OFFSET, RCM_MULTIBIT(spec->divider));
	ret = am261x_poll(mss, src_sel + RCM_STATUS_OFFSET, RCM_STATUS_CURRDIVIDER,
			  FIELD_PREP(RCM_STATUS_CURRDIVIDER, spec->divider));
	if (ret != 0) {
		return ret;
	}

	am261x_write(mss, src_sel, RCM_MULTIBIT(spec->sel));

	return am261x_poll(mss, src_sel + RCM_STATUS_OFFSET, RCM_STATUS_CLKINUSE, BIT(spec->sel));
}

static int am261x_clk_on(const struct device *dev, clock_control_subsys_t sys)
{
	const struct am261x_rcm_config *config = dev->config;
	struct am261x_rcm_data *data = dev->data;
	struct am261x_clk_spec spec;
	k_spinlock_key_t key;
	bool shared_on = false;
	int ret;

	ret = am261x_clk_decode(sys, &spec);
	if (ret != 0) {
		return ret;
	}

	if (am261x_src_rate(config->top, spec.src) == 0U) {
		return -ENOTSUP;
	}

	key = k_spin_lock(&data->lock);

	for (uint32_t i = 0U; i < AM261X_CLK_NUM; i++) {
		if ((i != spec.id) && (am261x_clks[i].src_sel == spec.clk->src_sel) &&
		    ((data->on & BIT64(i)) != 0U)) {
			shared_on = true;
		}
	}

	if (shared_on) {
		uint32_t src_sel = spec.clk->src_sel;

		if (((am261x_read(config->mss, src_sel) & RCM_SRC_MASK) != spec.sel) ||
		    ((am261x_read(config->mss, src_sel + RCM_DIV_OFFSET) & RCM_DIV_MASK) !=
		     spec.divider)) {
			ret = -EBUSY;
		}
	}

	if (ret == 0) {
		/*
		 * CLK_STATUS reads 0 while the clock is gated, ungate it before the
		 * divider and source switch.
		 */
		am261x_write(config->mss, spec.clk->gate, RCM_UNGATED);
		if (!shared_on) {
			ret = am261x_clk_set(config->mss, &spec);
		}
		if (ret == 0) {
			data->on |= BIT64(spec.id);
		} else {
			am261x_write(config->mss, spec.clk->gate, RCM_GATED);
			data->on &= ~BIT64(spec.id);
		}
	}

	k_spin_unlock(&data->lock, key);

	return ret;
}

static int am261x_clk_off(const struct device *dev, clock_control_subsys_t sys)
{
	const struct am261x_rcm_config *config = dev->config;
	struct am261x_rcm_data *data = dev->data;
	struct am261x_clk_spec spec;
	k_spinlock_key_t key;
	int ret;

	ret = am261x_clk_decode(sys, &spec);
	if (ret != 0) {
		return ret;
	}

	key = k_spin_lock(&data->lock);

	am261x_write(config->mss, spec.clk->gate, RCM_GATED);
	data->on &= ~BIT64(spec.id);

	k_spin_unlock(&data->lock, key);

	return 0;
}

static int am261x_clk_get_rate(const struct device *dev, clock_control_subsys_t sys, uint32_t *rate)
{
	const struct am261x_rcm_config *config = dev->config;
	struct am261x_clk_spec spec;
	uint32_t src_rate;
	int ret;

	ret = am261x_clk_decode(sys, &spec);
	if (ret != 0) {
		return ret;
	}

	/* CPTS_GENF0 is generated by CPSW, its rate is not known */
	if (spec.src == AM261X_SRC_CPTS_GENF0) {
		return -ENOTSUP;
	}

	/* The source select and divider must be programmed as in the specifier */
	if (((am261x_read(config->mss, spec.clk->src_sel) & RCM_SRC_MASK) != spec.sel) ||
	    ((am261x_read(config->mss, spec.clk->src_sel + RCM_DIV_OFFSET) & RCM_DIV_MASK) !=
	     spec.divider)) {
		return -EAGAIN;
	}

	/* The source PLL is not locked or its output is gated */
	src_rate = am261x_src_rate(config->top, spec.src);
	if (src_rate == 0U) {
		return -EAGAIN;
	}

	*rate = src_rate / (spec.divider + 1U);

	return 0;
}

static enum clock_control_status am261x_clk_get_status(const struct device *dev,
						       clock_control_subsys_t sys)
{
	const struct am261x_rcm_config *config = dev->config;
	struct am261x_clk_spec spec;

	if (am261x_clk_decode(sys, &spec) != 0) {
		return CLOCK_CONTROL_STATUS_UNKNOWN;
	}

	if (am261x_read(config->mss, spec.clk->gate) == RCM_GATED) {
		return CLOCK_CONTROL_STATUS_OFF;
	}

	return CLOCK_CONTROL_STATUS_ON;
}

static int am261x_rcm_init(const struct device *dev)
{
	const struct am261x_rcm_config *config = dev->config;

	if (!device_is_ready(config->top)) {
		LOG_ERR_DEVICE_NOT_READY(config->top);
		return -ENODEV;
	}

	if (!device_is_ready(config->mss)) {
		LOG_ERR_DEVICE_NOT_READY(config->mss);
		return -ENODEV;
	}

	return am261x_clocks_init(config);
}

static DEVICE_API(clock_control, am261x_rcm_api) = {
	.on = am261x_clk_on,
	.off = am261x_clk_off,
	.get_rate = am261x_clk_get_rate,
	.get_status = am261x_clk_get_status,
};

#define RCM_TOP_NODE DT_PHANDLE(RCM_NODE, ti_top_rcm)
#define RCM_MSS_NODE DT_PHANDLE(RCM_NODE, ti_mss_rcm)

/* PLL of a ti,am261x-pll node, from its offset in TOP_RCM */
#define PLL_OFFSET(node) (DT_REG_ADDR(node) - DT_REG_ADDR(RCM_TOP_NODE))

#define PLL_ID(node)                                                                               \
	((PLL_OFFSET(node) == PLL_CORE_BASE)  ? PLL_CORE                                           \
	 : (PLL_OFFSET(node) == PLL_PER_BASE) ? PLL_PER                                            \
					      : PLL_ETH)

#define PLL_HSDIV(node, n) DT_PROP_BY_IDX(node, ti_hsdiv, n)

#define PLL_CONFIG(node)                                                                           \
	[PLL_ID(node)] = {                                                                         \
		.mult = DT_PROP(node, ti_mult),                                                    \
		.prediv = DT_PROP(node, ti_prediv),                                                \
		.hsdiv = {PLL_HSDIV(node, 0), PLL_HSDIV(node, 1), PLL_HSDIV(node, 2),              \
			  PLL_HSDIV(node, 3)},                                                     \
		.ext_ref = PLL_REF_IS(node, ext_ref),                                              \
	},

#define PLL_REF_IS(node, name) DT_SAME_NODE(DT_CLOCKS_CTLR(node), RCM_CLK(name))

#define PLL_CHECK(node)                                                                            \
	BUILD_ASSERT((PLL_OFFSET(node) == PLL_CORE_BASE) || (PLL_OFFSET(node) == PLL_PER_BASE) ||  \
			     (PLL_OFFSET(node) == PLL_ETH_BASE),                                   \
		     "PLL reg must be TOP_RCM + offset");                                          \
	BUILD_ASSERT(PLL_REF_IS(node, xtal) || PLL_REF_IS(node, ext_ref),                          \
		     "PLL reference must be the crystal or EXT_REFCLK0");                          \
	BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(DT_CLOCKS_CTLR(node)),                                \
		     "PLL reference clock must be okay");                                          \
	BUILD_ASSERT((PLL_OFFSET(node) != PLL_ETH_BASE) ||                                         \
			     ((PLL_HSDIV(node, 1) == 0) && (PLL_HSDIV(node, 3) == 0)),             \
		     "ETH PLL has no CLKOUT1 or CLKOUT3 output");

DT_FOREACH_STATUS_OKAY(ti_am261x_pll, PLL_CHECK)

/*
 * The R5SS clock is programmed when its node is okay: its source is the CLKOUT0
 * output of the CORE or ETH PLL, or an oscillator. SYS_CLK is divided from it.
 */
#define R5SS_NODE   RCM_CLK(r5ss)
#define R5SS_PARENT DT_CLOCKS_CTLR(R5SS_NODE)

#if DT_NODE_HAS_STATUS_OKAY(R5SS_NODE)
#define R5SS_PARENT_IS_PLL(base)                                                                   \
	COND_CODE_1(DT_NODE_HAS_COMPAT(R5SS_PARENT, ti_am261x_pll),                                \
		    ((PLL_OFFSET(R5SS_PARENT) == (base))), (0))

#define R5SS_SEL                                                                                   \
	(R5SS_PARENT_IS_PLL(PLL_CORE_BASE)                    ? R5SS_SRC_CORE                      \
	 : R5SS_PARENT_IS_PLL(PLL_ETH_BASE)                   ? R5SS_SRC_ETH                       \
	 : DT_SAME_NODE(R5SS_PARENT, RCM_CLK(xtal))           ? R5SS_SRC_XTALCLK                   \
	 : DT_SAME_NODE(R5SS_PARENT, RCM_CLK(ext_ref))        ? R5SS_SRC_EXT_REFCLK                \
	 : DT_SAME_NODE(R5SS_PARENT, RCM_CLK(wucpu))          ? R5SS_SRC_WUCPUCLK                  \
							      : UINT8_MAX)
BUILD_ASSERT(R5SS_SEL != UINT8_MAX, "R5SS source must be pll_core, pll_eth or an oscillator");
BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(R5SS_PARENT), "R5SS source clock must be okay");
BUILD_ASSERT(COND_CODE_1(DT_PHA_HAS_CELL(R5SS_NODE, clocks, output),
			 ((DT_CLOCKS_CELL(R5SS_NODE, output) == 0)), (1)),
					  "R5SS source must be the CLKOUT0 output of the PLL");
#else
#define R5SS_SEL UINT8_MAX
#endif

#define SYS_CLK_NODE RCM_CLK(sys)

#if DT_NODE_HAS_STATUS_OKAY(SYS_CLK_NODE)
#define SYS_CLK_DIV DT_PROP(SYS_CLK_NODE, clock_div)
#else
#define SYS_CLK_DIV 0
#endif

static const struct am261x_rcm_config rcm_config = {
	.top = DEVICE_DT_GET(RCM_TOP_NODE),
	.mss = DEVICE_DT_GET(RCM_MSS_NODE),
	.pll = {DT_FOREACH_STATUS_OKAY(ti_am261x_pll, PLL_CONFIG)},
	.r5ss_sel = R5SS_SEL,
	.sys_clk_div = SYS_CLK_DIV,
};

static struct am261x_rcm_data rcm_data;

DEVICE_DT_INST_DEFINE(0, am261x_rcm_init, NULL, &rcm_data, &rcm_config, PRE_KERNEL_1,
		      CONFIG_CLOCK_CONTROL_INIT_PRIORITY, &am261x_rcm_api);
