/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner T153 Clock Control Unit (CCU).
 */

#define DT_DRV_COMPAT allwinner_sun8i_t153_ccu_clk

#include <errno.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/syscon.h>
#include <zephyr/dt-bindings/clock/sun8i_t153_ccu.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/util.h>

#define PLL_PERI0_CTRL_REG   0x00a0U
#define PLL_PERI1_CTRL_REG   0x00c0U
#define PLL_PERI_EN          BIT(31)
#define PLL_PERI_LOCK_ENABLE BIT(29)
#define PLL_PERI_LOCK        BIT(28)
#define PLL_PERI_OUTPUT_GATE BIT(27)
#define PLL_PERI_SDM_EN      BIT(24)
#define PLL_PERI_P1          GENMASK(22, 20)
#define PLL_PERI_P0          GENMASK(18, 16)
#define PLL_PERI_N           GENMASK(15, 8)
#define PLL_PERI_N_MIN       11U
#define PLL_PERI_N_MAX       254U
#define PLL_PERI_P2          GENMASK(4, 2)
#define PLL_PERI_M1          BIT(1)
#define PLL_PERI0_PAT0_REG   0x00a8U
#define PLL_PERI1_PAT0_REG   0x00c8U
#define PLL_PERI_PAT0_EN     BIT(31)

#define AHB_CLK_REG      0x0500U
#define APB1_CLK_REG     0x0518U
#define APB_UART_CLK_REG 0x0538U
#define GAR_RESET_N      BIT(16)
#define GAR_BUS_CLK_EN   BIT(0)

/* AHB and APB1 use a two-bit source selector. */
#define BUS_CLK_SRC_SEL GENMASK(25, 24)
#define CLK_SRC_SEL     GENMASK(26, 24)
#define CLK_FACTOR_M    GENMASK(4, 0)
#define CLK_FACTOR_N    GENMASK(12, 8)
#define CLK_GATING      BIT(31)

/* Outputs with both ALL and SW gates require both bits. */
#define PERI0_GATE_EN           0x1908U
#define PERI1_GATE_EN           0x190cU
#define PERI0_GATE_STAT         0x1988U
#define PERI1_GATE_STAT         0x198cU
#define PERI_GATE_NO_AUTO_SHIFT 16U
#define PERI0_GATE_800M         BIT(26)
#define PERI1_GATE_800M         BIT(27)
#define PERI0_GATE_600M         BIT(25)
#define PERI1_GATE_600M         GENMASK(26, 25)
#define PERI_GATE_480M          GENMASK(24, 23)
#define PERI_GATE_300M          GENMASK(21, 20)
#define PERI_GATE_400M          GENMASK(18, 17)
#define PERI_GATE_200M          BIT(16)

#define SPI_MAX_RATE_HZ  100000000U /* SPI master mode */
#define SPIF_MAX_RATE_HZ 200000000U /* DTR uses twice the 100 MHz serial clock. */

/* One of the longest paths is SPI -> PERI0_300M -> PERI0_600M -> PERI0PLL2X -> VCO -> HOSC. */
#define T153_CCU_MAX_DEPTH 6U

/*
 * A devicetree clock ID selects a peripheral clock in t153_ccu_clocks[].
 * Each clock embeds a t153_ccu_clk and links to its parents by pointer.
 * Internal clocks such as the PLL outputs need no clock IDs.
 */
struct t153_ccu_clk;

struct t153_ccu_parent;

/* Keep the rate as a fraction to avoid rounding when checking for an exact match. */
struct t153_ccu_rate {
	uint64_t numerator;
	uint32_t divisor;
};

/* State for a single walk up the clock tree to calculate a rate or check source readiness. */
struct t153_ccu_path {
	const struct t153_ccu_clk *clk; /* next node to resolve, NULL at the end of the path */
	struct t153_ccu_rate *rate;     /* accumulated rate factors, NULL for a readiness check */
	uint16_t cached_reg;            /* CCU offset of the last register read into value */
	uint32_t value;
};

struct t153_ccu_clk_ops {
	/* Process the current node and advance path->clk to its parent, or NULL at the root. */
	int (*resolve)(const struct device *dev, struct t153_ccu_path *path);
	int (*set_gate)(const struct device *dev, const struct t153_ccu_clk *clk, bool enable);
	int (*set_rate)(const struct device *dev, const struct t153_ccu_clk *clk, uint32_t rate);
};

struct t153_ccu_clk {
	uint16_t reg;
	const struct t153_ccu_clk_ops *ops;
};

/* External clock with an optional rate provider. */
struct t153_ccu_ext {
	struct t153_ccu_clk common;
	const struct device *dev;
};

/* PLL VCO with a single reference input. */
struct t153_ccu_pll_vco {
	struct t153_ccu_clk common;
	const struct t153_ccu_clk *parent;
	uint16_t pat0_reg; /* pattern control register for this PLL */
};

/* Clock with a fixed integer divisor. */
struct t153_ccu_fixed_div {
	struct t153_ccu_clk common;
	const struct t153_ccu_clk *parent;
	uint8_t divisor;
};

/* Gated clock with the same rate as its parent. */
struct t153_ccu_gate {
	struct t153_ccu_clk common;
	const struct t153_ccu_clk *parent;
	uint32_t gate_mask;
};

/* Clock with one or two linear dividers, an optional mux and an optional gate. */
struct t153_ccu_composite {
	struct t153_ccu_clk common;
	uint32_t gate_mask;
	uint32_t mux_mask;
	uint32_t m_mask;
	uint32_t n_mask;
	uint32_t max_rate; /* rate limit in Hz for set_rate(), or zero for no limit */
	const struct t153_ccu_parent *parents; /* indexed by mux value, or 0 without a mux */
	size_t num_parents;
};

