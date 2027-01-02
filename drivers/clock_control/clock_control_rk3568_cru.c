/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Zifeng Su
 * SPDX-License-Identifier: Apache-2.0
 *
 * Rockchip RK3568 PMUCRU and CRU clock controller.
 */

#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/dt-bindings/clock/rk3568-cru.h>
#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(clock_control_rk3568_cru, CONFIG_CLOCK_CONTROL_LOG_LEVEL);

/* Main CRU register offsets (base 0xfdd20000) */
#define RK3568_CRU_PLL_CON(n)     ((n) * 4U)
#define RK3568_CRU_MODE_CON0      0x00C0U
#define RK3568_CRU_CLKSEL_CON(n)  (((n) * 4U) + 0x0100U)
#define RK3568_CRU_CLKGATE_CON(n) (((n) * 4U) + 0x0300U)

/* PMUCRU register offsets (base 0xfdd00000) */
#define RK3568_PMU_PLL_CON(n)     ((n) * 4U)
#define RK3568_PMU_MODE_CON0      0x0080U
#define RK3568_PMU_CLKSEL_CON(n)  (((n) * 4U) + 0x0100U)
#define RK3568_PMU_CLKGATE_CON(n) (((n) * 4U) + 0x0180U)

/*
 * RK3036-type PLL register bitfields used by all RK3568 PLLs:
 *   PLL_CON0: FBDIV [11:0], POSTDIV1 [14:12]
 *   PLL_CON1: REFDIV [5:0], POSTDIV2 [8:6], DSMPD [12]
 *   PLL_CON2: FRAC [23:0] (active when DSMPD == 0)
 *
 * Normal mode output:
 *   Fout = (FIN * FBDIV + ((FIN * FRAC) >> 24)) / (REFDIV * POSTDIV1 * POSTDIV2)
 */
#define RK3568_PLL_FBDIV_MASK     GENMASK(11, 0)
#define RK3568_PLL_POSTDIV1_SHIFT 12U
#define RK3568_PLL_POSTDIV1_MASK  GENMASK(2, 0)
#define RK3568_PLL_REFDIV_MASK    GENMASK(5, 0)
#define RK3568_PLL_POSTDIV2_SHIFT 6U
#define RK3568_PLL_POSTDIV2_MASK  GENMASK(2, 0)
#define RK3568_PLL_DSMPD_BIT      BIT(12)
#define RK3568_PLL_FRAC_MASK      GENMASK(23, 0)
#define RK3568_PLL_MODE_MASK      0x3U
#define RK3568_PLL_MODE_SLOW      0U
#define RK3568_PLL_MODE_NORMAL    1U

#define RK3568_XIN24M_HZ  MHZ(24)
#define RK3568_XIN32K_HZ  32768U
#define RK3568_USB480M_HZ MHZ(480)

#define RK3568_CRU_MAX_PARENTS 6U
#define RK3568_CRU_MAX_DEPTH   6U
#define RK3568_CRU_MAX_EXT     3U

/*
 * Internal non-DT clock IDs for oscillators, intermediate taps, UART muxes,
 * and parents provided by another clock controller. All internal IDs are at
 * or above RK3568_INT_ID_BASE and are never accepted from consumers.
 */
#define RK3568_INT_ID_BASE      0xFF00U
#define RK3568_INT_XIN24M       0xFFFFU
#define RK3568_INT_XIN32K       0xFFFEU
#define RK3568_INT_EXT(n)       (0xFF00U + (n))
#define RK3568_INT_GPLL_400M    0xFFF0U
#define RK3568_INT_GPLL_300M    0xFFEFU
#define RK3568_INT_GPLL_200M    0xFFEEU
#define RK3568_INT_GPLL_150M    0xFFEDU
#define RK3568_INT_GPLL_100M    0xFFECU
#define RK3568_INT_GPLL_75M     0xFFEBU
#define RK3568_INT_GPLL_20M     0xFFEAU
#define RK3568_INT_OSC_750K     0xFFE9U
#define RK3568_INT_OSC_375K     0xFFE8U
#define RK3568_INT_UART0_MUX    0xFFC0U
#define RK3568_INT_UART_FRAC(n) (0xFFD0U + (n))
#define RK3568_INT_UART_MUX(n)  (0xFFC0U + (n))

/* Indices of parents provided by another clock controller (DT clock-names) */
enum rk3568_cru_ext_idx {
	RK3568_EXT_GPLL,
	RK3568_EXT_CPLL,
	RK3568_EXT_USB480M,
};

enum rk3568_cru_node_type {
	RK3568_NODE_FIXED,
	RK3568_NODE_PLL,
	RK3568_NODE_CLKSEL,
	RK3568_NODE_FRAC,
	RK3568_NODE_FACTOR,
	RK3568_NODE_EXT,
};

enum rk3568_cru_flag {
	RK3568_CLK_MUX = BIT(0),
	RK3568_CLK_DIV = BIT(1),
	RK3568_CLK_GATE = BIT(2),
	RK3568_CLK_CRITICAL = BIT(3),
	/* Mux field lives in MODE_CON0 instead of a CLKSEL_CON register */
	RK3568_CLK_MODE_REG = BIT(4),
};

struct rk3568_cru_pll {
	uint16_t id;
	uint16_t con;
	uint8_t mode_shift;
};

struct rk3568_cru_node {
	uint16_t id;
	uint16_t con;      /* CLKSEL_CON index, or external parent index for EXT */
	uint32_t gate_off; /* CLKGATE_CON byte offset */
	uint32_t fixed_hz; /* FIXED rate, or FACTOR divisor */
	uint8_t type;
	uint8_t flags;
	uint8_t sel_shift;
	uint8_t sel_width;
	uint8_t div_shift;
	uint8_t div_width;
	uint8_t gate_shift;
	uint8_t num_parents;
	uint16_t parents[RK3568_CRU_MAX_PARENTS];
};

struct rk3568_cru_desc {
	uint32_t mode_con0_off;
	uint32_t clksel_base_off;
	const struct rk3568_cru_pll *plls;
	size_t num_plls;
	const struct rk3568_cru_node *nodes;
	size_t num_nodes;
};

/* Row initializer helpers */
#define RK3568_FIXED(_id, _rate)                                                                   \
	{                                                                                          \
		.id = (_id),                                                                       \
		.type = RK3568_NODE_FIXED,                                                         \
		.fixed_hz = (_rate),                                                               \
	}

#define RK3568_PLL(_id)                                                                            \
	{                                                                                          \
		.id = (_id),                                                                       \
		.type = RK3568_NODE_PLL,                                                           \
	}

#define RK3568_EXT(_idx)                                                                           \
	{                                                                                          \
		.id = RK3568_INT_EXT(_idx),                                                        \
		.type = RK3568_NODE_EXT,                                                           \
		.con = (_idx),                                                                     \
	}

#define RK3568_MUX_MODE_CRITICAL(_id, _sel_shift, _sel_width, ...)                                 \
	{                                                                                          \
		.id = (_id),                                                                       \
		.type = RK3568_NODE_CLKSEL,                                                        \
		.flags = RK3568_CLK_MUX | RK3568_CLK_MODE_REG | RK3568_CLK_CRITICAL,               \
		.sel_shift = (_sel_shift),                                                         \
		.sel_width = (_sel_width),                                                         \
		.num_parents = NUM_VA_ARGS(__VA_ARGS__),                                           \
		.parents = {__VA_ARGS__},                                                          \
	}

#define RK3568_FACTOR(_id, _parent, _div)                                                          \
	{                                                                                          \
		.id = (_id),                                                                       \
		.type = RK3568_NODE_FACTOR,                                                        \
		.fixed_hz = (_div),                                                                \
		.num_parents = 1U,                                                                 \
		.parents = {(_parent)},                                                            \
	}

#define RK3568_FRAC(_id, _parent, _con, _gate_off, _gate_shift)                                    \
	{                                                                                          \
		.id = (_id),                                                                       \
		.type = RK3568_NODE_FRAC,                                                          \
		.flags = RK3568_CLK_GATE,                                                          \
		.con = (_con),                                                                     \
		.gate_off = (_gate_off),                                                           \
		.gate_shift = (_gate_shift),                                                       \
		.num_parents = 1U,                                                                 \
		.parents = {(_parent)},                                                            \
	}

