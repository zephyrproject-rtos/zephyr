/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 KylinSoft Corporation
 * SPDX-License-Identifier: Apache-2.0
 *
 * Rockchip RK3588 CRU clock controller.
 */

#define DT_DRV_COMPAT rockchip_rk3588_cru_clk

#include <stdint.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/rockchip_rk3588.h>
#include <zephyr/dt-bindings/clock/rk3588-cru.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(clock_control_rk3588_cru, CONFIG_CLOCK_CONTROL_LOG_LEVEL);

#define RK3588_CRU_PLL_CON(n)         ((n) * 4U)
#define RK3588_CRU_MODE_CON0          0x280U
#define RK3588_CRU_CLKSEL_CON(n)      (((n) * 4U) + 0x300U)
#define RK3588_CRU_CLKGATE_CON(n)     (((n) * 4U) + 0x800U)
#define RK3588_PMU1CRU_CLKGATE_CON(n) (((n) * 4U) + 0x30800U)

/*
 * CLKSEL_CON register index of a PMU1CRU node, for the row macros below: the
 * PMU1CRU is 0x30000 above the CRU, whose CLKSEL_CON registers are 32-bit.
 */
#define RK3588_PMU1CRU_CLKSEL_CON(n) ((n) + 0xC000U)

/*
 * Every clock the driver knows is one row of rk3588_cru_nodes. A row tells how
 * its rate is computed (type) and which parts or policies apply (flags);
 * the fields of an absent part are zero and never read. A row corresponds to
 * one entry of the clock table of Linux's clk-rk3588.c: a COMPOSITE there is a
 * row with mux, divider and gate, a GATE only carries the gate fields, a
 * COMPOSITE_NODIV has no divider, and a COMPOSITE_FRACMUX has the fractional
 * divider.
 */
enum rk3588_cru_node_type {
	RK3588_NODE_FIXED,    /* constant rate, fixed_hz */
	RK3588_NODE_EXTERNAL, /* external input, optional DT rate in fixed_hz */
	RK3588_NODE_PLL,      /* rate read from the PLL registers, rk3588_cru_plls */
	RK3588_NODE_CLKSEL,   /* rate from the parent selected in a CLKSEL_CON register */
};

enum rk3588_cru_flag {
	RK3588_CLK_MUX = BIT(0),      /* parent selector in a CLKSEL_CON register */
	RK3588_CLK_DIV = BIT(1),      /* programmable divider in a CLKSEL_CON register */
	RK3588_CLK_GATE = BIT(2),     /* gate in a CLKGATE_CON register */
	RK3588_CLK_CRITICAL = BIT(3), /* shared root, must stay enabled; only off() is refused */
	RK3588_CLK_FRAC = BIT(4),     /* fractional divider in a CLKSEL_CON register */
};

#define RK3588_CRU_MAX_PARENTS 5U
#define RK3588_CRU_MAX_DEPTH   6U

BUILD_ASSERT(RK3588_CRU_MAX_PARENTS >= 3U, "the UART selectors have three parents");

#define RK3588_DT_EXT_CLK_HZ(name)                                                                 \
	COND_CODE_1(DT_INST_CLOCKS_HAS_NAME(0, name),                                              \
		    (COND_CODE_1(DT_NODE_HAS_STATUS_OKAY(DT_INST_CLOCKS_CTLR_BY_NAME(0, name)),    \
				 (DT_PROP_OR(DT_INST_CLOCKS_CTLR_BY_NAME(0, name),                 \
					     clock_frequency, 0U)),                                \
				 (0U))),                                                           \
		    (0U))

struct rk3588_cru_node {
	uint16_t id;
	uint32_t gate_off; /* CLKGATE_CON offset, set with RK3588_CLK_GATE */
	uint32_t fixed_hz; /* set with RK3588_NODE_FIXED or optional RK3588_NODE_EXTERNAL */
	uint8_t type;
	uint8_t flags;
	uint16_t con; /* CLKSEL_CON index of the mux and divider */
	uint8_t sel_shift;
	uint8_t sel_width;
	uint8_t div_shift;
	uint8_t div_width;
	uint8_t gate_shift;
	uint8_t num_parents; /* parents selectable by the mux, at most one without */
	uint16_t parents[RK3588_CRU_MAX_PARENTS];
};

/*
 * Initializers of the node rows, one per combination of parts a clock offers.
 * The trailing arguments of the macros that take a parent list name the parents
 * in the order the selector encodes them. The parameters are named unlike the
 * fields they initialize, which the preprocessor would substitute as well.
 */
#define RK3588_FIXED(_id, _rate)                                                                   \
	{                                                                                          \
		.id = (_id),                                                                       \
		.type = RK3588_NODE_FIXED,                                                         \
		.fixed_hz = (_rate),                                                               \
	}

#define RK3588_EXTERNAL(_id, _rate)                                                                \
	{                                                                                          \
		.id = (_id),                                                                       \
		.type = RK3588_NODE_EXTERNAL,                                                      \
		.fixed_hz = (_rate),                                                               \
	}

#define RK3588_PLL(_id)                                                                            \
	{                                                                                          \
		.id = (_id),                                                                       \
		.type = RK3588_NODE_PLL,                                                           \
	}

#define RK3588_GATE(_id, _gate_off, _gate_shift)                                                   \
	{                                                                                          \
		.id = (_id),                                                                       \
		.type = RK3588_NODE_CLKSEL,                                                        \
		.flags = RK3588_CLK_GATE,                                                          \
		.gate_off = (_gate_off),                                                           \
		.gate_shift = (_gate_shift),                                                       \
	}

/* A gate that passes the rate of its single parent through unchanged. */
#define RK3588_GATE_FROM(_id, _parent, _gate_off, _gate_shift)                                     \
	{                                                                                          \
		.id = (_id),                                                                       \
		.type = RK3588_NODE_CLKSEL,                                                        \
		.flags = RK3588_CLK_GATE,                                                          \
		.num_parents = 1,                                                                  \
		.parents = {_parent},                                                              \
		.gate_off = (_gate_off),                                                           \
		.gate_shift = (_gate_shift),                                                       \
	}

/* A divider and a gate that pass the rate of their single parent. */
#define RK3588_DIV_GATE_FLAGS(_id, _con, _div_shift, _div_width, _gate_off, _gate_shift,           \
			      _extra_flags, _parent)                                               \
	{                                                                                          \
		.id = (_id),                                                                       \
		.type = RK3588_NODE_CLKSEL,                                                        \
		.flags = RK3588_CLK_DIV | RK3588_CLK_GATE | (_extra_flags),                        \
		.con = (_con),                                                                     \
		.div_shift = (_div_shift),                                                         \
		.div_width = (_div_width),                                                         \
		.num_parents = 1,                                                                  \
		.parents = {_parent},                                                              \
		.gate_off = (_gate_off),                                                           \
		.gate_shift = (_gate_shift),                                                       \
	}

#define RK3588_DIV_GATE_CRITICAL(_id, _con, _div_shift, _div_width, _gate_off, _gate_shift,        \
				 _parent)                                                          \
	RK3588_DIV_GATE_FLAGS(_id, _con, _div_shift, _div_width, _gate_off, _gate_shift,           \
			      RK3588_CLK_CRITICAL, _parent)

#define RK3588_MUX_GATE_FLAGS(_id, _con, _sel_shift, _sel_width, _gate_off, _gate_shift,           \
			      _extra_flags, ...)                                                   \
	{                                                                                          \
		.id = (_id),                                                                       \
		.type = RK3588_NODE_CLKSEL,                                                        \
		.flags = RK3588_CLK_MUX | RK3588_CLK_GATE | (_extra_flags),                        \
		.con = (_con),                                                                     \
		.sel_shift = (_sel_shift),                                                         \
		.sel_width = (_sel_width),                                                         \
		.num_parents = NUM_VA_ARGS(__VA_ARGS__),                                           \
		.parents = {__VA_ARGS__},                                                          \
		.gate_off = (_gate_off),                                                           \
		.gate_shift = (_gate_shift),                                                       \
	}

#define RK3588_MUX_GATE(_id, _con, _sel_shift, _sel_width, _gate_off, _gate_shift, ...)            \
	RK3588_MUX_GATE_FLAGS(_id, _con, _sel_shift, _sel_width, _gate_off, _gate_shift, 0U,       \
			      __VA_ARGS__)

#define RK3588_MUX_GATE_CRITICAL(_id, _con, _sel_shift, _sel_width, _gate_off, _gate_shift, ...)   \
	RK3588_MUX_GATE_FLAGS(_id, _con, _sel_shift, _sel_width, _gate_off, _gate_shift,           \
			      RK3588_CLK_CRITICAL, __VA_ARGS__)

#define RK3588_MUX_DIV_GATE_FLAGS(_id, _con, _sel_shift, _sel_width, _div_shift, _div_width,       \
				  _gate_off, _gate_shift, _extra_flags, ...)                       \
	{                                                                                          \
		.id = (_id),                                                                       \
		.type = RK3588_NODE_CLKSEL,                                                        \
		.flags = RK3588_CLK_MUX | RK3588_CLK_DIV | RK3588_CLK_GATE | (_extra_flags),       \
		.con = (_con),                                                                     \
		.sel_shift = (_sel_shift),                                                         \
		.sel_width = (_sel_width),                                                         \
		.div_shift = (_div_shift),                                                         \
		.div_width = (_div_width),                                                         \
		.num_parents = NUM_VA_ARGS(__VA_ARGS__),                                           \
		.parents = {__VA_ARGS__},                                                          \
		.gate_off = (_gate_off),                                                           \
		.gate_shift = (_gate_shift),                                                       \
	}