/* A parent clock and the output gates to check when this input is selected. */
struct t153_ccu_parent {
	const struct t153_ccu_clk *clk;
	uint16_t gate_en_reg;   /* output enables and Auto/No-Auto mode bits */
	uint16_t gate_stat_reg; /* output status bits at the same positions as the enables */
	uint32_t gate_mask;     /* zero for inputs without a gate to check */
};

/* The output divider and the VCO must use the same snapshot of the PLL control register. */
static int t153_ccu_read_node(const struct device *dev, struct t153_ccu_path *path)
{
	const struct device *syscon = dev->config;
	uint16_t reg = path->clk->reg;
	k_spinlock_key_t key;
	int ret;

	if (path->cached_reg == reg) {
		return 0;
	}

	/* Gate updates already hold the lock. Rate queries must serialize with set_rate(). */
	if (path->rate != NULL && path->clk->ops->set_rate != NULL) {
		key = k_spin_lock(dev->data);
		ret = syscon_read_reg(syscon, reg, &path->value);
		k_spin_unlock(dev->data, key);
	} else {
		ret = syscon_read_reg(syscon, reg, &path->value);
	}

	path->cached_reg = reg;
	return ret;
}

/*
 * Follow the selected parents up to an external input. Each resolver advances
 * path.clk and, for a rate query, accumulates its multipliers and divisors.
 * A rate query can report the configured rate while a peripheral is gated.
 *
 * Before enabling a peripheral, pass a NULL rate to check the selected path
 * instead. A source such as SYS_32K can be usable even if its rate is unknown.
 */
static int t153_ccu_resolve(const struct device *dev, const struct t153_ccu_clk *clk,
			    struct t153_ccu_rate *rate)
{
	struct t153_ccu_path path = {
		.clk = clk,
		.rate = rate,
		.cached_reg = UINT16_MAX,
	};
	int ret;

	if (rate != NULL) {
		rate->numerator = 1U;
		rate->divisor = 1U;
	}

	for (size_t i = 0U; i < T153_CCU_MAX_DEPTH; i++) {
		ret = path.clk->ops->resolve(dev, &path);
		if (ret < 0 || path.clk == NULL) {
			return ret;
		}
	}
	return -ELOOP;
}

/* Disabling a peripheral only closes its own gate, even if its source is no longer ready. */
static int t153_ccu_update_gate(const struct device *dev, const struct t153_ccu_clk *clk,
				uint32_t mask, bool enable)
{
	const struct device *syscon = dev->config;
	k_spinlock_key_t key;
	int ret;

	key = k_spin_lock(dev->data);
	ret = enable ? t153_ccu_resolve(dev, clk, NULL) : 0;
	if (ret == 0) {
		ret = syscon_update_bits(syscon, clk->reg, mask, enable ? mask : 0U);
	}
	k_spin_unlock(dev->data, key);

	return ret;
}

static int t153_ccu_ext_resolve(const struct device *dev, struct t153_ccu_path *path)
{
	const struct t153_ccu_ext *ext = CONTAINER_OF(path->clk, struct t153_ccu_ext, common);
	uint32_t hz;
	int ret;

	ARG_UNUSED(dev);
	path->clk = NULL;
	if (path->rate == NULL) {
		return 0;
	}
	if (ext->dev == NULL) {
		return -ENOTSUP;
	}

	ret = clock_control_get_rate(ext->dev, CLOCK_CONTROL_SUBSYS_ALL, &hz);
	if (ret < 0) {
		return ret;
	}
	path->rate->numerator *= hz;
	return 0;
}

/*
 * Both PERI PLLs run at HOSC * (N + 1) / (M1 + 1) in integer mode, using
 * the raw register fields. An active sigma-delta pattern can modulate the
 * rate or supply a fractional multiplier. In either case we can still check
 * PLL readiness without calculating the rate.
 */
static int t153_ccu_pll_vco_resolve(const struct device *dev, struct t153_ccu_path *path)
{
	const struct device *syscon = dev->config;
	const struct t153_ccu_pll_vco *vco =
		CONTAINER_OF(path->clk, struct t153_ccu_pll_vco, common);
	uint32_t required = PLL_PERI_EN | PLL_PERI_OUTPUT_GATE;
	uint32_t val, n, m1;
	int ret;

	ret = t153_ccu_read_node(dev, path);
	if (ret < 0) {
		return ret;
	}
	val = path->value;
	if ((val & PLL_PERI_LOCK_ENABLE) != 0U) {
		required |= PLL_PERI_LOCK;
	}
	if ((val & required) != required) {
		return -EAGAIN;
	}

	n = FIELD_GET(PLL_PERI_N, val);
	m1 = FIELD_GET(PLL_PERI_M1, val);
	if (!IN_RANGE(n, PLL_PERI_N_MIN, PLL_PERI_N_MAX)) {
		return -EINVAL;
	}

	path->clk = vco->parent;
	if (path->rate == NULL) {
		return 0;
	}
	if ((val & PLL_PERI_SDM_EN) != 0U) {
		uint32_t pattern;

		ret = syscon_read_reg(syscon, vco->pat0_reg, &pattern);
		if (ret < 0) {
			return ret;
		}
		if ((pattern & PLL_PERI_PAT0_EN) != 0U) {
			return -ENOTSUP;
		}
	}

	path->rate->numerator *= n + 1U;
	path->rate->divisor *= m1 + 1U;
	return 0;
}

static int t153_ccu_fixed_div_resolve(const struct device *dev, struct t153_ccu_path *path)
{
	const struct t153_ccu_fixed_div *fdiv =
		CONTAINER_OF(path->clk, struct t153_ccu_fixed_div, common);

	ARG_UNUSED(dev);
	if (path->rate != NULL) {
		path->rate->divisor *= fdiv->divisor;
	}
	path->clk = fdiv->parent;
	return 0;
}

