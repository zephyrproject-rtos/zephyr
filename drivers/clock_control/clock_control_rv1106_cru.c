/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT rockchip_rv1106_cru

#include <zephyr/arch/cpu.h>
#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/dt-bindings/clock/rv1106-cru.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#define TOPCRU             0x10000U
#define PERICRU            0x12000U
#define CORECRU            0x18000U
#define CLKSEL(domain, n)  ((domain) + 0x300U + 4U * (n))
#define CLKGATE(domain, n) ((domain) + 0x800U + 4U * (n))
#define PLL_MODE           (TOPCRU + 0x280U)
#define OSC_HZ             24000000U

/* Internal nodes are not part of the devicetree binding. */
#define XIN24M        0xffffU
#define INTERNAL_BASE 0xff00U
#define UART_TOP(n)   (INTERNAL_BASE + (n))
#define MAX_DEPTH     8U

DEVICE_MMIO_TOPLEVEL_STATIC(cru, DT_DRV_INST(0));
static struct k_spinlock cru_lock;

enum node_type {
	FIXED,
	PLL,
	BRANCH,
	FRAC,
	/* Selects integer source, fractional source or oscillator, in that order. */
	FRAC_MUX,
};

struct cru_node {
	uint16_t id;
	uint16_t parents[3];
	uint32_t sel_off;
	uint32_t gate_off;
	uint32_t fixed_hz;
	uint8_t type;
	uint8_t mux_shift;
	uint8_t mux_width;
	uint8_t div_shift;
	uint8_t div_width;
	uint8_t gate_shift;
	bool critical;
};

#define GATE_FIELDS(domain, reg, bit) .gate_off = CLKGATE(domain, reg), .gate_shift = (bit)

#define RV1106_GATE(clk, parent, domain, reg, bit)                                                 \
	{.id = (clk), .type = BRANCH, .parents = {parent}, GATE_FIELDS(domain, reg, bit)}

#define RV1106_COMPOSITE(clk, reg, shift, gate, shared)                                            \
	{.id = (clk),                                                                              \
	 .type = BRANCH,                                                                           \
	 .parents = {PLL_GPLL, PLL_CPLL},                                                          \
	 .sel_off = CLKSEL(TOPCRU, reg),                                                           \
	 .mux_shift = (shift) + 5,                                                                 \
	 .mux_width = 1,                                                                           \
	 .div_shift = (shift),                                                                     \
	 .div_width = 5,                                                                           \
	 .critical = (shared),                                                                     \
	 GATE_FIELDS(TOPCRU, (gate) / 16, (gate) % 16)}

/*
 * The three consecutive TOP gates control SRC, FRAC and the mux output.
 * The MCU also needs a separate PERI gate downstream of the TOP gate.
 * Gate numbers below count from bit 0 of GATE_CON00 within each domain.
 */
