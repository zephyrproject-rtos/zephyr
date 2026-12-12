/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/clock_control.h>
#include <zephyr/dt-bindings/clock/bcm2835-cprman.h>
#include <zephyr/kernel.h>

/* A clock identifier is the offset of its control register; the divider follows it */
#define CM_DIV           0x4U
#define CM_PASSWORD      0x5a000000U
#define CM_CTL_SRC_MASK  GENMASK(3, 0)
#define CM_CTL_ENAB      BIT(4)
#define CM_CTL_BUSY      BIT(7)
#define CM_CTL_MASH_MASK GENMASK(10, 9)
#define CM_CTL_MASH_1    BIT(9)
#define CM_DIV_MASK      GENMASK(23, 0)
#define CM_DIV_FRAC_MASK GENMASK(11, 0)
#define CM_DIV_FRAC_BITS 12U

/* Sources 4 to 6 are a channel of PLLA, PLLC and PLLD */
#define CM_SRC_OSC  1U
#define CM_SRC_PLLA 4U
#define CM_SRC_PLLD 6U

#define CM_BUSY_TIMEOUT_US 1000U

/* The registers of PLLA, PLLC and PLLD are 0x20 apart */
#define A2W_PLL_ANA1(pll) (0x1014U + (0x20U * (pll)))
#define A2W_PLL_CTRL(pll) (0x1100U + (0x20U * (pll)))
#define A2W_PLL_FRAC(pll) (0x1200U + (0x20U * (pll)))

#define A2W_PLL_ANA1_PREDIV    BIT(14)
#define A2W_PLL_CTRL_NDIV_MASK GENMASK(9, 0)
#define A2W_PLL_CTRL_PDIV_MASK GENMASK(14, 12)
#define A2W_PLL_FRAC_MASK      GENMASK(19, 0)
#define A2W_PLL_FRAC_BITS      20U

/* Channel dividers of the PLLs */
#define A2W_PLLA_CORE         0x1400U
#define A2W_PLLC_CORE0        0x1620U
#define A2W_PLLD_CORE         0x1440U
#define A2W_PLLA_PER          0x1500U
#define A2W_PLLC_PER          0x1520U
#define A2W_PLLD_PER          0x1540U
#define A2W_PLL_CHAN_DIV_MASK GENMASK(7, 0)
#define A2W_PLL_CHAN_DIV_MAX  256U

struct bcm2835_cprman_config {
	DEVICE_MMIO_ROM;
	uint32_t osc_rate;
	bool pll_prediv;
};

struct bcm2835_cprman_data {
	DEVICE_MMIO_RAM;
	struct k_spinlock lock;
};

static bool bcm2835_cprman_has_mash(uint32_t clk)
{
	return ((clk >= BCM2835_CLOCK_GP0) && (clk <= BCM2835_CLOCK_GP2)) ||
	       (clk == BCM2835_CLOCK_PCM) || (clk == BCM2835_CLOCK_PWM);
}

static int bcm2835_cprman_source_rate(const struct device *dev, uint32_t clk, uint32_t src,
				      uint64_t *rate)
{
	static const uint16_t core_chan[] = {A2W_PLLA_CORE, A2W_PLLC_CORE0, A2W_PLLD_CORE};
	static const uint16_t per_chan[] = {A2W_PLLA_PER, A2W_PLLC_PER, A2W_PLLD_PER};
	const struct bcm2835_cprman_config *config = dev->config;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t pll;
	uint32_t ctrl;
	uint32_t ana1;
	uint32_t ndiv;
	uint32_t pdiv;
	uint32_t frac;
	uint32_t chan_div;
	uint64_t pll_rate;

	if (src == CM_SRC_OSC) {
		*rate = config->osc_rate;
		return 0;
	}

	if ((src < CM_SRC_PLLA) || (src > CM_SRC_PLLD)) {
		return -ENOTSUP;
	}

	pll = src - CM_SRC_PLLA;

	ctrl = sys_read32(base + A2W_PLL_CTRL(pll));
	ana1 = sys_read32(base + A2W_PLL_ANA1(pll));
	ndiv = FIELD_GET(A2W_PLL_CTRL_NDIV_MASK, ctrl);
	pdiv = FIELD_GET(A2W_PLL_CTRL_PDIV_MASK, ctrl);
	frac = sys_read32(base + A2W_PLL_FRAC(pll)) & A2W_PLL_FRAC_MASK;

	/* The VPU clock runs from the core channel, the others from the peripheral channel */
	if (clk == BCM2835_CLOCK_VPU) {
		chan_div = sys_read32(base + core_chan[pll]) & A2W_PLL_CHAN_DIV_MASK;
	} else {
		chan_div = sys_read32(base + per_chan[pll]) & A2W_PLL_CHAN_DIV_MASK;
	}

	if (pdiv == 0U) {
		return -EIO;
	}

	if (chan_div == 0U) {
		chan_div = A2W_PLL_CHAN_DIV_MAX;
	}

	/* The PLL multiplies the oscillator by ndiv plus a 20-bit fraction */
	pll_rate = (uint64_t)config->osc_rate * ndiv;
	pll_rate += ((uint64_t)config->osc_rate * frac) >> A2W_PLL_FRAC_BITS;

	if (config->pll_prediv && ((ana1 & A2W_PLL_ANA1_PREDIV) != 0U)) {
		pll_rate *= 2U;
	}

	*rate = pll_rate / pdiv / chan_div;

	return 0;
}