static int t153_ccu_bus_gate_resolve(const struct device *dev, struct t153_ccu_path *path)
{
	const struct t153_ccu_gate *gate = CONTAINER_OF(path->clk, struct t153_ccu_gate, common);
	uint32_t val;
	int ret;

	/* The peripheral must be out of reset before enabling its bus clock. */
	if (path->rate == NULL) {
		const struct device *syscon = dev->config;

		ret = syscon_read_reg(syscon, path->clk->reg, &val);
		if (ret < 0) {
			return ret;
		}
		if ((val & GAR_RESET_N) == 0U) {
			return -EAGAIN;
		}
	}
	path->clk = gate->parent;
	return 0;
}

static int t153_ccu_bus_set_gate(const struct device *dev, const struct t153_ccu_clk *clk,
				 bool enable)
{
	const struct t153_ccu_gate *gate = CONTAINER_OF(clk, struct t153_ccu_gate, common);

	return t153_ccu_update_gate(dev, clk, gate->gate_mask, enable);
}

/* An absent field selects parent zero or a divisor of one. */
static uint32_t t153_ccu_composite_field(uint32_t mask, uint32_t val)
{
	return mask == 0U ? 0U : FIELD_GET(mask, val);
}

static uint32_t t153_ccu_composite_divisor(const struct t153_ccu_composite *composite, uint32_t val)
{
	uint32_t m = t153_ccu_composite_field(composite->m_mask, val) + 1U;
	uint32_t n = t153_ccu_composite_field(composite->n_mask, val) + 1U;

	return m * n;
}

static uint32_t t153_ccu_composite_rate_mask(const struct t153_ccu_composite *composite)
{
	return composite->mux_mask | composite->m_mask | composite->n_mask;
}

/*
 * All gates in the selected output's mask must be enabled in GATE_EN.
 * Only gates in No-Auto mode must also report an active clock in GATE_STAT.
 */
static int t153_ccu_check_parent_gate(const struct device *dev,
				      const struct t153_ccu_parent *parent)
{
	const struct device *syscon = dev->config;
	uint32_t mask = parent->gate_mask;
	uint32_t val;
	int ret;

	if (mask == 0U) {
		return 0;
	}

	ret = syscon_read_reg(syscon, parent->gate_en_reg, &val);
	if (ret < 0) {
		return ret;
	}
	if ((val & mask) != mask) {
		return -EAGAIN;
	}

	/*
	 * Auto mode delegates clock gating to hardware, which responds to
	 * downstream clock requests. Shift the No-Auto bits up by 16 to keep
	 * only the gates that require a status check.
	 */
	mask &= val << PERI_GATE_NO_AUTO_SHIFT;
	if (mask == 0U) {
		return 0;
	}
	ret = syscon_read_reg(syscon, parent->gate_stat_reg, &val);
	if (ret < 0) {
		return ret;
	}
	return (val & mask) == mask ? 0 : -EAGAIN;
}

static int t153_ccu_composite_resolve(const struct device *dev, struct t153_ccu_path *path)
{
	const struct t153_ccu_composite *composite =
		CONTAINER_OF(path->clk, struct t153_ccu_composite, common);
	uint32_t sel;
	int ret;

	ret = t153_ccu_read_node(dev, path);
	if (ret < 0) {
		return ret;
	}
	sel = t153_ccu_composite_field(composite->mux_mask, path->value);
	if (sel >= composite->num_parents || composite->parents[sel].clk == NULL) {
		return path->rate == NULL ? -EINVAL : -ENOTSUP;
	}
	if (path->rate != NULL) {
		path->rate->divisor *= t153_ccu_composite_divisor(composite, path->value);
	} else {
		ret = t153_ccu_check_parent_gate(dev, &composite->parents[sel]);
		if (ret < 0) {
			return ret;
		}
	}
	path->clk = composite->parents[sel].clk;
	return 0;
}

static int t153_ccu_composite_set_gate(const struct device *dev, const struct t153_ccu_clk *clk,
				       bool enable)
{
	const struct t153_ccu_composite *composite =
		CONTAINER_OF(clk, struct t153_ccu_composite, common);

	if (composite->gate_mask == 0U) {
		return -ENOTSUP;
	}
	return t153_ccu_update_gate(dev, clk, composite->gate_mask, enable);
}

static bool t153_ccu_composite_factors(const struct t153_ccu_composite *composite, uint32_t divisor,
				       uint32_t *fields)
{
	uint32_t max_m = t153_ccu_composite_field(composite->m_mask, UINT32_MAX) + 1U;
	uint32_t max_n = t153_ccu_composite_field(composite->n_mask, UINT32_MAX) + 1U;

	for (uint32_t m = 1U; m <= max_m; m++) {
		uint32_t n = divisor / m;

		if (n <= max_n && m * n == divisor) {
			*fields = FIELD_PREP(composite->m_mask, m - 1U) |
				  FIELD_PREP(composite->n_mask, n - 1U);
			return true;
		}
	}
	return false;
}

/*
 * Keep the current mux and divider settings if they already yield the
 * requested rate. Otherwise use the first available parent in mux order
 * that can supply the rate exactly.
 */