#define RK3568_GATE_FROM_FLAGS(_id, _parent, _gate_off, _gate_shift, _extra)                       \
	{                                                                                          \
		.id = (_id),                                                                       \
		.type = RK3568_NODE_CLKSEL,                                                        \
		.flags = RK3568_CLK_GATE | (_extra),                                               \
		.gate_off = (_gate_off),                                                           \
		.gate_shift = (_gate_shift),                                                       \
		.num_parents = 1U,                                                                 \
		.parents = {(_parent)},                                                            \
	}

#define RK3568_GATE_FROM(_id, _parent, _gate_off, _gate_shift)                                     \
	RK3568_GATE_FROM_FLAGS(_id, _parent, _gate_off, _gate_shift, 0U)

#define RK3568_GATE_FROM_CRITICAL(_id, _parent, _gate_off, _gate_shift)                            \
	RK3568_GATE_FROM_FLAGS(_id, _parent, _gate_off, _gate_shift, RK3568_CLK_CRITICAL)

#define RK3568_MUX_FLAGS(_id, _con, _sel_shift, _sel_width, _extra, ...)                           \
	{                                                                                          \
		.id = (_id),                                                                       \
		.type = RK3568_NODE_CLKSEL,                                                        \
		.flags = RK3568_CLK_MUX | (_extra),                                                \
		.con = (_con),                                                                     \
		.sel_shift = (_sel_shift),                                                         \
		.sel_width = (_sel_width),                                                         \
		.num_parents = NUM_VA_ARGS(__VA_ARGS__),                                           \
		.parents = {__VA_ARGS__},                                                          \
	}

#define RK3568_MUX(_id, _con, _sel_shift, _sel_width, ...)                                         \
	RK3568_MUX_FLAGS(_id, _con, _sel_shift, _sel_width, 0U, __VA_ARGS__)

#define RK3568_MUX_CRITICAL(_id, _con, _sel_shift, _sel_width, ...)                                \
	RK3568_MUX_FLAGS(_id, _con, _sel_shift, _sel_width, RK3568_CLK_CRITICAL, __VA_ARGS__)

#define RK3568_DIV_GATE_FLAGS(_id, _parent, _con, _div_shift, _div_width, _gate_off, _gate_shift,  \
			      _extra)                                                              \
	{                                                                                          \
		.id = (_id),                                                                       \
		.type = RK3568_NODE_CLKSEL,                                                        \
		.flags = RK3568_CLK_DIV | RK3568_CLK_GATE | (_extra),                              \
		.con = (_con),                                                                     \
		.div_shift = (_div_shift),                                                         \
		.div_width = (_div_width),                                                         \
		.gate_off = (_gate_off),                                                           \
		.gate_shift = (_gate_shift),                                                       \
		.num_parents = 1U,                                                                 \
		.parents = {(_parent)},                                                            \
	}

#define RK3568_DIV_GATE(_id, _parent, _con, _div_shift, _div_width, _gate_off, _gate_shift)        \
	RK3568_DIV_GATE_FLAGS(_id, _parent, _con, _div_shift, _div_width, _gate_off, _gate_shift,  \
			      0U)

#define RK3568_DIV_GATE_CRITICAL(_id, _parent, _con, _div_shift, _div_width, _gate_off,            \
				 _gate_shift)                                                      \
	RK3568_DIV_GATE_FLAGS(_id, _parent, _con, _div_shift, _div_width, _gate_off, _gate_shift,  \
			      RK3568_CLK_CRITICAL)

#define RK3568_MUX_GATE_FLAGS(_id, _con, _sel_shift, _sel_width, _gate_off, _gate_shift, _extra,   \
			      ...)                                                                 \
	{                                                                                          \
		.id = (_id),                                                                       \
		.type = RK3568_NODE_CLKSEL,                                                        \
		.flags = RK3568_CLK_MUX | RK3568_CLK_GATE | (_extra),                              \
		.con = (_con),                                                                     \
		.sel_shift = (_sel_shift),                                                         \
		.sel_width = (_sel_width),                                                         \
		.gate_off = (_gate_off),                                                           \
		.gate_shift = (_gate_shift),                                                       \
		.num_parents = NUM_VA_ARGS(__VA_ARGS__),                                           \
		.parents = {__VA_ARGS__},                                                          \
	}

#define RK3568_MUX_GATE(_id, _con, _sel_shift, _sel_width, _gate_off, _gate_shift, ...)            \
	RK3568_MUX_GATE_FLAGS(_id, _con, _sel_shift, _sel_width, _gate_off, _gate_shift, 0U,       \
			      __VA_ARGS__)

#define RK3568_MUX_GATE_CRITICAL(_id, _con, _sel_shift, _sel_width, _gate_off, _gate_shift, ...)   \
	RK3568_MUX_GATE_FLAGS(_id, _con, _sel_shift, _sel_width, _gate_off, _gate_shift,           \
			      RK3568_CLK_CRITICAL, __VA_ARGS__)

#define RK3568_MUX_DIV_GATE(_id, _con, _sel_shift, _sel_width, _div_shift, _div_width, _gate_off,  \
			    _gate_shift, ...)                                                      \
	{                                                                                          \
		.id = (_id),                                                                       \
		.type = RK3568_NODE_CLKSEL,                                                        \
		.flags = RK3568_CLK_MUX | RK3568_CLK_DIV | RK3568_CLK_GATE,                        \
		.con = (_con),                                                                     \
		.sel_shift = (_sel_shift),                                                         \
		.sel_width = (_sel_width),                                                         \
		.div_shift = (_div_shift),                                                         \
		.div_width = (_div_width),                                                         \
		.gate_off = (_gate_off),                                                           \
		.gate_shift = (_gate_shift),                                                       \
		.num_parents = NUM_VA_ARGS(__VA_ARGS__),                                           \
		.parents = {__VA_ARGS__},                                                          \
	}