#define RK3588_MUX_DIV_GATE(_id, _con, _sel_shift, _sel_width, _div_shift, _div_width, _gate_off,  \
			    _gate_shift, ...)                                                      \
	RK3588_MUX_DIV_GATE_FLAGS(_id, _con, _sel_shift, _sel_width, _div_shift, _div_width,       \
				  _gate_off, _gate_shift, 0U, __VA_ARGS__)

#define RK3588_MUX_DIV_GATE_CRITICAL(_id, _con, _sel_shift, _sel_width, _div_shift, _div_width,    \
				     _gate_off, _gate_shift, ...)                                  \
	RK3588_MUX_DIV_GATE_FLAGS(_id, _con, _sel_shift, _sel_width, _div_shift, _div_width,       \
				  _gate_off, _gate_shift, RK3588_CLK_CRITICAL, __VA_ARGS__)

/* A parent selector without a gate or divider of its own. */
#define RK3588_MUX(_id, _con, _sel_shift, _sel_width, ...)                                         \
	{                                                                                          \
		.id = (_id),                                                                       \
		.type = RK3588_NODE_CLKSEL,                                                        \
		.flags = RK3588_CLK_MUX,                                                           \
		.con = (_con),                                                                     \
		.sel_shift = (_sel_shift),                                                         \
		.sel_width = (_sel_width),                                                         \
		.num_parents = NUM_VA_ARGS(__VA_ARGS__),                                           \
		.parents = {__VA_ARGS__},                                                          \
	}

/*
 * A fractional divider with a gate: the rate is parent * numerator / denominator,
 * with the numerator in the upper and the denominator in the lower 16 bits.
 */
#define RK3588_FRAC(_id, _con, _gate_off, _gate_shift, _parent)                                    \
	{                                                                                          \
		.id = (_id),                                                                       \
		.type = RK3588_NODE_CLKSEL,                                                        \
		.flags = RK3588_CLK_GATE | RK3588_CLK_FRAC,                                        \
		.con = (_con),                                                                     \
		.num_parents = 1,                                                                  \
		.parents = {_parent},                                                              \
		.gate_off = (_gate_off),                                                           \
		.gate_shift = (_gate_shift),                                                       \
	}

/*
 * A PLL runs at FIN * (m + k / 65536) / (p * 2^s), with m in PLL_CON0, p and s
 * in PLL_CON1 and the signed k in PLL_CON2. MODE_CON0 bypasses it to the
 * 24 MHz oscillator, or to the 32 kHz one in deep slow mode.
 */
#define RK3588_PLL_M_MASK      GENMASK(9, 0)
#define RK3588_PLL_P_MASK      GENMASK(5, 0)
#define RK3588_PLL_S_SHIFT     6U
#define RK3588_PLL_S_MASK      GENMASK(2, 0)
#define RK3588_PLL_K_MASK      GENMASK(15, 0)
#define RK3588_PLL_MODE_MASK   0x3U
#define RK3588_PLL_MODE_SLOW   0U
#define RK3588_PLL_MODE_NORMAL 1U
#define RK3588_XIN24M_HZ       MHZ(24)
#define RK3588_XIN32K_HZ       32768U

struct rk3588_cru_pll {
	uint16_t id;        /* identifier of the PLL node */
	uint16_t con;       /* index of its first PLL_CON register */
	uint8_t mode_shift; /* its mode bits in MODE_CON0 */
};

static const struct rk3588_cru_pll rk3588_cru_plls[] = {
	{.id = PLL_GPLL, .con = 112, .mode_shift = 2},
	{.id = PLL_CPLL, .con = 104, .mode_shift = 8},
	{.id = PLL_PPLL, .con = 0x2080, .mode_shift = 10}, /* PHP CRU, 0x8200 */
};

