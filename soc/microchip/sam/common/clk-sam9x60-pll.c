/*
 * Copyright (C) 2025 Microchip Technology Inc. and its subsidiaries
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 */

#include <pmc.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(clk_pll, CONFIG_CLOCK_CONTROL_LOG_LEVEL);

#define	PMC_PLL_CTRL0_DIV_MSK	GENMASK(7, 0)
#define	PMC_PLL_CTRL1_MUL_MSK	GENMASK(31, 24)
#define	PMC_PLL_CTRL1_FRACR_MSK	GENMASK(21, 0)

# define do_div(n, base) ({				\
	uint32_t __base = (base);			\
	uint32_t __rem;					\
	__rem = ((uint64_t)(n)) % __base;		\
	(n) = ((uint64_t)(n)) / __base;			\
	__rem;						\
})

#define DIV_ROUND_CLOSEST_ULL(x, divisor)(		\
{							\
	__typeof__(divisor) __d = divisor;		\
	unsigned long long _tmp = (x) + (__d) / 2;	\
	do_div(_tmp, __d);				\
	_tmp;						\
}							\
)

/* Calculate "x * n / d" without unnecessary overflow or loss of precision. */
#define mult_frac(x, n, d)				\
({							\
	__typeof__(x) x_ = (x);				\
	__typeof__(n) n_ = (n);				\
	__typeof__(d) d_ = (d);				\
							\
	__typeof__(x_) q = x_ / d_;			\
	__typeof__(x_) r = x_ % d_;			\
	q * n_ + r * n_ / d_;				\
})

#define PLL_MAX_ID		SOC_NUM_CLOCK_PLL_FRAC

/*
 * Lock time limit. The longest PLL start-up time in the SAMA7D6, SAMA7G5 and
 * SAM9X7 data sheets is 150 us (SAMA7D6 USB PLL, SAM9X7 UPLL); allow well
 * above it before reporting a failure.
 */
#define PLL_LOCK_TIMEOUT_US 1000U

struct sam9x60_pll_core {
	pmc_registers_t *pmc;
	struct k_spinlock *lock;
	const struct clk_pll_characteristics *characteristics;
	const struct clk_pll_layout *layout;
	struct device clk;
	const struct device *parent;
	uint8_t id;
};

struct sam9x60_frac {
	struct sam9x60_pll_core core;
	uint32_t frac;
	uint16_t mul;
};

struct sam9x60_div {
	struct sam9x60_pll_core core;
	uint8_t div;
};

#define to_sam9x60_pll_core(ptr)	CONTAINER_OF(ptr, struct sam9x60_pll_core, clk)
#define to_sam9x60_frac(ptr)		CONTAINER_OF(ptr, struct sam9x60_frac, core)
#define to_sam9x60_div(ptr)		CONTAINER_OF(ptr, struct sam9x60_div, core)

static struct sam9x60_frac clocks_frac[SOC_NUM_CLOCK_PLL_FRAC];
static uint32_t clocks_frac_idx;

static struct sam9x60_div clocks_div[SOC_NUM_CLOCK_PLL_DIV];
static uint32_t clocks_div_idx;

static inline bool sam9x60_pll_ready(pmc_registers_t *pmc, int id)
{
	unsigned int status;

	status = pmc->PMC_PLL_ISR0;

	return !!(status & BIT(id));
}

