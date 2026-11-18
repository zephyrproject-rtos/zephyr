/*
 * Copyright (C) 2024 Alif Semiconductor.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include "dphy_dw.h"
#include "dsi_dw_priv.h"

LOG_MODULE_REGISTER(dphy_dw, CONFIG_MIPI_DSI_LOG_LEVEL);

/* Maximum time to wait for PLL lock and for the lanes to reach stop state. */
#define DPHY_DW_STARTUP_TIMEOUT_US 1000000U

/* Context passed to the test and control interface helpers. */
struct dphy_dw_ctx {
	const struct device *dev;
	const struct dphy_dw_ops *ops;
};

static const struct dphy_freq_range frequency_range[] = {
	{80, 0x00, 0x1e9, 21, 17, 15, 10},      {90, 0x10, 0x1e9, 23, 17, 16, 10},
	{100, 0x20, 0x1e9, 22, 17, 16, 10},     {110, 0x30, 0x1e9, 25, 18, 17, 11},
	{120, 0x01, 0x1e9, 26, 20, 18, 11},     {130, 0x11, 0x1e9, 27, 19, 19, 11},
	{140, 0x21, 0x1e9, 27, 19, 19, 11},     {150, 0x31, 0x1e9, 28, 20, 20, 12},
	{160, 0x02, 0x1e9, 30, 21, 22, 13},     {170, 0x12, 0x1e9, 30, 21, 23, 13},
	{180, 0x22, 0x1e9, 31, 21, 23, 13},     {190, 0x32, 0x1e9, 32, 22, 24, 13},
	{205, 0x03, 0x1e9, 35, 22, 25, 13},     {220, 0x13, 0x1e9, 37, 26, 27, 15},
	{235, 0x23, 0x1e9, 38, 28, 27, 16},     {250, 0x33, 0x1e9, 41, 29, 30, 17},
	{275, 0x04, 0x1e9, 43, 29, 32, 18},     {300, 0x14, 0x1e9, 45, 32, 35, 19},
	{325, 0x25, 0x1e9, 48, 33, 36, 18},     {350, 0x35, 0x1e9, 51, 35, 40, 20},
	{400, 0x05, 0x1e9, 59, 37, 44, 21},     {450, 0x16, 0x1e9, 65, 40, 49, 23},
	{500, 0x26, 0x1e9, 71, 41, 54, 24},     {550, 0x37, 0x1e9, 77, 44, 57, 26},
	{600, 0x07, 0x1e9, 82, 46, 64, 27},     {650, 0x18, 0x1e9, 87, 48, 67, 28},
	{700, 0x28, 0x1e9, 94, 52, 71, 29},     {750, 0x39, 0x1e9, 99, 52, 75, 31},
	{800, 0x09, 0x1e9, 105, 55, 82, 32},    {850, 0x19, 0x1e9, 110, 58, 85, 32},
	{900, 0x29, 0x1e9, 115, 58, 88, 35},    {950, 0x3a, 0x1e9, 120, 62, 93, 36},
	{1000, 0x0a, 0x1e9, 128, 63, 99, 38},   {1050, 0x1a, 0x1e9, 132, 65, 102, 38},
	{1100, 0x2a, 0x1e9, 138, 67, 106, 39},  {1150, 0x3b, 0x1e9, 146, 69, 112, 42},
	{1200, 0x0b, 0x1e9, 151, 71, 117, 43},  {1250, 0x1b, 0x1e9, 153, 74, 120, 45},
	{1300, 0x2b, 0x1e9, 160, 73, 124, 46},  {1350, 0x3c, 0x1e9, 165, 76, 130, 47},
	{1400, 0x0c, 0x1e9, 172, 78, 134, 49},  {1450, 0x1c, 0x1e9, 177, 80, 138, 49},
	{1500, 0x2c, 0x1e9, 183, 81, 143, 52},  {1550, 0x3d, 0x10f, 191, 84, 147, 52},
	{1600, 0x0d, 0x118, 194, 85, 152, 52},  {1650, 0x1d, 0x121, 201, 86, 155, 53},
	{1700, 0x2e, 0x12a, 208, 88, 161, 53},  {1750, 0x3e, 0x132, 212, 89, 165, 53},
	{1800, 0x0e, 0x13b, 220, 90, 171, 54},  {1850, 0x1e, 0x144, 223, 92, 175, 54},
	{1900, 0x2f, 0x14d, 231, 91, 180, 55},  {1950, 0x3f, 0x155, 236, 95, 185, 56},
	{2000, 0x0f, 0x15e, 243, 97, 190, 56},  {2050, 0x40, 0x167, 248, 99, 194, 58},
	{2100, 0x41, 0x170, 252, 100, 199, 59}, {2150, 0x42, 0x178, 259, 102, 204, 61},
	{2200, 0x43, 0x181, 266, 105, 210, 62}, {2250, 0x44, 0x18a, 269, 109, 213, 63},
	{2300, 0x45, 0x193, 272, 109, 217, 65}, {2350, 0x46, 0x19b, 281, 112, 225, 66},
	{2400, 0x47, 0x1a4, 283, 115, 226, 66}, {2450, 0x48, 0x1ad, 282, 115, 226, 67},
	{2500, 0x49, 0x1e9, 281, 118, 227, 67},
};

