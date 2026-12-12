/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Jonathan Elliot Peace <jep@alphabetiq.com>
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/clock_control.h>
#include <zephyr/dt-bindings/clock/bcm283x-clock.h>
#include <zephyr/kernel.h>

/* A clock identifier is the offset of its control register; the divider follows it */
#define CM_DIV           0x4U
#define CM_PASSWORD      0x5a000000U
#define CM_CTL_SRC_MASK  GENMASK(3, 0)
#define CM_CTL_ENAB      BIT(4)
#define CM_CTL_BUSY      BIT(7)
#define CM_CTL_FRAC      BIT(9)
#define CM_CTL_MASH_MASK GENMASK(10, 9)
#define CM_DIV_FRAC_MASK GENMASK(11, 0)
#define CM_DIV_FRAC_BITS 12U

/* Sources 4 to 7 are a channel of a PLL; the VPU clock has two more channels of PLLC */
#define CM_SRC_OSC            1U
#define CM_SRC_PLLA           4U
#define CM_SRC_PLLC           5U
#define CM_SRC_PLLD           6U
#define CM_SRC_PLLH_AUX       7U
#define CM_SRC_VPU_PLLC_CORE1 8U
#define CM_SRC_VPU_PLLC_CORE2 9U

#define CM_BUSY_TIMEOUT_US 1000U

/* The registers of PLLA, PLLC, PLLD and PLLH are 0x20 apart, in this order */
#define PLLA 0U
#define PLLC 1U
#define PLLD 2U
#define PLLH 3U

#define A2W_PLL_ANA1(pll) (0x1014U + (0x20U * (pll)))
#define A2W_PLL_CTRL(pll) (0x1100U + (0x20U * (pll)))
#define A2W_PLL_FRAC(pll) (0x1200U + (0x20U * (pll)))

#define A2W_PLL_ANA1_PREDIV    BIT(14)
#define A2W_PLLH_ANA1_PREDIV   BIT(11)
#define A2W_PLL_CTRL_NDIV_MASK GENMASK(9, 0)
#define A2W_PLL_CTRL_PDIV_MASK GENMASK(14, 12)
#define A2W_PLL_FRAC_MASK      GENMASK(19, 0)
#define A2W_PLL_FRAC_BITS      20U

/* Channel dividers of the PLLs */
#define A2W_PLLA_CORE         0x1400U
#define A2W_PLLC_CORE0        0x1620U
#define A2W_PLLC_CORE1        0x1420U
#define A2W_PLLC_CORE2        0x1320U
#define A2W_PLLD_CORE         0x1440U
#define A2W_PLLA_PER          0x1500U
#define A2W_PLLC_PER          0x1520U
#define A2W_PLLD_PER          0x1540U
#define A2W_PLLH_AUX          0x1360U
#define A2W_PLL_CHAN_DIV_MASK GENMASK(7, 0)
#define A2W_PLL_CHAN_DIV_MAX  256U

struct bcm283x_clock_config {
	DEVICE_MMIO_ROM;
	uint32_t osc_rate;
	/* The BCM2711 has neither the predivider of the PLLs nor PLLH */
	bool pll_prediv;
	bool pllh;
};

struct bcm283x_clock_data {
	DEVICE_MMIO_RAM;
	struct k_spinlock lock;
};

/* GP2 has no noise shaping, unlike GP0 and GP1 */
static bool bcm283x_clock_has_mash(uint32_t clk)
{
	return (clk == BCM283X_CLOCK_GP0) || (clk == BCM283X_CLOCK_GP1) ||
	       (clk == BCM283X_CLOCK_PCM) || (clk == BCM283X_CLOCK_PWM);
}