static int sam9x60_frac_pll_set(struct sam9x60_pll_core *core)
{
	struct sam9x60_frac *frac = to_sam9x60_frac(core);

	pmc_registers_t *pmc = core->pmc;
	uint32_t val, cfrac, cmul;
	k_spinlock_key_t key;
	int ret = 0;

	key = k_spin_lock(core->lock);

	reg_update_bits(pmc->PMC_PLL_UPDT, PMC_PLL_UPDT_ID_Msk, core->id);
	val = pmc->PMC_PLL_CTRL1;
	cmul = (val & core->layout->mul_mask) >> core->layout->mul_shift;
	cfrac = (val & core->layout->frac_mask) >> core->layout->frac_shift;

	if (sam9x60_pll_ready(pmc, core->id) &&
	    (cmul == frac->mul && cfrac == frac->frac)) {
		goto unlock;
	}

	/* The data sheet's recommended PMC_PLL_ACR value for this PLL */
	if (core->characteristics->acr != 0U) {
		val = core->characteristics->acr;
	} else if (core->characteristics->upll != 0U) {
		val = AT91_PMC_PLL_ACR_DEFAULT_UPLL;
	} else {
		val = AT91_PMC_PLL_ACR_DEFAULT_PLLA;
	}
	pmc->PMC_PLL_ACR = val;

	pmc->PMC_PLL_CTRL1 = (frac->mul << core->layout->mul_shift) |
			     (frac->frac << core->layout->frac_shift);

#ifdef PMC_PLL_ACR_UTMIBG_Msk
	if (core->characteristics->upll) {
		/* Enable the UTMI internal bandgap */
		val |= PMC_PLL_ACR_UTMIBG_Msk;
		pmc->PMC_PLL_ACR = val;

		k_busy_wait(10);

		/* Enable the UTMI internal regulator */
		val |= PMC_PLL_ACR_UTMIVR_Msk;
		pmc->PMC_PLL_ACR = val;

		k_busy_wait(10);
	}
#endif

	reg_update_bits(pmc->PMC_PLL_UPDT,
			PMC_PLL_UPDT_UPDATE_Msk | PMC_PLL_UPDT_ID_Msk,
			PMC_PLL_UPDT_UPDATE_Msk | core->id);

	pmc->PMC_PLL_CTRL0 |= PMC_PLL_CTRL0_ENLOCK_Msk | PMC_PLL_CTRL0_ENPLL_Msk;

	reg_update_bits(pmc->PMC_PLL_UPDT,
			PMC_PLL_UPDT_UPDATE_Msk | PMC_PLL_UPDT_ID_Msk,
			PMC_PLL_UPDT_UPDATE_Msk | core->id);

	if (!WAIT_FOR(sam9x60_pll_ready(pmc, core->id), PLL_LOCK_TIMEOUT_US, k_busy_wait(1))) {
		ret = -ETIMEDOUT;
	}

unlock:
	k_spin_unlock(core->lock, key);

	if (ret != 0) {
		LOG_ERR("PLL %u did not lock after its setup", core->id);
	}

	return ret;
}

static int sam9x60_clk_frac_pll_on(const struct device *dev, clock_control_subsys_t sys)
{
	ARG_UNUSED(sys);

	struct sam9x60_pll_core *core = to_sam9x60_pll_core(dev);

	return sam9x60_frac_pll_set(core);
}

static int sam9x60_clk_frac_pll_off(const struct device *dev, clock_control_subsys_t sys)
{
	ARG_UNUSED(sys);

	struct sam9x60_pll_core *core = to_sam9x60_pll_core(dev);
	pmc_registers_t *pmc = core->pmc;
	k_spinlock_key_t key;

	key = k_spin_lock(core->lock);

	reg_update_bits(pmc->PMC_PLL_UPDT, PMC_PLL_UPDT_ID_Msk, core->id);

	reg_update_bits(pmc->PMC_PLL_CTRL0, PMC_PLL_CTRL0_ENPLL_Msk, 0);

#ifdef PMC_PLL_ACR_UTMIBG_Msk
	if (core->characteristics->upll) {
		reg_update_bits(pmc->PMC_PLL_ACR,
				PMC_PLL_ACR_UTMIBG_Msk | PMC_PLL_ACR_UTMIVR_Msk, 0);
	}
#endif

	reg_update_bits(pmc->PMC_PLL_UPDT,
			PMC_PLL_UPDT_UPDATE_Msk | PMC_PLL_UPDT_ID_Msk,
			PMC_PLL_UPDT_UPDATE_Msk | core->id);

	k_spin_unlock(core->lock, key);

	return 0;
}

static enum clock_control_status sam9x60_clk_frac_pll_get_status(const struct device *dev,
								 clock_control_subsys_t sys)
{
	ARG_UNUSED(sys);

	struct sam9x60_pll_core *core = to_sam9x60_pll_core(dev);

	if (sam9x60_pll_ready(core->pmc, core->id)) {
		return CLOCK_CONTROL_STATUS_ON;
	} else {
		return CLOCK_CONTROL_STATUS_OFF;
	}
}