static const struct rk3588_cru_node rk3588_cru_nodes[] = {
	/*
	 * Rate sources. Linux registers the 50 MHz to 400 MHz taps as critical
	 * clocks: they feed many controllers and must stay enabled.
	 */
	RK3588_FIXED(RK3588_CRU_CLK_XIN24M, RK3588_XIN24M_HZ),
	RK3588_FIXED(RK3588_CRU_CLK_XIN32K, RK3588_XIN32K_HZ),
	RK3588_EXTERNAL(RK3588_CRU_CLK_GMAC0_PTPREF_IO, RK3588_DT_EXT_CLK_HZ(clk_gmac0_ptpref_io)),
	RK3588_EXTERNAL(RK3588_CRU_CLK_GMAC1_PTPREF_IO, RK3588_DT_EXT_CLK_HZ(clk_gmac1_ptpref_io)),
	RK3588_PLL(PLL_GPLL),
	RK3588_PLL(PLL_CPLL),
	RK3588_PLL(PLL_PPLL),
	RK3588_MUX_DIV_GATE_CRITICAL(CLK_50M_SRC, 0, 5, 1, 0, 5, RK3588_CRU_CLKGATE_CON(0), 0,
				     PLL_GPLL, PLL_CPLL),
	RK3588_MUX_DIV_GATE_CRITICAL(CLK_100M_SRC, 0, 11, 1, 6, 5, RK3588_CRU_CLKGATE_CON(0), 1,
				     PLL_GPLL, PLL_CPLL),
	RK3588_MUX_DIV_GATE_CRITICAL(CLK_150M_SRC, 1, 5, 1, 0, 5, RK3588_CRU_CLKGATE_CON(0), 2,
				     PLL_GPLL, PLL_CPLL),
	RK3588_MUX_DIV_GATE_CRITICAL(CLK_200M_SRC, 1, 11, 1, 6, 5, RK3588_CRU_CLKGATE_CON(0), 3,
				     PLL_GPLL, PLL_CPLL),
	RK3588_MUX_DIV_GATE_CRITICAL(CLK_400M_SRC, 3, 11, 1, 6, 5, RK3588_CRU_CLKGATE_CON(0), 7,
				     PLL_GPLL, PLL_CPLL),

	/* GPIO bank peripheral clocks and 24 MHz or 32 kHz debounce clocks */
	RK3588_GATE(PCLK_GPIO1, RK3588_CRU_CLKGATE_CON(16), 14),
	RK3588_MUX_DIV_GATE(DBCLK_GPIO1, 60, 8, 1, 3, 5, RK3588_CRU_CLKGATE_CON(16), 15,
			    RK3588_CRU_CLK_XIN24M, RK3588_CRU_CLK_XIN32K),
	RK3588_GATE(PCLK_GPIO2, RK3588_CRU_CLKGATE_CON(17), 0),
	RK3588_MUX_DIV_GATE(DBCLK_GPIO2, 60, 14, 1, 9, 5, RK3588_CRU_CLKGATE_CON(17), 1,
			    RK3588_CRU_CLK_XIN24M, RK3588_CRU_CLK_XIN32K),
	RK3588_GATE(PCLK_GPIO3, RK3588_CRU_CLKGATE_CON(17), 2),
	RK3588_MUX_DIV_GATE(DBCLK_GPIO3, 61, 5, 1, 0, 5, RK3588_CRU_CLKGATE_CON(17), 3,
			    RK3588_CRU_CLK_XIN24M, RK3588_CRU_CLK_XIN32K),
	RK3588_GATE(PCLK_GPIO4, RK3588_CRU_CLKGATE_CON(17), 4),
	RK3588_MUX_DIV_GATE(DBCLK_GPIO4, 61, 11, 1, 6, 5, RK3588_CRU_CLKGATE_CON(17), 5,
			    RK3588_CRU_CLK_XIN24M, RK3588_CRU_CLK_XIN32K),
	RK3588_GATE(PCLK_GPIO0, RK3588_PMU1CRU_CLKGATE_CON(5), 5),
	RK3588_MUX_GATE(DBCLK_GPIO0, RK3588_PMU1CRU_CLKSEL_CON(17), 0, 1,
			RK3588_PMU1CRU_CLKGATE_CON(5), 6, RK3588_CRU_CLK_XIN24M,
			RK3588_CRU_CLK_XIN32K),

	/* I2C controllers: bus gate, and a rate mux between the fixed taps */
	RK3588_GATE(PCLK_I2C1, RK3588_CRU_CLKGATE_CON(10), 8),
	RK3588_GATE(PCLK_I2C2, RK3588_CRU_CLKGATE_CON(10), 9),
	RK3588_GATE(PCLK_I2C3, RK3588_CRU_CLKGATE_CON(10), 10),
	RK3588_GATE(PCLK_I2C4, RK3588_CRU_CLKGATE_CON(10), 11),
	RK3588_GATE(PCLK_I2C5, RK3588_CRU_CLKGATE_CON(10), 12),
	RK3588_GATE(PCLK_I2C6, RK3588_CRU_CLKGATE_CON(10), 13),
	RK3588_GATE(PCLK_I2C7, RK3588_CRU_CLKGATE_CON(10), 14),
	RK3588_GATE(PCLK_I2C8, RK3588_CRU_CLKGATE_CON(10), 15),
	RK3588_MUX_GATE(CLK_I2C1, 38, 6, 1, RK3588_CRU_CLKGATE_CON(11), 0, CLK_200M_SRC,
			CLK_100M_SRC),
	RK3588_MUX_GATE(CLK_I2C2, 38, 7, 1, RK3588_CRU_CLKGATE_CON(11), 1, CLK_200M_SRC,
			CLK_100M_SRC),
	RK3588_MUX_GATE(CLK_I2C3, 38, 8, 1, RK3588_CRU_CLKGATE_CON(11), 2, CLK_200M_SRC,
			CLK_100M_SRC),
	RK3588_MUX_GATE(CLK_I2C4, 38, 9, 1, RK3588_CRU_CLKGATE_CON(11), 3, CLK_200M_SRC,
			CLK_100M_SRC),
	RK3588_MUX_GATE(CLK_I2C5, 38, 10, 1, RK3588_CRU_CLKGATE_CON(11), 4, CLK_200M_SRC,
			CLK_100M_SRC),
	RK3588_MUX_GATE(CLK_I2C6, 38, 11, 1, RK3588_CRU_CLKGATE_CON(11), 5, CLK_200M_SRC,
			CLK_100M_SRC),
	RK3588_MUX_GATE(CLK_I2C7, 38, 12, 1, RK3588_CRU_CLKGATE_CON(11), 6, CLK_200M_SRC,
			CLK_100M_SRC),
	RK3588_MUX_GATE(CLK_I2C8, 38, 13, 1, RK3588_CRU_CLKGATE_CON(11), 7, CLK_200M_SRC,
			CLK_100M_SRC),

	/* PWM controllers and their 24 MHz capture gates */
	RK3588_GATE(PCLK_PWM1, RK3588_CRU_CLKGATE_CON(15), 3),
	RK3588_MUX_GATE(CLK_PWM1, 59, 12, 2, RK3588_CRU_CLKGATE_CON(15), 4, CLK_100M_SRC,
			CLK_50M_SRC, RK3588_CRU_CLK_XIN24M),
	RK3588_GATE_FROM(CLK_PWM1_CAPTURE, RK3588_CRU_CLK_XIN24M, RK3588_CRU_CLKGATE_CON(15), 5),
	RK3588_GATE(PCLK_PWM2, RK3588_CRU_CLKGATE_CON(15), 6),
	RK3588_MUX_GATE(CLK_PWM2, 59, 14, 2, RK3588_CRU_CLKGATE_CON(15), 7, CLK_100M_SRC,
			CLK_50M_SRC, RK3588_CRU_CLK_XIN24M),
	RK3588_GATE_FROM(CLK_PWM2_CAPTURE, RK3588_CRU_CLK_XIN24M, RK3588_CRU_CLKGATE_CON(15), 8),
	RK3588_GATE(PCLK_PWM3, RK3588_CRU_CLKGATE_CON(15), 9),
	RK3588_MUX_GATE(CLK_PWM3, 60, 0, 2, RK3588_CRU_CLKGATE_CON(15), 10, CLK_100M_SRC,
			CLK_50M_SRC, RK3588_CRU_CLK_XIN24M),
	RK3588_GATE_FROM(CLK_PWM3_CAPTURE, RK3588_CRU_CLK_XIN24M, RK3588_CRU_CLKGATE_CON(15), 11),

	/* SARADC controller */
	RK3588_GATE(PCLK_SARADC, RK3588_CRU_CLKGATE_CON(11), 14),
	RK3588_MUX_DIV_GATE(CLK_SARADC, 40, 14, 1, 6, 8, RK3588_CRU_CLKGATE_CON(11), 15, PLL_GPLL,
			    RK3588_CRU_CLK_XIN24M),

	/* SPI controllers: a mux over the fixed taps, without a divider */
	RK3588_GATE(PCLK_SPI0, RK3588_CRU_CLKGATE_CON(14), 6),
	RK3588_GATE(PCLK_SPI1, RK3588_CRU_CLKGATE_CON(14), 7),
	RK3588_GATE(PCLK_SPI2, RK3588_CRU_CLKGATE_CON(14), 8),
	RK3588_GATE(PCLK_SPI3, RK3588_CRU_CLKGATE_CON(14), 9),
	RK3588_GATE(PCLK_SPI4, RK3588_CRU_CLKGATE_CON(14), 10),
	RK3588_MUX_GATE(CLK_SPI0, 59, 2, 2, RK3588_CRU_CLKGATE_CON(14), 11, CLK_200M_SRC,
			CLK_150M_SRC, RK3588_CRU_CLK_XIN24M),
	RK3588_MUX_GATE(CLK_SPI1, 59, 4, 2, RK3588_CRU_CLKGATE_CON(14), 12, CLK_200M_SRC,
			CLK_150M_SRC, RK3588_CRU_CLK_XIN24M),
	RK3588_MUX_GATE(CLK_SPI2, 59, 6, 2, RK3588_CRU_CLKGATE_CON(14), 13, CLK_200M_SRC,
			CLK_150M_SRC, RK3588_CRU_CLK_XIN24M),
	RK3588_MUX_GATE(CLK_SPI3, 59, 8, 2, RK3588_CRU_CLKGATE_CON(14), 14, CLK_200M_SRC,
			CLK_150M_SRC, RK3588_CRU_CLK_XIN24M),
	RK3588_MUX_GATE(CLK_SPI4, 59, 10, 2, RK3588_CRU_CLKGATE_CON(14), 15, CLK_200M_SRC,
			CLK_150M_SRC, RK3588_CRU_CLK_XIN24M),

	/*
	 * UART controllers: the source mux/divider, its fractional divider, the
	 * selector between the two and the oscillator, and the SCLK gate.
	 */
	RK3588_GATE(PCLK_UART1, RK3588_CRU_CLKGATE_CON(12), 2),
	RK3588_GATE(PCLK_UART2, RK3588_CRU_CLKGATE_CON(12), 3),
	RK3588_GATE(PCLK_UART3, RK3588_CRU_CLKGATE_CON(12), 4),
	RK3588_GATE(PCLK_UART4, RK3588_CRU_CLKGATE_CON(12), 5),
	RK3588_GATE(PCLK_UART5, RK3588_CRU_CLKGATE_CON(12), 6),
	RK3588_GATE(PCLK_UART6, RK3588_CRU_CLKGATE_CON(12), 7),
	RK3588_GATE(PCLK_UART7, RK3588_CRU_CLKGATE_CON(12), 8),
	RK3588_GATE(PCLK_UART8, RK3588_CRU_CLKGATE_CON(12), 9),
	RK3588_GATE(PCLK_UART9, RK3588_CRU_CLKGATE_CON(12), 10),
	RK3588_MUX_DIV_GATE(CLK_UART1_SRC, 41, 14, 1, 9, 5, RK3588_CRU_CLKGATE_CON(12), 11,
			    PLL_GPLL, PLL_CPLL),
	RK3588_FRAC(CLK_UART1_FRAC, 42, RK3588_CRU_CLKGATE_CON(12), 12, CLK_UART1_SRC),
	RK3588_MUX(CLK_UART1, 43, 0, 2, CLK_UART1_SRC, CLK_UART1_FRAC, RK3588_CRU_CLK_XIN24M),
	RK3588_GATE_FROM(SCLK_UART1, CLK_UART1, RK3588_CRU_CLKGATE_CON(12), 13),
	RK3588_MUX_DIV_GATE(CLK_UART2_SRC, 43, 7, 1, 2, 5, RK3588_CRU_CLKGATE_CON(12), 14, PLL_GPLL,
			    PLL_CPLL),
	RK3588_FRAC(CLK_UART2_FRAC, 44, RK3588_CRU_CLKGATE_CON(12), 15, CLK_UART2_SRC),
	RK3588_MUX(CLK_UART2, 45, 0, 2, CLK_UART2_SRC, CLK_UART2_FRAC, RK3588_CRU_CLK_XIN24M),
	RK3588_GATE_FROM(SCLK_UART2, CLK_UART2, RK3588_CRU_CLKGATE_CON(13), 0),
	RK3588_MUX_DIV_GATE(CLK_UART3_SRC, 45, 7, 1, 2, 5, RK3588_CRU_CLKGATE_CON(13), 1, PLL_GPLL,
			    PLL_CPLL),
	RK3588_FRAC(CLK_UART3_FRAC, 46, RK3588_CRU_CLKGATE_CON(13), 2, CLK_UART3_SRC),
	RK3588_MUX(CLK_UART3, 47, 0, 2, CLK_UART3_SRC, CLK_UART3_FRAC, RK3588_CRU_CLK_XIN24M),
	RK3588_GATE_FROM(SCLK_UART3, CLK_UART3, RK3588_CRU_CLKGATE_CON(13), 3),
	RK3588_MUX_DIV_GATE(CLK_UART4_SRC, 47, 7, 1, 2, 5, RK3588_CRU_CLKGATE_CON(13), 4, PLL_GPLL,
			    PLL_CPLL),
	RK3588_FRAC(CLK_UART4_FRAC, 48, RK3588_CRU_CLKGATE_CON(13), 5, CLK_UART4_SRC),
	RK3588_MUX(CLK_UART4, 49, 0, 2, CLK_UART4_SRC, CLK_UART4_FRAC, RK3588_CRU_CLK_XIN24M),
	RK3588_GATE_FROM(SCLK_UART4, CLK_UART4, RK3588_CRU_CLKGATE_CON(13), 6),
	RK3588_MUX_DIV_GATE(CLK_UART5_SRC, 49, 7, 1, 2, 5, RK3588_CRU_CLKGATE_CON(13), 7, PLL_GPLL,
			    PLL_CPLL),
	RK3588_FRAC(CLK_UART5_FRAC, 50, RK3588_CRU_CLKGATE_CON(13), 8, CLK_UART5_SRC),
	RK3588_MUX(CLK_UART5, 51, 0, 2, CLK_UART5_SRC, CLK_UART5_FRAC, RK3588_CRU_CLK_XIN24M),
	RK3588_GATE_FROM(SCLK_UART5, CLK_UART5, RK3588_CRU_CLKGATE_CON(13), 9),
	RK3588_MUX_DIV_GATE(CLK_UART6_SRC, 51, 7, 1, 2, 5, RK3588_CRU_CLKGATE_CON(13), 10, PLL_GPLL,
			    PLL_CPLL),
	RK3588_FRAC(CLK_UART6_FRAC, 52, RK3588_CRU_CLKGATE_CON(13), 11, CLK_UART6_SRC),
	RK3588_MUX(CLK_UART6, 53, 0, 2, CLK_UART6_SRC, CLK_UART6_FRAC, RK3588_CRU_CLK_XIN24M),
	RK3588_GATE_FROM(SCLK_UART6, CLK_UART6, RK3588_CRU_CLKGATE_CON(13), 12),
	RK3588_MUX_DIV_GATE(CLK_UART7_SRC, 53, 7, 1, 2, 5, RK3588_CRU_CLKGATE_CON(13), 13, PLL_GPLL,
			    PLL_CPLL),
	RK3588_FRAC(CLK_UART7_FRAC, 54, RK3588_CRU_CLKGATE_CON(13), 14, CLK_UART7_SRC),
	RK3588_MUX(CLK_UART7, 55, 0, 2, CLK_UART7_SRC, CLK_UART7_FRAC, RK3588_CRU_CLK_XIN24M),
	RK3588_GATE_FROM(SCLK_UART7, CLK_UART7, RK3588_CRU_CLKGATE_CON(13), 15),
	RK3588_MUX_DIV_GATE(CLK_UART8_SRC, 55, 7, 1, 2, 5, RK3588_CRU_CLKGATE_CON(14), 0, PLL_GPLL,
			    PLL_CPLL),
	RK3588_FRAC(CLK_UART8_FRAC, 56, RK3588_CRU_CLKGATE_CON(14), 1, CLK_UART8_SRC),
	RK3588_MUX(CLK_UART8, 57, 0, 2, CLK_UART8_SRC, CLK_UART8_FRAC, RK3588_CRU_CLK_XIN24M),
	RK3588_GATE_FROM(SCLK_UART8, CLK_UART8, RK3588_CRU_CLKGATE_CON(14), 2),
	RK3588_MUX_DIV_GATE(CLK_UART9_SRC, 57, 7, 1, 2, 5, RK3588_CRU_CLKGATE_CON(14), 3, PLL_GPLL,
			    PLL_CPLL),
	RK3588_FRAC(CLK_UART9_FRAC, 58, RK3588_CRU_CLKGATE_CON(14), 4, CLK_UART9_SRC),
	RK3588_MUX(CLK_UART9, 59, 0, 2, CLK_UART9_SRC, CLK_UART9_FRAC, RK3588_CRU_CLK_XIN24M),
	RK3588_GATE_FROM(SCLK_UART9, CLK_UART9, RK3588_CRU_CLKGATE_CON(14), 5),

	/* Watchdog timer: bus clock; the timer clock is an SCMI clock */
	RK3588_GATE(PCLK_WDT0, RK3588_CRU_CLKGATE_CON(15), 0),

	/* Bus timers: a shared root mux and per-timer gates */
	RK3588_GATE(PCLK_BUSTIMER0, RK3588_CRU_CLKGATE_CON(15), 12),
	RK3588_GATE(PCLK_BUSTIMER1, RK3588_CRU_CLKGATE_CON(15), 13),
	RK3588_MUX_GATE_CRITICAL(CLK_BUS_TIMER_ROOT, 60, 2, 1, RK3588_CRU_CLKGATE_CON(15), 14,
				 RK3588_CRU_CLK_XIN24M, CLK_100M_SRC),
	RK3588_GATE_FROM(CLK_BUSTIMER0, CLK_BUS_TIMER_ROOT, RK3588_CRU_CLKGATE_CON(15), 15),
	RK3588_GATE_FROM(CLK_BUSTIMER1, CLK_BUS_TIMER_ROOT, RK3588_CRU_CLKGATE_CON(16), 0),
	RK3588_GATE_FROM(CLK_BUSTIMER2, CLK_BUS_TIMER_ROOT, RK3588_CRU_CLKGATE_CON(16), 1),
	RK3588_GATE_FROM(CLK_BUSTIMER3, CLK_BUS_TIMER_ROOT, RK3588_CRU_CLKGATE_CON(16), 2),
	RK3588_GATE_FROM(CLK_BUSTIMER4, CLK_BUS_TIMER_ROOT, RK3588_CRU_CLKGATE_CON(16), 3),
	RK3588_GATE_FROM(CLK_BUSTIMER5, CLK_BUS_TIMER_ROOT, RK3588_CRU_CLKGATE_CON(16), 4),
	RK3588_GATE_FROM(CLK_BUSTIMER6, CLK_BUS_TIMER_ROOT, RK3588_CRU_CLKGATE_CON(16), 5),
	RK3588_GATE_FROM(CLK_BUSTIMER7, CLK_BUS_TIMER_ROOT, RK3588_CRU_CLKGATE_CON(16), 6),
	RK3588_GATE_FROM(CLK_BUSTIMER8, CLK_BUS_TIMER_ROOT, RK3588_CRU_CLKGATE_CON(16), 7),
	RK3588_GATE_FROM(CLK_BUSTIMER9, CLK_BUS_TIMER_ROOT, RK3588_CRU_CLKGATE_CON(16), 8),
	RK3588_GATE_FROM(CLK_BUSTIMER10, CLK_BUS_TIMER_ROOT, RK3588_CRU_CLKGATE_CON(16), 9),
	RK3588_GATE_FROM(CLK_BUSTIMER11, CLK_BUS_TIMER_ROOT, RK3588_CRU_CLKGATE_CON(16), 10),

	/* eMMC controller: HCLK and ACLK come from unmodeled bus roots */
	RK3588_GATE(HCLK_EMMC, RK3588_CRU_CLKGATE_CON(31), 4),
	RK3588_GATE(ACLK_EMMC, RK3588_CRU_CLKGATE_CON(31), 5),
	RK3588_MUX_DIV_GATE(CCLK_EMMC, 77, 14, 2, 8, 6, RK3588_CRU_CLKGATE_CON(31), 6, PLL_GPLL,
			    PLL_CPLL, RK3588_CRU_CLK_XIN24M),
	RK3588_MUX_DIV_GATE(BCLK_EMMC, 78, 5, 1, 0, 5, RK3588_CRU_CLKGATE_CON(31), 7, PLL_GPLL,
			    PLL_CPLL),
	RK3588_GATE_FROM(TMCLK_EMMC, RK3588_CRU_CLK_XIN24M, RK3588_CRU_CLKGATE_CON(31), 8),

	/*
	 * Ethernet controller. Selector 1 of the PTP reference muxes is an
	 * external input whose frequency may be provided in devicetree, and the
	 * ACLK and PCLK of the controllers come from unmodeled bus roots.
	 */
	RK3588_MUX_DIV_GATE(MCLK_GMAC0_OUT, 15, 7, 1, 0, 7, RK3588_CRU_CLKGATE_CON(5), 3, PLL_GPLL,
			    PLL_CPLL),
	RK3588_MUX_DIV_GATE(CLK_GMAC0_PTP_REF, 81, 6, 1, 0, 6, RK3588_CRU_CLKGATE_CON(34), 10,
			    PLL_CPLL, RK3588_CRU_CLK_GMAC0_PTPREF_IO),
	RK3588_MUX_DIV_GATE(CLK_GMAC1_PTP_REF, 81, 13, 1, 7, 6, RK3588_CRU_CLKGATE_CON(34), 11,
			    PLL_CPLL, RK3588_CRU_CLK_GMAC1_PTPREF_IO),
	RK3588_MUX_DIV_GATE(CLK_GMAC_125M, 83, 15, 1, 8, 7, RK3588_CRU_CLKGATE_CON(35), 5, PLL_GPLL,
			    PLL_CPLL),
	RK3588_MUX_DIV_GATE(CLK_GMAC_50M, 84, 7, 1, 0, 7, RK3588_CRU_CLKGATE_CON(35), 6, PLL_GPLL,
			    PLL_CPLL),
	RK3588_GATE(PCLK_GMAC0, RK3588_CRU_CLKGATE_CON(32), 3),
	RK3588_GATE(PCLK_GMAC1, RK3588_CRU_CLKGATE_CON(32), 4),
	RK3588_GATE(ACLK_GMAC0, RK3588_CRU_CLKGATE_CON(32), 10),
	RK3588_GATE(ACLK_GMAC1, RK3588_CRU_CLKGATE_CON(32), 11),

	/*
	 * USB 3.0 OTG0 controller and its USB 2.0 PHY: the suspend and
	 * reference clocks run from the oscillator, the ACLK from an unmodeled
	 * root, and the PHY reference muxes the oscillator with PPLL.
	 */
	RK3588_GATE(ACLK_USB3OTG0, RK3588_CRU_CLKGATE_CON(42), 4),
	RK3588_GATE_FROM(SUSPEND_CLK_USB3OTG0, RK3588_CRU_CLK_XIN24M, RK3588_CRU_CLKGATE_CON(42),
			 5),
	RK3588_GATE_FROM(REF_CLK_USB3OTG0, RK3588_CRU_CLK_XIN24M, RK3588_CRU_CLKGATE_CON(42), 6),
	RK3588_MUX_DIV_GATE(CLK_USB2PHY_HDPTXRXPHY_REF, RK3588_PMU1CRU_CLKSEL_CON(14), 14, 1, 9, 5,
			    RK3588_PMU1CRU_CLKGATE_CON(4), 7, RK3588_CRU_CLK_XIN24M, PLL_PPLL),

	/*
	 * PMU1 CRU, the always-on domain of the PMU. Its 400M source is fed from
	 * the main CRU, the 100M and 50M taps divide it further, and the PMU1
	 * PWM that drives the ROCK 5B fan selects between them. The sources stay
	 * critical because PMU bus clocks that the driver does not model also
	 * derive from them.
	 */
	RK3588_MUX_DIV_GATE_CRITICAL(CLK_PMU1_400M_SRC, RK3588_PMU1CRU_CLKSEL_CON(1), 5, 1, 0, 5,
				     RK3588_PMU1CRU_CLKGATE_CON(0), 4, CLK_400M_SRC,
				     RK3588_CRU_CLK_XIN24M),
	RK3588_DIV_GATE_CRITICAL(CLK_PMU1_100M_SRC, RK3588_PMU1CRU_CLKSEL_CON(0), 4, 3,
				 RK3588_PMU1CRU_CLKGATE_CON(0), 1, CLK_PMU1_400M_SRC),
	RK3588_DIV_GATE_CRITICAL(CLK_PMU1_50M_SRC, RK3588_PMU1CRU_CLKSEL_CON(0), 0, 4,
				 RK3588_PMU1CRU_CLKGATE_CON(0), 0, CLK_PMU1_400M_SRC),
	RK3588_GATE(PCLK_PMU1PWM, RK3588_PMU1CRU_CLKGATE_CON(1), 12),
	RK3588_MUX_GATE(CLK_PMU1PWM, RK3588_PMU1CRU_CLKSEL_CON(2), 9, 2,
			RK3588_PMU1CRU_CLKGATE_CON(1), 13, CLK_PMU1_100M_SRC, CLK_PMU1_50M_SRC,
			RK3588_CRU_CLK_XIN24M),
	RK3588_GATE_FROM(CLK_PMU1PWM_CAPTURE, RK3588_CRU_CLK_XIN24M, RK3588_PMU1CRU_CLKGATE_CON(1),
			 14),
};

