/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SDHC_SDHC_COMMON_H_
#define ZEPHYR_DRIVERS_SDHC_SDHC_COMMON_H_

/**
 * @file sdhc_common.h
 * @brief Common utilities shared by SDHC vendor drivers.
 *
 * This header provides shared configuration structures and helpers that
 * vendor-specific SDHC drivers are expected to use for consistent behavior
 * across the subsystem.  The set of utilities offered here will grow over
 * time; drivers should prefer the helpers in this file over re-implementing
 * equivalent logic locally.
 */

#include <zephyr/drivers/sdhc.h>

/**
 * @name UHS-I bus speed modes of the sd-uhs-modes property
 * @{
 */
#define SDHC_COMMON_SD_UHS_SDR50  BIT(0) /**< SDR50 */
#define SDHC_COMMON_SD_UHS_DDR50  BIT(1) /**< DDR50 */
#define SDHC_COMMON_SD_UHS_SDR104 BIT(2) /**< SDR104 */
/** All UHS-I bus speed modes */
#define SDHC_COMMON_SD_UHS_ALL                                                                     \
	(SDHC_COMMON_SD_UHS_SDR50 | SDHC_COMMON_SD_UHS_DDR50 | SDHC_COMMON_SD_UHS_SDR104)
/** @} */

/** @cond INTERNAL_HIDDEN */
#define SDHC_COMMON_SD_UHS_MODE_DT(node_id, mode, bit)                                             \
	(DT_ENUM_HAS_VALUE(node_id, sd_uhs_modes, mode) ? (bit) : 0)
#define SDHC_COMMON_SD_UHS_MODE_DT_INST(n, mode, bit)                                              \
	SDHC_COMMON_SD_UHS_MODE_DT(DT_DRV_INST(n), mode, bit)
/** @endcond */

/**
 * @brief UHS-I bus speed modes allowed by the sd-uhs-modes property of a node
 *
 * @param node_id DT node identifier.
 * @return Bitmask of SDHC_COMMON_SD_UHS_* values, all modes if the property is absent.
 */
#define SDHC_COMMON_SD_UHS_MODES_DT(node_id)                                                       \
	COND_CODE_1(DT_NODE_HAS_PROP(node_id, sd_uhs_modes),                                       \
		    ((SDHC_COMMON_SD_UHS_MODE_DT(node_id, sdr50, SDHC_COMMON_SD_UHS_SDR50) |       \
		      SDHC_COMMON_SD_UHS_MODE_DT(node_id, ddr50, SDHC_COMMON_SD_UHS_DDR50) |       \
		      SDHC_COMMON_SD_UHS_MODE_DT(node_id, sdr104, SDHC_COMMON_SD_UHS_SDR104))),    \
		    (SDHC_COMMON_SD_UHS_ALL))

/**
 * @brief UHS-I bus speed modes allowed by the sd-uhs-modes property of an instance
 *
 * @param n DT instance number.
 * @return Bitmask of SDHC_COMMON_SD_UHS_* values, all modes if the property is absent.
 */
#define SDHC_COMMON_SD_UHS_MODES_DT_INST(n) SDHC_COMMON_SD_UHS_MODES_DT(DT_DRV_INST(n))

/**
 * @brief SD host controller common configuration
 */
struct sdhc_common_config {
	uint32_t max_current_330;       /**< Max current (mA) at 3.3V */
	uint32_t max_current_300;       /**< Max current (mA) at 3.0V */
	uint32_t max_current_180;       /**< Max current (mA) at 1.8V */
	uint32_t min_bus_freq;          /**< Min bus frequency (Hz) */
	uint32_t max_bus_freq;          /**< Max bus frequency (Hz) */
	uint32_t power_delay_ms;        /**< Delay for power up */
	uint8_t bus_width;              /**< Data bus width */
	uint8_t sd_uhs_modes;           /**< Allowed UHS-I modes (SDHC_COMMON_SD_UHS_*) */
	bool mmc_hs200_1_8v;            /**< HS200 support */
	bool mmc_hs400_1_8v;            /**< HS400 support */
	bool mmc_hs400_enhanced_strobe; /**< HS400 enhanced strobe mode support */
	bool non_removable;             /**< Card is non-removable */
};

/**
 * @brief SD host controller common configuration initialization for node
 */
