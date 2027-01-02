/*
 * Copyright (c) 2019-2020 Peter Bigot Consulting, LLC
 * Copyright (c) 2021 NXP
 * Copyright (c) 2022 Nordic Semiconductor ASA
 * Copyright (c) 2023 EPAM Systems
 * Copyright (c) 2023 Meta Platforms
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @ingroup regulator_interface
 * @brief Main header file for regulator driver API.
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_REGULATOR_H_
#define ZEPHYR_INCLUDE_DRIVERS_REGULATOR_H_

/**
 * @brief Interfaces for regulators.
 * @defgroup regulator_interface Regulator
 * @since 2.4
 * @version 0.1.0
 * @ingroup io_interfaces
 * @{
 *
 * @defgroup devicetree-regulator Devicetree Regulator API
 * @ingroup devicetree
 * @ingroup regulator_interface
 * @{
 * @}
 */

#include <errno.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#ifdef CONFIG_REGULATOR_THREAD_SAFE_REFCNT
#include <zephyr/kernel.h>
#endif
#include <zephyr/sys/slist.h>
#include <zephyr/sys/util_macro.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Opaque type to store regulator DVS states */
typedef uint8_t regulator_dvs_state_t;

/** Opaque type to store regulator modes */
typedef uint8_t regulator_mode_t;

/** Opaque bit map for regulator error flags (see @ref REGULATOR_ERRORS) */
typedef uint8_t regulator_error_flags_t;

/**
 * @name Regulator error flags.
 * @anchor REGULATOR_ERRORS
 * @{
 */

/** Voltage is too high. */
#define REGULATOR_ERROR_OVER_VOLTAGE BIT(0)
/** Current is too high. */
#define REGULATOR_ERROR_OVER_CURRENT BIT(1)
/** Temperature is too high. */
#define REGULATOR_ERROR_OVER_TEMP    BIT(2)
/** Voltage is too low. */
#define REGULATOR_ERROR_UNDER_VOLTAGE BIT(3)

/** @} */

/**
 * @brief Regulator event types
 */
enum regulator_event_type {
	/** @brief Regulator voltage is detected */
	REGULATOR_VOLTAGE_DETECTED,
	/** @brief Regulator voltage is removed */
	REGULATOR_VOLTAGE_REMOVED,
};

/** @brief Regulator event structure */
struct regulator_event {
	/** @brief Event type */
	enum regulator_event_type type;
};

/**
 * @brief Regulator callback function signature
 *
 * @param dev Regulator device instance
 * @param evt Regulator event
 * @param user_data User data
 */
typedef void (*regulator_callback_t)(const struct device *dev,
				     const struct regulator_event *const evt,
				     const void *const user_data);

/**
 * @def_driverbackendgroup{Regulator,regulator_interface}
 * @{
 */

/**
 * @brief Set a DVS state.
 * See regulator_parent_dvs_state_set() for argument description.
 */
typedef int (*regulator_dvs_state_set_t)(const struct device *dev,
					 regulator_dvs_state_t state);

/**
 * @brief Enter ship mode.
 * See regulator_parent_ship_mode() for argument description.
 */
typedef int (*regulator_ship_mode_t)(const struct device *dev);

/**
 * @driver_ops{Regulator Parent}
 */
__subsystem struct regulator_parent_driver_api {
	/** @driver_ops_optional @copybrief regulator_parent_dvs_state_set */
	regulator_dvs_state_set_t dvs_state_set;
	/** @driver_ops_optional @copybrief regulator_parent_ship_mode */
	regulator_ship_mode_t ship_mode;
};

/**
 * @brief Enable a regulator.
 * See regulator_enable() for argument description.
 */
typedef int (*regulator_enable_t)(const struct device *dev);

/**
 * @brief Disable a regulator.
 * See regulator_disable() for argument description.
 */
typedef int (*regulator_disable_t)(const struct device *dev);

/**
 * @brief Obtain the number of supported voltage levels.
 * See regulator_count_voltages() for argument description.
 */
typedef unsigned int (*regulator_count_voltages_t)(const struct device *dev);

/**
 * @brief Obtain the value of a voltage given an index.
 * See regulator_list_voltage() for argument description.
 */
typedef int (*regulator_list_voltage_t)(const struct device *dev,
					unsigned int idx, int32_t *volt_uv);

/**
 * @brief Set the output voltage.
 * See regulator_set_voltage() for argument description.
 */