struct clock_control_rk3588_config {
	DEVICE_MMIO_ROM;
};

struct clock_control_rk3588_data {
	DEVICE_MMIO_RAM;
	struct k_spinlock lock;
};

static const struct rk3588_cru_node *rk3588_cru_node_lookup(uint16_t clk_id)
{
	for (size_t i = 0U; i < ARRAY_SIZE(rk3588_cru_nodes); i++) {
		if (rk3588_cru_nodes[i].id == clk_id) {
			return &rk3588_cru_nodes[i];
		}
	}

	return NULL;
}

static const struct rk3588_cru_node *rk3588_cru_subsys_lookup(clock_control_subsys_t sys)
{
	uintptr_t raw_id = (uintptr_t)sys;
	const struct rk3588_cru_node *node;

	if (raw_id > UINT16_MAX) {
		return NULL;
	}

	node = rk3588_cru_node_lookup((uint16_t)raw_id);
	if ((node == NULL) || (node->type == RK3588_NODE_FIXED) ||
	    (node->type == RK3588_NODE_EXTERNAL)) {
		return NULL;
	}

	return node;
}

static const struct rk3588_cru_pll *rk3588_cru_pll_lookup(uint16_t clk_id)
{
	for (size_t i = 0U; i < ARRAY_SIZE(rk3588_cru_plls); i++) {
		if (rk3588_cru_plls[i].id == clk_id) {
			return &rk3588_cru_plls[i];
		}
	}

	return NULL;
}