#define RK3568_UART_NODES(_n, _src_con, _pclk_gate, _pclk_bit, _src_bit, _frac_bit, _sclk_bit)     \
	RK3568_GATE_FROM(PCLK_UART##_n, PCLK_BUS, RK3568_CRU_CLKGATE_CON(_pclk_gate), _pclk_bit),  \
		RK3568_MUX_DIV_GATE(CLK_UART##_n##_SRC, _src_con, 8, 2, 0, 7,                      \
				    RK3568_CRU_CLKGATE_CON(_pclk_gate), _src_bit, PLL_GPLL,        \
				    PLL_CPLL, USB480M),                                            \
		RK3568_FRAC(RK3568_INT_UART_FRAC(_n), CLK_UART##_n##_SRC, (_src_con) + 1U,         \
			    RK3568_CRU_CLKGATE_CON(_pclk_gate), _frac_bit),                        \
		RK3568_MUX(RK3568_INT_UART_MUX(_n), _src_con, 12, 2, CLK_UART##_n##_SRC,           \
			   RK3568_INT_UART_FRAC(_n), RK3568_INT_XIN24M),                           \
		RK3568_GATE_FROM(SCLK_UART##_n, RK3568_INT_UART_MUX(_n),                           \
				 RK3568_CRU_CLKGATE_CON(_pclk_gate), _sclk_bit)

/* ===================== Main CRU (0xfdd20000) ===================== */

#if DT_HAS_COMPAT_STATUS_OKAY(rockchip_rk3568_cru_clk)

static const struct rk3568_cru_pll rk3568_cru_plls[] = {
	{.id = PLL_APLL, .con = 0, .mode_shift = 0},
	{.id = PLL_DPLL, .con = 8, .mode_shift = 2},
	{.id = PLL_CPLL, .con = 24, .mode_shift = 4},
	{.id = PLL_GPLL, .con = 16, .mode_shift = 6},
	{.id = PLL_NPLL, .con = 32, .mode_shift = 10},
	{.id = PLL_VPLL, .con = 40, .mode_shift = 12},
};

static const struct rk3568_cru_node rk3568_cru_nodes[] = {
	/* Fixed oscillators and PLL roots */
	RK3568_FIXED(RK3568_INT_XIN24M, RK3568_XIN24M_HZ),
	RK3568_FIXED(RK3568_INT_XIN32K, RK3568_XIN32K_HZ),
	/*
	 * USB480M_PHY is the 480 MHz output of the USB2 PHY. It is modelled as a
	 * fixed rate; it is only valid while the PHY is powered.
	 */
	RK3568_FIXED(USB480M_PHY, RK3568_USB480M_HZ),
	RK3568_PLL(PLL_APLL),
	RK3568_PLL(PLL_DPLL),
	RK3568_PLL(PLL_CPLL),
	RK3568_PLL(PLL_GPLL),
	RK3568_PLL(PLL_NPLL),
	RK3568_PLL(PLL_VPLL),

	/*
	 * usb480m: MODE_CON0[15:14] selects xin24m, usb480m_phy, or clk_rtc_32k.
	 * clk_rtc_32k is approximated by the 32.768 kHz oscillator.
	 */
	RK3568_MUX_MODE_CRITICAL(USB480M, 14, 2, RK3568_INT_XIN24M, USB480M_PHY, RK3568_INT_XIN32K),

	/* Shared GPLL / CPLL divider taps (critical roots) */
	RK3568_DIV_GATE_CRITICAL(RK3568_INT_GPLL_400M, PLL_GPLL, 75, 0, 5,
				 RK3568_CRU_CLKGATE_CON(35), 0),
	RK3568_DIV_GATE_CRITICAL(RK3568_INT_GPLL_300M, PLL_GPLL, 75, 8, 5,
				 RK3568_CRU_CLKGATE_CON(35), 1),
	RK3568_DIV_GATE_CRITICAL(RK3568_INT_GPLL_200M, PLL_GPLL, 76, 0, 5,
				 RK3568_CRU_CLKGATE_CON(35), 2),
	RK3568_DIV_GATE_CRITICAL(RK3568_INT_GPLL_150M, PLL_GPLL, 76, 8, 5,
				 RK3568_CRU_CLKGATE_CON(35), 3),
	RK3568_DIV_GATE_CRITICAL(RK3568_INT_GPLL_100M, PLL_GPLL, 77, 0, 5,
				 RK3568_CRU_CLKGATE_CON(35), 4),
	RK3568_DIV_GATE_CRITICAL(RK3568_INT_GPLL_75M, PLL_GPLL, 77, 8, 5,
				 RK3568_CRU_CLKGATE_CON(35), 5),
	RK3568_DIV_GATE_CRITICAL(RK3568_INT_GPLL_20M, PLL_GPLL, 78, 0, 6,
				 RK3568_CRU_CLKGATE_CON(35), 6),
	RK3568_DIV_GATE_CRITICAL(CPLL_500M, PLL_CPLL, 78, 8, 5, RK3568_CRU_CLKGATE_CON(35), 7),
	RK3568_DIV_GATE_CRITICAL(CPLL_333M, PLL_CPLL, 79, 0, 5, RK3568_CRU_CLKGATE_CON(35), 8),
	RK3568_DIV_GATE_CRITICAL(CPLL_250M, PLL_CPLL, 79, 8, 5, RK3568_CRU_CLKGATE_CON(35), 9),
	RK3568_DIV_GATE_CRITICAL(CPLL_125M, PLL_CPLL, 80, 0, 5, RK3568_CRU_CLKGATE_CON(35), 10),
	RK3568_DIV_GATE_CRITICAL(CPLL_100M, PLL_CPLL, 82, 0, 5, RK3568_CRU_CLKGATE_CON(35), 11),
	RK3568_DIV_GATE_CRITICAL(CPLL_62P5M, PLL_CPLL, 80, 8, 5, RK3568_CRU_CLKGATE_CON(35), 12),
	RK3568_DIV_GATE_CRITICAL(CPLL_50M, PLL_CPLL, 81, 0, 5, RK3568_CRU_CLKGATE_CON(35), 13),
	RK3568_DIV_GATE_CRITICAL(CPLL_25M, PLL_CPLL, 81, 8, 6, RK3568_CRU_CLKGATE_CON(35), 14),
	RK3568_DIV_GATE_CRITICAL(RK3568_INT_OSC_750K, RK3568_INT_XIN24M, 82, 8, 6,
				 RK3568_CRU_CLKGATE_CON(35), 15),
	RK3568_FACTOR(RK3568_INT_OSC_375K, RK3568_INT_OSC_750K, 2U),

	/* System bus roots */
	RK3568_MUX_GATE_CRITICAL(ACLK_BUS, 50, 0, 2, RK3568_CRU_CLKGATE_CON(26), 0,
				 RK3568_INT_GPLL_200M, RK3568_INT_GPLL_150M, RK3568_INT_GPLL_100M,
				 RK3568_INT_XIN24M),
	RK3568_MUX_GATE_CRITICAL(PCLK_BUS, 50, 4, 2, RK3568_CRU_CLKGATE_CON(26), 1,
				 RK3568_INT_GPLL_100M, RK3568_INT_GPLL_75M, CPLL_50M,
				 RK3568_INT_XIN24M),
	RK3568_MUX_GATE_CRITICAL(ACLK_TOP_HIGH, 73, 0, 2, RK3568_CRU_CLKGATE_CON(33), 0, CPLL_500M,
				 RK3568_INT_GPLL_400M, RK3568_INT_GPLL_300M, RK3568_INT_XIN24M),
	RK3568_MUX_GATE_CRITICAL(ACLK_TOP_LOW, 73, 4, 2, RK3568_CRU_CLKGATE_CON(33), 1,
				 RK3568_INT_GPLL_400M, RK3568_INT_GPLL_300M, RK3568_INT_GPLL_200M,
				 RK3568_INT_XIN24M),
	RK3568_MUX_GATE_CRITICAL(HCLK_TOP, 73, 8, 2, RK3568_CRU_CLKGATE_CON(33), 2,
				 RK3568_INT_GPLL_150M, RK3568_INT_GPLL_100M, RK3568_INT_GPLL_75M,
				 RK3568_INT_XIN24M),
	RK3568_MUX_GATE_CRITICAL(PCLK_TOP, 73, 12, 2, RK3568_CRU_CLKGATE_CON(33), 3,
				 RK3568_INT_GPLL_100M, RK3568_INT_GPLL_75M, CPLL_50M,
				 RK3568_INT_XIN24M),
	RK3568_MUX_GATE_CRITICAL(ACLK_PERIMID, 10, 4, 2, RK3568_CRU_CLKGATE_CON(14), 0,
				 RK3568_INT_GPLL_300M, RK3568_INT_GPLL_200M, RK3568_INT_GPLL_100M,
				 RK3568_INT_XIN24M),
	RK3568_MUX_GATE_CRITICAL(HCLK_PERIMID, 10, 6, 2, RK3568_CRU_CLKGATE_CON(14), 1,
				 RK3568_INT_GPLL_150M, RK3568_INT_GPLL_100M, RK3568_INT_GPLL_75M,
				 RK3568_INT_XIN24M),
	RK3568_MUX_GATE_CRITICAL(ACLK_PHP, 30, 0, 2, RK3568_CRU_CLKGATE_CON(14), 8,
				 RK3568_INT_GPLL_300M, RK3568_INT_GPLL_200M, RK3568_INT_GPLL_100M,
				 RK3568_INT_XIN24M),
	RK3568_MUX_GATE_CRITICAL(HCLK_PHP, 30, 2, 2, RK3568_CRU_CLKGATE_CON(14), 9,
				 RK3568_INT_GPLL_150M, RK3568_INT_GPLL_100M, RK3568_INT_GPLL_75M,
				 RK3568_INT_XIN24M),
	RK3568_DIV_GATE_CRITICAL(PCLK_PHP, ACLK_PHP, 30, 4, 4, RK3568_CRU_CLKGATE_CON(14), 10),
	RK3568_MUX_GATE_CRITICAL(ACLK_USB, 32, 0, 2, RK3568_CRU_CLKGATE_CON(16), 0,
				 RK3568_INT_GPLL_300M, RK3568_INT_GPLL_200M, RK3568_INT_GPLL_100M,
				 RK3568_INT_XIN24M),
	RK3568_MUX_GATE_CRITICAL(HCLK_USB, 32, 2, 2, RK3568_CRU_CLKGATE_CON(16), 1,
				 RK3568_INT_GPLL_150M, RK3568_INT_GPLL_100M, RK3568_INT_GPLL_75M,
				 RK3568_INT_XIN24M),
	RK3568_DIV_GATE_CRITICAL(PCLK_USB, ACLK_USB, 32, 4, 4, RK3568_CRU_CLKGATE_CON(16), 2),
	RK3568_MUX_GATE_CRITICAL(ACLK_SECURE_FLASH, 27, 0, 2, RK3568_CRU_CLKGATE_CON(8), 7,
				 RK3568_INT_GPLL_200M, RK3568_INT_GPLL_150M, RK3568_INT_GPLL_100M,
				 RK3568_INT_XIN24M),
	RK3568_MUX_GATE_CRITICAL(HCLK_SECURE_FLASH, 27, 2, 2, RK3568_CRU_CLKGATE_CON(8), 8,
				 RK3568_INT_GPLL_150M, RK3568_INT_GPLL_100M, RK3568_INT_GPLL_75M,
				 RK3568_INT_XIN24M),

	/* Shared I2C and GPIO debounce roots */
	RK3568_MUX_GATE(CLK_I2C, 71, 8, 2, RK3568_CRU_CLKGATE_CON(32), 10, RK3568_INT_GPLL_200M,
			RK3568_INT_GPLL_100M, RK3568_INT_XIN24M, CPLL_100M),
	RK3568_MUX_GATE(DBCLK_GPIO, 72, 14, 1, RK3568_CRU_CLKGATE_CON(32), 11, RK3568_INT_XIN24M,
			RK3568_INT_XIN32K),

	/* GPIO1-GPIO4 */
	RK3568_GATE_FROM(PCLK_GPIO1, PCLK_BUS, RK3568_CRU_CLKGATE_CON(31), 2),
	RK3568_GATE_FROM(DBCLK_GPIO1, DBCLK_GPIO, RK3568_CRU_CLKGATE_CON(31), 3),
	RK3568_GATE_FROM(PCLK_GPIO2, PCLK_BUS, RK3568_CRU_CLKGATE_CON(31), 4),
	RK3568_GATE_FROM(DBCLK_GPIO2, DBCLK_GPIO, RK3568_CRU_CLKGATE_CON(31), 5),
	RK3568_GATE_FROM(PCLK_GPIO3, PCLK_BUS, RK3568_CRU_CLKGATE_CON(31), 6),
	RK3568_GATE_FROM(DBCLK_GPIO3, DBCLK_GPIO, RK3568_CRU_CLKGATE_CON(31), 7),
	RK3568_GATE_FROM(PCLK_GPIO4, PCLK_BUS, RK3568_CRU_CLKGATE_CON(31), 8),
	RK3568_GATE_FROM(DBCLK_GPIO4, DBCLK_GPIO, RK3568_CRU_CLKGATE_CON(31), 9),

	/* I2C1-I2C5 */
	RK3568_GATE_FROM(PCLK_I2C1, PCLK_BUS, RK3568_CRU_CLKGATE_CON(30), 0),
	RK3568_GATE_FROM(CLK_I2C1, CLK_I2C, RK3568_CRU_CLKGATE_CON(30), 1),
	RK3568_GATE_FROM(PCLK_I2C2, PCLK_BUS, RK3568_CRU_CLKGATE_CON(30), 2),
	RK3568_GATE_FROM(CLK_I2C2, CLK_I2C, RK3568_CRU_CLKGATE_CON(30), 3),
	RK3568_GATE_FROM(PCLK_I2C3, PCLK_BUS, RK3568_CRU_CLKGATE_CON(30), 4),
	RK3568_GATE_FROM(CLK_I2C3, CLK_I2C, RK3568_CRU_CLKGATE_CON(30), 5),
	RK3568_GATE_FROM(PCLK_I2C4, PCLK_BUS, RK3568_CRU_CLKGATE_CON(30), 6),
	RK3568_GATE_FROM(CLK_I2C4, CLK_I2C, RK3568_CRU_CLKGATE_CON(30), 7),
	RK3568_GATE_FROM(PCLK_I2C5, PCLK_BUS, RK3568_CRU_CLKGATE_CON(30), 8),
	RK3568_GATE_FROM(CLK_I2C5, CLK_I2C, RK3568_CRU_CLKGATE_CON(30), 9),

	/* SPI0-SPI3 */
	RK3568_GATE_FROM(PCLK_SPI0, PCLK_BUS, RK3568_CRU_CLKGATE_CON(30), 10),
	RK3568_MUX_GATE(CLK_SPI0, 72, 0, 2, RK3568_CRU_CLKGATE_CON(30), 11, RK3568_INT_GPLL_200M,
			RK3568_INT_XIN24M, CPLL_100M),
	RK3568_GATE_FROM(PCLK_SPI1, PCLK_BUS, RK3568_CRU_CLKGATE_CON(30), 12),
	RK3568_MUX_GATE(CLK_SPI1, 72, 2, 2, RK3568_CRU_CLKGATE_CON(30), 13, RK3568_INT_GPLL_200M,
			RK3568_INT_XIN24M, CPLL_100M),
	RK3568_GATE_FROM(PCLK_SPI2, PCLK_BUS, RK3568_CRU_CLKGATE_CON(30), 14),
	RK3568_MUX_GATE(CLK_SPI2, 72, 4, 2, RK3568_CRU_CLKGATE_CON(30), 15, RK3568_INT_GPLL_200M,
			RK3568_INT_XIN24M, CPLL_100M),
	RK3568_GATE_FROM(PCLK_SPI3, PCLK_BUS, RK3568_CRU_CLKGATE_CON(31), 0),
	RK3568_MUX_GATE(CLK_SPI3, 72, 6, 2, RK3568_CRU_CLKGATE_CON(31), 1, RK3568_INT_GPLL_200M,
			RK3568_INT_XIN24M, CPLL_100M),

	/* PWM1-PWM3 */
	RK3568_GATE_FROM(PCLK_PWM1, PCLK_BUS, RK3568_CRU_CLKGATE_CON(31), 10),
	RK3568_MUX_GATE(CLK_PWM1, 72, 8, 2, RK3568_CRU_CLKGATE_CON(31), 11, RK3568_INT_GPLL_100M,
			RK3568_INT_XIN24M, CPLL_100M),
	RK3568_GATE_FROM(CLK_PWM1_CAPTURE, RK3568_INT_XIN24M, RK3568_CRU_CLKGATE_CON(31), 12),
	RK3568_GATE_FROM(PCLK_PWM2, PCLK_BUS, RK3568_CRU_CLKGATE_CON(31), 13),
	RK3568_MUX_GATE(CLK_PWM2, 72, 10, 2, RK3568_CRU_CLKGATE_CON(31), 14, RK3568_INT_GPLL_100M,
			RK3568_INT_XIN24M, CPLL_100M),
	RK3568_GATE_FROM(CLK_PWM2_CAPTURE, RK3568_INT_XIN24M, RK3568_CRU_CLKGATE_CON(31), 15),
	RK3568_GATE_FROM(PCLK_PWM3, PCLK_BUS, RK3568_CRU_CLKGATE_CON(32), 0),
	RK3568_MUX_GATE(CLK_PWM3, 72, 12, 2, RK3568_CRU_CLKGATE_CON(32), 1, RK3568_INT_GPLL_100M,
			RK3568_INT_XIN24M, CPLL_100M),
	RK3568_GATE_FROM(CLK_PWM3_CAPTURE, RK3568_INT_XIN24M, RK3568_CRU_CLKGATE_CON(32), 2),

	/* UART1-UART9 */
	RK3568_UART_NODES(1, 52, 27, 12, 13, 14, 15),
	RK3568_UART_NODES(2, 54, 28, 0, 1, 2, 3),
	RK3568_UART_NODES(3, 56, 28, 4, 5, 6, 7),
	RK3568_UART_NODES(4, 58, 28, 8, 9, 10, 11),
	RK3568_UART_NODES(5, 60, 28, 12, 13, 14, 15),
	RK3568_UART_NODES(6, 62, 29, 0, 1, 2, 3),
	RK3568_UART_NODES(7, 64, 29, 4, 5, 6, 7),
	RK3568_UART_NODES(8, 66, 29, 8, 9, 10, 11),
	RK3568_UART_NODES(9, 68, 29, 12, 13, 14, 15),

	/* SARADC, TSADC, Watchdog, and Timers */
	RK3568_GATE_FROM(PCLK_SARADC, PCLK_BUS, RK3568_CRU_CLKGATE_CON(26), 7),
	RK3568_GATE_FROM(CLK_SARADC, RK3568_INT_XIN24M, RK3568_CRU_CLKGATE_CON(26), 8),
	RK3568_GATE_FROM(PCLK_TSADC, PCLK_BUS, RK3568_CRU_CLKGATE_CON(26), 4),
	RK3568_MUX_DIV_GATE(CLK_TSADC_TSEN, 51, 4, 2, 0, 3, RK3568_CRU_CLKGATE_CON(26), 5,
			    RK3568_INT_XIN24M, RK3568_INT_GPLL_100M, CPLL_100M),
	RK3568_DIV_GATE(CLK_TSADC, CLK_TSADC_TSEN, 51, 8, 7, RK3568_CRU_CLKGATE_CON(26), 6),
	RK3568_GATE_FROM(PCLK_WDT_NS, PCLK_BUS, RK3568_CRU_CLKGATE_CON(26), 13),
	RK3568_GATE_FROM(TCLK_WDT_NS, RK3568_INT_XIN24M, RK3568_CRU_CLKGATE_CON(26), 14),
	RK3568_GATE_FROM(PCLK_TIMER, PCLK_BUS, RK3568_CRU_CLKGATE_CON(32), 3),
	RK3568_GATE_FROM(CLK_TIMER0, RK3568_INT_XIN24M, RK3568_CRU_CLKGATE_CON(32), 4),
	RK3568_GATE_FROM(CLK_TIMER1, RK3568_INT_XIN24M, RK3568_CRU_CLKGATE_CON(32), 5),
	RK3568_GATE_FROM(CLK_TIMER2, RK3568_INT_XIN24M, RK3568_CRU_CLKGATE_CON(32), 6),
	RK3568_GATE_FROM(CLK_TIMER3, RK3568_INT_XIN24M, RK3568_CRU_CLKGATE_CON(32), 7),
	RK3568_GATE_FROM(CLK_TIMER4, RK3568_INT_XIN24M, RK3568_CRU_CLKGATE_CON(32), 8),
	RK3568_GATE_FROM(CLK_TIMER5, RK3568_INT_XIN24M, RK3568_CRU_CLKGATE_CON(32), 9),

	/* SDMMC0-2, eMMC, GMAC0-1, CAN0-2 */
	RK3568_GATE_FROM(HCLK_SDMMC0, HCLK_PHP, RK3568_CRU_CLKGATE_CON(15), 0),
	RK3568_MUX_GATE(CLK_SDMMC0, 30, 8, 3, RK3568_CRU_CLKGATE_CON(15), 1, RK3568_INT_XIN24M,
			RK3568_INT_GPLL_400M, RK3568_INT_GPLL_300M, CPLL_100M, CPLL_50M,
			RK3568_INT_OSC_750K),
	RK3568_GATE_FROM(HCLK_SDMMC1, HCLK_PHP, RK3568_CRU_CLKGATE_CON(15), 2),
	RK3568_MUX_GATE(CLK_SDMMC1, 30, 12, 3, RK3568_CRU_CLKGATE_CON(15), 3, RK3568_INT_XIN24M,
			RK3568_INT_GPLL_400M, RK3568_INT_GPLL_300M, CPLL_100M, CPLL_50M,
			RK3568_INT_OSC_750K),
	RK3568_GATE_FROM(HCLK_SDMMC2, HCLK_USB, RK3568_CRU_CLKGATE_CON(17), 0),
	RK3568_MUX_GATE(CLK_SDMMC2, 32, 8, 3, RK3568_CRU_CLKGATE_CON(17), 1, RK3568_INT_XIN24M,
			RK3568_INT_GPLL_400M, RK3568_INT_GPLL_300M, CPLL_100M, CPLL_50M,
			RK3568_INT_OSC_750K),
	RK3568_GATE_FROM(ACLK_EMMC, ACLK_SECURE_FLASH, RK3568_CRU_CLKGATE_CON(9), 5),
	RK3568_GATE_FROM(HCLK_EMMC, HCLK_SECURE_FLASH, RK3568_CRU_CLKGATE_CON(9), 6),
	RK3568_MUX_GATE(BCLK_EMMC, 28, 8, 2, RK3568_CRU_CLKGATE_CON(9), 7, RK3568_INT_GPLL_200M,
			RK3568_INT_GPLL_150M, CPLL_125M),
	RK3568_MUX_GATE(CCLK_EMMC, 28, 12, 3, RK3568_CRU_CLKGATE_CON(9), 8, RK3568_INT_XIN24M,
			RK3568_INT_GPLL_200M, RK3568_INT_GPLL_150M, CPLL_100M, CPLL_50M,
			RK3568_INT_OSC_375K),
	RK3568_GATE_FROM(TCLK_EMMC, RK3568_INT_XIN24M, RK3568_CRU_CLKGATE_CON(9), 9),
	RK3568_GATE_FROM(ACLK_GMAC0, ACLK_PHP, RK3568_CRU_CLKGATE_CON(15), 5),
	RK3568_GATE_FROM(PCLK_GMAC0, PCLK_PHP, RK3568_CRU_CLKGATE_CON(15), 6),
	RK3568_GATE_FROM(ACLK_GMAC1, ACLK_USB, RK3568_CRU_CLKGATE_CON(17), 3),
	RK3568_GATE_FROM(PCLK_GMAC1, PCLK_USB, RK3568_CRU_CLKGATE_CON(17), 4),
	RK3568_GATE_FROM(PCLK_CAN0, PCLK_BUS, RK3568_CRU_CLKGATE_CON(27), 5),
	RK3568_MUX_DIV_GATE(CLK_CAN0, 70, 7, 1, 0, 5, RK3568_CRU_CLKGATE_CON(27), 6, PLL_GPLL,
			    PLL_CPLL),
	RK3568_GATE_FROM(PCLK_CAN1, PCLK_BUS, RK3568_CRU_CLKGATE_CON(27), 7),
	RK3568_MUX_DIV_GATE(CLK_CAN1, 70, 15, 1, 8, 5, RK3568_CRU_CLKGATE_CON(27), 8, PLL_GPLL,
			    PLL_CPLL),
	RK3568_GATE_FROM(PCLK_CAN2, PCLK_BUS, RK3568_CRU_CLKGATE_CON(27), 9),
	RK3568_MUX_DIV_GATE(CLK_CAN2, 71, 7, 1, 0, 5, RK3568_CRU_CLKGATE_CON(27), 10, PLL_GPLL,
			    PLL_CPLL),
};

static const struct rk3568_cru_desc rk3568_cru_clk_desc = {
	.mode_con0_off = RK3568_CRU_MODE_CON0,
	.clksel_base_off = RK3568_CRU_CLKSEL_CON(0),
	.plls = rk3568_cru_plls,
	.num_plls = ARRAY_SIZE(rk3568_cru_plls),
	.nodes = rk3568_cru_nodes,
	.num_nodes = ARRAY_SIZE(rk3568_cru_nodes),
};

#endif /* DT_HAS_COMPAT_STATUS_OKAY(rockchip_rk3568_cru_clk) */

/* ===================== PMUCRU (0xfdd00000) ===================== */

#if DT_HAS_COMPAT_STATUS_OKAY(rockchip_rk3568_pmucru_clk)

static const struct rk3568_cru_pll rk3568_pmucru_plls[] = {
	{.id = PLL_PPLL, .con = 0, .mode_shift = 0},
	{.id = PLL_HPLL, .con = 16, .mode_shift = 2},
};

static const struct rk3568_cru_node rk3568_pmucru_nodes[] = {
	RK3568_FIXED(RK3568_INT_XIN24M, RK3568_XIN24M_HZ),
	RK3568_FIXED(RK3568_INT_XIN32K, RK3568_XIN32K_HZ),
	RK3568_PLL(PLL_PPLL),
	RK3568_PLL(PLL_HPLL),

	/* Parents provided by the main CRU through the DT clocks property */
	RK3568_EXT(RK3568_EXT_GPLL),
	RK3568_EXT(RK3568_EXT_CPLL),
	RK3568_EXT(RK3568_EXT_USB480M),

	/* PMU domain root: PPLL or GPLL (critical root) */
	RK3568_MUX_CRITICAL(CLK_PDPMU, 2, 15, 1, PLL_PPLL, RK3568_INT_EXT(RK3568_EXT_GPLL)),
	RK3568_DIV_GATE_CRITICAL(PCLK_PDPMU, CLK_PDPMU, 2, 0, 5, RK3568_PMU_CLKGATE_CON(0), 2),
	RK3568_GATE_FROM_CRITICAL(PCLK_PMU, PCLK_PDPMU, RK3568_PMU_CLKGATE_CON(0), 6),

	/* PMU peripherals: I2C0, UART0, PWM0, GPIO0 */
	RK3568_GATE_FROM(PCLK_I2C0, PCLK_PDPMU, RK3568_PMU_CLKGATE_CON(1), 0),
	RK3568_DIV_GATE(CLK_I2C0, CLK_PDPMU, 3, 0, 7, RK3568_PMU_CLKGATE_CON(1), 1),
	RK3568_GATE_FROM(PCLK_UART0, PCLK_PDPMU, RK3568_PMU_CLKGATE_CON(1), 2),
	RK3568_MUX_DIV_GATE(CLK_UART0_DIV, 4, 8, 2, 0, 7, RK3568_PMU_CLKGATE_CON(1), 3, PLL_PPLL,
			    RK3568_INT_EXT(RK3568_EXT_USB480M), RK3568_INT_EXT(RK3568_EXT_CPLL),
			    RK3568_INT_EXT(RK3568_EXT_GPLL)),
	RK3568_FRAC(CLK_UART0_FRAC, CLK_UART0_DIV, 5, RK3568_PMU_CLKGATE_CON(1), 4),
	RK3568_MUX(RK3568_INT_UART0_MUX, 4, 10, 2, CLK_UART0_DIV, CLK_UART0_FRAC,
		   RK3568_INT_XIN24M),
	RK3568_GATE_FROM(SCLK_UART0, RK3568_INT_UART0_MUX, RK3568_PMU_CLKGATE_CON(1), 5),
	RK3568_GATE_FROM(PCLK_PWM0, PCLK_PDPMU, RK3568_PMU_CLKGATE_CON(1), 6),
	RK3568_MUX_DIV_GATE(CLK_PWM0, 6, 7, 1, 0, 7, RK3568_PMU_CLKGATE_CON(1), 7,
			    RK3568_INT_XIN24M, CLK_PDPMU),
	RK3568_GATE_FROM(PCLK_GPIO0, PCLK_PDPMU, RK3568_PMU_CLKGATE_CON(1), 9),
	RK3568_MUX_GATE(DBCLK_GPIO0, 6, 15, 1, RK3568_PMU_CLKGATE_CON(1), 10, RK3568_INT_XIN24M,
			RK3568_INT_XIN32K),
};

static const struct rk3568_cru_desc rk3568_pmucru_clk_desc = {
	.mode_con0_off = RK3568_PMU_MODE_CON0,
	.clksel_base_off = RK3568_PMU_CLKSEL_CON(0),
	.plls = rk3568_pmucru_plls,
	.num_plls = ARRAY_SIZE(rk3568_pmucru_plls),
	.nodes = rk3568_pmucru_nodes,
	.num_nodes = ARRAY_SIZE(rk3568_pmucru_nodes),
};

#endif /* DT_HAS_COMPAT_STATUS_OKAY(rockchip_rk3568_pmucru_clk) */

/* ===================== Core Clock Engine ===================== */

struct rk3568_cru_ext {
	const struct device *dev;
	uint32_t id;
};

struct clock_control_rk3568_config {
	DEVICE_MMIO_ROM;
	const struct rk3568_cru_desc *desc;
	struct rk3568_cru_ext ext[RK3568_CRU_MAX_EXT];
	uint8_t num_ext;
};

struct clock_control_rk3568_data {
	DEVICE_MMIO_RAM;
	struct k_spinlock lock;
};

static inline uint32_t rk3568_node_reg_off(const struct rk3568_cru_desc *desc,
					   const struct rk3568_cru_node *node)
{
	if ((node->flags & RK3568_CLK_MODE_REG) != 0U) {
		return desc->mode_con0_off;
	}

	return desc->clksel_base_off + ((uint32_t)node->con * 4U);
}

static const struct rk3568_cru_node *rk3568_node_lookup(const struct rk3568_cru_desc *desc,
							uint16_t clk_id)
{
	for (size_t i = 0U; i < desc->num_nodes; i++) {
		if (desc->nodes[i].id == clk_id) {
			return &desc->nodes[i];
		}
	}

	return NULL;
}

static const struct rk3568_cru_node *rk3568_subsys_lookup(const struct rk3568_cru_desc *desc,
							  clock_control_subsys_t sys)
{
	uintptr_t raw_id = (uintptr_t)sys;

	if (raw_id >= RK3568_INT_ID_BASE) {
		return NULL;
	}

	return rk3568_node_lookup(desc, (uint16_t)raw_id);
}

static const struct rk3568_cru_pll *rk3568_pll_lookup(const struct rk3568_cru_desc *desc,
						      uint16_t clk_id)
{
	for (size_t i = 0U; i < desc->num_plls; i++) {
		if (desc->plls[i].id == clk_id) {
			return &desc->plls[i];
		}
	}

	return NULL;
}

static void rk3568_gate_write(mm_reg_t base, uint32_t gate_off, uint8_t gate_shift, bool enable)
{
	uint32_t val = BIT(gate_shift) << 16;

	if (!enable) {
		val |= BIT(gate_shift);
	}

	sys_write32(val, base + gate_off);
}

static bool rk3568_gate_is_enabled(mm_reg_t base, const struct rk3568_cru_node *node)
{
	if ((node->flags & RK3568_CLK_GATE) == 0U) {
		return true;
	}

	return (sys_read32(base + node->gate_off) & BIT(node->gate_shift)) == 0U;
}

static uint32_t rk3568_pll_get_rate(mm_reg_t base, const struct rk3568_cru_desc *desc,
				    const struct rk3568_cru_pll *pll)
{
	uint32_t mode =
		(sys_read32(base + desc->mode_con0_off) >> pll->mode_shift) & RK3568_PLL_MODE_MASK;
	uint32_t con0;
	uint32_t con1;
	uint32_t fbdiv;
	uint32_t postdiv1;
	uint32_t refdiv;
	uint32_t postdiv2;
	uint64_t rate64;
	uint64_t denom;

	if (mode == RK3568_PLL_MODE_SLOW) {
		return RK3568_XIN24M_HZ;
	}
	if (mode != RK3568_PLL_MODE_NORMAL) {
		return RK3568_XIN32K_HZ;
	}

	con0 = sys_read32(base + RK3568_CRU_PLL_CON(pll->con));
	con1 = sys_read32(base + RK3568_CRU_PLL_CON(pll->con + 1U));

	fbdiv = con0 & RK3568_PLL_FBDIV_MASK;
	postdiv1 = (con0 >> RK3568_PLL_POSTDIV1_SHIFT) & RK3568_PLL_POSTDIV1_MASK;
	refdiv = con1 & RK3568_PLL_REFDIV_MASK;
	postdiv2 = (con1 >> RK3568_PLL_POSTDIV2_SHIFT) & RK3568_PLL_POSTDIV2_MASK;

	denom = (uint64_t)refdiv * postdiv1 * postdiv2;
	if (denom == 0U) {
		return 0U;
	}

	rate64 = (uint64_t)RK3568_XIN24M_HZ * fbdiv;
	if ((con1 & RK3568_PLL_DSMPD_BIT) == 0U) {
		uint32_t frac =
			sys_read32(base + RK3568_CRU_PLL_CON(pll->con + 2U)) & RK3568_PLL_FRAC_MASK;

		rate64 += ((uint64_t)RK3568_XIN24M_HZ * frac) >> 24;
	}

	return (uint32_t)(rate64 / denom);
}

static int rk3568_ext_get_rate(const struct clock_control_rk3568_config *cfg,
			       const struct rk3568_cru_node *node, uint64_t *rate)
{
	const struct rk3568_cru_ext *ext;
	uint32_t ext_rate = 0U;
	int ret;

	if (node->con >= cfg->num_ext) {
		return -ENOTSUP;
	}

	ext = &cfg->ext[node->con];
	if (!device_is_ready(ext->dev)) {
		return -ENODEV;
	}

	ret = clock_control_get_rate(ext->dev, (clock_control_subsys_t)(uintptr_t)ext->id,
				     &ext_rate);
	if (ret != 0) {
		return ret;
	}

	*rate = ext_rate;

	return 0;
}

static int rk3568_node_get_parent(const struct rk3568_cru_desc *desc,
				  const struct rk3568_cru_node *node, uint32_t con,
				  const struct rk3568_cru_node **parent)
{
	uint32_t sel;

	if ((node->flags & RK3568_CLK_MUX) != 0U) {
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

	*parent = rk3568_node_lookup(desc, node->parents[sel]);
	if (*parent == NULL) {
		return -ENOTSUP;
	}

	return 0;
}

static inline bool rk3568_node_has_parent(const struct rk3568_cru_node *node)
{
	return (node->type == RK3568_NODE_CLKSEL) || (node->type == RK3568_NODE_FRAC) ||
	       (node->type == RK3568_NODE_FACTOR);
}

static int rk3568_node_enable(mm_reg_t base, const struct rk3568_cru_desc *desc,
			      const struct rk3568_cru_node *node)
{
	const struct rk3568_cru_node *chain[RK3568_CRU_MAX_DEPTH];
	uint8_t count = 0U;

	/* Parents in another controller (EXT) are owned and kept running by it */
	while (rk3568_node_has_parent(node)) {
		const struct rk3568_cru_node *parent = NULL;
		uint32_t con = 0U;
		int ret;

		if (count >= RK3568_CRU_MAX_DEPTH) {
			return -EIO;
		}

		if ((node->flags & RK3568_CLK_MUX) != 0U) {
			con = sys_read32(base + rk3568_node_reg_off(desc, node));
		}

		ret = rk3568_node_get_parent(desc, node, con, &parent);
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
		if ((chain[count]->flags & RK3568_CLK_GATE) != 0U) {
			rk3568_gate_write(base, chain[count]->gate_off, chain[count]->gate_shift,
					  true);
		}
	}

	return 0;
}

static int rk3568_node_get_rate_frac(const struct device *dev, const struct rk3568_cru_node *node,
				     uint64_t *num, uint64_t *den)
{
	const struct clock_control_rk3568_config *cfg = dev->config;
	const struct rk3568_cru_desc *desc = cfg->desc;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t muls[RK3568_CRU_MAX_DEPTH];
	uint32_t divs[RK3568_CRU_MAX_DEPTH];
	const struct rk3568_cru_pll *pll;
	uint8_t depth = 0U;
	uint64_t cur_num = 0U;
	uint64_t cur_den = 1U;
	int ret = 0;

	while (rk3568_node_has_parent(node)) {
		const struct rk3568_cru_node *parent = NULL;
		uint32_t con = 0U;
		uint32_t mult = 1U;
		uint32_t divisor = 1U;

		if (depth >= RK3568_CRU_MAX_DEPTH) {
			return -EIO;
		}

		if ((node->type == RK3568_NODE_FRAC) ||
		    ((node->flags & (RK3568_CLK_MUX | RK3568_CLK_DIV)) != 0U)) {
			con = sys_read32(base + rk3568_node_reg_off(desc, node));
		}

		ret = rk3568_node_get_parent(desc, node, con, &parent);
		if (ret != 0) {
			return ret;
		}
		if (parent == NULL) {
			return -ENOTSUP;
		}

		if (node->type == RK3568_NODE_FACTOR) {
			divisor = node->fixed_hz;
		} else if (node->type == RK3568_NODE_FRAC) {
			uint32_t fnum = (con >> 16) & 0xFFFFU;
			uint32_t fden = con & 0xFFFFU;

			if ((fnum != 0U) && (fden != 0U)) {
				mult = fnum;
				divisor = fden;
			}
		} else if ((node->flags & RK3568_CLK_DIV) != 0U) {
			uint32_t div_mask = GENMASK(node->div_width - 1U, 0);

			divisor = ((con >> node->div_shift) & div_mask) + 1U;
		} else {
			/* Mux-only or gate-only stage preserves a 1:1 ratio */
		}

		muls[depth] = mult;
		divs[depth] = divisor;
		depth++;
		node = parent;
	}

	switch (node->type) {
	case RK3568_NODE_FIXED:
		cur_num = node->fixed_hz;
		break;
	case RK3568_NODE_PLL:
		pll = rk3568_pll_lookup(desc, node->id);
		if (pll == NULL) {
			ret = -ENOTSUP;
		} else {
			cur_num = rk3568_pll_get_rate(base, desc, pll);
			if (cur_num == 0U) {
				ret = -EIO;
			}
		}
		break;
	case RK3568_NODE_EXT:
		ret = rk3568_ext_get_rate(cfg, node, &cur_num);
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
		if (cur_num > (UINT64_MAX / muls[depth])) {
			return -ERANGE;
		}
		cur_num *= muls[depth];
		if (cur_den > (UINT64_MAX / divs[depth])) {
			return -ERANGE;
		}
		cur_den *= divs[depth];
	}

	*num = cur_num;
	*den = cur_den;

	return 0;
}

static int rk3568_round_rate(uint64_t num, uint64_t den, uint32_t *rate)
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

static int rk3568_node_get_rate(const struct device *dev, const struct rk3568_cru_node *node,
				uint32_t *rate)
{
	uint64_t num;
	uint64_t den;
	int ret;

	ret = rk3568_node_get_rate_frac(dev, node, &num, &den);
	if (ret != 0) {
		return ret;
	}

	return rk3568_round_rate(num, den, rate);
}

static int rk3568_node_set_rate(const struct device *dev, const struct rk3568_cru_node *node,
				uint32_t rate)
{
	const struct clock_control_rk3568_config *cfg = dev->config;
	const struct rk3568_cru_desc *desc = cfg->desc;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	const struct rk3568_cru_node *best_parent = NULL;
	uint32_t best_rate = 0U;
	uint32_t best_sel = 0U;
	uint32_t best_div = 1U;
	uint32_t mask = 0U;
	uint32_t val = 0U;

	if ((node->type != RK3568_NODE_CLKSEL) ||
	    ((node->flags & (RK3568_CLK_MUX | RK3568_CLK_DIV)) == 0U)) {
		return -ENOTSUP;
	}

	for (uint32_t sel = 0U; sel < node->num_parents; sel++) {
		const struct rk3568_cru_node *parent = rk3568_node_lookup(desc, node->parents[sel]);
		uint64_t parent_num;
		uint64_t parent_den;
		uint32_t div_max = 1U;
		uint64_t divisor;
		uint32_t candidate_rate;

		if (parent == NULL) {
			continue;
		}
		/* Without a mux, only the single wired parent may be used */
		if (((node->flags & RK3568_CLK_MUX) == 0U) && (sel != 0U)) {
			break;
		}
		if ((rk3568_node_get_rate_frac(dev, parent, &parent_num, &parent_den) != 0) ||
		    (parent_num == 0U) || (parent_den == 0U)) {
			continue;
		}
		if ((node->flags & RK3568_CLK_DIV) != 0U) {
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
				    (rk3568_round_rate(parent_num, parent_den * divisor,
						       &candidate_rate) != 0) ||
				    (candidate_rate > rate)) {
					divisor = DIV_ROUND_UP(parent_num, scaled_rate);
				}
			}
		}
		if ((divisor > div_max) || (parent_den > (UINT64_MAX / divisor))) {
			continue;
		}

		if (rk3568_round_rate(parent_num, parent_den * divisor, &candidate_rate) != 0) {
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

	/* Make sure the new parent runs before switching to it */
	if (rk3568_gate_is_enabled(base, node)) {
		int ret = rk3568_node_enable(base, desc, best_parent);

		if (ret != 0) {
			return ret;
		}
	}

	if ((node->flags & RK3568_CLK_MUX) != 0U) {
		mask |= GENMASK(node->sel_width - 1U, 0) << node->sel_shift;
		val |= best_sel << node->sel_shift;
	}
	if ((node->flags & RK3568_CLK_DIV) != 0U) {
		mask |= GENMASK(node->div_width - 1U, 0) << node->div_shift;
		val |= (best_div - 1U) << node->div_shift;
	}
	sys_write32((mask << 16) | val, base + rk3568_node_reg_off(desc, node));

	return 0;
}

static int rk3568_verify_desc(const struct clock_control_rk3568_config *cfg)
{
	const struct rk3568_cru_desc *desc = cfg->desc;

	for (size_t i = 0U; i < desc->num_nodes; i++) {
		const struct rk3568_cru_node *node = &desc->nodes[i];

		for (size_t j = 0U; j < i; j++) {
			if (desc->nodes[j].id == node->id) {
				LOG_ERR("duplicate clock id %u", node->id);
				return -EINVAL;
			}
		}

		if (node->type == RK3568_NODE_PLL) {
			if (rk3568_pll_lookup(desc, node->id) == NULL) {
				LOG_ERR("missing PLL entry for id %u", node->id);
				return -EINVAL;
			}
		} else if (node->type == RK3568_NODE_EXT) {
			if (node->con >= cfg->num_ext) {
				LOG_ERR("missing external parent %u for clock %u", node->con,
					node->id);
				return -EINVAL;
			}
		} else if (rk3568_node_has_parent(node)) {
			if (((node->flags & RK3568_CLK_MUX) != 0U) &&
			    (node->num_parents > BIT(node->sel_width))) {
				LOG_ERR("too many parents for clock %u", node->id);
				return -EINVAL;
			}
			for (uint8_t p = 0U; p < node->num_parents; p++) {
				if (rk3568_node_lookup(desc, node->parents[p]) == NULL) {
					LOG_ERR("unknown parent %u for clock %u", node->parents[p],
						node->id);
					return -EINVAL;
				}
			}
		} else {
			/* Fixed-rate root nodes carry no parents or extra table entries */
		}
	}

	return 0;
}

static int clock_control_rk3568_init(const struct device *dev)
{
	const struct clock_control_rk3568_config *cfg = dev->config;
	int ret = rk3568_verify_desc(cfg);

	if (ret != 0) {
		return ret;
	}

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	return 0;
}

static int clock_control_rk3568_on(const struct device *dev, clock_control_subsys_t sys)
{
	const struct clock_control_rk3568_config *cfg = dev->config;
	struct clock_control_rk3568_data *data = dev->data;
	const struct rk3568_cru_node *node = rk3568_subsys_lookup(cfg->desc, sys);
	k_spinlock_key_t key;
	int ret;

	if (node == NULL) {
		return -EINVAL;
	}
	if ((node->flags & RK3568_CLK_GATE) == 0U) {
		return -ENOTSUP;
	}

	key = k_spin_lock(&data->lock);
	ret = rk3568_node_enable(DEVICE_MMIO_GET(dev), cfg->desc, node);
	k_spin_unlock(&data->lock, key);

	return ret;
}

static int clock_control_rk3568_off(const struct device *dev, clock_control_subsys_t sys)
{
	const struct clock_control_rk3568_config *cfg = dev->config;
	struct clock_control_rk3568_data *data = dev->data;
	const struct rk3568_cru_node *node = rk3568_subsys_lookup(cfg->desc, sys);
	k_spinlock_key_t key;

	if (node == NULL) {
		return -EINVAL;
	}
	if ((node->flags & RK3568_CLK_GATE) == 0U) {
		return -ENOTSUP;
	}
	if ((node->flags & RK3568_CLK_CRITICAL) != 0U) {
		return -EPERM;
	}

	key = k_spin_lock(&data->lock);
	rk3568_gate_write(DEVICE_MMIO_GET(dev), node->gate_off, node->gate_shift, false);
	k_spin_unlock(&data->lock, key);

	return 0;
}

static enum clock_control_status clock_control_rk3568_get_status(const struct device *dev,
								 clock_control_subsys_t sys)
{
	const struct clock_control_rk3568_config *cfg = dev->config;
	const struct rk3568_cru_node *node = rk3568_subsys_lookup(cfg->desc, sys);

	if (node == NULL) {
		return CLOCK_CONTROL_STATUS_UNKNOWN;
	}

	return rk3568_gate_is_enabled(DEVICE_MMIO_GET(dev), node) ? CLOCK_CONTROL_STATUS_ON
								  : CLOCK_CONTROL_STATUS_OFF;
}

static int clock_control_rk3568_get_rate(const struct device *dev, clock_control_subsys_t sys,
					 uint32_t *rate)
{
	const struct clock_control_rk3568_config *cfg = dev->config;
	struct clock_control_rk3568_data *data = dev->data;
	const struct rk3568_cru_node *node = rk3568_subsys_lookup(cfg->desc, sys);
	k_spinlock_key_t key;
	int ret;

	if (rate == NULL) {
		return -EINVAL;
	}
	if (node == NULL) {
		return -ENOTSUP;
	}

	key = k_spin_lock(&data->lock);
	ret = rk3568_node_get_rate(dev, node, rate);
	k_spin_unlock(&data->lock, key);

	return ret;
}

static int clock_control_rk3568_set_rate(const struct device *dev, clock_control_subsys_t sys,
					 clock_control_subsys_rate_t rate)
{
	const struct clock_control_rk3568_config *cfg = dev->config;
	struct clock_control_rk3568_data *data = dev->data;
	const struct rk3568_cru_node *node = rk3568_subsys_lookup(cfg->desc, sys);
	uintptr_t req_rate = (uintptr_t)rate;
	k_spinlock_key_t key;
	int ret;

	if (node == NULL) {
		return -ENOTSUP;
	}
	/* Critical clocks feed system buses and must not be re-parented or re-divided */
	if ((node->flags & RK3568_CLK_CRITICAL) != 0U) {
		return -EPERM;
	}
	if ((req_rate == 0U) || (req_rate > UINT32_MAX)) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);
	ret = rk3568_node_set_rate(dev, node, (uint32_t)req_rate);
	k_spin_unlock(&data->lock, key);

	return ret;
}

static DEVICE_API(clock_control, clock_control_rk3568_api) = {
	.on = clock_control_rk3568_on,
	.off = clock_control_rk3568_off,
	.get_rate = clock_control_rk3568_get_rate,
	.set_rate = clock_control_rk3568_set_rate,
	.get_status = clock_control_rk3568_get_status,
};

#define RK3568_CRU_CLK_INIT(inst)                                                                  \
	static struct clock_control_rk3568_data rk3568_cru_clk_data_##inst;                        \
	static const struct clock_control_rk3568_config rk3568_cru_clk_cfg_##inst = {              \
		DEVICE_MMIO_ROM_INIT(DT_INST_PARENT(inst)),                                        \
		.desc = &rk3568_cru_clk_desc,                                                      \
		.num_ext = 0U,                                                                     \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(inst, clock_control_rk3568_init, NULL, &rk3568_cru_clk_data_##inst,  \
			      &rk3568_cru_clk_cfg_##inst, PRE_KERNEL_1,                            \
			      CONFIG_CLOCK_CONTROL_INIT_PRIORITY, &clock_control_rk3568_api);

#define DT_DRV_COMPAT rockchip_rk3568_cru_clk
DT_INST_FOREACH_STATUS_OKAY(RK3568_CRU_CLK_INIT)
#undef DT_DRV_COMPAT

#define RK3568_PMUCRU_EXT(inst, name)                                                              \
	{                                                                                          \
		.dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR_BY_NAME(inst, name)),                     \
		.id = DT_INST_CLOCKS_CELL_BY_NAME(inst, name, clkid),                              \
	}