typedef int (*regulator_set_voltage_t)(const struct device *dev, int32_t min_uv,
				       int32_t max_uv);

/**
 * @brief Obtain output voltage.
 * See regulator_get_voltage() for argument description.
 */
typedef int (*regulator_get_voltage_t)(const struct device *dev,
				       int32_t *volt_uv);

/**
 * @brief Obtain the number of supported current limit levels.
 * See regulator_count_current_limits() for argument description.
 */
typedef unsigned int (*regulator_count_current_limits_t)(const struct device *dev);

/**
 * @brief Obtain the value of a current limit given an index.
 * See regulator_list_current_limit() for argument description.
 */
typedef int (*regulator_list_current_limit_t)(const struct device *dev,
					      unsigned int idx, int32_t *current_ua);

/**
 * @brief Set output current limit.
 * See regulator_set_current_limit() for argument description.
 */
typedef int (*regulator_set_current_limit_t)(const struct device *dev,
					     int32_t min_ua, int32_t max_ua);

/**
 * @brief Get output current limit.
 * See regulator_get_current_limit() for argument description.
 */
typedef int (*regulator_get_current_limit_t)(const struct device *dev,
					     int32_t *curr_ua);

/**
 * @brief Set mode.
 * See regulator_set_mode() for argument description.
 */
typedef int (*regulator_set_mode_t)(const struct device *dev,
				    regulator_mode_t mode);

/**
 * @brief Get mode.
 * See regulator_get_mode() for argument description.
 */
typedef int (*regulator_get_mode_t)(const struct device *dev,
				    regulator_mode_t *mode);

/**
 * @brief Set active discharge setting.
 * See regulator_set_active_discharge() for argument description.
 */
typedef int (*regulator_set_active_discharge_t)(const struct device *dev,
				    bool active_discharge);

/**
 * @brief Get active discharge setting.
 * See regulator_get_active_discharge() for argument description.
 */
typedef int (*regulator_get_active_discharge_t)(const struct device *dev,
				    bool *active_discharge);

/**
 * @brief Get active error flags.
 * See regulator_get_error_flags() for argument description.
 */
typedef int (*regulator_get_error_flags_t)(
	const struct device *dev, regulator_error_flags_t *flags);

/**
 * @brief Set event handler function.
 * See regulator_set_callback() for argument description.
 */
typedef int (*regulator_set_callback_t)(const struct device *dev,
	regulator_callback_t cb, const void *const user_data);

/**
 * @brief Get the hardware enabled state.
 * See regulator_is_enabled() for argument description.
 */
typedef int (*regulator_is_enabled_t)(const struct device *dev);

/**
 * @driver_ops{Regulator}
 */
__subsystem struct regulator_driver_api {
	/** @driver_ops_optional @copybrief regulator_enable */
	regulator_enable_t enable;
	/** @driver_ops_optional @copybrief regulator_disable */
	regulator_disable_t disable;
	/** @driver_ops_optional @copybrief regulator_count_voltages */
	regulator_count_voltages_t count_voltages;
	/** @driver_ops_optional @copybrief regulator_list_voltage */
	regulator_list_voltage_t list_voltage;
	/** @driver_ops_optional @copybrief regulator_set_voltage */
	regulator_set_voltage_t set_voltage;
	/**
	 * @driver_ops_optional @copybrief regulator_get_voltage
	 *
	 * Required if @kconfig{CONFIG_REGULATOR_CONSUMER} is enabled and @c set_voltage is
	 * implemented.
	 */
	regulator_get_voltage_t get_voltage;
	/** @driver_ops_optional @copybrief regulator_count_current_limits */
	regulator_count_current_limits_t count_current_limits;
	/** @driver_ops_optional @copybrief regulator_list_current_limit */
	regulator_list_current_limit_t list_current_limit;
	/** @driver_ops_optional @copybrief regulator_set_current_limit */
	regulator_set_current_limit_t set_current_limit;
	/** @driver_ops_optional @copybrief regulator_get_current_limit */
	regulator_get_current_limit_t get_current_limit;
	/** @driver_ops_optional @copybrief regulator_set_mode */
	regulator_set_mode_t set_mode;
	/** @driver_ops_optional @copybrief regulator_get_mode */
	regulator_get_mode_t get_mode;
	/** @driver_ops_optional @copybrief regulator_set_active_discharge */
	regulator_set_active_discharge_t set_active_discharge;
	/** @driver_ops_optional @copybrief regulator_get_active_discharge */
	regulator_get_active_discharge_t get_active_discharge;
	/** @driver_ops_optional @copybrief regulator_get_error_flags */
	regulator_get_error_flags_t get_error_flags;
	/** @driver_ops_optional @copybrief regulator_set_callback */
	regulator_set_callback_t set_callback;
	/** @driver_ops_optional @copybrief regulator_is_enabled_t */
	regulator_is_enabled_t is_enabled;
};