static void rk3588_cru_gate_write(mm_reg_t base, uint32_t gate_off, uint8_t gate_shift, bool enable)
{
	uint32_t val = BIT(gate_shift) << 16;

	if (!enable) {
		val |= BIT(gate_shift);
	}

	sys_write32(val, base + gate_off);
}

static bool rk3588_cru_gate_is_enabled(mm_reg_t base, const struct rk3588_cru_node *node)
{
	if ((node->flags & RK3588_CLK_GATE) == 0U) {
		return true;
	}

	return (sys_read32(base + node->gate_off) & BIT(node->gate_shift)) == 0U;
}

static uint32_t rk3588_cru_pll_get_rate(mm_reg_t base, const struct rk3588_cru_pll *pll)
{
	uint32_t mode =
		(sys_read32(base + RK3588_CRU_MODE_CON0) >> pll->mode_shift) & RK3588_PLL_MODE_MASK;
	uint32_t con1;
	uint32_t m;
	uint32_t p;
	uint32_t s;
	int16_t k;
	int64_t vco;

	if (mode == RK3588_PLL_MODE_SLOW) {
		return RK3588_XIN24M_HZ;
	}
	if (mode != RK3588_PLL_MODE_NORMAL) {
		return RK3588_XIN32K_HZ;
	}

	con1 = sys_read32(base + RK3588_CRU_PLL_CON(pll->con + 1U));
	p = con1 & RK3588_PLL_P_MASK;
	if (p == 0U) {
		return 0U;
	}

	m = sys_read32(base + RK3588_CRU_PLL_CON(pll->con)) & RK3588_PLL_M_MASK;
	s = (con1 >> RK3588_PLL_S_SHIFT) & RK3588_PLL_S_MASK;
	k = (int16_t)(sys_read32(base + RK3588_CRU_PLL_CON(pll->con + 2U)) & RK3588_PLL_K_MASK);

	vco = ((int64_t)RK3588_XIN24M_HZ * (((int64_t)m * 65536LL) + k)) / ((int64_t)p * 65536LL);
	if (vco <= 0) {
		return 0U;
	}

	return (uint32_t)((uint64_t)vco >> s);
}

/*
 * Resolve the currently selected parent of a CLKSEL node. Sets *parent to NULL
 * when the node has no modeled parent (a pure gate). Returns -EIO if the
 * hardware mux selector points outside the modeled parent list.
 */
static int rk3588_cru_node_get_parent(const struct rk3588_cru_node *node, uint32_t con,
				      const struct rk3588_cru_node **parent)
{
	uint32_t sel;

	if ((node->flags & RK3588_CLK_MUX) != 0U) {
		sel = (con >> node->sel_shift) & GENMASK(node->sel_width - 1U, 0);
		if (sel >= node->num_parents) {
			return -EIO;
		}
	} else if (node->num_parents == 1U) {
		sel = 0U;
	} else {
		*parent = NULL;
		return 0;
	}

	*parent = rk3588_cru_node_lookup(node->parents[sel]);
	if (*parent == NULL) {
		return -ENOTSUP;
	}

	return 0;
}

/*
 * Enable any gated parents along the currently selected parent chain before
 * enabling node itself. Returns an error if the selected mux input is invalid.
 */
static int rk3588_cru_node_enable(mm_reg_t base, const struct rk3588_cru_node *node)
{
	const struct rk3588_cru_node *chain[RK3588_CRU_MAX_DEPTH];
	uint8_t count = 0U;

	while (node->type == RK3588_NODE_CLKSEL) {
		const struct rk3588_cru_node *parent = NULL;
		uint32_t con = 0U;
		int ret;

		if (count >= RK3588_CRU_MAX_DEPTH) {
			return -EIO;
		}

		if ((node->flags & RK3588_CLK_MUX) != 0U) {
			con = sys_read32(base + RK3588_CRU_CLKSEL_CON(node->con));
		}

		ret = rk3588_cru_node_get_parent(node, con, &parent);
		if (ret != 0) {
			return ret;
		}

		chain[count] = node;
		count++;
		if (parent == NULL) {
			break;
		}
		node = parent;
	}

	while (count > 0U) {
		count--;
		if ((chain[count]->flags & RK3588_CLK_GATE) != 0U) {
			rk3588_cru_gate_write(base, chain[count]->gate_off,
					      chain[count]->gate_shift, true);
		}
	}

	return 0;
}

/*
 * Exact rate of node as num / den, following its parent chain up to
 * RK3588_CRU_MAX_DEPTH nodes. Without a mux a node passes the rate of its
 * single parent, if it has one, through unchanged. The divider and fraction
 * factors are carried into the result so that callers can round once.
 */