static int t153_ccu_select_composite_rate(const struct device *dev,
					  const struct t153_ccu_composite *composite, uint32_t val,
					  uint32_t hz, uint32_t *config)
{
	uint32_t current = t153_ccu_composite_field(composite->mux_mask, val);
	uint32_t max_sel = t153_ccu_composite_field(composite->mux_mask, UINT32_MAX);
	uint32_t max_divisor = t153_ccu_composite_divisor(composite, UINT32_MAX);
	bool found = false;

	/* A shared parent table can have more entries than this mux can select. */
	for (size_t i = 0U; i < composite->num_parents && i <= max_sel; i++) {
		const struct t153_ccu_parent *parent = &composite->parents[i];
		struct t153_ccu_rate rate;
		uint64_t target, divisor;
		uint32_t fields;
		int ret;

		if (parent->clk == NULL || (found && i != current)) {
			continue;
		}
		ret = t153_ccu_resolve(dev, parent->clk, &rate);
		if (ret == -EAGAIN || ret == -ENOTSUP || ret == -EINVAL) {
			continue;
		}
		if (ret < 0) {
			return ret;
		}

		target = (uint64_t)hz * rate.divisor;
		divisor = rate.numerator / target;
		if (divisor == 0U || divisor > max_divisor || divisor * target != rate.numerator) {
			continue;
		}
		if (i == current && divisor == t153_ccu_composite_divisor(composite, val)) {
			fields = val & t153_ccu_composite_rate_mask(composite);
		} else if (!found &&
			   t153_ccu_composite_factors(composite, (uint32_t)divisor, &fields)) {
			fields |= FIELD_PREP(composite->mux_mask, i);
		} else {
			continue;
		}

		ret = t153_ccu_check_parent_gate(dev, parent);
		if (ret == -EAGAIN) {
			continue;
		}
		if (ret < 0) {
			return ret;
		}
		*config = fields;
		found = true;
	}

	return found ? 0 : -EINVAL;
}

/*
 * The rate search ran outside the lock. Recheck the mux and dividers,
 * the selected parent's rate and its gates before writing. Use the gate
 * state read under the lock so a concurrent on() or off() is preserved.
 */
static int t153_ccu_program_composite_rate(const struct device *dev,
					   const struct t153_ccu_composite *composite,
					   uint32_t snapshot, uint32_t config, uint32_t hz)
{
	const struct device *syscon = dev->config;
	uint32_t sel = t153_ccu_composite_field(composite->mux_mask, config);
	const struct t153_ccu_parent *parent = &composite->parents[sel];
	uint16_t offset = composite->common.reg;
	uint32_t mask = t153_ccu_composite_rate_mask(composite);
	uint32_t gate = composite->gate_mask;
	struct t153_ccu_rate rate;
	uint32_t val;
	int ret;

	ret = syscon_read_reg(syscon, offset, &val);
	if (ret < 0) {
		return ret;
	}
	if (((snapshot ^ val) & mask) != 0U) {
		return -EAGAIN;
	}
	/* A shared PLL can stay locked while its output divider changes. */
	ret = t153_ccu_resolve(dev, parent->clk, &rate);
	if (ret < 0) {
		return ret;
	}
	if (rate.numerator !=
	    (uint64_t)hz * rate.divisor * t153_ccu_composite_divisor(composite, config)) {
		return -EAGAIN;
	}
	ret = t153_ccu_check_parent_gate(dev, parent);
	if (ret < 0) {
		return ret;
	}
	if ((val & mask) == config) {
		return -EALREADY;
	}
	if ((val & gate) == 0U) {
		return syscon_update_bits(syscon, offset, mask, config);
	}

	/* Set the source and dividers before ungating. */
	ret = syscon_update_bits(syscon, offset, gate, 0U);
	if (ret < 0) {
		return ret;
	}
	ret = syscon_update_bits(syscon, offset, mask, config);
	if (ret == 0) {
		ret = syscon_update_bits(syscon, offset, gate, gate);
	}

	/* Reopen the gate only after restoring the old settings. Preserve the original error. */
	if (ret < 0 && syscon_update_bits(syscon, offset, mask, val) == 0) {
		(void)syscon_update_bits(syscon, offset, gate, gate);
	}

	return ret;
}

/* The caller must quiesce the peripheral before changing its module clock. */
static int t153_ccu_composite_set_rate(const struct device *dev, const struct t153_ccu_clk *clk,
				       uint32_t rate)
{
	const struct device *syscon = dev->config;
	const struct t153_ccu_composite *composite =
		CONTAINER_OF(clk, struct t153_ccu_composite, common);
	k_spinlock_key_t key;
	uint32_t val, config;
	int ret;

	if (rate == 0U || (composite->max_rate != 0U && rate > composite->max_rate)) {
		return -EINVAL;
	}

	ret = syscon_read_reg(syscon, clk->reg, &val);
	if (ret < 0) {
		return ret;
	}
	ret = t153_ccu_select_composite_rate(dev, composite, val, rate, &config);
	if (ret < 0) {
		return ret;
	}

	/* Keep the rate search outside the critical section. */
	key = k_spin_lock(dev->data);
	ret = t153_ccu_program_composite_rate(dev, composite, val, config, rate);
	k_spin_unlock(dev->data, key);

	return ret;
}

static const struct t153_ccu_clk_ops t153_ccu_ext_ops = {
	.resolve = t153_ccu_ext_resolve,
};

static const struct t153_ccu_clk_ops t153_ccu_pll_vco_ops = {
	.resolve = t153_ccu_pll_vco_resolve,
};

static const struct t153_ccu_clk_ops t153_ccu_fixed_div_ops = {
	.resolve = t153_ccu_fixed_div_resolve,
};

static const struct t153_ccu_clk_ops t153_ccu_bus_gate_ops = {
	.resolve = t153_ccu_bus_gate_resolve,
	.set_gate = t153_ccu_bus_set_gate,
};

static const struct t153_ccu_clk_ops t153_ccu_composite_ro_ops = {
	.resolve = t153_ccu_composite_resolve,
};