/** @} */

/** @cond INTERNAL_HIDDEN */

/**
 * @name Regulator flags
 * @anchor REGULATOR_FLAGS
 * @{
 */
/** Indicates regulator must stay always ON */
#define REGULATOR_ALWAYS_ON	           BIT(0)
/** Indicates regulator must be initialized ON */
#define REGULATOR_BOOT_ON	           BIT(1)
/** Indicates if regulator must be enabled when initialized */
#define REGULATOR_INIT_ENABLED             (REGULATOR_ALWAYS_ON | REGULATOR_BOOT_ON)
/** Regulator active discharge state mask */
#define REGULATOR_ACTIVE_DISCHARGE_MASK    GENMASK(3, 2)
/** Regulator active discharge state flag position*/
#define REGULATOR_ACTIVE_DISCHARGE_POS     2
/** Disable regulator active discharge */
#define REGULATOR_ACTIVE_DISCHARGE_DISABLE 0
/** Enable regulator active discharge */
#define REGULATOR_ACTIVE_DISCHARGE_ENABLE  1
/** Leave regulator active discharge state as default */
#define REGULATOR_ACTIVE_DISCHARGE_DEFAULT 2
/** Regulator active discharge set bits */
#define REGULATOR_ACTIVE_DISCHARGE_SET_BITS(x) \
	(((x) << REGULATOR_ACTIVE_DISCHARGE_POS) & REGULATOR_ACTIVE_DISCHARGE_MASK)
/** Regulator active discharge get bits */
#define REGULATOR_ACTIVE_DISCHARGE_GET_BITS(x) \
	(((x) & REGULATOR_ACTIVE_DISCHARGE_MASK) >> REGULATOR_ACTIVE_DISCHARGE_POS)
/** Indicates regulator must be initialized OFF */
#define REGULATOR_BOOT_OFF BIT(4)

/** @} */

/** Indicates initial mode is unknown/not specified */
#define REGULATOR_INITIAL_MODE_UNKNOWN UINT8_MAX

/**
 * @brief Common regulator config.
 *
 * This structure **must** be placed first in the driver's config structure.
 */
struct regulator_common_config {
	/** Minimum allowed voltage, in microvolts. */
	int32_t min_uv;
	/** Maximum allowed voltage, in microvolts. */
	int32_t max_uv;
	/** Initial voltage, in microvolts. */
	int32_t init_uv;
	/** Minimum allowed current, in microamps. */
	int32_t min_ua;
	/** Maximum allowed current, in microamps. */
	int32_t max_ua;
	/** Initial current, in microamps. */
	int32_t init_ua;
	/** Startup delay, in microseconds. */
	uint32_t startup_delay_us;
	/** Off to on delay, in microseconds. */
	uint32_t off_on_delay_us;
	/** Allowed modes */
	const regulator_mode_t *allowed_modes;
	/** Number of allowed modes */
	uint8_t allowed_modes_cnt;
	/** Regulator initial mode */
	regulator_mode_t initial_mode;
	/** Flags (@ref REGULATOR_FLAGS). */
	uint8_t flags;
};

/**
 * @brief Initialize common driver config from devicetree.
 *
 * @param node_id Node identifier.
 */
