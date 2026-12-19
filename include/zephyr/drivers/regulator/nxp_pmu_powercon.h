/* SPDX-FileCopyrightText: Copyright 2026 NXP */
/* SPDX-License-Identifier: Apache-2.0 */

/**
 * @file
 * @brief Low-power requests for NXP PMU/POWERCON regulators.
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_REGULATOR_NXP_PMU_POWERCON_H_
#define ZEPHYR_INCLUDE_DRIVERS_REGULATOR_NXP_PMU_POWERCON_H_

#include <zephyr/drivers/regulator.h>
#include <zephyr/pm/state.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup regulator_nxp_pmu_powercon NXP PMU/POWERCON low-power profiles
 * @ingroup regulator_interface
 * @{
 */

/** An omitted request leaves the system power state's default in effect. */
enum pmu_powercon_lp_switch {
	PMU_POWERCON_LP_UNSPECIFIED, /**< No request. */
	PMU_POWERCON_LP_ON,          /**< Require the output or sensor to be on. */
	PMU_POWERCON_LP_OFF,         /**< Require the output or sensor to be off. */
};

/** DCDC PFM has value zero, so it cannot represent an omitted mode. */
#define PMU_POWERCON_LP_MODE_UNSPECIFIED UINT8_MAX

/** One regulator's requests for a particular system state and substate. */
struct pmu_powercon_lp_profile {
	struct pm_state_constraint target;  /**< System state selected by zephyr,power-state. */
	enum pmu_powercon_lp_switch output; /**< Output power request. */
	enum pmu_powercon_lp_switch sensor; /**< Window sensor request. */
	regulator_mode_t mode;              /**< Output mode or PMU_POWERCON_LP_MODE_UNSPECIFIED. */
	int32_t voltage_uv;                 /**< Target in microvolts or zero if omitted. */
};

/** Matching low-power profiles. An output with no enabled match has a NULL pointer. */
struct pmu_powercon_lp_profiles {
	const struct pmu_powercon_lp_profile *dcdc;    /**< Core DCDC. */
	const struct pmu_powercon_lp_profile *ldo0v8;  /**< 0.8 V LDO. */
	const struct pmu_powercon_lp_profile *ldo1v8;  /**< 1.8 V LDO. */
	const struct pmu_powercon_lp_profile *ldovdda; /**< Analog supply LDO. */
	const struct pmu_powercon_lp_profile *ldoa;    /**< CGU LDOA. */
	const struct pmu_powercon_lp_profile *ldoq;    /**< CGU LDOQ. */
	uint8_t dcdc_core_level; /**< Coarse PMU code when the DCDC voltage is specified. */
};

/**
 * @brief Look up the low-power requests of all outputs on a PMU/POWERCON controller.
 *
 * The lookup matches both the system state and substate exactly. The returned
 * pointers refer to constant devicetree data and remain valid for the lifetime
 * of the image. This operation reads no hardware and changes no enable counts.
 * The board supplies compatible output modes, shared trims and sensor thresholds.
 *
 * @param controller PMU/POWERCON controller device.
 * @param state Non-Active system power state.
 * @param substate_id Substate of @p state.
 * @param[out] lp_profiles Matching requests. Unchanged on error.
 *
 * @retval 0 Lookup succeeded, including when no output has a matching request.
 * @retval -EINVAL Invalid controller, state or result pointer.
 * @retval -ENODEV The controller or an output with a matching request is not ready.
 */
int pmu_powercon_get_lp_profiles(const struct device *controller, enum pm_state state,
				 uint8_t substate_id, struct pmu_powercon_lp_profiles *lp_profiles);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_REGULATOR_NXP_PMU_POWERCON_H_ */
