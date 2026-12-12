/*
 * Copyright (c) 2026 Texas Instruments Incorporated
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Certified PHYs of the CC2340R5. Each object points to an LRF_Config from
 * hal_ti (source/ti/radio_phys/cc23x0r5/) and selects one of its sub-PHYs.
 * PHYs the application does not use are removed at link time.
 *
 * Each device has its own catalog file, built only for that SoC (see
 * CMakeLists.txt). PHYs are certified per device, so another CC23x0 part
 * only has the PHYs its own catalog defines.
 */

#include <zephyr/drivers/basic_radio/ti_cc23x0.h>

#include <ti/drivers/rcl/LRF.h>

/* phyFeatures of the BLE 5 generic configuration (sub-PHY selection) */
#define PHY_FEATURE_BLE5_1M    0x0000U
#define PHY_FEATURE_BLE5_2M    0x0001U
#define PHY_FEATURE_BLE5_CODED 0x0002U

#define BAND_2G4_MIN_HZ 2400000000U
#define BAND_2G4_MAX_HZ 2483500000U
#define IEEE_2G4_MIN_HZ 2405000000U
#define IEEE_2G4_MAX_HZ 2480000000U

/* Default runtime parameters: 2440 MHz (IEEE 802.15.4 channel 18), 0 dBm */
#define DEFAULT_FREQ_HZ   2440000000U
#define DEFAULT_SYNC_WORD 0x930B51DEU
#define DEFAULT_TX_DBM    0

/* Exported by hal_ti, no header declares them */
extern const LRF_Config LRF_config_ble5_1m_2m_coded_generic;
extern const LRF_Config LRF_config_ieee_802_15_4_generic;
extern const LRF_Config LRF_config_prop_250kbps_msk_fec;
extern const LRF_Config LRF_config_prop_2mbps_320khz_gfsk;

BASIC_RADIO_CC23X0_PHY_DEFINE(basic_radio_cc23x0_phy_ble5_1m, &LRF_config_ble5_1m_2m_coded_generic,
			      PHY_FEATURE_BLE5_1M, BAND_2G4_MIN_HZ, BAND_2G4_MAX_HZ,
			      DEFAULT_FREQ_HZ, DEFAULT_SYNC_WORD, DEFAULT_TX_DBM);

BASIC_RADIO_CC23X0_PHY_DEFINE(basic_radio_cc23x0_phy_ble5_2m, &LRF_config_ble5_1m_2m_coded_generic,
			      PHY_FEATURE_BLE5_2M, BAND_2G4_MIN_HZ, BAND_2G4_MAX_HZ,
			      DEFAULT_FREQ_HZ, DEFAULT_SYNC_WORD, DEFAULT_TX_DBM);

/* Coded TX rate bit not set: S=8 */
BASIC_RADIO_CC23X0_PHY_DEFINE(basic_radio_cc23x0_phy_ble5_coded,
			      &LRF_config_ble5_1m_2m_coded_generic, PHY_FEATURE_BLE5_CODED,
			      BAND_2G4_MIN_HZ, BAND_2G4_MAX_HZ, DEFAULT_FREQ_HZ, DEFAULT_SYNC_WORD,
			      DEFAULT_TX_DBM);

BASIC_RADIO_CC23X0_PHY_DEFINE(basic_radio_cc23x0_phy_ieee_802_15_4,
			      &LRF_config_ieee_802_15_4_generic, 0U, IEEE_2G4_MIN_HZ,
			      IEEE_2G4_MAX_HZ, DEFAULT_FREQ_HZ, DEFAULT_SYNC_WORD, DEFAULT_TX_DBM);

BASIC_RADIO_CC23X0_PHY_DEFINE(basic_radio_cc23x0_phy_prop_250kbps_msk_fec,
			      &LRF_config_prop_250kbps_msk_fec, 0U, BAND_2G4_MIN_HZ,
			      BAND_2G4_MAX_HZ, DEFAULT_FREQ_HZ, DEFAULT_SYNC_WORD, DEFAULT_TX_DBM);

BASIC_RADIO_CC23X0_PHY_DEFINE(basic_radio_cc23x0_phy_prop_2mbps_320khz_gfsk,
			      &LRF_config_prop_2mbps_320khz_gfsk, 0U, BAND_2G4_MIN_HZ,
			      BAND_2G4_MAX_HZ, DEFAULT_FREQ_HZ, DEFAULT_SYNC_WORD, DEFAULT_TX_DBM);

/*
 * Standard PHY profiles. Empty until the profiles are agreed between
 * vendors. The CC2340R5 is a 2.4 GHz radio, so the sub-GHz profiles stay
 * NULL.
 */
const struct basic_radio_cc23x0_phy *const
	basic_radio_cc23x0_std_phys[BASIC_RADIO_STD_PHY_COUNT] = {
	[BASIC_RADIO_STD_PHY_2GFSK_1M] = NULL,
	[BASIC_RADIO_STD_PHY_2GFSK_50K] = NULL,
};

const struct basic_radio_cc23x0_phy *const basic_radio_cc23x0_phy_default =
	&basic_radio_cc23x0_phy_ble5_1m;