static long sam9x60_frac_pll_compute_mul_frac(struct sam9x60_pll_core *core,
					      unsigned long rate,
					      unsigned long parent_rate,
					      bool update)
{
	struct sam9x60_frac *frac = to_sam9x60_frac(core);
	unsigned long tmprate, remainder;
	unsigned long nmul = 0;
	unsigned long nfrac = 0;

	if (rate < core->characteristics->core_output[0].min ||
	    rate > core->characteristics->core_output[0].max) {
		return -ERANGE;
	}

	/*
	 * Calculate the multiplier associated with the current
	 * divider that provide the closest rate to the requested one.
	 */
	nmul = mult_frac(rate, 1, parent_rate);
	tmprate = mult_frac(parent_rate, nmul, 1);
	remainder = rate - tmprate;

	if (remainder) {
		nfrac = DIV_ROUND_CLOSEST_ULL((uint64_t)remainder * (1 << 22),
					      parent_rate);

		tmprate += DIV_ROUND_CLOSEST_ULL((uint64_t)nfrac * parent_rate,
						 (1 << 22));
	}

	/* Check if resulted rate is a valid.  */
	if (tmprate < core->characteristics->core_output[0].min ||
	    tmprate > core->characteristics->core_output[0].max) {
		return -ERANGE;
	}

	if (update) {
		frac->mul = nmul - 1;
		frac->frac = nfrac;
	}

	return tmprate;
}

static int sam9x60_clk_frac_pll_get_rate(const struct device *dev,
					 clock_control_subsys_t sys, uint32_t *rate)
{
	ARG_UNUSED(sys);

	struct sam9x60_pll_core *core = to_sam9x60_pll_core(dev);
	struct sam9x60_frac *frac = to_sam9x60_frac(core);
	pmc_registers_t *pmc = core->pmc;
	uint32_t ctrl1, mul, fracr;
	k_spinlock_key_t key;
	int retval;

	retval = clock_control_get_rate(frac->core.parent, NULL, rate);
	if (retval) {
		LOG_ERR("get parent clock rate failed.");
		*rate = 0;
	} else {
		key = k_spin_lock(core->lock);

		reg_update_bits(pmc->PMC_PLL_UPDT, PMC_PLL_UPDT_ID_Msk, core->id);
		ctrl1 = pmc->PMC_PLL_CTRL1;

		k_spin_unlock(core->lock, key);

		mul = FIELD_GET(PMC_PLL_CTRL1_MUL_MSK, ctrl1);
		fracr = FIELD_GET(PMC_PLL_CTRL1_FRACR_MSK, ctrl1);

		*rate = *rate * (mul + 1) +
			DIV_ROUND_CLOSEST_ULL((uint64_t)*rate * fracr, (1 << 22));
	}
	LOG_DBG("clk %s: rate %d", dev->name, *rate);

	return retval;
}

static int sam9x60_clk_frac_pll_set_rate(const struct device *dev, clock_control_subsys_t sys,
					 clock_control_subsys_rate_t rate)
{
	ARG_UNUSED(sys);

	struct sam9x60_pll_core *core = to_sam9x60_pll_core(dev);
	uint32_t req = (uint32_t)(uintptr_t)rate;
	uint32_t parent_rate;
	k_spinlock_key_t key;
	long achieved;
	int ret;

	ret = clock_control_get_rate(core->parent, NULL, &parent_rate);
	if (ret != 0) {
		return ret;
	}

	if (parent_rate == 0U) {
		return -EINVAL;
	}

	key = k_spin_lock(core->lock);
	achieved = sam9x60_frac_pll_compute_mul_frac(core, req, parent_rate, true);
	k_spin_unlock(core->lock, key);

	if (achieved < 0) {
		LOG_ERR("%s: rate %u out of range", dev->name, req);
		return -EINVAL;
	}

	/* A locked PLL can be reconfigured without switching it off. */
	if (sam9x60_pll_ready(core->pmc, core->id)) {
		return sam9x60_frac_pll_set(core);
	}

	return 0;
}

static DEVICE_API(clock_control, frac_pll_api) = {
	.on = sam9x60_clk_frac_pll_on,
	.off = sam9x60_clk_frac_pll_off,
	.get_rate = sam9x60_clk_frac_pll_get_rate,
	.get_status = sam9x60_clk_frac_pll_get_status,
	.set_rate = sam9x60_clk_frac_pll_set_rate,
};