#define REGULATOR_DT_COMMON_CONFIG_INIT(node_id)                               \
	{                                                                      \
		.min_uv = DT_PROP_OR(node_id, regulator_min_microvolt,         \
				     INT32_MIN),                               \
		.max_uv = DT_PROP_OR(node_id, regulator_max_microvolt,         \
				     INT32_MAX),                               \
		.init_uv = DT_PROP_OR(node_id, regulator_init_microvolt,       \
				      INT32_MIN),			       \
		.min_ua = DT_PROP_OR(node_id, regulator_min_microamp,          \
				     INT32_MIN),                               \
		.max_ua = DT_PROP_OR(node_id, regulator_max_microamp,          \
				     INT32_MAX),                               \
		.init_ua = DT_PROP_OR(node_id, regulator_init_microamp,       \
				      INT32_MIN),			       \
		.startup_delay_us = DT_PROP_OR(node_id, startup_delay_us, 0),  \
		.off_on_delay_us = DT_PROP_OR(node_id, off_on_delay_us, 0),    \
		.allowed_modes = (const regulator_mode_t [])                   \
			DT_PROP_OR(node_id, regulator_allowed_modes, {}),      \
		.allowed_modes_cnt =                                           \
			DT_PROP_LEN_OR(node_id, regulator_allowed_modes, 0),   \
		.initial_mode = DT_PROP_OR(node_id, regulator_initial_mode,    \
					   REGULATOR_INITIAL_MODE_UNKNOWN),    \
		.flags = ((DT_PROP_OR(node_id, regulator_always_on, 0U) *      \
			   REGULATOR_ALWAYS_ON) |                              \
			  (DT_PROP_OR(node_id, regulator_boot_on, 0U) *        \
			   REGULATOR_BOOT_ON) |                                \
			  (REGULATOR_ACTIVE_DISCHARGE_SET_BITS(                \
			   DT_PROP_OR(node_id, regulator_active_discharge,     \
			   REGULATOR_ACTIVE_DISCHARGE_DEFAULT))) |             \
			  (DT_PROP_OR(node_id, regulator_boot_off, 0U) *       \
			   REGULATOR_BOOT_OFF)),                               \
	}

/**
 * @brief Initialize common driver config from devicetree instance.
 *
 * @param inst Instance.
 */
#define REGULATOR_DT_INST_COMMON_CONFIG_INIT(inst)                             \
	REGULATOR_DT_COMMON_CONFIG_INIT(DT_DRV_INST(inst))

/**
 * @brief Common regulator data.
 *
 * This structure **must** be placed first in the driver's data structure.
 */
struct regulator_common_data {
#if defined(CONFIG_REGULATOR_THREAD_SAFE_REFCNT) || defined(__DOXYGEN__)
	/** Lock (only if @kconfig{CONFIG_REGULATOR_THREAD_SAFE_REFCNT}=y) */
	struct k_mutex lock;
#endif
	/** Reference count */
	int refcnt;
#if defined(CONFIG_REGULATOR_CONSUMER)
	int opencnt;
	bool exclusive;
	sys_slist_t consumer_list;
#endif
};

/**
 * @brief Initialize common regulator data.
 *
 * This function **must** be called when driver is initialized.
 *
 * @param dev Regulator device instance.
 */
void regulator_common_data_init(const struct device *dev);

/**
 * @brief Common function to initialize the regulator at init time.
 *
 * This function needs to be called after drivers initialize the regulator. It
 * will:
 *
 * - Automatically enable the regulator if it is set to `regulator-boot-on`
 *   or `regulator-always-on` and increase its usage count.
 * - Automatically disable the regulator if it is set to `regulator-boot-off`.
 * - Configure the regulator mode if `regulator-initial-mode` is set.
 * - Ensure regulator voltage is set to a valid range.
 *
 * Regulators that are enabled by default in hardware, must set @p is_enabled to
 * `true`.
 *
 * @param dev Regulator device instance
 * @param is_enabled Indicate if the regulator is enabled by default in
 * hardware.
 *
 * @return 0 on success, negative errno value on failure.
 */
int regulator_common_init(const struct device *dev, bool is_enabled);

/**
 * @brief Check if regulator is expected to be enabled at init time.
 *
 * @param dev Regulator device instance
 * @retval true Regulator needs to be enabled at init time.
 * @retval false Regulator does not need to be enabled at init time.
 */
static inline bool regulator_common_is_init_enabled(const struct device *dev)
{
	const struct regulator_common_config *config =
		(const struct regulator_common_config *)dev->config;

	return (config->flags & REGULATOR_INIT_ENABLED) != 0U;
}

/**
 * @brief Get minimum supported voltage.
 *
 * @param dev Regulator device instance.
 * @param min_uv Where minimum voltage will be stored, in microvolts.
 *
 * @retval 0 on success.
 * @retval -ENOENT Minimum voltage is not specified.
 */
static inline int regulator_common_get_min_voltage(const struct device *dev, int32_t *min_uv)
{
	const struct regulator_common_config *config =
		(const struct regulator_common_config *)dev->config;

	if (config->min_uv == INT32_MIN) {
		return -ENOENT;
	}

	*min_uv = config->min_uv;
	return 0;
}