static const struct dphy_pll_vco_ctrl vco_ctrl_range[] = {
	{MHZ(1170), MHZ(1250), 0x03},      {MHZ(975), MHZ(1230), 0x07},
	{MHZ(853.125), MHZ(1025.0), 0x08}, {MHZ(706.875), MHZ(896.875), 0x08},
	{MHZ(585), MHZ(743.125), 0x0b},    {MHZ(487.5), MHZ(615), 0x0f},
	{MHZ(426.56), MHZ(512.5), 0x10},   {MHZ(353.4), MHZ(484.4), 0x10},
	{MHZ(292.5), MHZ(371.5), 0x13},    {MHZ(243.75), MHZ(307.5), 0x17},
	{MHZ(213.3), MHZ(256.25), 0x18},   {MHZ(176.72), MHZ(224.2), 0x18},
	{MHZ(146.25), MHZ(185.78), 0x1b},  {MHZ(121.88), MHZ(153.75), 0x1f},
	{MHZ(106.64), MHZ(125.12), 0x20},  {MHZ(88.36), MHZ(112.1), 0x20},
	{MHZ(73.13), MHZ(92.9), 0x23},     {MHZ(60.93), MHZ(76.87), 0x27},
	{MHZ(53.32), MHZ(64), 0x28},       {MHZ(44.18), MHZ(56), 0x28},
	{MHZ(40), MHZ(46.44), 0x2b},
};

static void dphy_dw_test_set(const struct dphy_dw_ctx *ctx, enum dphy_dw_test_signal sig,
			     uint8_t value)
{
	ctx->ops->test_write(ctx->dev, DPHY_DW_TEST_PORT_TX, sig, value);
}

static void dphy_dw_ctrl_set(const struct dphy_dw_ctx *ctx, enum dphy_dw_ctrl_signal sig,
			     uint32_t value)
{
	ctx->ops->ctrl_write(ctx->dev, sig, value);
}

/* Latch the 12-bit address of a TX test control register: 4-bit MSB, then 8-bit LSB. */
static void mipi_dphy_select_register(const struct dphy_dw_ctx *ctx, uint16_t address)
{
	dphy_dw_test_set(ctx, DPHY_DW_TESTCLK, 0U);
	dphy_dw_test_set(ctx, DPHY_DW_TESTEN, 0U);
	dphy_dw_test_set(ctx, DPHY_DW_TESTEN, 1U);
	dphy_dw_test_set(ctx, DPHY_DW_TESTCLK, 1U);
	dphy_dw_test_set(ctx, DPHY_DW_TESTDIN, 0U);
	dphy_dw_test_set(ctx, DPHY_DW_TESTCLK, 0U);
	dphy_dw_test_set(ctx, DPHY_DW_TESTEN, 0U);
	dphy_dw_test_set(ctx, DPHY_DW_TESTDIN, (uint8_t)(address >> 8U));
	dphy_dw_test_set(ctx, DPHY_DW_TESTCLK, 1U);
	dphy_dw_test_set(ctx, DPHY_DW_TESTCLK, 0U);
	dphy_dw_test_set(ctx, DPHY_DW_TESTEN, 1U);
	dphy_dw_test_set(ctx, DPHY_DW_TESTCLK, 1U);
	dphy_dw_test_set(ctx, DPHY_DW_TESTDIN, (uint8_t)address);
	dphy_dw_test_set(ctx, DPHY_DW_TESTCLK, 0U);
}