/* The bits of the 12.12 divider that a generator has, which is its highest divider */
static uint32_t bcm283x_clock_div_mask(uint32_t clk)
{
	uint32_t int_bits = 12U;
	uint32_t frac_bits = 12U;

	switch (clk) {
	case BCM283X_CLOCK_VPU:
		frac_bits = 8U;
		break;
	case BCM283X_CLOCK_UART:
		int_bits = 10U;
		break;
	case BCM283X_CLOCK_SMI:
	case BCM283X_CLOCK_EMMC:
	case BCM2711_CLOCK_EMMC2:
		int_bits = 4U;
		frac_bits = 8U;
		break;
	default:
		break;
	}

	return GENMASK(CM_DIV_FRAC_BITS + int_bits - 1U, CM_DIV_FRAC_BITS - frac_bits);
}

/*
 * The divider a generator divides by: without CM_CTL_FRAC or noise shaping, the integer part.
 * The BCM2711 reads CM_CTL_FRAC as set on the generators that have no noise shaping.
 */
static uint32_t bcm283x_clock_divider(uint32_t clk, uint32_t ctl, uint32_t divider)
{
	uint32_t frac_en = bcm283x_clock_has_mash(clk) ? CM_CTL_MASH_MASK : CM_CTL_FRAC;

	divider &= bcm283x_clock_div_mask(clk);

	if ((ctl & frac_en) == 0U) {
		divider &= ~CM_DIV_FRAC_MASK;
	}

	return divider;
}

/* The PLL behind a source of a clock, and the register of the channel divider that follows it */
static int bcm283x_clock_source_channel(uint32_t clk, uint32_t src, uint32_t *pll, uint32_t *chan)
{
	bool vpu = clk == BCM283X_CLOCK_VPU;

	switch (src) {
	case CM_SRC_PLLA:
		*pll = PLLA;
		*chan = vpu ? A2W_PLLA_CORE : A2W_PLLA_PER;
		return 0;
	case CM_SRC_PLLC:
		*pll = PLLC;
		*chan = vpu ? A2W_PLLC_CORE0 : A2W_PLLC_PER;
		return 0;
	case CM_SRC_PLLD:
		*pll = PLLD;
		*chan = vpu ? A2W_PLLD_CORE : A2W_PLLD_PER;
		return 0;
	case CM_SRC_PLLH_AUX:
		*pll = PLLH;
		*chan = A2W_PLLH_AUX;
		return 0;
	case CM_SRC_VPU_PLLC_CORE1:
		*pll = PLLC;
		*chan = A2W_PLLC_CORE1;
		return vpu ? 0 : -ENOTSUP;
	case CM_SRC_VPU_PLLC_CORE2:
		*pll = PLLC;
		*chan = A2W_PLLC_CORE2;
		return vpu ? 0 : -ENOTSUP;
	default:
		return -ENOTSUP;
	}
}

static int bcm283x_clock_pll_rate(const struct device *dev, uint32_t pll, uint64_t *rate)
{
	const struct bcm283x_clock_config *config = dev->config;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t ctrl = sys_read32(base + A2W_PLL_CTRL(pll));
	uint32_t ana1 = sys_read32(base + A2W_PLL_ANA1(pll));
	uint32_t frac = sys_read32(base + A2W_PLL_FRAC(pll)) & A2W_PLL_FRAC_MASK;
	uint32_t ndiv = FIELD_GET(A2W_PLL_CTRL_NDIV_MASK, ctrl);
	uint32_t pdiv = FIELD_GET(A2W_PLL_CTRL_PDIV_MASK, ctrl);
	uint32_t prediv = (pll == PLLH) ? A2W_PLLH_ANA1_PREDIV : A2W_PLL_ANA1_PREDIV;
	uint64_t pll_rate;

	if ((pll == PLLH) && !config->pllh) {
		return -ENOTSUP;
	}

	if (pdiv == 0U) {
		return -EIO;
	}

	/* The PLL multiplies the oscillator by ndiv plus a 20-bit fraction */
	pll_rate = (uint64_t)config->osc_rate * ndiv;
	pll_rate += ((uint64_t)config->osc_rate * frac) >> A2W_PLL_FRAC_BITS;

	if (config->pll_prediv && ((ana1 & prediv) != 0U)) {
		pll_rate *= 2U;
	}

	*rate = pll_rate / pdiv;

	return 0;
}