static int rk3588_cru_node_get_rate_frac(mm_reg_t base, const struct rk3588_cru_node *node,
					 uint64_t *num, uint64_t *den)
{
	uint32_t mults[RK3588_CRU_MAX_DEPTH];
	uint32_t divs[RK3588_CRU_MAX_DEPTH];
	const struct rk3588_cru_pll *pll;
	uint8_t depth = 0U;
	uint64_t cur_num = 0U;
	uint64_t cur_den = 1U;
	int ret = 0;

	while (node->type == RK3588_NODE_CLKSEL) {
		const struct rk3588_cru_node *parent = NULL;
		uint32_t con = 0U;
		uint32_t multiplier = 1U;
		uint32_t divisor = 1U;

		if (depth >= RK3588_CRU_MAX_DEPTH) {
			return -EIO;
		}

		if ((node->flags & (RK3588_CLK_MUX | RK3588_CLK_DIV | RK3588_CLK_FRAC)) != 0U) {
			con = sys_read32(base + RK3588_CRU_CLKSEL_CON(node->con));
		}

		ret = rk3588_cru_node_get_parent(node, con, &parent);
		if (ret != 0) {
			return ret;
		}
		if (parent == NULL) {
			return -ENOTSUP;
		}

		if ((node->flags & RK3588_CLK_DIV) != 0U) {
			uint32_t div_mask = GENMASK(node->div_width - 1U, 0);

			divisor = ((con >> node->div_shift) & div_mask) + 1U;
		}
		if ((node->flags & RK3588_CLK_FRAC) != 0U) {
			multiplier = con >> 16;
			divisor = con & GENMASK(15, 0);

			/* Like clk_fd_recalc_rate(): a zero fraction bypasses the divider. */
			if ((multiplier == 0U) || (divisor == 0U)) {
				multiplier = 1U;
				divisor = 1U;
			}
		}

		mults[depth] = multiplier;
		divs[depth] = divisor;
		depth++;
		node = parent;
	}

	switch (node->type) {
	case RK3588_NODE_FIXED:
		cur_num = node->fixed_hz;
		break;
	case RK3588_NODE_EXTERNAL:
		if (node->fixed_hz == 0U) {
			ret = -ENOTSUP;
		} else {
			cur_num = node->fixed_hz;
		}
		break;
	case RK3588_NODE_PLL:
		pll = rk3588_cru_pll_lookup(node->id);
		if (pll == NULL) {
			ret = -ENOTSUP;
		} else {
			cur_num = rk3588_cru_pll_get_rate(base, pll);
			if (cur_num == 0U) {
				ret = -EIO;
			}
		}
		break;
	default:
		ret = -EIO;
		break;
	}

	if (ret != 0) {
		return ret;
	}

	while (depth > 0U) {
		depth--;
		if (cur_num > (UINT64_MAX / mults[depth])) {
			return -ERANGE;
		}
		cur_num *= mults[depth];
		if (cur_den > (UINT64_MAX / divs[depth])) {
			return -ERANGE;
		}
		cur_den *= divs[depth];
	}

	*num = cur_num;
	*den = cur_den;

	return 0;
}

static int rk3588_cru_round_rate(uint64_t num, uint64_t den, uint32_t *rate)
{
	uint64_t rounded;

	if (den == 0U) {
		return -EIO;
	}
	if (num > (UINT64_MAX - (den / 2U))) {
		return -ERANGE;
	}

	rounded = (num + (den / 2U)) / den;
	if (rounded > UINT32_MAX) {
		return -ERANGE;
	}

	*rate = (uint32_t)rounded;

	return 0;
}

static int rk3588_cru_node_get_rate(mm_reg_t base, const struct rk3588_cru_node *node,
				    uint32_t *rate)
{
	uint64_t num;
	uint64_t den;
	int ret;

	ret = rk3588_cru_node_get_rate_frac(base, node, &num, &den);
	if (ret != 0) {
		return ret;
	}

	return rk3588_cru_round_rate(num, den, rate);
}

/*
 * Program the fractional divider so that the parent rate times the fraction
 * gives rate. The register holds the numerator in the high half and the
 * denominator in the low half, written together.
 */
static int rk3588_cru_node_set_frac(mm_reg_t base, const struct rk3588_cru_node *node,
				    uint32_t rate)
{
	const struct rk3588_cru_node *parent = NULL;
	uint64_t parent_num;
	uint64_t parent_den;
	uint64_t scaled;
	uint32_t divisor;
	uint32_t num;
	uint32_t den;
	int ret;

	ret = rk3588_cru_node_get_parent(node, 0U, &parent);
	if (ret != 0) {
		return ret;
	}
	if (parent == NULL) {
		return -ENOTSUP;
	}

	ret = rk3588_cru_node_get_rate_frac(base, parent, &parent_num, &parent_den);
	if (ret != 0) {
		return ret;
	}
	if ((parent_num == 0U) || (parent_den == 0U)) {
		return -EIO;
	}
	/* Nested fractional dividers exceed the 32-bit operands of sys_gcd(). */
	if (parent_num > UINT32_MAX) {
		return -ERANGE;
	}
	if (rate == 0U) {
		return -EINVAL;
	}

	/*
	 * The fractional divider can only divide: reject a rate above the parent.
	 * The division also keeps rate * parent_den within parent_num.
	 */
	if (parent_den > (parent_num / rate)) {
		return -EINVAL;
	}
	scaled = (uint64_t)rate * parent_den;

	divisor = sys_gcd((uint32_t)scaled, (uint32_t)parent_num);
	num = (uint32_t)scaled / divisor;
	den = (uint32_t)parent_num / divisor;
	if ((num > UINT16_MAX) || (den > UINT16_MAX)) {
		return -ERANGE;
	}

	if (rk3588_cru_gate_is_enabled(base, node)) {
		ret = rk3588_cru_node_enable(base, parent);
		if (ret != 0) {
			return ret;
		}
	}

	sys_write32((num << 16) | den, base + RK3588_CRU_CLKSEL_CON(node->con));

	return 0;
}

static bool rk3588_cru_find_assigned_parent(const uint32_t *pairs, size_t count, uint16_t clk_id,
					    uint32_t *parent_id)
{
	bool found = false;

	if (pairs == NULL) {
		return false;
	}

	for (size_t i = 0U; (i + 1U) < count; i += 2U) {
		if (pairs[i] == clk_id) {
			*parent_id = pairs[i + 1U];
			found = true;
		}
	}

	return found;
}

/*
 * Set rate on node: a selector without a divider or gate forwards to the
 * parent it already points at, a fractional divider is programmed directly,
 * and otherwise the parent and divider that come closest to rate without
 * exceeding it are selected. An explicitly assigned parent is kept when one
 * is supplied in assigned_parents.
 */
static int rk3588_cru_node_set_rate(mm_reg_t base, const struct rk3588_cru_node *node,
				    uint32_t rate, const uint32_t *assigned_parents,
				    size_t assigned_parent_count)
{
	const struct rk3588_cru_node *best_parent = NULL;
	uint32_t best_rate = 0U;
	uint32_t best_sel = 0U;
	uint32_t best_div = 0U;
	uint32_t mask = 0U;
	uint32_t val = 0U;
	uint8_t depth = 0U;
	bool parent_assigned;
	uint32_t assigned_parent = 0U;

	/*
	 * A selector without a divider or a gate of its own forwards the request
	 * to the parent it already points at, like CLK_SET_RATE_PARENT in Linux,
	 * and never switches source on its own.
	 */
	while ((node->type == RK3588_NODE_CLKSEL) && ((node->flags & RK3588_CLK_MUX) != 0U) &&
	       ((node->flags & (RK3588_CLK_DIV | RK3588_CLK_GATE)) == 0U)) {
		const struct rk3588_cru_node *parent = NULL;
		uint32_t con;
		int ret;

		if (depth >= RK3588_CRU_MAX_DEPTH) {
			return -EIO;
		}
		con = sys_read32(base + RK3588_CRU_CLKSEL_CON(node->con));
		ret = rk3588_cru_node_get_parent(node, con, &parent);
		if (ret != 0) {
			return ret;
		}
		if (parent == NULL) {
			return -ENOTSUP;
		}

		node = parent;
		depth++;
	}

	if ((node->type != RK3588_NODE_CLKSEL) ||
	    ((node->flags & (RK3588_CLK_MUX | RK3588_CLK_DIV | RK3588_CLK_FRAC)) == 0U)) {
		return -ENOTSUP;
	}
	if ((node->flags & RK3588_CLK_FRAC) != 0U) {
		return rk3588_cru_node_set_frac(base, node, rate);
	}

	parent_assigned = rk3588_cru_find_assigned_parent(assigned_parents, assigned_parent_count,
							  node->id, &assigned_parent);

	for (uint32_t sel = 0U; sel < node->num_parents; sel++) {
		const struct rk3588_cru_node *parent = rk3588_cru_node_lookup(node->parents[sel]);
		uint64_t parent_num;
		uint64_t parent_den;
		uint32_t div_max = 1U;
		uint64_t divisor;
		uint32_t candidate_rate;

		if (parent == NULL) {
			continue;
		}
		if (parent_assigned && (node->parents[sel] != assigned_parent)) {
			continue;
		}
		if ((rk3588_cru_node_get_rate_frac(base, parent, &parent_num, &parent_den) != 0) ||
		    (parent_num == 0U) || (parent_den == 0U)) {
			continue;
		}
		if ((node->flags & RK3588_CLK_DIV) != 0U) {
			div_max = BIT(node->div_width);
		}

		if (parent_den > (UINT64_MAX / (uint64_t)rate)) {
			divisor = 1U;
		} else {
			uint64_t scaled_rate = parent_den * (uint64_t)rate;

			if (parent_num <= scaled_rate) {
				divisor = 1U;
			} else {
				divisor = parent_num / scaled_rate;
				if ((divisor == 0U) || (parent_den > (UINT64_MAX / divisor)) ||
				    (rk3588_cru_round_rate(parent_num, parent_den * divisor,
							   &candidate_rate) != 0) ||
				    (candidate_rate > rate)) {
					divisor = DIV_ROUND_UP(parent_num, scaled_rate);
				}
			}
		}
		if ((divisor > div_max) || (parent_den > (UINT64_MAX / divisor))) {
			continue;
		}

		if (rk3588_cru_round_rate(parent_num, parent_den * divisor, &candidate_rate) != 0) {
			continue;
		}
		if ((candidate_rate <= best_rate) || (candidate_rate > rate)) {
			continue;
		}

		best_rate = candidate_rate;
		best_sel = sel;
		best_div = (uint32_t)divisor;
		best_parent = parent;
	}

	if (best_parent == NULL) {
		return -EINVAL;
	}

	if (rk3588_cru_gate_is_enabled(base, node)) {
		int ret = rk3588_cru_node_enable(base, best_parent);

		if (ret != 0) {
			return ret;
		}
	}

	if ((node->flags & RK3588_CLK_MUX) != 0U) {
		mask |= GENMASK(node->sel_width - 1U, 0) << node->sel_shift;
		val |= best_sel << node->sel_shift;
	}
	if ((node->flags & RK3588_CLK_DIV) != 0U) {
		mask |= GENMASK(node->div_width - 1U, 0) << node->div_shift;
		val |= (best_div - 1U) << node->div_shift;
	}
	sys_write32((mask << 16) | val, base + RK3588_CRU_CLKSEL_CON(node->con));

	return 0;
}