/**
 * @brief Get maximum supported voltage.
 *
 * @param dev Regulator device instance.
 * @param max_uv Where maximum voltage will be stored, in microvolts.
 *
 * @retval 0 on success.
 * @retval -ENOENT Maximum voltage is not specified.
 */
static inline int regulator_common_get_max_voltage(const struct device *dev, int32_t *max_uv)
{
	const struct regulator_common_config *config =
		(const struct regulator_common_config *)dev->config;

	if (config->max_uv == INT32_MAX) {
		return -ENOENT;
	}

	*max_uv = config->max_uv;
	return 0;
}

/** @endcond */

/**
 * @brief Regulator Parent Interface
 * @defgroup regulator_parent_interface Regulator Parent Interface
 * @{
 */

/**
 * @brief Set a DVS state.
 *
 * Some PMICs feature DVS (Dynamic Voltage Scaling) by allowing to program the
 * voltage level for multiple states. Such states may be automatically changed
 * by hardware using GPIO pins. Certain MCUs even allow to automatically
 * configure specific output pins when entering low-power modes so that PMIC
 * state is changed without software intervention. This API can be used when
 * state needs to be changed by software.
 *
 * @param dev Parent regulator device instance.
 * @param state DVS state (vendor specific identifier).
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -ENOTSUP Given state is not supported.
 * @retval -EPERM State can't be changed by software.
 * @retval -ENOSYS Function is not implemented.
 */
static inline int regulator_parent_dvs_state_set(const struct device *dev,
						 regulator_dvs_state_t state)
{
	const struct regulator_parent_driver_api *api = DEVICE_API_GET(regulator_parent, dev);

	if (api->dvs_state_set == NULL) {
		return -ENOSYS;
	}

	return api->dvs_state_set(dev, state);
}

/**
 * @brief Enter ship mode.
 *
 * Some PMICs feature a ship mode, which allows the system to save power.
 * Exit from low power is normally by pin transition.
 *
 * This API can be used when ship mode needs to be entered.
 *
 * @param dev Parent regulator device instance.
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -ENOSYS Function is not implemented.
 */
static inline int regulator_parent_ship_mode(const struct device *dev)
{
	const struct regulator_parent_driver_api *api = DEVICE_API_GET(regulator_parent, dev);

	if (api->ship_mode == NULL) {
		return -ENOSYS;
	}

	return api->ship_mode(dev);
}

/** @} */

#if !defined(CONFIG_REGULATOR_CONSUMER) || defined(__DOXYGEN__)
/**
 * @brief Enable a regulator.
 *
 * Reference-counted request that a regulator be turned on. A regulator is
 * considered "on" when it has reached a stable/usable state. Regulators that
 * are always on, or configured in devicetree with `regulator-always-on` will
 * always stay enabled, and so this function will always succeed.
 *
 * @param dev Regulator device instance
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -ENOTSUP Regulator enablement can not be controlled.
 */
int regulator_enable(const struct device *dev);

/**
 * @brief Check if a regulator is enabled.
 *
 * @param dev Regulator device instance.
 *
 * @retval true If regulator is enabled.
 * @retval false If regulator is disabled.
 */
bool regulator_is_enabled(const struct device *dev);

/**
 * @brief Disable a regulator.
 *
 * Release a regulator after a previous regulator_enable() completed
 * successfully. Regulators that are always on, or configured in devicetree with
 * `regulator-always-on` will always stay enabled, and so this function will
 * always succeed.
 *
 * This must be invoked at most once for each successful regulator_enable().
 *
 * @param dev Regulator device instance.
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -ENOTSUP Regulator disablement can not be controlled.
 */
int regulator_disable(const struct device *dev);

/**
 * @brief Obtain the number of supported voltage levels.
 *
 * Each voltage level supported by a regulator gets an index, starting from
 * zero. The total number of supported voltage levels can be used together with
 * regulator_list_voltage() to list all supported voltage levels.
 *
 * @param dev Regulator device instance.
 *
 * @return Number of supported voltages.
 */
static inline unsigned int regulator_count_voltages(const struct device *dev)
{
	const struct regulator_driver_api *api = DEVICE_API_GET(regulator, dev);

	if (api->count_voltages == NULL) {
		return 0U;
	}

	return api->count_voltages(dev);
}