static int bcm283x_clock_source_rate(const struct device *dev, uint32_t clk, uint32_t src,
				     uint64_t *rate)
{
	const struct bcm283x_clock_config *config = dev->config;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t pll;
	uint32_t chan;
	uint32_t chan_div;
	uint64_t pll_rate;
	int ret;

	if (src == CM_SRC_OSC) {
		*rate = config->osc_rate;
		return 0;
	}

	ret = bcm283x_clock_source_channel(clk, src, &pll, &chan);
	if (ret != 0) {
		return ret;
	}

	ret = bcm283x_clock_pll_rate(dev, pll, &pll_rate);
	if (ret != 0) {
		return ret;
	}

	chan_div = sys_read32(base + chan) & A2W_PLL_CHAN_DIV_MASK;
	if (chan_div == 0U) {
		chan_div = A2W_PLL_CHAN_DIV_MAX;
	}

	*rate = pll_rate / chan_div;

	return 0;
}

static int bcm283x_clock_on(const struct device *dev, clock_control_subsys_t sys)
{
	struct bcm283x_clock_data *data = dev->data;
	mm_reg_t reg = DEVICE_MMIO_GET(dev) + (uint32_t)(uintptr_t)sys;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	sys_write32(CM_PASSWORD | sys_read32(reg) | CM_CTL_ENAB, reg);

	k_spin_unlock(&data->lock, key);

	return 0;
}

static int bcm283x_clock_off(const struct device *dev, clock_control_subsys_t sys)
{
	struct bcm283x_clock_data *data = dev->data;
	mm_reg_t reg = DEVICE_MMIO_GET(dev) + (uint32_t)(uintptr_t)sys;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	sys_write32(CM_PASSWORD | (sys_read32(reg) & ~CM_CTL_ENAB), reg);

	k_spin_unlock(&data->lock, key);

	/* The generator stops at the end of its cycle */
	if (!WAIT_FOR((sys_read32(reg) & CM_CTL_BUSY) == 0U, CM_BUSY_TIMEOUT_US, k_busy_wait(1U))) {
		return -ETIMEDOUT;
	}

	return 0;
}

static int bcm283x_clock_get_rate(const struct device *dev, clock_control_subsys_t sys,
				  uint32_t *rate)
{
	struct bcm283x_clock_data *data = dev->data;
	uint32_t clk = (uint32_t)(uintptr_t)sys;
	mm_reg_t reg = DEVICE_MMIO_GET(dev) + clk;
	uint32_t ctl;
	uint32_t divider;
	uint64_t src_rate;
	k_spinlock_key_t key;
	int ret;

	/* set_rate changes both registers under the lock */
	key = k_spin_lock(&data->lock);
	ctl = sys_read32(reg);
	divider = sys_read32(reg + CM_DIV);
	k_spin_unlock(&data->lock, key);

	ret = bcm283x_clock_source_rate(dev, clk, FIELD_GET(CM_CTL_SRC_MASK, ctl), &src_rate);
	if (ret != 0) {
		return ret;
	}

	divider = bcm283x_clock_divider(clk, ctl, divider);
	if (divider == 0U) {
		return -EIO;
	}

	*rate = (uint32_t)((src_rate << CM_DIV_FRAC_BITS) / divider);

	return 0;
}