static int bcm2835_cprman_on(const struct device *dev, clock_control_subsys_t sys)
{
	struct bcm2835_cprman_data *data = dev->data;
	mm_reg_t reg = DEVICE_MMIO_GET(dev) + (uint32_t)(uintptr_t)sys;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	sys_write32(CM_PASSWORD | sys_read32(reg) | CM_CTL_ENAB, reg);

	k_spin_unlock(&data->lock, key);

	return 0;
}

static int bcm2835_cprman_off(const struct device *dev, clock_control_subsys_t sys)
{
	struct bcm2835_cprman_data *data = dev->data;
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

static int bcm2835_cprman_get_rate(const struct device *dev, clock_control_subsys_t sys,
				   uint32_t *rate)
{
	uint32_t clk = (uint32_t)(uintptr_t)sys;
	mm_reg_t reg = DEVICE_MMIO_GET(dev) + clk;
	uint32_t ctl = sys_read32(reg);
	uint32_t divider = sys_read32(reg + CM_DIV) & CM_DIV_MASK;
	uint64_t src_rate;
	int ret;

	ret = bcm2835_cprman_source_rate(dev, clk, FIELD_GET(CM_CTL_SRC_MASK, ctl), &src_rate);
	if (ret != 0) {
		return ret;
	}

	/* Without noise shaping the generator divides by the integer part only */
	if (bcm2835_cprman_has_mash(clk) && ((ctl & CM_CTL_MASH_MASK) == 0U)) {
		divider &= ~CM_DIV_FRAC_MASK;
	}

	if (divider == 0U) {
		return -EIO;
	}

	*rate = (uint32_t)((src_rate << CM_DIV_FRAC_BITS) / divider);

	return 0;
}

static int bcm2835_cprman_set_rate(const struct device *dev, clock_control_subsys_t sys,
				   clock_control_subsys_rate_t sys_rate)
{
	struct bcm2835_cprman_data *data = dev->data;
	uint32_t clk = (uint32_t)(uintptr_t)sys;
	uint32_t rate = (uint32_t)(uintptr_t)sys_rate;
	mm_reg_t reg = DEVICE_MMIO_GET(dev) + clk;
	uint32_t src = FIELD_GET(CM_CTL_SRC_MASK, sys_read32(reg));
	uint64_t src_rate;
	uint64_t divider;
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

	ret = bcm2835_cprman_source_rate(dev, clk, src, &src_rate);
	if (ret != 0) {
		return ret;
	}

	divider = (src_rate << CM_DIV_FRAC_BITS) / rate;
	if ((divider < BIT(CM_DIV_FRAC_BITS)) || (divider > CM_DIV_MASK)) {
		return -EINVAL;
	}

	/* Noise shaping gives the fractional part of the divider */
	if (bcm2835_cprman_has_mash(clk) && ((divider & CM_DIV_FRAC_MASK) != 0U)) {
		src |= CM_CTL_MASH_1;
	}

	/* The divider changes while the generator is stopped */
	key = k_spin_lock(&data->lock);
	ctl = sys_read32(reg);
	sys_write32(CM_PASSWORD | (ctl & ~CM_CTL_ENAB), reg);
	k_spin_unlock(&data->lock, key);

	if (!WAIT_FOR((sys_read32(reg) & CM_CTL_BUSY) == 0U, CM_BUSY_TIMEOUT_US, k_busy_wait(1U))) {
		return -ETIMEDOUT;
	}

	key = k_spin_lock(&data->lock);

	/* Turned on by another caller in the meantime */
	if ((sys_read32(reg) & CM_CTL_BUSY) != 0U) {
		k_spin_unlock(&data->lock, key);
		return -EBUSY;
	}

	sys_write32(CM_PASSWORD | src, reg);
	sys_write32(CM_PASSWORD | (uint32_t)divider, reg + CM_DIV);

	if ((ctl & CM_CTL_ENAB) != 0U) {
		sys_write32(CM_PASSWORD | src | CM_CTL_ENAB, reg);
	}

	k_spin_unlock(&data->lock, key);

	return 0;
}

static int bcm2835_cprman_init(const struct device *dev)
{
	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	return 0;
}

static DEVICE_API(clock_control, bcm2835_cprman_api) = {
	.on = bcm2835_cprman_on,
	.off = bcm2835_cprman_off,
	.get_rate = bcm2835_cprman_get_rate,
	.set_rate = bcm2835_cprman_set_rate,
};

#define BCM2835_CPRMAN_INIT(node_id, prediv)                                                       \
	static const struct bcm2835_cprman_config bcm2835_cprman_config_##node_id = {              \
		DEVICE_MMIO_ROM_INIT(node_id),                                                     \
		.osc_rate = DT_PROP(DT_CLOCKS_CTLR(node_id), clock_frequency),                     \
		.pll_prediv = prediv,                                                              \
	};                                                                                         \
                                                                                                   \
	static struct bcm2835_cprman_data bcm2835_cprman_data_##node_id;                           \
                                                                                                   \
	DEVICE_DT_DEFINE(node_id, bcm2835_cprman_init, NULL, &bcm2835_cprman_data_##node_id,       \
			 &bcm2835_cprman_config_##node_id, PRE_KERNEL_1,                           \
			 CONFIG_CLOCK_CONTROL_INIT_PRIORITY, &bcm2835_cprman_api);

DT_FOREACH_STATUS_OKAY_VARGS(brcm_bcm2835_cprman, BCM2835_CPRMAN_INIT, true)
DT_FOREACH_STATUS_OKAY_VARGS(brcm_bcm2711_cprman, BCM2835_CPRMAN_INIT, false)