/* Use for leaf clocks with read-only parents, which set_rate() rechecks under the lock. */
static const struct t153_ccu_clk_ops t153_ccu_composite_rw_ops = {
	.resolve = t153_ccu_composite_resolve,
	.set_gate = t153_ccu_composite_set_gate,
	.set_rate = t153_ccu_composite_set_rate,
};

#define T153_CCU_FIXED_DIV(_name, _parent, _div)                                                   \
	static const struct t153_ccu_fixed_div _name = {                                           \
		.common = {.ops = &t153_ccu_fixed_div_ops},                                        \
		.parent = &(_parent).common,                                                       \
		.divisor = (_div),                                                                 \
	}

#define T153_CCU_COMPOSITE_RO(_name, _reg, _parents, ...)                                          \
	static const struct t153_ccu_composite _name = {                                           \
		.common = {.reg = (_reg), .ops = &t153_ccu_composite_ro_ops},                      \
		.parents = (_parents),                                                             \
		.num_parents = ARRAY_SIZE(_parents),                                               \
		__VA_ARGS__,                                                                       \
	}

/* External input clocks from Devicetree. */
static const struct t153_ccu_ext t153_ccu_hosc_clk = {
	.common = {.ops = &t153_ccu_ext_ops},
	.dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR_BY_NAME(0, hosc)),
};

static const struct t153_ccu_ext t153_ccu_iosc_clk = {
	.common = {.ops = &t153_ccu_ext_ops},
	.dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR_BY_NAME(0, iosc)),
};

/*
 * P0, P1 and P2 feed the 2X, 800M and 480M outputs of each PERI PLL.
 * Fixed dividers below 2X supply 600M, 400M, 300M and 200M. The names
 * give nominal frequencies. The actual rates depend on the PLL settings.
 */
static const struct t153_ccu_pll_vco t153_ccu_pll_peri0_vco = {
	.common = {.reg = PLL_PERI0_CTRL_REG, .ops = &t153_ccu_pll_vco_ops},
	.parent = &t153_ccu_hosc_clk.common,
	.pat0_reg = PLL_PERI0_PAT0_REG,
};

static const struct t153_ccu_pll_vco t153_ccu_pll_peri1_vco = {
	.common = {.reg = PLL_PERI1_CTRL_REG, .ops = &t153_ccu_pll_vco_ops},
	.parent = &t153_ccu_hosc_clk.common,
	.pat0_reg = PLL_PERI1_PAT0_REG,
};

static const struct t153_ccu_parent t153_ccu_pll_peri0_output_parents[] = {
	{.clk = &t153_ccu_pll_peri0_vco.common},
};

T153_CCU_COMPOSITE_RO(t153_ccu_pll_peri0_2x, PLL_PERI0_CTRL_REG, t153_ccu_pll_peri0_output_parents,
		      .m_mask = PLL_PERI_P0);
T153_CCU_COMPOSITE_RO(t153_ccu_pll_peri0_800m, PLL_PERI0_CTRL_REG,
		      t153_ccu_pll_peri0_output_parents, .m_mask = PLL_PERI_P1);
T153_CCU_COMPOSITE_RO(t153_ccu_pll_peri0_480m, PLL_PERI0_CTRL_REG,
		      t153_ccu_pll_peri0_output_parents, .m_mask = PLL_PERI_P2);

T153_CCU_FIXED_DIV(t153_ccu_pll_peri0_600m, t153_ccu_pll_peri0_2x, 2U);
T153_CCU_FIXED_DIV(t153_ccu_pll_peri0_400m, t153_ccu_pll_peri0_2x, 3U);
T153_CCU_FIXED_DIV(t153_ccu_pll_peri0_300m, t153_ccu_pll_peri0_600m, 2U);
T153_CCU_FIXED_DIV(t153_ccu_pll_peri0_200m, t153_ccu_pll_peri0_400m, 2U);

static const struct t153_ccu_parent t153_ccu_pll_peri1_output_parents[] = {
	{.clk = &t153_ccu_pll_peri1_vco.common},
};

T153_CCU_COMPOSITE_RO(t153_ccu_pll_peri1_2x, PLL_PERI1_CTRL_REG, t153_ccu_pll_peri1_output_parents,
		      .m_mask = PLL_PERI_P0);
T153_CCU_COMPOSITE_RO(t153_ccu_pll_peri1_800m, PLL_PERI1_CTRL_REG,
		      t153_ccu_pll_peri1_output_parents, .m_mask = PLL_PERI_P1);
T153_CCU_COMPOSITE_RO(t153_ccu_pll_peri1_480m, PLL_PERI1_CTRL_REG,
		      t153_ccu_pll_peri1_output_parents, .m_mask = PLL_PERI_P2);

T153_CCU_FIXED_DIV(t153_ccu_pll_peri1_600m, t153_ccu_pll_peri1_2x, 2U);
T153_CCU_FIXED_DIV(t153_ccu_pll_peri1_400m, t153_ccu_pll_peri1_2x, 3U);
T153_CCU_FIXED_DIV(t153_ccu_pll_peri1_300m, t153_ccu_pll_peri1_600m, 2U);
T153_CCU_FIXED_DIV(t153_ccu_pll_peri1_200m, t153_ccu_pll_peri1_400m, 2U);

/* Optional clock source for GPIO interrupt debouncing. */
T153_CCU_FIXED_DIV(t153_ccu_gpio_60m, t153_ccu_pll_peri0_600m, 10U);

/* SYS_32K is a valid firmware selection without a rate provider. */
static const struct t153_ccu_ext t153_ccu_sys_32k = {
	.common = {.ops = &t153_ccu_ext_ops},
};