static int bcm283x_clock_set_rate(const struct device *dev, clock_control_subsys_t sys,
				  clock_control_subsys_rate_t sys_rate)
{
	struct bcm283x_clock_data *data = dev->data;
	uint32_t clk = (uint32_t)(uintptr_t)sys;
	uint32_t rate = (uint32_t)(uintptr_t)sys_rate;
	mm_reg_t reg = DEVICE_MMIO_GET(dev) + clk;
	uint32_t src = FIELD_GET(CM_CTL_SRC_MASK, sys_read32(reg));
	uint64_t src_rate;
	uint64_t divider;
	uint32_t div_mask = bcm283x_clock_div_mask(clk);
	uint32_t ctl;
	k_spinlock_key_t key;
	int ret;

	if (rate == 0U) {
		return -EINVAL;
	}

	/* A clock keeps its source; one without a source runs from the oscillator */
	if (src == 0U) {
		src = CM_SRC_OSC;
	}

	ret = bcm283x_clock_source_rate(dev, clk, src, &src_rate);
	if (ret != 0) {
		return ret;
	}

	divider = (src_rate << CM_DIV_FRAC_BITS) / rate;
	if ((divider < BIT(CM_DIV_FRAC_BITS)) || (divider > (div_mask | CM_DIV_FRAC_MASK))) {
		return -EINVAL;
	}

	/* Drop the fractional bits that the generator does not implement */
	divider &= div_mask;

	/*
	 * The fractional part of the divider needs CM_CTL_FRAC, which is one stage of noise
	 * shaping on a generator that has it. Noise shaping does not divide by less than 2.
	 */
	if ((divider & CM_DIV_FRAC_MASK) != 0U) {
		if (bcm283x_clock_has_mash(clk) && (divider < BIT(CM_DIV_FRAC_BITS + 1U))) {
			return -EINVAL;
		}

		src |= CM_CTL_FRAC;
	}

	key = k_spin_lock(&data->lock);

	/* The divider changes while the generator is stopped, which takes one of its cycles */
	ctl = sys_read32(reg);
	sys_write32(CM_PASSWORD | (ctl & ~CM_CTL_ENAB), reg);

	if (!WAIT_FOR((sys_read32(reg) & CM_CTL_BUSY) == 0U, CM_BUSY_TIMEOUT_US, k_busy_wait(1U))) {
		/* Nothing has changed: leave the generator as it was */
		sys_write32(CM_PASSWORD | ctl, reg);
		k_spin_unlock(&data->lock, key);
		return -ETIMEDOUT;
	}

	sys_write32(CM_PASSWORD | src, reg);
	sys_write32(CM_PASSWORD | (uint32_t)divider, reg + CM_DIV);

	if ((ctl & CM_CTL_ENAB) != 0U) {
		sys_write32(CM_PASSWORD | src | CM_CTL_ENAB, reg);
	}

	k_spin_unlock(&data->lock, key);

	return 0;
}

static int bcm283x_clock_init(const struct device *dev)
{
	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	return 0;
}

static DEVICE_API(clock_control, bcm283x_clock_api) = {
	.on = bcm283x_clock_on,
	.off = bcm283x_clock_off,
	.get_rate = bcm283x_clock_get_rate,
	.set_rate = bcm283x_clock_set_rate,
};

#define BCM283X_CLOCK_INIT(node_id, bcm2835)                                                       \
	static const struct bcm283x_clock_config bcm283x_clock_config_##node_id = {                \
		DEVICE_MMIO_ROM_INIT(node_id),                                                     \
		.osc_rate = DT_PROP(DT_CLOCKS_CTLR(node_id), clock_frequency),                     \
		.pll_prediv = bcm2835,                                                             \
		.pllh = bcm2835,                                                                   \
	};                                                                                         \
                                                                                                   \
	static struct bcm283x_clock_data bcm283x_clock_data_##node_id;                             \
                                                                                                   \
	DEVICE_DT_DEFINE(node_id, bcm283x_clock_init, NULL, &bcm283x_clock_data_##node_id,         \
			 &bcm283x_clock_config_##node_id, PRE_KERNEL_1,                            \
			 CONFIG_CLOCK_CONTROL_INIT_PRIORITY, &bcm283x_clock_api);

DT_FOREACH_STATUS_OKAY_VARGS(brcm_bcm283x_clock, BCM283X_CLOCK_INIT, true)
DT_FOREACH_STATUS_OKAY_VARGS(brcm_bcm2711_clock, BCM283X_CLOCK_INIT, false)