#define RK3568_PMUCRU_CLK_INIT(inst)                                                               \
	static struct clock_control_rk3568_data rk3568_pmucru_clk_data_##inst;                     \
	static const struct clock_control_rk3568_config rk3568_pmucru_clk_cfg_##inst = {           \
		DEVICE_MMIO_ROM_INIT(DT_INST_PARENT(inst)),                                        \
		.desc = &rk3568_pmucru_clk_desc,                                                   \
		.ext =                                                                             \
			{                                                                          \
				[RK3568_EXT_GPLL] = RK3568_PMUCRU_EXT(inst, gpll),                 \
				[RK3568_EXT_CPLL] = RK3568_PMUCRU_EXT(inst, cpll),                 \
				[RK3568_EXT_USB480M] = RK3568_PMUCRU_EXT(inst, usb480m),           \
			},                                                                         \
		.num_ext = RK3568_CRU_MAX_EXT,                                                     \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(inst, clock_control_rk3568_init, NULL,                               \
			      &rk3568_pmucru_clk_data_##inst, &rk3568_pmucru_clk_cfg_##inst,       \
			      PRE_KERNEL_1, CONFIG_CLOCK_CONTROL_INIT_PRIORITY,                    \
			      &clock_control_rk3568_api);

#define DT_DRV_COMPAT rockchip_rk3568_pmucru_clk
DT_INST_FOREACH_STATUS_OKAY(RK3568_PMUCRU_CLK_INIT)
#undef DT_DRV_COMPAT