static uint8_t mipi_dphy_read_register(const struct dphy_dw_ctx *ctx, uint16_t address)
{
	uint8_t ret;

	mipi_dphy_select_register(ctx, address);
	ret = ctx->ops->test_read(ctx->dev, DPHY_DW_TEST_PORT_TX);
	dphy_dw_test_set(ctx, DPHY_DW_TESTEN, 0U);

	return ret;
}

static void mipi_dphy_write_register(const struct dphy_dw_ctx *ctx, uint16_t address,
				     uint8_t data)
{
	mipi_dphy_select_register(ctx, address);
	dphy_dw_test_set(ctx, DPHY_DW_TESTEN, 0U);
	dphy_dw_test_set(ctx, DPHY_DW_TESTDIN, data);
	dphy_dw_test_set(ctx, DPHY_DW_TESTCLK, 1U);
	dphy_dw_test_set(ctx, DPHY_DW_TESTCLK, 0U);
}

static void mipi_dphy_mask_write_register(const struct dphy_dw_ctx *ctx, uint16_t address,
					  uint8_t data, uint8_t mask, uint8_t shift)
{
	uint8_t tmp = mipi_dphy_read_register(ctx, address);

	tmp &= ~(mask << shift);
	tmp |= (data & mask) << shift;
	mipi_dphy_write_register(ctx, address, tmp);
}

static int dphy_pll_calculate_mnp(uint32_t pll_fout, uint16_t *pll_m, uint16_t *pll_n,
				  uint8_t *pll_p, uint8_t *vco_ctrl, uint32_t ref_clk_freq)
{
	uint32_t delta = UINT32_MAX;
	uint32_t cand;
	float freq_mhz = pll_fout / 1000000.0;

	if ((pll_fout > vco_ctrl_range[0].max_freq) ||
	    (pll_fout < vco_ctrl_range[ARRAY_SIZE(vco_ctrl_range) - 1].min_freq)) {
		LOG_ERR("Invalid Frequency requested.");
		return -EINVAL;
	}

	for (int i = 0; i < ARRAY_SIZE(vco_ctrl_range); i++) {
		uint16_t m, n;
		uint8_t p, vco;
		uint32_t calculated_freq;
		float tmp;

		if (pll_fout > vco_ctrl_range[i].max_freq) {
			break;
		}
		if (pll_fout < vco_ctrl_range[i].min_freq) {
			continue;
		}

		vco = vco_ctrl_range[i].vco_ctrl;
		p = PLL_OUT_DIV_FACTOR(vco);
		for (n = 1; n <= 16; n++) {
			if ((ref_clk_freq / n) > MHZ(24) || (ref_clk_freq / n) < MHZ(8)) {
				continue;
			}

			m = CEIL((freq_mhz * 2 * p * n) / (ref_clk_freq / 1000000.0f));

			tmp = ref_clk_freq / (n * (p << 1));
			tmp *= m;

			calculated_freq = (uint32_t)tmp;
			cand = pll_fout > calculated_freq ? pll_fout - calculated_freq :
				calculated_freq - pll_fout;
			if (cand < delta) {
				delta = cand;
				*pll_m = m;
				*pll_n = n;
				*pll_p = p;
				*vco_ctrl = vco;
			}
		}
	}

	if (!(*pll_m)) {
		return -EINVAL;
	}
	return 0;
}

