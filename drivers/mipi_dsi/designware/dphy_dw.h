/*
 * Copyright (C) 2024 Alif Semiconductor.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Programming of the Synopsys DesignWare MIPI D-PHY v1.2 (bidirectional) as
 * the transmitter of a DesignWare MIPI DSI host.
 *
 * The D-PHY is configured through its test and control interface and a set of
 * system control signals. Which registers drive these depends on the SoC, so
 * the caller provides them as callbacks in struct dphy_dw_ops.
 */

#ifndef ZEPHYR_DRIVERS_MIPI_DSI_DESIGNWARE_DPHY_DW_H_
#define ZEPHYR_DRIVERS_MIPI_DSI_DESIGNWARE_DPHY_DW_H_

#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/sys/util.h>

/* DPHY TX Regs */
#define dphy4txtester_DIG_RDWR_TX_SYS_3            0x004
#define dphy4txtester_DIG_RD_TX_SYS_0              0x01e
#define dphy4txtester_DIG_RD_TX_SYS_1              0x01f
#define dphy4txtester_DIG_RDWR_TX_CB_0             0x1aa
#define dphy4txtester_DIG_RDWR_TX_CB_1             0x1ab
#define dphy4txtester_DIG_RDWR_TX_CB_2             0x1ac
#define dphy4txtester_DIG_RDWR_TX_CB_3             0x1ad
#define dphy4txtester_DIG_RDWR_TX_DAC_0            0x1da
#define dphy4txtester_DIG_RD_TX_DAC_0              0x1f2
#define dphy4txtester_DIG_RDWR_TX_SLEW_0           0x26b
#define dphy4txtester_DIG_RDWR_TX_SLEW_5           0x270
#define dphy4txtester_DIG_RDWR_TX_SLEW_6           0x271
#define dphy4txtester_DIG_RDWR_TX_SLEW_7           0x272
#define dphy4txtester_DIG_RDWR_TX_CLK_TERMLOWCAP   0x402
#define dphy4txtester_DIG_RDWR_TX_LANE0_LANE_0     0x501
#define dphy4txtester_DIG_RDWR_TX_LANE1_LANE_0     0x701
#define dphy4txtester_DIG_RDWR_TX_LANE1_SLEWRATE_0 0x70b
#define dphy4txtester_DIG_RDWR_TX_LANE2_SLEWRATE_0 0x90b
#define dphy4txtester_DIG_RDWR_TX_LANE3_SLEWRATE_0 0xb0b

/* TX PLL register index */
#define dphy4txtester_DIG_RDWR_TX_PLL_0  0x15d
#define dphy4txtester_DIG_RDWR_TX_PLL_1  0x15e
#define dphy4txtester_DIG_RDWR_TX_PLL_5  0x162
#define dphy4txtester_DIG_RDWR_TX_PLL_9  0x166
#define dphy4txtester_DIG_RDWR_TX_PLL_10 0x167
#define dphy4txtester_DIG_RDWR_TX_PLL_13 0x16a
#define dphy4txtester_DIG_RDWR_TX_PLL_17 0x16e
#define dphy4txtester_DIG_RDWR_TX_PLL_27 0x178
#define dphy4txtester_DIG_RDWR_TX_PLL_28 0x179
#define dphy4txtester_DIG_RDWR_TX_PLL_29 0x17a
#define dphy4txtester_DIG_RDWR_TX_PLL_30 0x17b
#define dphy4txtester_DIG_RD_TX_PLL_0    0x191

/* Charge-pump Programmability */
#define DPHY_CPBIAS_CNTRL            0
#define DPHY_GMP_CNTRL               0x01
#define DPHY_INT_CNTRL               0x04
#define DPHY_PROP_CNTRL              0x10
#define DPHY_CB_VREF_MPLL_REG_REL_RW 0x02

/* Oscillation target for slew rate calibration */
#define DPHY_LESS_THEN_1GBPS_SR_OSC_FREQ_TARGET 657UL
#define DPHY_MORE_THEN_1GBPS_SR_OSC_FREQ_TARGET 920UL

struct dphy_freq_range {
	uint16_t bitrate_in_mbps;
	uint8_t hsfreqrange;
	uint16_t osc_freq_target;
	uint16_t clk_lp2hs;
	uint16_t clk_hs2lp;
	uint16_t lane_lp2hs;
	uint16_t lane_hs2lp;
};

struct dphy_pll_vco_ctrl {
	float min_freq;
	float max_freq;
	uint8_t vco_ctrl;
};

/*
 * vco_cntrl[5:3] dictate the output division factor
 *	vco_cntrl[5:3]	Output Division Factor
 *	3b'000			2
 *	3b'001			4
 *	3b'010			8
 *	3b'011			16
 *	3b'100			32
 *	3b'101			64
 */
#define PLL_OUT_DIV_FACTOR(vco_cntrl) (1 << ((0x7 & ((vco_cntrl) >> 3)) + 1))