/**
 * @brief Obtain the value of a voltage given an index.
 *
 * Each voltage level supported by a regulator gets an index, starting from
 * zero. Together with regulator_count_voltages(), this function can be used
 * to iterate over all supported voltages.
 *
 * @param dev Regulator device instance.
 * @param idx Voltage index.
 * @param[out] volt_uv Where voltage for the given @p idx will be stored, in
 * microvolts.
 *
 * @retval 0 @p idx corresponds to a supported voltage.
 * @retval -EINVAL @p idx does not correspond to a supported voltage.
 */
static inline int regulator_list_voltage(const struct device *dev,
					 unsigned int idx, int32_t *volt_uv)
{
	const struct regulator_driver_api *api = DEVICE_API_GET(regulator, dev);

	if (api->list_voltage == NULL) {
		return -EINVAL;
	}

	return api->list_voltage(dev, idx, volt_uv);
}
#endif

#if !defined(CONFIG_REGULATOR_CONSUMER) || defined(__DOXYGEN__)
/**
 * @brief Check if a voltage within a window is supported.
 *
 * @param dev Regulator device instance.
 * @param min_uv Minimum voltage in microvolts.
 * @param max_uv maximum voltage in microvolts.
 *
 * @retval true Voltage is supported.
 * @retval false Voltage is not supported.
 */
bool regulator_is_supported_voltage(const struct device *dev, int32_t min_uv, int32_t max_uv);

/**
 * @brief Set the output voltage.
 *
 * The output voltage will be configured to the closest supported output
 * voltage. regulator_get_voltage() can be used to obtain the actual configured
 * voltage. The voltage will be applied to the active or selected mode. Output
 * voltage may be limited using `regulator-min-microvolt` and/or
 * `regulator-max-microvolt` in devicetree.
 *
 * @param dev Regulator device instance.
 * @param min_uv Minimum acceptable voltage in microvolts.
 * @param max_uv Maximum acceptable voltage in microvolts.
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -EINVAL Given voltage window is not valid.
 * @retval -ENOSYS Function is not implemented.
 */
int regulator_set_voltage(const struct device *dev, int32_t min_uv,
			  int32_t max_uv);

/**
 * @brief Obtain output voltage.
 *
 * @param dev Regulator device instance.
 * @param[out] volt_uv Where configured output voltage will be stored.
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -ENOSYS Function is not implemented.
 */
static inline int regulator_get_voltage(const struct device *dev,
					int32_t *volt_uv)
{
	const struct regulator_driver_api *api = DEVICE_API_GET(regulator, dev);

	if (api->get_voltage == NULL) {
		return -ENOSYS;
	}

	return api->get_voltage(dev, volt_uv);
}

/**
 * @brief Obtain the number of supported current limit levels.
 *
 * Each current limit level supported by a regulator gets an index, starting from
 * zero. The total number of supported current limit levels can be used together with
 * regulator_list_current_limit() to list all supported current limit levels.
 *
 * @param dev Regulator device instance.
 *
 * @return Number of supported current limits.
 */
static inline unsigned int regulator_count_current_limits(const struct device *dev)
{
	const struct regulator_driver_api *api = DEVICE_API_GET(regulator, dev);

	if (api->count_current_limits == NULL) {
		return 0U;
	}

	return api->count_current_limits(dev);
}

/**
 * @brief Obtain the value of a current limit given an index.
 *
 * Each current limit level supported by a regulator gets an index, starting from
 * zero. Together with regulator_count_current_limits(), this function can be used
 * to iterate over all supported current limits.
 *
 * @param dev Regulator device instance.
 * @param idx Current index.
 * @param[out] current_ua Where current for the given @p idx will be stored, in
 * microamps.
 *
 * @retval 0 @p idx corresponds to a supported current limit.
 * @retval -EINVAL @p idx does not correspond to a supported current limit.
 */
static inline int regulator_list_current_limit(const struct device *dev,
					       unsigned int idx, int32_t *current_ua)
{
	const struct regulator_driver_api *api = DEVICE_API_GET(regulator, dev);

	if (api->list_current_limit == NULL) {
		return -EINVAL;
	}

	return api->list_current_limit(dev, idx, current_ua);
}