static int dphy_dw_config_pll(const struct dphy_dw_ctx *ctx, struct dphy_dsi_settings *phy,
			      uint32_t ref_clk_freq)
{
	float temp_freq;
	uint8_t tmp = 0;

	/*
	 * PLL configuration mechanism:
	 *	0 - through SoC registers.
	 *	1 - through Test Control interface.
	 */
	/* Enable PLL shadow cntrl bit:config through test cntrl interface. */
	dphy_dw_ctrl_set(ctx, DPHY_DW_CTRL_PLL_SHADOW_CONTROL, 1U);

	/*
	 * PLL clksel[1:0]:
	 *	2b'00 - Clocks stopped
	 *	2b'01 - Clocks generated
	 *	2b'10 - Buffered clkext
	 *	2b'11 - Forbidden
	 *
	 * Select output clock to be generated by the PLL (clksel - 2b'01).
	 */
	dphy_dw_ctrl_set(ctx, DPHY_DW_CTRL_PLL_CLKSEL, 1U);

	/* Set PLL m[9:0] to regs - 0x179, 0x17a */
	mipi_dphy_mask_write_register(ctx, dphy4txtester_DIG_RDWR_TX_PLL_28,
				      (uint8_t)phy->pll_m, 0xff, 0x0);
	mipi_dphy_mask_write_register(ctx, dphy4txtester_DIG_RDWR_TX_PLL_29,
				      (uint8_t)(phy->pll_m >> 8), 0x3, 0x0);

	tmp = mipi_dphy_read_register(ctx, dphy4txtester_DIG_RDWR_TX_PLL_30);
	/* Override the feedback divider m with above written values. */
	tmp |= BIT(0);

	/* Set up vco_cntrl value. */
	tmp &= ~(0x3f << 1);
	tmp |= (phy->vco_cntrl & 0x3f) << 1;
	tmp |= BIT(7);
	mipi_dphy_write_register(ctx, dphy4txtester_DIG_RDWR_TX_PLL_30, tmp);

	/* Set up n[3:0] */
	tmp = mipi_dphy_read_register(ctx, dphy4txtester_DIG_RDWR_TX_PLL_27);
	tmp &= ~(0xf << 3);
	tmp |= (((phy->pll_n - 1) & 0xf) << 3) | BIT(7);
	mipi_dphy_write_register(ctx, dphy4txtester_DIG_RDWR_TX_PLL_27, tmp);

	/* Setup charge-pump bias */
	mipi_dphy_mask_write_register(ctx, dphy4txtester_DIG_RDWR_TX_PLL_1,
				      DPHY_CPBIAS_CNTRL, 0x7f, 0);

	/* Setup Integral charge-pump co-efficient */
	mipi_dphy_mask_write_register(ctx, dphy4txtester_DIG_RDWR_TX_PLL_5,
				      DPHY_INT_CNTRL, 0x3f, 2);

	/* Setup GMP Control register */
	mipi_dphy_mask_write_register(ctx, dphy4txtester_DIG_RDWR_TX_PLL_5, DPHY_GMP_CNTRL, 0x3, 0);

	/* Setup the PLL reference voltage control */
	mipi_dphy_mask_write_register(ctx, dphy4txtester_DIG_RDWR_TX_CB_3, 0x02, 0x7, 0);

	/* Setup proportional charge-pump co-efficient */
	mipi_dphy_mask_write_register(ctx, dphy4txtester_DIG_RDWR_TX_PLL_17,
				      DPHY_PROP_CNTRL, 0x3f, 0);

	/* Enable the PLL power. */
	mipi_dphy_mask_write_register(ctx, dphy4txtester_DIG_RDWR_TX_PLL_17, 3, 0x3, 6);

	/* Final PLL Frequency calibrated */
	temp_freq = ref_clk_freq;
	temp_freq /= (phy->pll_n * (phy->pll_p << 1));
	temp_freq *= phy->pll_m;

	phy->pll_fout = (uint32_t)temp_freq;
	return 0;
}