/*
 * Select parent_id as the source of node, enabling gated sources on the new
 * parent chain when node is active. Callers must hold the CRU lock at runtime.
 */
static int rk3588_cru_node_set_parent(mm_reg_t base, const struct rk3588_cru_node *node,
				      uint32_t parent_id)
{
	const struct rk3588_cru_node *parent;
	uint32_t mask;
	uint32_t sel;
	int ret = 0;

	if ((node->flags & RK3588_CLK_MUX) == 0U) {
		return -ENOTSUP;
	}

	for (sel = 0U; sel < node->num_parents; sel++) {
		if (node->parents[sel] == parent_id) {
			break;
		}
	}
	if (sel == node->num_parents) {
		return -EINVAL;
	}

	parent = rk3588_cru_node_lookup(node->parents[sel]);
	if (parent == NULL) {
		return -ENOTSUP;
	}
	/* An external input without a rate in devicetree cannot provide a clock. */
	if ((parent->type == RK3588_NODE_EXTERNAL) && (parent->fixed_hz == 0U)) {
		return -ENOTSUP;
	}

	if (rk3588_cru_gate_is_enabled(base, node)) {
		ret = rk3588_cru_node_enable(base, parent);
		if (ret != 0) {
			return ret;
		}
	}

	mask = GENMASK(node->sel_width - 1U, 0U) << node->sel_shift;
	sys_write32((mask << 16) | (sel << node->sel_shift),
		    base + RK3588_CRU_CLKSEL_CON(node->con));

	return 0;
}

static int rk3588_cru_apply_assigned_pairs(mm_reg_t base, const uint32_t *parent_pairs,
					 size_t parent_pairs_len, const uint32_t *rate_pairs,
					 size_t rate_pairs_len)
{
	const struct rk3588_cru_node *node;
	int ret;

	for (size_t i = 0U; (parent_pairs != NULL) && ((i + 1U) < parent_pairs_len); i += 2U) {
		node = rk3588_cru_subsys_lookup((clock_control_subsys_t)(uintptr_t)parent_pairs[i]);
		if (node == NULL) {
			LOG_ERR("assigned clock %u is unknown", parent_pairs[i]);
			return -EINVAL;
		}

		ret = rk3588_cru_node_set_parent(base, node, parent_pairs[i + 1U]);
		if (ret != 0) {
			LOG_ERR("clock %u: cannot select parent %u (%d)", parent_pairs[i],
				parent_pairs[i + 1U], ret);
			return ret;
		}
	}

	for (size_t i = 0U; (rate_pairs != NULL) && ((i + 1U) < rate_pairs_len); i += 2U) {
		node = rk3588_cru_subsys_lookup((clock_control_subsys_t)(uintptr_t)rate_pairs[i]);
		if (node == NULL) {
			LOG_ERR("assigned clock %u is unknown", rate_pairs[i]);
			return -EINVAL;
		}
		if (rate_pairs[i + 1U] == 0U) {
			LOG_ERR("clock %u: rate must not be zero", rate_pairs[i]);
			return -EINVAL;
		}

		ret = rk3588_cru_node_set_rate(base, node, rate_pairs[i + 1U], parent_pairs,
					       parent_pairs_len);
		if (ret != 0) {
			LOG_ERR("clock %u: cannot set rate %u (%d)", rate_pairs[i],
				rate_pairs[i + 1U], ret);
			return ret;
		}
	}

	return 0;
}

static int rk3588_cru_apply_assigned_clocks(mm_reg_t base)
{
#if DT_INST_NODE_HAS_PROP(0, rockchip_assigned_clock_parents)
	static const uint32_t parents[] = DT_INST_PROP(0, rockchip_assigned_clock_parents);

	BUILD_ASSERT((DT_INST_PROP_LEN(0, rockchip_assigned_clock_parents) % 2U) == 0U,
		     "rockchip,assigned-clock-parents entries must be <clock_id parent_id> pairs");
#endif
#if DT_INST_NODE_HAS_PROP(0, rockchip_assigned_clock_rates)
	static const uint32_t rates[] = DT_INST_PROP(0, rockchip_assigned_clock_rates);

	BUILD_ASSERT((DT_INST_PROP_LEN(0, rockchip_assigned_clock_rates) % 2U) == 0U,
		     "rockchip,assigned-clock-rates entries must be <clock_id rate_hz> pairs");
#endif
	const uint32_t *parent_pairs = NULL;
	size_t parent_pairs_len = 0U;
	const uint32_t *rate_pairs = NULL;
	size_t rate_pairs_len = 0U;

#if DT_INST_NODE_HAS_PROP(0, rockchip_assigned_clock_parents)
	parent_pairs = parents;
	parent_pairs_len = ARRAY_SIZE(parents);
#endif
#if DT_INST_NODE_HAS_PROP(0, rockchip_assigned_clock_rates)
	rate_pairs = rates;
	rate_pairs_len = ARRAY_SIZE(rates);
#endif

	return rk3588_cru_apply_assigned_pairs(base, parent_pairs, parent_pairs_len, rate_pairs,
					       rate_pairs_len);
}

static bool rk3588_cru_node_parents_resolved(const struct rk3588_cru_node *node,
					     const bool *resolved)
{
	if (node->type != RK3588_NODE_CLKSEL) {
		return true;
	}

	for (uint8_t i = 0U; i < node->num_parents; i++) {
		const struct rk3588_cru_node *parent = rk3588_cru_node_lookup(node->parents[i]);

		if (parent == NULL) {
			return false;
		}
		if ((parent->type == RK3588_NODE_CLKSEL) &&
		    (!resolved[(size_t)(parent - rk3588_cru_nodes)])) {
			return false;
		}
	}

	return true;
}

/*
 * Verify that every parent ID exists and every parent chain reaches a root
 * within RK3588_CRU_MAX_DEPTH CLKSEL nodes (which also rules out cycles).
 */
static bool rk3588_cru_verify_parents(void)
{
	bool resolved[ARRAY_SIZE(rk3588_cru_nodes)] = {false};
	bool all_resolved = false;

	for (uint8_t step = 0U; step < RK3588_CRU_MAX_DEPTH; step++) {
		bool next[ARRAY_SIZE(rk3588_cru_nodes)];

		all_resolved = true;
		for (size_t i = 0U; i < ARRAY_SIZE(rk3588_cru_nodes); i++) {
			next[i] = rk3588_cru_node_parents_resolved(&rk3588_cru_nodes[i], resolved);
			if (!next[i]) {
				all_resolved = false;
			}
		}
		if (all_resolved) {
			break;
		}
		(void)memcpy(resolved, next, sizeof(resolved));
	}

	return all_resolved;
}

static bool rk3588_cru_verify_clksel_node(const struct rk3588_cru_node *node)
{
	if (node->flags == 0U) {
		return false;
	}

	if ((node->flags & RK3588_CLK_MUX) != 0U) {
		if ((node->sel_width == 0U) || ((node->sel_shift + node->sel_width) > 16U) ||
		    (node->num_parents == 0U) || (node->num_parents > RK3588_CRU_MAX_PARENTS) ||
		    (node->num_parents > BIT(node->sel_width))) {
			return false;
		}
	} else {
		if ((node->sel_width != 0U) || (node->num_parents > 1U)) {
			return false;
		}
	}

	if ((node->flags & RK3588_CLK_DIV) != 0U) {
		if ((node->div_width == 0U) || ((node->div_shift + node->div_width) > 16U)) {
			return false;
		}
	} else {
		if (node->div_width != 0U) {
			return false;
		}
	}

	if ((node->flags & RK3588_CLK_FRAC) != 0U) {
		if (((node->flags & (RK3588_CLK_MUX | RK3588_CLK_DIV)) != 0U) ||
		    ((node->flags & RK3588_CLK_GATE) == 0U) || (node->num_parents != 1U)) {
			return false;
		}
	}

	if (((node->flags & RK3588_CLK_MUX) != 0U) && ((node->flags & RK3588_CLK_DIV) != 0U)) {
		uint32_t sel_mask = GENMASK(node->sel_width - 1U, 0) << node->sel_shift;
		uint32_t div_mask = GENMASK(node->div_width - 1U, 0) << node->div_shift;

		if ((sel_mask & div_mask) != 0U) {
			return false;
		}
	}

	if ((node->flags & RK3588_CLK_GATE) != 0U) {
		if ((node->gate_off == 0U) || (node->gate_shift >= 16U)) {
			return false;
		}
	} else {
		if ((node->gate_off != 0U) || ((node->flags & RK3588_CLK_CRITICAL) != 0U)) {
			return false;
		}
	}

	return true;
}

/* Bits of one CLKSEL_CON register that a row drives, or zero without a field. */
static uint32_t rk3588_cru_node_con_mask(const struct rk3588_cru_node *node)
{
	uint32_t mask = 0U;

	if (node->type != RK3588_NODE_CLKSEL) {
		return 0U;
	}
	if ((node->flags & RK3588_CLK_MUX) != 0U) {
		mask |= GENMASK(node->sel_width - 1U, 0) << node->sel_shift;
	}
	if ((node->flags & RK3588_CLK_DIV) != 0U) {
		mask |= GENMASK(node->div_width - 1U, 0) << node->div_shift;
	}
	if ((node->flags & RK3588_CLK_FRAC) != 0U) {
		/* The fraction owns the whole register: num in [31:16], den in [15:0]. */
		mask = GENMASK(31, 0);
	}

	return mask;
}