/* AHB and APB1 have only two mux bits. Only APB_UART can select input 4. */
static const struct t153_ccu_parent t153_ccu_bus_parents[] = {
	[0] = {.clk = &t153_ccu_hosc_clk.common},
	[1] = {.clk = &t153_ccu_sys_32k.common},
	[2] = {.clk = &t153_ccu_iosc_clk.common},
	[3] = {&t153_ccu_pll_peri0_600m.common, PERI0_GATE_EN, PERI0_GATE_STAT, PERI0_GATE_600M},
	[4] = {&t153_ccu_pll_peri0_480m.common, PERI0_GATE_EN, PERI0_GATE_STAT, PERI_GATE_480M},
};

/* SMHC0, SMHC1 and SMHC3 share the same mux layout. */
static const struct t153_ccu_parent t153_ccu_smhc_parents[] = {
	[0] = {.clk = &t153_ccu_hosc_clk.common},
	[1] = {&t153_ccu_pll_peri0_400m.common, PERI0_GATE_EN, PERI0_GATE_STAT, PERI_GATE_400M},
	[2] = {&t153_ccu_pll_peri0_300m.common, PERI0_GATE_EN, PERI0_GATE_STAT, PERI_GATE_300M},
	[3] = {&t153_ccu_pll_peri1_400m.common, PERI1_GATE_EN, PERI1_GATE_STAT, PERI_GATE_400M},
	[4] = {&t153_ccu_pll_peri1_300m.common, PERI1_GATE_EN, PERI1_GATE_STAT, PERI_GATE_300M},
};

static const struct t153_ccu_parent t153_ccu_smhc2_parents[] = {
	[0] = {.clk = &t153_ccu_hosc_clk.common},
	[1] = {&t153_ccu_pll_peri0_800m.common, PERI0_GATE_EN, PERI0_GATE_STAT, PERI0_GATE_800M},
	[2] = {&t153_ccu_pll_peri0_600m.common, PERI0_GATE_EN, PERI0_GATE_STAT, PERI0_GATE_600M},
	[3] = {&t153_ccu_pll_peri1_800m.common, PERI1_GATE_EN, PERI1_GATE_STAT, PERI1_GATE_800M},
	[4] = {&t153_ccu_pll_peri1_600m.common, PERI1_GATE_EN, PERI1_GATE_STAT, PERI1_GATE_600M},
};

static const struct t153_ccu_parent t153_ccu_spi_parents[] = {
	[0] = {.clk = &t153_ccu_hosc_clk.common},
	[1] = {&t153_ccu_pll_peri0_480m.common, PERI0_GATE_EN, PERI0_GATE_STAT, PERI_GATE_480M},
	[2] = {&t153_ccu_pll_peri0_300m.common, PERI0_GATE_EN, PERI0_GATE_STAT, PERI_GATE_300M},
	[3] = {&t153_ccu_pll_peri0_200m.common, PERI0_GATE_EN, PERI0_GATE_STAT, PERI_GATE_200M},
	[4] = {&t153_ccu_pll_peri1_480m.common, PERI1_GATE_EN, PERI1_GATE_STAT, PERI_GATE_480M},
	[5] = {&t153_ccu_pll_peri1_300m.common, PERI1_GATE_EN, PERI1_GATE_STAT, PERI_GATE_300M},
	[6] = {&t153_ccu_pll_peri1_200m.common, PERI1_GATE_EN, PERI1_GATE_STAT, PERI_GATE_200M},
};

static const struct t153_ccu_parent t153_ccu_spif_parents[] = {
	[0] = {.clk = &t153_ccu_hosc_clk.common},
	[1] = {&t153_ccu_pll_peri0_480m.common, PERI0_GATE_EN, PERI0_GATE_STAT, PERI_GATE_480M},
	[2] = {&t153_ccu_pll_peri0_400m.common, PERI0_GATE_EN, PERI0_GATE_STAT, PERI_GATE_400M},
	[3] = {&t153_ccu_pll_peri0_300m.common, PERI0_GATE_EN, PERI0_GATE_STAT, PERI_GATE_300M},
	[4] = {&t153_ccu_pll_peri1_480m.common, PERI1_GATE_EN, PERI1_GATE_STAT, PERI_GATE_480M},
	[5] = {&t153_ccu_pll_peri1_400m.common, PERI1_GATE_EN, PERI1_GATE_STAT, PERI_GATE_400M},
	[6] = {&t153_ccu_pll_peri1_300m.common, PERI1_GATE_EN, PERI1_GATE_STAT, PERI_GATE_300M},
};

static const struct t153_ccu_parent t153_ccu_can_parents[] = {
	{&t153_ccu_pll_peri0_400m.common, PERI0_GATE_EN, PERI0_GATE_STAT, PERI_GATE_400M},
};

/* Shared bus clocks. */
T153_CCU_COMPOSITE_RO(t153_ccu_ahb_clk, AHB_CLK_REG, t153_ccu_bus_parents,
		      .mux_mask = BUS_CLK_SRC_SEL, .m_mask = CLK_FACTOR_M);
T153_CCU_COMPOSITE_RO(t153_ccu_apb1_clk, APB1_CLK_REG, t153_ccu_bus_parents,
		      .mux_mask = BUS_CLK_SRC_SEL, .m_mask = CLK_FACTOR_M);
T153_CCU_COMPOSITE_RO(t153_ccu_apb_uart_clk, APB_UART_CLK_REG, t153_ccu_bus_parents,
		      .mux_mask = CLK_SRC_SEL, .m_mask = CLK_FACTOR_M);

/* File-scope compound literals keep each DT ID with its clock definition. */
#define T153_CCU_LEAF(_type, ...) (&((const struct _type){__VA_ARGS__}).common)
#define T153_CCU_BUS_GATE(_reg, _parent)                                                           \
	T153_CCU_LEAF(t153_ccu_gate, .common = {.reg = (_reg), .ops = &t153_ccu_bus_gate_ops},     \
		      .parent = &(_parent).common, .gate_mask = GAR_BUS_CLK_EN)

