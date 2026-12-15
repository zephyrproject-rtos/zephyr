/*
 * Copyright (C) 2023 Intel Corporation
 * Copyright (C) 2026 Altera Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SDHC_SDHC_CDNS_H
#define ZEPHYR_DRIVERS_SDHC_SDHC_CDNS_H

#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/regulator.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/drivers/sdhc.h>
#include <zephyr/sd/sd_spec.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include "sdhc_standard_core.h"

/* Voltage of the bus IO lines supply for 3.3 V and 1.8 V signalling */
#define SDHC_CDNS_VQMMC_3_3_UV 3300000
#define SDHC_CDNS_VQMMC_1_8_UV 1800000

/* Settling time of the bus IO lines supply after a voltage change */
#define SDHC_CDNS_VQMMC_SETTLE_MS 200U

/* Size of one ADMA2 descriptor line with a 64-bit address, the larger of the two */
#define SDHC_CDNS_ADMA2_LINE_SIZE sizeof(struct sdhc_adma2_desc64)

/**
 * @brief Holds device private data.
 */
struct sdhc_cdns_data {
	/**< Standard host data, mapping of the slot registers set; must be first */
	struct sdhc_standard_host_common_data standard;
	/**< Mapped address of the host registers set */
	mm_reg_t host_base;
	/**< SD host controller timing mode the PHY is configured for */
	uint32_t timing_mode;
	/**< ADMA2 descriptor table */
	uint8_t adma2_table[MAX(1, CONFIG_SDHC_CDNS_DESC_SIZE) * SDHC_CDNS_ADMA2_LINE_SIZE]
		__aligned(CONFIG_SDHC_BUFFER_ALIGNMENT);
};

/**
 * @brief Holds SDHC configuration data.
 */
struct sdhc_cdns_config {
	/**< Standard host config, slot registers set and sdhc.yaml properties; must be first */
	struct sdhc_standard_host_common_config standard;
	/**< Pointer to the device structure representing the clock bus */
	const struct device *clock_dev;
	/**< device structure representing the clock ID */
	clock_control_subsys_t clock_id;
	/**< Reset lines toggled at init, in devicetree order */
	const struct reset_dt_spec *resets;
	/**< Number of entries in resets */
	size_t num_resets;
	/**< Supply of the bus IO lines, NULL if the board does not switch it */
	const struct device *vqmmc;
	/**< Connects the interrupt, NULL when the controller is polled */
	void (*irq_config_fn)(void);
	/**< Physical address of the host registers set */
	uintptr_t host_phys;
	/**< Size of the host registers set, 0 without a "host" region */
	size_t host_size;
	/**< Card detection pin available or not */
	bool broken_cd;
	/* Cadence specific quirks */
	const struct sdhc_cdns_quirks *const quirks;
	/* Cadence specific quirks config */
	const void *quirk_config;
};

/* Vendor quirks per driver instance */
struct sdhc_cdns_quirks {
	/* One-time PHY bring-up at device init, before any mode is selected. */
	int (*phy_init)(const struct device *dev);
	/* Apply PHY/HRS tuning for a negotiated SDHC_TIMING_* mode. */
	int (*phy_config)(const struct device *dev);
};

/* clang-format off */
#define SDHC_CDNS_QUIRK_CONFIG(dev)                                                                \
	(((const struct sdhc_cdns_config *)(dev)->config)->quirk_config)

#if DT_HAS_COMPAT_STATUS_OKAY(cdns_sd6hc)
#include "sdhc_cdns6.h"
#endif

#define SDHC_CDNS_HAS_QUIRK(n)                                                                     \
	DT_NODE_VENDOR_HAS_IDX(DT_DRV_INST(n), 1)

#define SDHC_CDNS_QUIRK_GET(n) COND_CODE_1(SDHC_CDNS_HAS_QUIRK(n),                                 \
			(&sdhc_cdns_quirks_##n),                                                   \
			(NULL))

#define SDHC_CDNS_QUIRK_CONFIG_GET(n)                                                              \
	COND_CODE_1(SDHC_CDNS_HAS_QUIRK(n),                                                        \
			(&sdhc_cdns_quirk_config_##n),                                             \
			(NULL))

#define CDNS_QUIRK_FUNC_DEFINE(fname)                                                              \
	static inline int sdhc_cdns_quirk_##fname(const struct device *dev)                        \
	{                                                                                          \
		const struct sdhc_cdns_config *const config = dev->config;                         \
		const struct sdhc_cdns_quirks *const quirks = config->quirks;                      \
	                                                                                           \
		if (quirks != NULL && quirks->fname != NULL) {                                     \
			return config->quirks->fname(dev);                                         \
		}                                                                                  \
		return 0;                                                                          \
	}

CDNS_QUIRK_FUNC_DEFINE(phy_init)
CDNS_QUIRK_FUNC_DEFINE(phy_config)
/* clang-format on */

#endif /* ZEPHYR_DRIVERS_SDHC_SDHC_CDNS_H */