int sam9x60_clk_register_frac_pll(pmc_registers_t *const pmc, struct k_spinlock *lock,
				  const char *name,
				  const struct device *parent, uint8_t id,
				  const struct clk_pll_characteristics *characteristics,
				  const struct clk_pll_layout *layout, struct device **clk)
{
	struct sam9x60_frac *frac;
	uint32_t parent_rate;
	k_spinlock_key_t key;
	unsigned int val;
	int ret = 0;

	if (id > PLL_MAX_ID || !lock || !parent) {
		return -EINVAL;
	}

	frac = &clocks_frac[clocks_frac_idx++];
	if (clocks_frac_idx > ARRAY_SIZE(clocks_frac)) {
		LOG_ERR("Array for PLL frac clock not enough");
		return -ENOMEM;
	}

	*clk = &frac->core.clk;
	(*clk)->name = name;
	(*clk)->api = &frac_pll_api;
	frac->core.parent = parent;
	frac->core.id = id;
	frac->core.characteristics = characteristics;
	frac->core.layout = layout;
	frac->core.pmc = pmc;
	frac->core.lock = lock;

	key = k_spin_lock(frac->core.lock);
	if (sam9x60_pll_ready(pmc, id)) {
		reg_update_bits(pmc->PMC_PLL_UPDT, PMC_PLL_UPDT_ID_Msk, id);
		val = pmc->PMC_PLL_CTRL1;
		frac->mul = FIELD_GET(PMC_PLL_CTRL1_MUL_MSK, val);
		frac->frac = FIELD_GET(PMC_PLL_CTRL1_FRACR_MSK, val);
	} else {
		/*
		 * This means the PLL is not setup by bootloaders. In this
		 * case we need to set the minimum rate for it. Otherwise
		 * a clock child of this PLL may be enabled before setting
		 * its rate leading to enabling this PLL with unsupported
		 * rate. This will lead to PLL not being locked at all.
		 */
		ret = clock_control_get_rate(parent, NULL, &parent_rate);
		if (ret) {
			LOG_ERR("get parent clock rate failed.");
			goto free;
		}

		long tmp = sam9x60_frac_pll_compute_mul_frac(&frac->core,
							     characteristics->core_output[0].min,
							     parent_rate, true);
		if (tmp < 0) {
			ret = -ENOTSUP;
		}
	}

free:
	k_spin_unlock(frac->core.lock, key);

	return ret;
}

/* This function should be called with spinlock acquired. */
static int sam9x60_div_pll_set_div(struct sam9x60_pll_core *core, uint32_t div, bool enable)
{
	pmc_registers_t *pmc = core->pmc;
	uint32_t ena_msk = enable ? core->layout->endiv_mask : 0;
	uint32_t ena_val = enable ? (1 << core->layout->endiv_shift) : 0;

	reg_update_bits(pmc->PMC_PLL_CTRL0,
			core->layout->div_mask | ena_msk,
			(div << core->layout->div_shift) | ena_val);

	reg_update_bits(pmc->PMC_PLL_UPDT,
			PMC_PLL_UPDT_UPDATE_Msk | PMC_PLL_UPDT_ID_Msk,
			PMC_PLL_UPDT_UPDATE_Msk | core->id);

	if (!WAIT_FOR(sam9x60_pll_ready(pmc, core->id), PLL_LOCK_TIMEOUT_US, k_busy_wait(1))) {
		return -ETIMEDOUT;
	}

	return 0;
}

static int sam9x60_div_pll_set(struct sam9x60_pll_core *core)
{
	struct sam9x60_div *div = to_sam9x60_div(core);
	pmc_registers_t *pmc = core->pmc;
	k_spinlock_key_t key;
	uint32_t val, cdiv;
	int ret = 0;

	key = k_spin_lock(core->lock);
	reg_update_bits(pmc->PMC_PLL_UPDT, PMC_PLL_UPDT_ID_Msk, core->id);
	val = pmc->PMC_PLL_CTRL0;
	cdiv = (val & core->layout->div_mask) >> core->layout->div_shift;

	/* Stop if enabled an nothing changed. */
	if (!!(val & core->layout->endiv_mask) && cdiv == div->div) {
		goto unlock;
	}

	ret = sam9x60_div_pll_set_div(core, div->div, true);

unlock:
	k_spin_unlock(core->lock, key);

	if (ret != 0) {
		LOG_ERR("PLL %u did not lock after a divider update", core->id);
	}

	return ret;
}

static int sam9x60_clk_div_pll_on(const struct device *dev, clock_control_subsys_t sys)
{
	ARG_UNUSED(sys);

	struct sam9x60_pll_core *core = to_sam9x60_pll_core(dev);
	int ret;

	/*
	 * The divider output only locks once its fractional PLL runs. A shared
	 * fractional PLL stays on for its other users; an owned one is stopped
	 * again when the divider fails to start.
	 */
	ret = clock_control_on(core->parent, NULL);
	if (ret != 0) {
		return ret;
	}

	ret = sam9x60_div_pll_set(core);
	if ((ret != 0) && core->characteristics->div_owns_core) {
		(void)clock_control_off(core->parent, NULL);
	}

	return ret;
}