#define SDHC_COMMON_CONFIG_DT_INIT(node_id)                                                        \
	{                                                                                          \
		.max_current_330 = DT_PROP(node_id, max_current_330),                              \
		.max_current_300 = DT_PROP(node_id, max_current_300),                              \
		.max_current_180 = DT_PROP(node_id, max_current_180),                              \
		.min_bus_freq = DT_PROP(node_id, min_bus_freq),                                    \
		.max_bus_freq = DT_PROP(node_id, max_bus_freq),                                    \
		.power_delay_ms = DT_PROP(node_id, power_delay_ms),                                \
		.bus_width = DT_PROP_OR(node_id, bus_width, 1),                                    \
		.sd_uhs_modes = SDHC_COMMON_SD_UHS_MODES_DT(node_id),                              \
		.mmc_hs200_1_8v = DT_PROP(node_id, mmc_hs200_1_8v),                                \
		.mmc_hs400_1_8v = DT_PROP(node_id, mmc_hs400_1_8v),                                \
		.mmc_hs400_enhanced_strobe = DT_PROP(node_id, mmc_hs400_enhanced_strobe),          \
		.non_removable = DT_PROP_OR(node_id, non_removable, false),                        \
	}

/**
 * @brief SD host controller common configuration initialization for instance
 */
#define SDHC_COMMON_CONFIG_DT_INST_INIT(n) SDHC_COMMON_CONFIG_DT_INIT(DT_DRV_INST(n))

/**
 * @brief Convert enum sd_voltage to a human-readable string
 *
 * @param voltage Enum value
 * @return String like "1.8V" or "3.3V", or "Unknown" for out-of-range values
 */
static inline const char *sd_voltage_str(enum sd_voltage voltage)
{
	static const char *const sig_vol_str[] = {
		[0] = "Unset",		 [SD_VOL_3_3_V] = "3.3V", [SD_VOL_3_0_V] = "3.0V",
		[SD_VOL_1_8_V] = "1.8V", [SD_VOL_1_2_V] = "1.2V",
	};

	if (voltage >= 0 && voltage < ARRAY_SIZE(sig_vol_str)) {
		return sig_vol_str[voltage];
	} else {
		return "Unknown";
	}
}

/**
 * @brief Convert enum timing to a human-readable string
 *
 * @param timing Enum value
 * @return String like "LEGACY" or "HS200", or "Unknown" for out-of-range values
 */
static inline const char *sdhc_timing_mode_str(enum sdhc_timing_mode timing)
{
	static const char *const timing_str[] = {
		[0] = "Unset",
		[SDHC_TIMING_LEGACY] = "LEGACY",
		[SDHC_TIMING_HS] = "HS",
#ifdef CONFIG_SDHC_SUPPORTS_UHS
		[SDHC_TIMING_SDR12] = "SDR12",
		[SDHC_TIMING_SDR25] = "SDR25",
		[SDHC_TIMING_SDR50] = "SDR50",
		[SDHC_TIMING_SDR104] = "SDR104",
		[SDHC_TIMING_DDR50] = "DDR50",
		[SDHC_TIMING_DDR52] = "DDR52",
		[SDHC_TIMING_HS200] = "HS200",
		[SDHC_TIMING_HS400] = "HS400",
#endif /* CONFIG_SDHC_SUPPORTS_UHS */
	};

	if (timing >= 0 && timing < ARRAY_SIZE(timing_str)) {
		return timing_str[timing];
	} else {
		return "Unknown";
	}
}

/**
 * @brief Initialize host properties from DT-derived configuration.
 *
 * Populates @p props with values sourced from @p cfg, which is generated
 * from the device tree node of the host controller. Typically called once
 * during driver initialization before passing @p props to the SDHC subsystem.
 *
 * @param props Output structure to be populated.
 * @param cfg   DT-derived configuration for the host controller.
 */
void sdhc_common_dt_props_init(struct sdhc_host_props *props, const struct sdhc_common_config *cfg);

/**
 * @brief Restrict host properties and capabilities with DT-derived configuration.
 *
 * Clears UHS-I bus speed modes, 8-bit bus support and eMMC HS400 modes in
 * @p props that @p cfg or the controller's hardware capabilities do not allow.
 * Call it after @ref sdhc_common_dt_props_init and after reading the host
 * capabilities from the controller.
 *
 * @param props Host properties to restrict.
 * @param cfg   DT-derived configuration for the host controller.
 */
void sdhc_common_dt_props_restrict(struct sdhc_host_props *props,
				   const struct sdhc_common_config *cfg);

#endif /* ZEPHYR_DRIVERS_SDHC_SDHC_COMMON_H_ */