#define T153_CCU_COMPOSITE_RW(_reg, _parents, ...)                                                 \
	T153_CCU_LEAF(t153_ccu_composite,                                                          \
		      .common = {.reg = (_reg), .ops = &t153_ccu_composite_rw_ops},                \
		      .parents = (_parents), .num_parents = ARRAY_SIZE(_parents), __VA_ARGS__)

#define T153_CCU_MN_CLK(_reg, _parents, _max_rate)                                                 \
	T153_CCU_COMPOSITE_RW(_reg, _parents, .gate_mask = CLK_GATING, .mux_mask = CLK_SRC_SEL,    \
			      .m_mask = CLK_FACTOR_M, .n_mask = CLK_FACTOR_N,                      \
			      .max_rate = (_max_rate))

#define T153_CCU_SPI_CLK(_reg) T153_CCU_MN_CLK(_reg, t153_ccu_spi_parents, SPI_MAX_RATE_HZ)
#define T153_CCU_CAN_CLK(_reg)                                                                     \
	T153_CCU_COMPOSITE_RW(_reg, t153_ccu_can_parents, .gate_mask = CLK_GATING,                 \
			      .m_mask = CLK_FACTOR_M)

/* Start at the lowest exported DT ID. Unassigned slots remain NULL. */
#define CCU_FIRST_ID  CLK_SMHC0
#define CCU_INDEX(id) ((id) - CCU_FIRST_ID)

/* Bus clock IDs control the local GAR gates. Firmware manages the shared AHB and MBUS gates. */
static const struct t153_ccu_clk *const t153_ccu_clocks[] = {
	[CCU_INDEX(CLK_SMHC0)] = T153_CCU_MN_CLK(0x0d00U, t153_ccu_smhc_parents, 0U),
	[CCU_INDEX(CLK_BUS_SMHC0_AHB)] = T153_CCU_BUS_GATE(0x0d0cU, t153_ccu_ahb_clk),
	[CCU_INDEX(CLK_SMHC1)] = T153_CCU_MN_CLK(0x0d10U, t153_ccu_smhc_parents, 0U),
	[CCU_INDEX(CLK_BUS_SMHC1_AHB)] = T153_CCU_BUS_GATE(0x0d1cU, t153_ccu_ahb_clk),
	[CCU_INDEX(CLK_SMHC2)] = T153_CCU_MN_CLK(0x0d20U, t153_ccu_smhc2_parents, 0U),
	[CCU_INDEX(CLK_BUS_SMHC2_AHB)] = T153_CCU_BUS_GATE(0x0d2cU, t153_ccu_ahb_clk),
	[CCU_INDEX(CLK_SMHC3)] = T153_CCU_MN_CLK(0x0d30U, t153_ccu_smhc_parents, 0U),
	[CCU_INDEX(CLK_BUS_SMHC3_AHB)] = T153_CCU_BUS_GATE(0x0d3cU, t153_ccu_ahb_clk),

	/* UART bus gates share the APB_UART mux and divider. */
	[CCU_INDEX(CLK_BUS_UART0_APB)] = T153_CCU_BUS_GATE(0x0e00U, t153_ccu_apb_uart_clk),
	[CCU_INDEX(CLK_BUS_UART1_APB)] = T153_CCU_BUS_GATE(0x0e04U, t153_ccu_apb_uart_clk),
	[CCU_INDEX(CLK_BUS_UART2_APB)] = T153_CCU_BUS_GATE(0x0e08U, t153_ccu_apb_uart_clk),
	[CCU_INDEX(CLK_BUS_UART3_APB)] = T153_CCU_BUS_GATE(0x0e0cU, t153_ccu_apb_uart_clk),
	[CCU_INDEX(CLK_BUS_UART4_APB)] = T153_CCU_BUS_GATE(0x0e10U, t153_ccu_apb_uart_clk),
	[CCU_INDEX(CLK_BUS_UART5_APB)] = T153_CCU_BUS_GATE(0x0e14U, t153_ccu_apb_uart_clk),
	[CCU_INDEX(CLK_BUS_UART6_APB)] = T153_CCU_BUS_GATE(0x0e18U, t153_ccu_apb_uart_clk),
	[CCU_INDEX(CLK_BUS_UART7_APB)] = T153_CCU_BUS_GATE(0x0e20U, t153_ccu_apb_uart_clk),
	[CCU_INDEX(CLK_BUS_UART8_APB)] = T153_CCU_BUS_GATE(0x0e24U, t153_ccu_apb_uart_clk),
	[CCU_INDEX(CLK_BUS_UART9_APB)] = T153_CCU_BUS_GATE(0x0e28U, t153_ccu_apb_uart_clk),

	/* TWI bus gates take their rate from APB1. */
	[CCU_INDEX(CLK_BUS_TWI0_APB)] = T153_CCU_BUS_GATE(0x0e80U, t153_ccu_apb1_clk),
	[CCU_INDEX(CLK_BUS_TWI1_APB)] = T153_CCU_BUS_GATE(0x0e84U, t153_ccu_apb1_clk),
	[CCU_INDEX(CLK_BUS_TWI2_APB)] = T153_CCU_BUS_GATE(0x0e88U, t153_ccu_apb1_clk),
	[CCU_INDEX(CLK_BUS_TWI3_APB)] = T153_CCU_BUS_GATE(0x0e8cU, t153_ccu_apb1_clk),
	[CCU_INDEX(CLK_BUS_TWI4_APB)] = T153_CCU_BUS_GATE(0x0e90U, t153_ccu_apb1_clk),
	[CCU_INDEX(CLK_BUS_TWI5_APB)] = T153_CCU_BUS_GATE(0x0e94U, t153_ccu_apb1_clk),

	/* SPIF has its own parent selection and rate limit. */
	[CCU_INDEX(CLK_SPI0)] = T153_CCU_SPI_CLK(0x0f00U),
	[CCU_INDEX(CLK_BUS_SPI0_AHB)] = T153_CCU_BUS_GATE(0x0f04U, t153_ccu_ahb_clk),
	[CCU_INDEX(CLK_SPI1)] = T153_CCU_SPI_CLK(0x0f08U),
	[CCU_INDEX(CLK_BUS_SPI1_AHB)] = T153_CCU_BUS_GATE(0x0f0cU, t153_ccu_ahb_clk),
	[CCU_INDEX(CLK_SPI2)] = T153_CCU_SPI_CLK(0x0f10U),
	[CCU_INDEX(CLK_BUS_SPI2_AHB)] = T153_CCU_BUS_GATE(0x0f14U, t153_ccu_ahb_clk),
	[CCU_INDEX(CLK_SPIF)] = T153_CCU_MN_CLK(0x0f18U, t153_ccu_spif_parents, SPIF_MAX_RATE_HZ),
	[CCU_INDEX(CLK_BUS_SPIF_AHB)] = T153_CCU_BUS_GATE(0x0f1cU, t153_ccu_ahb_clk),
	[CCU_INDEX(CLK_SPI3)] = T153_CCU_SPI_CLK(0x0f20U),
	[CCU_INDEX(CLK_BUS_SPI3_AHB)] = T153_CCU_BUS_GATE(0x0f24U, t153_ccu_ahb_clk),

	[CCU_INDEX(CLK_GPIO_60M)] = &t153_ccu_gpio_60m.common,

	[CCU_INDEX(CLK_CAN0)] = T153_CCU_CAN_CLK(0x0f80U),
	[CCU_INDEX(CLK_BUS_CAN0)] = T153_CCU_BUS_GATE(0x0f84U, t153_ccu_ahb_clk),
	[CCU_INDEX(CLK_CAN1)] = T153_CCU_CAN_CLK(0x0f88U),
	[CCU_INDEX(CLK_BUS_CAN1)] = T153_CCU_BUS_GATE(0x0f8cU, t153_ccu_ahb_clk),
};