static int sam9x60_clk_div_pll_off(const struct device *dev, clock_control_subsys_t sys)
{
	ARG_UNUSED(sys);

	struct sam9x60_pll_core *core = to_sam9x60_pll_core(dev);
	pmc_registers_t *pmc = core->pmc;
	k_spinlock_key_t key;

	key = k_spin_lock(core->lock);

	reg_update_bits(pmc->PMC_PLL_UPDT, PMC_PLL_UPDT_ID_Msk, core->id);

	reg_update_bits(pmc->PMC_PLL_CTRL0, core->layout->endiv_mask, 0);

	reg_update_bits(pmc->PMC_PLL_UPDT,
			PMC_PLL_UPDT_UPDATE_Msk | PMC_PLL_UPDT_ID_Msk,
			PMC_PLL_UPDT_UPDATE_Msk | core->id);

	k_spin_unlock(core->lock, key);

	/* Stop the fractional PLL too when this divider owns it. */
	if (core->characteristics->div_owns_core) {
		return clock_control_off(core->parent, NULL);
	}

	return 0;
}

static enum clock_control_status sam9x60_clk_div_pll_get_status(const struct device *dev,
								clock_control_subsys_t sys)
{
	ARG_UNUSED(sys);

	struct sam9x60_pll_core *core = to_sam9x60_pll_core(dev);
	pmc_registers_t *pmc = core->pmc;
	k_spinlock_key_t key;
	uint32_t val;

	key = k_spin_lock(core->lock);

	reg_update_bits(pmc->PMC_PLL_UPDT, PMC_PLL_UPDT_ID_Msk, core->id);
	val = pmc->PMC_PLL_CTRL0;

	k_spin_unlock(core->lock, key);

	if (!!(val & core->layout->endiv_mask)) {
		return CLOCK_CONTROL_STATUS_ON;
	} else {
		return CLOCK_CONTROL_STATUS_OFF;
	}
}

static int sam9x60_clk_div_pll_get_rate(const struct device *dev,
					clock_control_subsys_t sys, uint32_t *rate)
{
	ARG_UNUSED(sys);

	struct sam9x60_pll_core *core = to_sam9x60_pll_core(dev);
	struct sam9x60_div *div = to_sam9x60_div(core);
	int retval = 0;

	retval = clock_control_get_rate(div->core.parent, NULL, rate);
	if (retval) {
		LOG_ERR("get parent clock rate failed.");
		*rate = 0;
	} else {
		*rate = DIV_ROUND_CLOSEST_ULL(*rate, div->div + 1);
	}
	LOG_DBG("clk %s: rate %d", dev->name, *rate);

	return retval;
}

/* Store a new divider and program it if the divider output is enabled. */
static int sam9x60_div_pll_update(struct sam9x60_pll_core *core, uint8_t div_field)
{
	struct sam9x60_div *div = to_sam9x60_div(core);
	pmc_registers_t *pmc = core->pmc;
	k_spinlock_key_t key;
	int ret = 0;

	key = k_spin_lock(core->lock);

	div->div = div_field;

	/* A locked PLL can be reconfigured without switching it off. */
	reg_update_bits(pmc->PMC_PLL_UPDT, PMC_PLL_UPDT_ID_Msk, core->id);
	if ((pmc->PMC_PLL_CTRL0 & core->layout->endiv_mask) != 0U) {
		ret = sam9x60_div_pll_set_div(core, div_field, true);
	}

	k_spin_unlock(core->lock, key);

	if (ret != 0) {
		LOG_ERR("PLL %u did not lock after a divider update", core->id);
	}

	return ret;
}