/**
 * @brief Set output current limit.
 *
 * The output current limit will be configured to the closest supported output
 * current limit. regulator_get_current_limit() can be used to obtain the actual
 * configured current limit. Current may be limited using `current-min-microamp`
 * and/or `current-max-microamp` in Devicetree.
 *
 * @param dev Regulator device instance.
 * @param min_ua Minimum acceptable current limit in microamps.
 * @param max_ua Maximum acceptable current limit in microamps.
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -EINVAL Given current limit window is not valid.
 * @retval -ENOSYS Function is not implemented.
 */
int regulator_set_current_limit(const struct device *dev, int32_t min_ua,
				int32_t max_ua);

/**
 * @brief Get output current limit.
 *
 * @param dev Regulator device instance.
 * @param[out] curr_ua Where output current limit will be stored.
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -ENOSYS Function is not implemented.
 */
static inline int regulator_get_current_limit(const struct device *dev,
					      int32_t *curr_ua)
{
	const struct regulator_driver_api *api = DEVICE_API_GET(regulator, dev);

	if (api->get_current_limit == NULL) {
		return -ENOSYS;
	}

	return api->get_current_limit(dev, curr_ua);
}

/**
 * @brief Set mode.
 *
 * Regulators can support multiple modes in order to permit different voltage
 * configuration or better power savings. This API will apply a mode for
 * the regulator. Allowed modes may be limited using `regulator-allowed-modes`
 * devicetree property.
 *
 * @param dev Regulator device instance.
 * @param mode Mode to select for this regulator.
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -ENOTSUP Mode is not supported.
 * @retval -ENOSYS Function is not implemented.
 */
int regulator_set_mode(const struct device *dev, regulator_mode_t mode);

/**
 * @brief Get mode.
 *
 * @param dev Regulator device instance.
 * @param[out] mode Where mode will be stored.
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -ENOSYS Function is not implemented.
 */
static inline int regulator_get_mode(const struct device *dev,
				     regulator_mode_t *mode)
{
	const struct regulator_driver_api *api = DEVICE_API_GET(regulator, dev);

	if (api->get_mode == NULL) {
		return -ENOSYS;
	}

	return api->get_mode(dev, mode);
}

/**
 * @brief Set active discharge setting.
 *
 * @param dev Regulator device instance.
 * @param active_discharge Active discharge enable or disable.
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -ENOSYS Function is not implemented.
 */
static inline int regulator_set_active_discharge(const struct device *dev,
				     bool active_discharge)
{
	const struct regulator_driver_api *api = DEVICE_API_GET(regulator, dev);

	if (api->set_active_discharge == NULL) {
		return -ENOSYS;
	}

	return api->set_active_discharge(dev, active_discharge);
}

/**
 * @brief Get active discharge setting.
 *
 * @param dev Regulator device instance.
 * @param[out] active_discharge Where active discharge will be stored.
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -ENOSYS Function is not implemented.
 */
static inline int regulator_get_active_discharge(const struct device *dev,
				     bool *active_discharge)
{
	const struct regulator_driver_api *api = DEVICE_API_GET(regulator, dev);

	if (api->get_active_discharge == NULL) {
		return -ENOSYS;
	}

	return api->get_active_discharge(dev, active_discharge);
}

/**
 * @brief Get active error flags.
 *
 * @param dev Regulator device instance.
 * @param[out] flags Where error flags will be stored.
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -ENOSYS Function is not implemented.
 */
static inline int regulator_get_error_flags(const struct device *dev,
					    regulator_error_flags_t *flags)
{
	const struct regulator_driver_api *api = DEVICE_API_GET(regulator, dev);

	if (api->get_error_flags == NULL) {
		return -ENOSYS;
	}

	return api->get_error_flags(dev, flags);
}
#endif

/**
 * @brief Set event handler function.
 *
 * The regulator may generate an interrupt when, for example, the voltage is
 * present. This can be used for USB VBUS voltage regulators to notify that a
 * device is connected to a port.
 *
 * @param dev Regulator device instance
 * @param cb Event handler
 * @param user_data User data
 *
 * @retval 0 on success.
 * @retval -ENOSYS Function is not implemented.
 */
static inline int regulator_set_callback(const struct device *dev,
					 regulator_callback_t cb,
					 const void *const user_data)
{
	const struct regulator_driver_api *api = DEVICE_API_GET(regulator, dev);

	if (api->set_callback == NULL) {
		return -ENOSYS;
	}

	return api->set_callback(dev, cb, user_data);
}

#ifdef __cplusplus
}
#endif

/** @} */

#endif /* ZEPHYR_INCLUDE_DRIVERS_REGULATOR_H_ */