/*
 * Rows may share one CLKSEL_CON register, but two of them must never drive
 * the same bits; the fractional divider owns its register entirely.
 */
static bool rk3588_cru_verify_con_overlaps(void)
{
	for (size_t i = 0U; i < ARRAY_SIZE(rk3588_cru_nodes); i++) {
		uint32_t mask = rk3588_cru_node_con_mask(&rk3588_cru_nodes[i]);

		if (mask == 0U) {
			continue;
		}
		for (size_t j = 0U; j < i; j++) {
			if (rk3588_cru_nodes[j].con != rk3588_cru_nodes[i].con) {
				continue;
			}
			if ((rk3588_cru_node_con_mask(&rk3588_cru_nodes[j]) & mask) != 0U) {
				LOG_ERR("clocks %u and %u overlap in CLKSEL_CON(%u)",
					rk3588_cru_nodes[j].id, rk3588_cru_nodes[i].id,
					rk3588_cru_nodes[i].con);
				return false;
			}
		}
	}

	return true;
}

/* Cross-check the flags of every row against its fields and parents. */
static int rk3588_cru_verify_nodes(void)
{
	for (size_t i = 0U; i < ARRAY_SIZE(rk3588_cru_nodes); i++) {
		const struct rk3588_cru_node *node = &rk3588_cru_nodes[i];
		bool valid = true;

		for (size_t j = 0U; j < i; j++) {
			if (rk3588_cru_nodes[j].id == node->id) {
				valid = false;
			}
		}

		switch (node->type) {
		case RK3588_NODE_FIXED:
			valid = valid && (node->fixed_hz != 0U) && (node->flags == 0U);
			break;
		case RK3588_NODE_EXTERNAL:
			valid = valid && (node->flags == 0U);
			break;
		case RK3588_NODE_PLL:
			valid = valid && (rk3588_cru_pll_lookup(node->id) != NULL) &&
				(node->flags == 0U);
			break;
		case RK3588_NODE_CLKSEL:
			valid = valid && rk3588_cru_verify_clksel_node(node);
			break;
		default:
			valid = false;
			break;
		}

		if (!valid) {
			LOG_ERR("invalid clock node %u", node->id);
			return -EINVAL;
		}
	}

	if (!rk3588_cru_verify_parents()) {
		LOG_ERR("invalid clock parent chain");
		return -EINVAL;
	}

	if (!rk3588_cru_verify_con_overlaps()) {
		return -EINVAL;
	}

	return 0;
}

static int clock_control_rk3588_init(const struct device *dev)
{
	int ret = rk3588_cru_verify_nodes();

	if (ret != 0) {
		return ret;
	}

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	ret = rk3588_cru_apply_assigned_clocks(DEVICE_MMIO_GET(dev));
	if (ret != 0) {
		return ret;
	}

	return 0;
}

/*
 * True if the currently selected parent chain of user contains target.
 * Callers must hold the CRU lock because the chain is read from CLKSEL_CON.
 */
static bool rk3588_cru_node_uses(mm_reg_t base, const struct rk3588_cru_node *user,
				 const struct rk3588_cru_node *target)
{
	for (uint8_t depth = 0U; depth < RK3588_CRU_MAX_DEPTH; depth++) {
		const struct rk3588_cru_node *parent = NULL;
		uint32_t con = 0U;
		int ret;

		if (user->type != RK3588_NODE_CLKSEL) {
			return false;
		}
		if ((user->flags & RK3588_CLK_MUX) != 0U) {
			con = sys_read32(base + RK3588_CRU_CLKSEL_CON(user->con));
		}

		ret = rk3588_cru_node_get_parent(user, con, &parent);
		if ((ret != 0) || (parent == NULL)) {
			return false;
		}
		if (parent == target) {
			return true;
		}
		user = parent;
	}

	return false;
}

/*
 * True if an enabled gated clock still selects target on its parent chain;
 * stopping target would also stop that consumer. Callers must hold the lock.
 */
static bool rk3588_cru_gate_in_use(mm_reg_t base, const struct rk3588_cru_node *target)
{
	for (size_t i = 0U; i < ARRAY_SIZE(rk3588_cru_nodes); i++) {
		const struct rk3588_cru_node *node = &rk3588_cru_nodes[i];

		if (node == target) {
			continue;
		}
		if ((node->flags & RK3588_CLK_GATE) == 0U) {
			continue;
		}
		if (!rk3588_cru_gate_is_enabled(base, node)) {
			continue;
		}
		if (rk3588_cru_node_uses(base, node, target)) {
			return true;
		}
	}

	return false;
}

static int clock_control_rk3588_on(const struct device *dev, clock_control_subsys_t sys)
{
	struct clock_control_rk3588_data *data = dev->data;
	const struct rk3588_cru_node *node = rk3588_cru_subsys_lookup(sys);
	k_spinlock_key_t key;
	int ret;

	if (node == NULL) {
		LOG_ERR("unknown clock id %lu", (unsigned long)(uintptr_t)sys);
		return -EINVAL;
	}
	if ((node->flags & RK3588_CLK_GATE) == 0U) {
		return -ENOTSUP;
	}

	key = k_spin_lock(&data->lock);
	ret = rk3588_cru_node_enable(DEVICE_MMIO_GET(dev), node);
	k_spin_unlock(&data->lock, key);

	return ret;
}

static int clock_control_rk3588_off(const struct device *dev, clock_control_subsys_t sys)
{
	struct clock_control_rk3588_data *data = dev->data;
	const struct rk3588_cru_node *node = rk3588_cru_subsys_lookup(sys);
	k_spinlock_key_t key;
	int ret = 0;

	if (node == NULL) {
		LOG_ERR("unknown clock id %lu", (unsigned long)(uintptr_t)sys);
		return -EINVAL;
	}
	if ((node->flags & RK3588_CLK_GATE) == 0U) {
		return -ENOTSUP;
	}
	if ((node->flags & RK3588_CLK_CRITICAL) != 0U) {
		return -EPERM;
	}

	/* Only gate the requested leaf; parents may be shared by other consumers. */
	key = k_spin_lock(&data->lock);
	if (rk3588_cru_gate_in_use(DEVICE_MMIO_GET(dev), node)) {
		ret = -EBUSY;
	} else {
		rk3588_cru_gate_write(DEVICE_MMIO_GET(dev), node->gate_off, node->gate_shift,
				      false);
	}
	k_spin_unlock(&data->lock, key);

	return ret;
}

static int clock_control_rk3588_get_rate(const struct device *dev, clock_control_subsys_t sys,
					 uint32_t *rate)
{
	struct clock_control_rk3588_data *data = dev->data;
	const struct rk3588_cru_node *node = rk3588_cru_subsys_lookup(sys);
	k_spinlock_key_t key;
	int ret;

	if (rate == NULL) {
		return -EINVAL;
	}
	if (node == NULL) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);
	ret = rk3588_cru_node_get_rate(DEVICE_MMIO_GET(dev), node, rate);
	k_spin_unlock(&data->lock, key);

	return ret;
}

static int clock_control_rk3588_set_rate(const struct device *dev, clock_control_subsys_t sys,
					 clock_control_subsys_rate_t rate)
{
	struct clock_control_rk3588_data *data = dev->data;
	const struct rk3588_cru_node *node = rk3588_cru_subsys_lookup(sys);
	uintptr_t req_rate = (uintptr_t)rate;
	k_spinlock_key_t key;
	int ret;

	if (node == NULL) {
		return -EINVAL;
	}
	if ((req_rate == 0U) || (req_rate > UINT32_MAX)) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);
	ret = rk3588_cru_node_set_rate(DEVICE_MMIO_GET(dev), node, (uint32_t)req_rate, NULL, 0U);
	k_spin_unlock(&data->lock, key);

	return ret;
}

static int clock_control_rk3588_configure(const struct device *dev, clock_control_subsys_t sys,
					  void *cfg)
{
	const struct rk3588_cru_clk_sel *sel_cfg = cfg;
	struct clock_control_rk3588_data *data = dev->data;
	const struct rk3588_cru_node *node = rk3588_cru_subsys_lookup(sys);
	k_spinlock_key_t key;
	int ret;

	if (node == NULL) {
		return -EINVAL;
	}
	if ((node->flags & RK3588_CLK_MUX) == 0U) {
		return -ENOTSUP;
	}
	if (sel_cfg == NULL) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);
	ret = rk3588_cru_node_set_parent(DEVICE_MMIO_GET(dev), node, sel_cfg->parent_id);
	k_spin_unlock(&data->lock, key);

	return ret;
}

static DEVICE_API(clock_control, clock_control_rk3588_api) = {
	.on = clock_control_rk3588_on,
	.off = clock_control_rk3588_off,
	.get_rate = clock_control_rk3588_get_rate,
	.set_rate = clock_control_rk3588_set_rate,
	.configure = clock_control_rk3588_configure,
};

static struct clock_control_rk3588_data rk3588_cru_data;

static const struct clock_control_rk3588_config clock_control_rk3588_config = {
	DEVICE_MMIO_ROM_INIT(DT_INST_PARENT(0)),
};

DEVICE_DT_INST_DEFINE(0, clock_control_rk3588_init, NULL, &rk3588_cru_data,
		      &clock_control_rk3588_config, PRE_KERNEL_1,
		      CONFIG_CLOCK_CONTROL_INIT_PRIORITY, &clock_control_rk3588_api);