int dphy_dw_master_setup(const struct device *dev, const struct dphy_dw_ops *ops,
			 uint32_t cfg_clk_hz, uint32_t ref_clk_hz, struct dphy_dsi_settings *phy)
{
	const struct dphy_dw_ctx ctx = {
		.dev = dev,
		.ops = ops,
	};
	uint32_t bitrate_mbps = DIV_ROUND_UP(phy->pll_fout, MHZ(1)) << 1;
	uint32_t lanes = BIT_MASK(phy->num_lanes);
	uint8_t cfgclkfreqrange = 0;
	uint8_t hsfreq = 0;
	int ret = 0;
	uint32_t i;

	for (i = 0; ((i < ARRAY_SIZE(frequency_range) - 1) &&
		     (bitrate_mbps > frequency_range[i].bitrate_in_mbps));
	     i++) {
	}

	hsfreq = frequency_range[i].hsfreqrange;
	LOG_DBG("hsfrequency - %d", hsfreq);

	/* Return the HS->LP and LP->HS timings to the calling driver. */
	phy->clk_hs2lp = frequency_range[i].clk_hs2lp;
	phy->clk_lp2hs = frequency_range[i].clk_lp2hs;
	phy->lane_hs2lp = frequency_range[i].lane_hs2lp;
	phy->lane_lp2hs = frequency_range[i].lane_lp2hs;

	LOG_DBG("CLK HS2LP: %d, CLK LP2HS: %d, LANE_HS2LP: %d, LANE_LP2HS: %d", phy->clk_hs2lp,
		phy->clk_lp2hs, phy->lane_hs2lp, phy->lane_lp2hs);

	/* Enable the data lanes in use. */
	dphy_dw_ctrl_set(&ctx, DPHY_DW_CTRL_ENABLE, lanes);

	/* Put D-PHY in shutdown mode prior to configuring the D-PHY. */
	dphy_dw_ctrl_set(&ctx, DPHY_DW_CTRL_RSTZ, 0U);
	dphy_dw_ctrl_set(&ctx, DPHY_DW_CTRL_SHUTDOWNZ, 0U);

	/* Set tx_rxz = 1 to enable D-PHY master side calibration. */
	dphy_dw_ctrl_set(&ctx, DPHY_DW_CTRL_TX_RXZ, 1U);

	/* Reset the RX and TX test and control interfaces. */
	ops->test_write(dev, DPHY_DW_TEST_PORT_RX, DPHY_DW_TESTCLR, 1U);
	ops->test_write(dev, DPHY_DW_TEST_PORT_TX, DPHY_DW_TESTCLR, 1U);

	k_busy_wait(1);

	ops->test_write(dev, DPHY_DW_TEST_PORT_RX, DPHY_DW_TESTCLR, 0U);
	ops->test_write(dev, DPHY_DW_TEST_PORT_TX, DPHY_DW_TESTCLR, 0U);

	/* Set up the HS frequency range. */
	dphy_dw_ctrl_set(&ctx, DPHY_DW_CTRL_HSFREQRANGE, hsfreq);

	/* Set TX register 0x16A: pll_mpll_prog_rw[1:0] */
	mipi_dphy_write_register(&ctx, dphy4txtester_DIG_RDWR_TX_PLL_13, 0x03);
	/*
	 * Set LP RX contention detector voltage ref as 325mV
	 * (reg 0x1ab[1:0] - 2b'10)
	 * and LPTX ref voltage selection as 1200mV
	 * (reg 0x1ab[2] = 1b'1)
	 */
	mipi_dphy_write_register(&ctx, dphy4txtester_DIG_RDWR_TX_CB_1, 0x6);

	mipi_dphy_write_register(&ctx, dphy4txtester_DIG_RDWR_TX_CB_0, 0x53);

	/*
	 * For datarates < 450 Mbps or when in HS BIST modes,
	 * clkdiv_clk_en must be enabled. To do this, write 1'b1 in TX
	 * config register with address 0x1ac bit [4].
	 */
	if (bitrate_mbps < 450) {
		mipi_dphy_mask_write_register(&ctx, dphy4txtester_DIG_RDWR_TX_CB_2, 1, 1, 4);
	}

	/*
	 * Set TX test ctrl register 0x402 txclk_term_lowcap_lp00_en_ovr_en_rw,
	 * txclk_term_lowcap_lp00_en_ovr_rw (bits [1:0]) to 2b'10)
	 */
	mipi_dphy_write_register(&ctx, dphy4txtester_DIG_RDWR_TX_CLK_TERMLOWCAP, 0x2);
	if (bitrate_mbps < 1000) {
		/* SR_OSC_FREQ_TARGET[11:0] - 657 = 0x291 */
		mipi_dphy_write_register(&ctx, dphy4txtester_DIG_RDWR_TX_SLEW_5, 0x91);
		mipi_dphy_write_register(&ctx, dphy4txtester_DIG_RDWR_TX_SLEW_6, 0x2);
		mipi_dphy_mask_write_register(&ctx, dphy4txtester_DIG_RDWR_TX_SLEW_7, 0x11, 0x11,
					      0);
	} else if (bitrate_mbps >= 1000 && bitrate_mbps < 1500) {
		/* SR_OSC_FREQ_TARGET[11:0] - 920 = 0x398 */
		mipi_dphy_write_register(&ctx, dphy4txtester_DIG_RDWR_TX_SLEW_5, 0x98);
		mipi_dphy_write_register(&ctx, dphy4txtester_DIG_RDWR_TX_SLEW_6, 0x3);
	}

	/* For disabled lanes set sr_finished_ovr_en = 1, sr_finished_ovr = 1,
	 * srcal_en_ovr_en = 1, through test control registers.
	 *	0x310 - Clock lane slew-rate calibration override.
	 *	0x50b - lane0 slew-rate calibration override.
	 *	0x70b - lane1 slew-rate calibration override.
	 *	0x90b - lane2 slew-rate calibration override.
	 *	0xb0b - lane3 slew-rate calibration override.
	 */
	if (phy->num_lanes == 1) {
		mipi_dphy_write_register(&ctx, dphy4txtester_DIG_RDWR_TX_LANE1_SLEWRATE_0, 0xe);
	}
	mipi_dphy_write_register(&ctx, dphy4txtester_DIG_RDWR_TX_LANE2_SLEWRATE_0, 0xe);
	mipi_dphy_write_register(&ctx, dphy4txtester_DIG_RDWR_TX_LANE3_SLEWRATE_0, 0xe);

	cfgclkfreqrange = ((cfg_clk_hz / MHZ(1)) - 17) << 2;
	dphy_dw_ctrl_set(&ctx, DPHY_DW_CTRL_CFGCLKFREQRANGE, cfgclkfreqrange);

	/*
	 * Find the parameters for the PLL to be written to DPLL config
	 */
	ret = dphy_pll_calculate_mnp(phy->pll_fout, &phy->pll_m, &phy->pll_n, &phy->pll_p,
				     &phy->vco_cntrl, ref_clk_hz);
	if (ret) {
		LOG_ERR("Failed to set the frequency!");
		return ret;
	}

	LOG_DBG("vco_cntrl: 0x%02x M: %d, N: %d P: %d", phy->vco_cntrl, phy->pll_m, phy->pll_n,
		phy->pll_p);

	/* Configure the PLL */
	ret = dphy_dw_config_pll(&ctx, phy, ref_clk_hz);
	if (ret) {
		LOG_ERR("PLL configuration failed.");
		return ret;
	}

	/* Set the base direction of the master side D-PHY lanes to TX. */
	dphy_dw_ctrl_set(&ctx, DPHY_DW_CTRL_BASEDIR, 0U);

	/* Do not force the lanes into receive mode. */
	dphy_dw_ctrl_set(&ctx, DPHY_DW_CTRL_FORCERXMODE, 0U);

	/*
	 * Enable clock and put D-PHY in start-up.
	 */
	k_busy_wait(1);
	dphy_dw_ctrl_set(&ctx, DPHY_DW_CTRL_ENABLECLK, 1U);
	k_busy_wait(1);
	dphy_dw_ctrl_set(&ctx, DPHY_DW_CTRL_SHUTDOWNZ, 1U);
	k_busy_wait(1);
	dphy_dw_ctrl_set(&ctx, DPHY_DW_CTRL_RSTZ, 1U);

	/* Wait for PLL to lock to the desired frequency. */
	if (!WAIT_FOR(ops->status_read(dev, DPHY_DW_STATUS_LOCK) != 0U,
		      DPHY_DW_STARTUP_TIMEOUT_US, k_busy_wait(1))) {
		LOG_ERR("D-PLL not locked to desired frequency.");
		return -ETIMEDOUT;
	}

	/* Wait for LP11 state to be driven. */
	if (!WAIT_FOR((ops->status_read(dev, DPHY_DW_STATUS_STOPSTATECLK) != 0U) &&
			      ((ops->status_read(dev, DPHY_DW_STATUS_STOPSTATEDATA) & lanes) ==
			       lanes),
		      DPHY_DW_STARTUP_TIMEOUT_US, k_busy_wait(1))) {
		LOG_ERR("D-PHY not locked to Stop-State. clk: %u data: 0x%x",
			ops->status_read(dev, DPHY_DW_STATUS_STOPSTATECLK),
			ops->status_read(dev, DPHY_DW_STATUS_STOPSTATEDATA));
		return -ETIMEDOUT;
	}

	return 0;
}