#define RV1106_UART(n, reg, shift, top, peri, apb)                                                 \
	RV1106_COMPOSITE(CLK_UART##n##_SRC, reg, shift, (top) - 2, false),                         \
		{.id = CLK_UART##n##_FRAC,                                                         \
		 .type = FRAC,                                                                     \
		 .parents = {CLK_UART##n##_SRC},                                                   \
		 .sel_off = CLKSEL(TOPCRU, (reg) + 1),                                             \
		 GATE_FIELDS(TOPCRU, ((top) - 1) / 16, ((top) - 1) % 16)},                         \
		{.id = CLK_UART##n,                                                                \
		 .type = FRAC_MUX,                                                                 \
		 .sel_off = CLKSEL(TOPCRU, (reg) + 2),                                             \
		 .mux_width = 2,                                                                   \
		 .parents = {CLK_UART##n##_SRC, CLK_UART##n##_FRAC, XIN24M}},                      \
		RV1106_GATE(UART_TOP(n), CLK_UART##n, TOPCRU, (top) / 16, (top) % 16),             \
		RV1106_GATE(SCLK_UART##n, UART_TOP(n), PERICRU, (peri) / 16, (peri) % 16),         \
		RV1106_GATE(PCLK_UART##n, PCLK_PERI_ROOT, PERICRU, (apb) / 16, (apb) % 16)

static const struct cru_node nodes[] = {
	{.id = XIN24M, .type = FIXED, .fixed_hz = OSC_HZ},
	{.id = PLL_CPLL, .type = PLL, .sel_off = TOPCRU + 0x20, .mux_shift = 2},
	{.id = PLL_GPLL, .type = PLL, .sel_off = TOPCRU + 0x60, .mux_shift = 4},

	RV1106_COMPOSITE(CLK_50M_SRC, 0, 0, 1, true),
	RV1106_COMPOSITE(CLK_100M_SRC, 0, 6, 2, true),
	{.id = PCLK_PERI_ROOT,
	 .type = BRANCH,
	 .critical = true,
	 .parents = {CLK_100M_SRC, CLK_50M_SRC, XIN24M},
	 .sel_off = CLKSEL(PERICRU, 1),
	 .mux_width = 2,
	 GATE_FIELDS(PERICRU, 0, 0)},

	RV1106_UART(0, 5, 0, 13, 110, 107),
	RV1106_UART(1, 7, 2, 16, 114, 111),
	RV1106_UART(2, 9, 2, 19, 38, 35),
	RV1106_UART(3, 11, 2, 22, 42, 39),
	RV1106_UART(4, 13, 2, 25, 46, 43),
	RV1106_UART(5, 15, 2, 28, 50, 47),

	/* The MCU HAL only specifies the gate. Its parent rate is unknown. */
	RV1106_GATE(PCLK_INTMUX, 0, CORECRU, 1, 9),
};

static const struct cru_node *lookup(uintptr_t id)
{
	for (size_t i = 0; i < ARRAY_SIZE(nodes); i++) {
		if (nodes[i].id == id) {
			return &nodes[i];
		}
	}

	return NULL;
}

/* High half selects the writable bits in gate and integer selector registers. */
static void write_masked(mm_reg_t base, uint32_t off, uint32_t mask, uint32_t value)
{
	sys_write32((mask << 16) | (value & mask), base + off);
}

static void gate_write(mm_reg_t base, const struct cru_node *node, bool enable)
{
	uint32_t bit = BIT(node->gate_shift);

	write_masked(base, node->gate_off, bit, enable ? 0U : bit);
}

struct clock_path {
	const struct cru_node *nodes[MAX_DEPTH];
	uint32_t values[MAX_DEPTH];
	size_t count;
};

/* Resolve the entire path before touching any gates. Zero denotes no parent. */
static int resolve_path(mm_reg_t base, const struct cru_node *node, struct clock_path *path)
{
	path->count = 0;
	while (node != NULL) {
		uint32_t val = 0;
		uint32_t sel = 0;

		if (path->count == MAX_DEPTH) {
			return -ELOOP;
		}
		if (node->type != PLL && node->sel_off != 0U) {
			val = sys_read32(base + node->sel_off);
			sel = (val >> node->mux_shift) & BIT_MASK(node->mux_width);
			if (sel >= ARRAY_SIZE(node->parents)) {
				return -EIO;
			}
		}
		path->nodes[path->count] = node;
		path->values[path->count++] = val;
		if (node->parents[sel] == 0U) {
			return 0;
		}
		node = lookup(node->parents[sel]);
	}

	return -EINVAL;
}

static int enable_path(mm_reg_t base, const struct cru_node *node)
{
	struct clock_path path;
	int ret = resolve_path(base, node, &path);

	if (ret != 0) {
		return ret;
	}
	while (path.count > 0U) {
		node = path.nodes[--path.count];
		if (node->gate_off != 0U) {
			gate_write(base, node, true);
		}
	}
	return 0;
}

static int pll_rate(mm_reg_t base, const struct cru_node *node, uint32_t *rate)
{
	uint32_t mode = (sys_read32(base + PLL_MODE) >> node->mux_shift) & 3U;
	mm_reg_t pll = base + node->sel_off;

	switch (mode) {
	case 0:
		*rate = OSC_HZ;
		return 0;
	case 1:
		break;
	case 2:
		*rate = 32768U;
		return 0;
	default:
		return -EIO;
	}

	uint32_t con0 = sys_read32(pll);
	uint32_t con1 = sys_read32(pll + 4);
	uint32_t fbdiv = FIELD_GET(GENMASK(11, 0), con0);
	uint32_t refdiv = FIELD_GET(GENMASK(5, 0), con1);
	uint32_t post1 = FIELD_GET(GENMASK(14, 12), con0);
	uint32_t post2 = FIELD_GET(GENMASK(8, 6), con1);
	uint32_t divisor = refdiv * post1 * post2;
	uint64_t hz = (uint64_t)OSC_HZ * fbdiv;

	if (divisor == 0U || fbdiv == 0U || (con1 & BIT(13)) != 0U) {
		return -EIO;
	}
	if ((con1 & BIT(12)) == 0U) {
		uint32_t frac = sys_read32(pll + 8) & BIT_MASK(24);

		hz += ((uint64_t)OSC_HZ * frac) >> 24;
	}
	hz /= divisor;
	if (hz > UINT32_MAX) {
		return -ERANGE;
	}
	*rate = hz;
	return 0;
}

static int node_rate(mm_reg_t base, const struct cru_node *node, uint32_t *rate)
{
	struct clock_path path;
	uint32_t hz = 0;
	int ret = resolve_path(base, node, &path);

	if (ret != 0) {
		return ret;
	}
	while (path.count > 0U) {
		uint32_t val = path.values[--path.count];

		node = path.nodes[path.count];
		switch (node->type) {
		case FIXED:
			hz = node->fixed_hz;
			break;
		case PLL:
			ret = pll_rate(base, node, &hz);
			if (ret != 0) {
				return ret;
			}
			break;
		case FRAC:
			if ((val >> 16) == 0U || (val >> 16) > (val & UINT16_MAX)) {
				return -EIO;
			}
			hz = (uint64_t)hz * (val >> 16) / (val & UINT16_MAX);
			break;
		default:
			hz /= 1U + ((val >> node->div_shift) & BIT_MASK(node->div_width));
			break;
		}
	}
	if (hz == 0U) {
		return -ENOTSUP;
	}
	*rate = hz;
	return 0;
}

struct rate_plan {
	uint32_t source;
	uint32_t divisor;
	uint32_t fraction;
};

/* Prefer exact integer division. Otherwise use a reduced 16:16 ratio. */
static int plan_rate(mm_reg_t base, const struct cru_node *src, uint32_t hz, struct rate_plan *plan)
{
	for (size_t i = 0; i < BIT(src->mux_width); i++) {
		uint32_t parent;
		int ret = node_rate(base, lookup(src->parents[i]), &parent);

		if (ret != 0 || parent < hz) {
			continue;
		}
		if (parent % hz == 0U && parent / hz <= BIT(src->div_width)) {
			*plan = (struct rate_plan){.source = i, .divisor = parent / hz};
			return 0;
		}
		if (plan->fraction != 0U) {
			continue;
		}

		/* An integer predivider can bring a long denominator into 16 bits. */
		for (uint32_t divisor = 1U;
		     divisor <= BIT(src->div_width) && parent / divisor >= hz; divisor++) {
			uint32_t input = parent / divisor;
			uint32_t gcd;

			if (parent % divisor != 0U) {
				continue;
			}
			gcd = sys_gcd_u(hz, input);
			if (input / gcd <= UINT16_MAX) {
				plan->source = i;
				plan->divisor = divisor;
				plan->fraction = ((hz / gcd) << 16) | (input / gcd);
				break;
			}
		}
	}

	return plan->fraction != 0U ? 0 : -ERANGE;
}

/* Only the peripheral's local divider and mux may change, never the PLLs. */
static int program_rate(mm_reg_t base, const struct cru_node *leaf, uint32_t hz)
{
	const struct cru_node *mux = leaf;
	const struct cru_node *src;
	const struct cru_node *frac;
	struct rate_plan plan = {0};
	uint32_t select = 2U;
	int ret;

	/* Skip pure gates without consulting the old mux selection. */
	for (size_t i = 0; i < MAX_DEPTH; i++) {
		if (mux == NULL || mux->critical) {
			return -EPERM;
		}
		if (mux->type != BRANCH || mux->mux_width != 0U || mux->div_width != 0U) {
			break;
		}
		mux = lookup(mux->parents[0]);
	}
	if (mux == NULL || mux->type != FRAC_MUX) {
		return -ENOTSUP;
	}

	src = lookup(mux->parents[0]);
	frac = lookup(mux->parents[1]);
	if (src == NULL || frac == NULL) {
		return -EINVAL;
	}
	if (hz != OSC_HZ) {
		uint32_t mask = (BIT_MASK(src->mux_width) << src->mux_shift) |
				(BIT_MASK(src->div_width) << src->div_shift);

		ret = plan_rate(base, src, hz, &plan);
		if (ret != 0) {
			return ret;
		}
		write_masked(base, src->sel_off, mask,
			     (plan.source << src->mux_shift) |
				     ((plan.divisor - 1U) << src->div_shift));
		select = 0U;
		if (plan.fraction != 0U) {
			/* Fraction registers use the entire word, without write enables. */
			sys_write32(plan.fraction, base + frac->sel_off);
			select = 1U;
		}
		/* Prepare the new parent before switching a live output. */
		if ((sys_read32(base + leaf->gate_off) & BIT(leaf->gate_shift)) == 0U) {
			ret = enable_path(base, select == 0U ? src : frac);
			if (ret != 0) {
				return ret;
			}
		}
	}
	write_masked(base, mux->sel_off, BIT_MASK(mux->mux_width) << mux->mux_shift,
		     select << mux->mux_shift);
	return 0;
}

#define CRU_NODE DT_DRV_INST(0)
#define CHECK_PROVIDER(node, prop, i)                                                              \
	BUILD_ASSERT(DT_SAME_NODE(node, DT_PHANDLE_BY_IDX(node, prop, i)),                         \
		     "Assigned clocks must belong to the RV1106 CRU");

BUILD_ASSERT(DT_INST_PROP_LEN_OR(0, rockchip_assigned_clocks, 0) ==
		     DT_INST_PROP_LEN_OR(0, rockchip_assigned_clock_rates, 0),
	     "Each assigned clock requires an initial rate");

struct clock_assignment {
	uint32_t id;
	uint32_t hz;
};

#define ASSIGNMENT(node, prop, i)                                                                  \
	{DT_PHA_BY_IDX(node, prop, i, clkid),                                                      \
	 DT_PROP_BY_IDX(node, rockchip_assigned_clock_rates, i)},

#if DT_NODE_HAS_PROP(CRU_NODE, rockchip_assigned_clocks)
DT_FOREACH_PROP_ELEM(CRU_NODE, rockchip_assigned_clocks, CHECK_PROVIDER)
#endif

static const struct clock_assignment assignments[] = {
#if DT_NODE_HAS_PROP(CRU_NODE, rockchip_assigned_clocks)
	DT_FOREACH_PROP_ELEM(CRU_NODE, rockchip_assigned_clocks, ASSIGNMENT)
#endif
};

static const struct cru_node *public_clock(clock_control_subsys_t sys)
{
	uintptr_t id = (uintptr_t)sys;

	return id < INTERNAL_BASE ? lookup(id) : NULL;
}

static int rv1106_clock_on(const struct device *dev, clock_control_subsys_t sys)
{
	const struct cru_node *node = public_clock(sys);
	int ret;

	if (node == NULL) {
		return -EINVAL;
	}
	if (node->gate_off == 0U) {
		return -ENOTSUP;
	}
	K_SPINLOCK(&cru_lock) {
		ret = enable_path(DEVICE_MMIO_TOPLEVEL_GET(cru), node);
	}
	return ret;
}

static int rv1106_clock_off(const struct device *dev, clock_control_subsys_t sys)
{
	const struct cru_node *node = public_clock(sys);

	if (node == NULL) {
		return -EINVAL;
	}
	if (node->critical) {
		return -EPERM;
	}
	if (node->gate_off == 0U) {
		return -ENOTSUP;
	}
	/* Other users, including Linux, may still depend on upstream gates. */
	K_SPINLOCK(&cru_lock) {
		gate_write(DEVICE_MMIO_TOPLEVEL_GET(cru), node, false);
	}
	return 0;
}

static int rv1106_clock_get_rate(const struct device *dev, clock_control_subsys_t sys,
				 uint32_t *rate)
{
	const struct cru_node *node = public_clock(sys);
	int ret;

	if (node == NULL || rate == NULL) {
		return -EINVAL;
	}
	K_SPINLOCK(&cru_lock) {
		ret = node_rate(DEVICE_MMIO_TOPLEVEL_GET(cru), node, rate);
	}
	return ret;
}

static int rv1106_clock_set_rate(const struct device *dev, clock_control_subsys_t sys,
				 clock_control_subsys_rate_t rate)
{
	const struct cru_node *node = public_clock(sys);
	uintptr_t hz = (uintptr_t)rate;
	int ret;

	if (node == NULL || hz == 0U || hz > UINT32_MAX) {
		return -EINVAL;
	}
	/* Only the board's explicitly assigned outputs may be reprogrammed. */
	for (size_t i = 0; i < ARRAY_SIZE(assignments); i++) {
		if (assignments[i].id == node->id) {
			K_SPINLOCK(&cru_lock) {
				ret = program_rate(DEVICE_MMIO_TOPLEVEL_GET(cru), node, hz);
			}
			return ret;
		}
	}
	return -EPERM;
}

static int rv1106_cru_init(const struct device *dev)
{
	DEVICE_MMIO_TOPLEVEL_MAP(cru, K_MEM_CACHE_NONE);

	for (size_t i = 0; i < ARRAY_SIZE(assignments); i++) {
		const struct clock_assignment *a = &assignments[i];
		const struct cru_node *node =
			public_clock((clock_control_subsys_t)(uintptr_t)a->id);
		int ret;

		if (node == NULL || node->gate_off == 0U) {
			return -EINVAL;
		}
		if (a->hz != 0U) {
			ret = program_rate(DEVICE_MMIO_TOPLEVEL_GET(cru), node, a->hz);
			if (ret != 0) {
				return ret;
			}
		}
	}
	return 0;
}

static DEVICE_API(clock_control, rv1106_cru_api) = {
	.on = rv1106_clock_on,
	.off = rv1106_clock_off,
	.get_rate = rv1106_clock_get_rate,
	.set_rate = rv1106_clock_set_rate,
};

DEVICE_DT_INST_DEFINE(0, rv1106_cru_init, NULL, NULL, NULL, PRE_KERNEL_1,
		      CONFIG_CLOCK_CONTROL_INIT_PRIORITY, &rv1106_cru_api);