static int sam9x60_clk_div_pll_set_rate(const struct device *dev, clock_control_subsys_t sys,
					clock_control_subsys_rate_t rate)
{
	ARG_UNUSED(sys);

	struct sam9x60_pll_core *core = to_sam9x60_pll_core(dev);
	struct sam9x60_div *div = to_sam9x60_div(core);
	const struct clk_range *range = &core->characteristics->output[0];
	const struct clk_range *core_range = &core->characteristics->core_output[0];
	const uint32_t div_max = (core->layout->div_mask >> core->layout->div_shift) + 1U;
	uint32_t req = (uint32_t)(uintptr_t)rate;
	uint64_t core_rate = 0U;
	uint32_t divider;
	uint8_t old_div;
	uint8_t new_div;
	int ret;

	/* Each divider has its own characteristics with one output range. */
	__ASSERT_NO_MSG(core->characteristics->num_output == 1);

	if ((req < range->min) || (req > range->max)) {
		LOG_ERR("%s: rate %u outside %lu..%lu", dev->name, req, range->min, range->max);
		return -EINVAL;
	}

	if (!core->characteristics->div_owns_core) {
		uint32_t parent_rate;
		uint32_t achieved;

		ret = clock_control_get_rate(core->parent, NULL, &parent_rate);
		if (ret != 0) {
			return ret;
		}

		if (parent_rate == 0U) {
			return -EINVAL;
		}

		divider = CLAMP(DIV_ROUND_CLOSEST(parent_rate, req), 1U, div_max);
		achieved = parent_rate / divider;
		if ((achieved < range->min) || (achieved > range->max)) {
			LOG_ERR("%s: rate %u not reachable from %u", dev->name, req, parent_rate);
			return -EINVAL;
		}

		return sam9x60_div_pll_update(core, (uint8_t)(divider - 1U));
	}

	/* The smallest divider that keeps the fractional PLL in its range */
	for (divider = 1U; divider <= div_max; divider++) {
		core_rate = (uint64_t)req * divider;
		if (core_rate >= core_range->min) {
			break;
		}
	}

	if ((divider > div_max) || (core_rate > core_range->max)) {
		LOG_ERR("%s: no divider for rate %u", dev->name, req);
		return -EINVAL;
	}

	old_div = div->div;
	new_div = (uint8_t)(divider - 1U);

	/*
	 * Keep the running output at or below the higher of the old and new
	 * rates: a larger divider is programmed before the fractional PLL, a
	 * smaller one after it.
	 */
	if (new_div > old_div) {
		ret = sam9x60_div_pll_update(core, new_div);
		if (ret != 0) {
			return ret;
		}
	}

	ret = clock_control_set_rate(core->parent, NULL,
				     (clock_control_subsys_rate_t)(uintptr_t)core_rate);
	if (ret != 0) {
		if (new_div > old_div) {
			(void)sam9x60_div_pll_update(core, old_div);
		}

		return ret;
	}

	if (new_div <= old_div) {
		ret = sam9x60_div_pll_update(core, new_div);
	}

	return ret;
}

static DEVICE_API(clock_control, div_pll_api) = {
	.on = sam9x60_clk_div_pll_on,
	.off = sam9x60_clk_div_pll_off,
	.get_rate = sam9x60_clk_div_pll_get_rate,
	.get_status = sam9x60_clk_div_pll_get_status,
	.set_rate = sam9x60_clk_div_pll_set_rate,
};

int sam9x60_clk_register_div_pll(pmc_registers_t *const pmc, struct k_spinlock *lock,
				 const char *name,
				 const struct device *parent, uint8_t id,
				 const struct clk_pll_characteristics *characteristics,
				 const struct clk_pll_layout *layout,
				 struct device **clk)
{
	struct sam9x60_div *div;
	k_spinlock_key_t key;
	uint32_t val;

	/* We only support one changeable PLL. */
	if (id > PLL_MAX_ID || !lock || !parent) {
		return -EINVAL;
	}

	div = &clocks_div[clocks_div_idx++];
	if (clocks_div_idx > ARRAY_SIZE(clocks_div)) {
		LOG_ERR("Array for PLL div clock not enough");
		return -ENOMEM;
	}

	*clk = &div->core.clk;
	(*clk)->name = name;
	(*clk)->api = &div_pll_api;
	div->core.parent = parent;
	div->core.id = id;
	div->core.characteristics = characteristics;
	div->core.layout = layout;
	div->core.pmc = pmc;
	div->core.lock = lock;

	key = k_spin_lock(div->core.lock);

	reg_update_bits(pmc->PMC_PLL_UPDT, PMC_PLL_UPDT_ID_Msk, id);
	val = pmc->PMC_PLL_CTRL0;
	div->div = FIELD_GET(PMC_PLL_CTRL0_DIV_MSK, val);

	k_spin_unlock(div->core.lock, key);

	return 0;
}