static const struct t153_ccu_clk *t153_ccu_find_clock(clock_control_subsys_t sys)
{
	uintptr_t id = (uintptr_t)sys;

	if (id < CCU_FIRST_ID || CCU_INDEX(id) >= ARRAY_SIZE(t153_ccu_clocks)) {
		return NULL;
	}

	return t153_ccu_clocks[CCU_INDEX(id)];
}

/* Firmware may leave unused PLLs off. Check each source only when a clock needs it. */
static int t153_ccu_init(const struct device *dev)
{
	const struct device *syscon = dev->config;

	if (!device_is_ready(syscon) || !device_is_ready(t153_ccu_hosc_clk.dev) ||
	    !device_is_ready(t153_ccu_iosc_clk.dev)) {
		return -ENODEV;
	}

	return 0;
}

static int t153_ccu_gate(const struct device *dev, clock_control_subsys_t sys, bool enable)
{
	const struct t153_ccu_clk *clk = t153_ccu_find_clock(sys);

	if (clk == NULL || clk->ops->set_gate == NULL) {
		return -ENOTSUP;
	}

	return clk->ops->set_gate(dev, clk, enable);
}

static int t153_ccu_on(const struct device *dev, clock_control_subsys_t sys)
{
	return t153_ccu_gate(dev, sys, true);
}

static int t153_ccu_off(const struct device *dev, clock_control_subsys_t sys)
{
	return t153_ccu_gate(dev, sys, false);
}

static int t153_ccu_get_rate(const struct device *dev, clock_control_subsys_t sys, uint32_t *rate)
{
	const struct t153_ccu_clk *clk = t153_ccu_find_clock(sys);
	struct t153_ccu_rate result;
	uint64_t hz;
	int ret;

	if (rate == NULL) {
		return -EINVAL;
	}
	if (clk == NULL) {
		return -ENOTSUP;
	}

	ret = t153_ccu_resolve(dev, clk, &result);
	if (ret < 0) {
		return ret;
	}
	hz = result.numerator / result.divisor;
	if (hz > UINT32_MAX) {
		return -ERANGE;
	}

	*rate = (uint32_t)hz;
	return 0;
}

/* rate carries a frequency in Hz encoded with UINT_TO_POINTER(). */
static int t153_ccu_set_rate(const struct device *dev, clock_control_subsys_t sys,
			     clock_control_subsys_rate_t rate)
{
	const struct t153_ccu_clk *clk = t153_ccu_find_clock(sys);

	if (clk == NULL || clk->ops->set_rate == NULL) {
		return -ENOTSUP;
	}
	if ((uintptr_t)rate > UINT32_MAX) {
		return -EINVAL;
	}

	return clk->ops->set_rate(dev, clk, POINTER_TO_UINT(rate));
}

static DEVICE_API(clock_control, t153_ccu_api) = {
	.on = t153_ccu_on,
	.off = t153_ccu_off,
	.get_rate = t153_ccu_get_rate,
	.set_rate = t153_ccu_set_rate,
};

static struct k_spinlock t153_ccu_lock;

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) == 1,
	     "Only one T153 CCU instance is supported");

DEVICE_DT_INST_DEFINE(0, t153_ccu_init, NULL, &t153_ccu_lock, DEVICE_DT_GET(DT_INST_PARENT(0)),
		      PRE_KERNEL_1, CONFIG_CLOCK_CONTROL_INIT_PRIORITY, &t153_ccu_api);