/* Utility functions. */
#define CEIL(x)  (((x) - (uint32_t)(x)) > 0 ? ((uint32_t)(x) + 1) : (uint32_t)(x))

/** Test and control interfaces of the D-PHY, one for each lane direction. */
enum dphy_dw_test_port {
	DPHY_DW_TEST_PORT_TX,
	DPHY_DW_TEST_PORT_RX,
};

/** Inputs of a D-PHY test and control interface. */
enum dphy_dw_test_signal {
	/** testclr: clears the interface and presets the D-PHY registers */
	DPHY_DW_TESTCLR,
	/** testclk: strobes testdin into the D-PHY */
	DPHY_DW_TESTCLK,
	/** testen: selects an address (1) or a data (0) operation */
	DPHY_DW_TESTEN,
	/** testdin[7:0]: data input bus */
	DPHY_DW_TESTDIN,
};

/** System control inputs of the D-PHY and of its PLL. */
enum dphy_dw_ctrl_signal {
	/** shutdownz: places the whole D-PHY in power down when 0 */
	DPHY_DW_CTRL_SHUTDOWNZ,
	/** rstz: places the D-PHY digital section in reset when 0 */
	DPHY_DW_CTRL_RSTZ,
	/** enableclk: enables the clock lane */
	DPHY_DW_CTRL_ENABLECLK,
	/** enable_N: bit N enables data lane N */
	DPHY_DW_CTRL_ENABLE,
	/** tx_rxz: master (1) or slave (0) D-PHY */
	DPHY_DW_CTRL_TX_RXZ,
	/** basedir_N: bit N set starts data lane N as receiver */
	DPHY_DW_CTRL_BASEDIR,
	/** forcerxmode_N: bit N forces data lane N into receive mode */
	DPHY_DW_CTRL_FORCERXMODE,
	/** hsfreqrange[6:0]: high-speed bit rate range */
	DPHY_DW_CTRL_HSFREQRANGE,
	/** cfgclkfreqrange[7:0]: configuration clock frequency range */
	DPHY_DW_CTRL_CFGCLKFREQRANGE,
	/** PLL shadow_control: PLL configured through the test interface (1) or the SoC (0) */
	DPHY_DW_CTRL_PLL_SHADOW_CONTROL,
	/** PLL clksel[1:0]: PLL output clock selection */
	DPHY_DW_CTRL_PLL_CLKSEL,
};

/** Status outputs of the D-PHY. */
enum dphy_dw_status_signal {
	/** lock: the PLL is locked */
	DPHY_DW_STATUS_LOCK,
	/** stopstateclk: the clock lane is in stop state */
	DPHY_DW_STATUS_STOPSTATECLK,
	/** stopstatedata_N: bit N set when data lane N is in stop state */
	DPHY_DW_STATUS_STOPSTATEDATA,
};

/** SoC specific access to the D-PHY signals. */
struct dphy_dw_ops {
	/** Drive an input of a test and control interface. */
	void (*test_write)(const struct device *dev, enum dphy_dw_test_port port,
			   enum dphy_dw_test_signal signal, uint8_t value);
	/** Read testdout[7:0] of a test and control interface. */
	uint8_t (*test_read)(const struct device *dev, enum dphy_dw_test_port port);
	/** Drive a system control input. */
	void (*ctrl_write)(const struct device *dev, enum dphy_dw_ctrl_signal signal,
			   uint32_t value);
	/** Read a status output. */
	uint32_t (*status_read)(const struct device *dev, enum dphy_dw_status_signal signal);
};

struct dphy_dsi_settings;

/**
 * @brief Configure and start the D-PHY as a DSI transmitter.
 *
 * Runs the D-PHY start-up sequence and returns once the PLL is locked and the
 * lanes are in stop state.
 *
 * @param dev Device passed to the callbacks in @p ops.
 * @param ops SoC specific access to the D-PHY signals.
 * @param cfg_clk_hz Frequency of the D-PHY configuration clock (cfg_clk).
 * @param ref_clk_hz Frequency of the D-PHY PLL reference clock (refclk).
 * @param phy num_lanes and pll_fout give the requested configuration. On
 *            success, pll_fout holds the frequency the PLL produces and the
 *            remaining fields describe the D-PHY configuration.
 *
 * @retval 0 The D-PHY is running.
 * @retval -EINVAL The requested PLL frequency cannot be generated.
 * @retval -ETIMEDOUT The PLL did not lock or the lanes did not reach stop state.
 */
int dphy_dw_master_setup(const struct device *dev, const struct dphy_dw_ops *ops,
			 uint32_t cfg_clk_hz, uint32_t ref_clk_hz, struct dphy_dsi_settings *phy);

#endif /* ZEPHYR_DRIVERS_MIPI_DSI_DESIGNWARE_DPHY_DW_H_ */
