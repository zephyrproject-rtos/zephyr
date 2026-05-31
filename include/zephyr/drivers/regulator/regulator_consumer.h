/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Regulator consumer API.
 */

#ifndef ZEPHYR_DRIVERS_REGULATOR_REGULATOR_CONSUMER_H_
#define ZEPHYR_DRIVERS_REGULATOR_REGULATOR_CONSUMER_H_

#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <zephyr/drivers/regulator.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(CONFIG_REGULATOR_CONSUMER)

/**
 * @brief Regulator consumer API.
 * @defgroup regulator_consumer_interface Regulator Consumer
 * @ingroup regulator_interface
 * @{
 */

/**
 * @brief Initialize a @ref regulator consumer descriptor from a devicetree supply.
 *
 * The regulator device is the node referenced by the @p rail ``-supply`` phandle of @p node, as
 * described by the devicetree regulator binding:
 * https://www.kernel.org/doc/Documentation/devicetree/bindings/regulator/regulator.yaml
 *
 * @param node Node identifier of the consumer device.
 * @param rail Supply name without the ``-supply`` suffix, in lowercase with underscores.
 */
#define DT_REGULATOR_GET_DEVICE(node, rail)                                                        \
	{                                                                                          \
		.rdev = DEVICE_DT_GET(DT_PHANDLE(node, rail##_supply)),                            \
		.regulator_params = {.min_uV = 0, .max_uV = 0, .mode = 0},                         \
		.enable_count = 0,                                                                 \
		.always_on = false,                                                                \
		.dev = DEVICE_DT_GET(node),                                                        \
	}

/**
 * @brief Initialize a @ref regulator consumer descriptor from a devicetree supply.
 *
 * @param inst Instance number of the consumer device.
 * @param rail Supply name without the ``-supply`` suffix, in lowercase with underscores.
 *
 * @see DT_REGULATOR_GET_DEVICE
 */
#define DT_REGULATOR_INST_GET_DEVICE(inst, rail) DT_REGULATOR_GET_DEVICE(DT_DRV_INST(inst), rail)

/** @brief Regulator acquisition type. */
enum regulator_get_type {
	/** The regulator is shared with other consumers. */
	REGULATOR_NORMAL,
	/** The regulator is owned by a single consumer. */
	REGULATOR_EXCLUSIVE,
	/** @cond INTERNAL_HIDDEN */
	MAX_REGULATOR_TYPE
	/** @endcond */
};

/** @brief Per-consumer regulator requests. */
struct regulator_parameters {
	/** Minimum voltage requested by the consumer (uV). */
	int32_t min_uV;
	/** Maximum voltage requested by the consumer (uV). */
	int32_t max_uV;
	/** Operating mode requested by the consumer. */
	regulator_mode_t mode;
};

/** @brief Regulator consumer descriptor. */
struct regulator {
	/** Regulator device supplying the consumer. */
	const struct device *rdev;
	/** Requests made by this consumer. */
	struct regulator_parameters regulator_params;
	/** Number of enable requests made by this consumer. */
	uint32_t enable_count;
	/** Regulator device is always on. */
	bool always_on;
	/** Consumer device. */
	const struct device *dev;
	/** @cond INTERNAL_HIDDEN */
	sys_snode_t node;
	/** @endcond */
};

/** @cond INTERNAL_HIDDEN */
struct regulator_dev_data {
	struct regulator_common_data common_data;
};

struct regulator_config {
	struct regulator_common_config config;
};
/** @endcond */

/**
 * @brief Acquire a shared regulator.
 *
 * The acquisition is permanent: there is no release function, so @p regulator must be statically
 * allocated and can be acquired only once.
 *
 * @param regulator Consumer descriptor with @c rdev set, see @ref DT_REGULATOR_GET_DEVICE.
 *
 * @retval 0 On success.
 * @retval -EINVAL If @p regulator or its regulator device is NULL, or @p regulator was already
 *                 acquired.
 * @retval -ENODEV If the regulator device is not ready.
 * @retval -EPERM If the regulator is held exclusively by another consumer.
 * @retval -errno Other negative errno code from the driver.
 */
int regulator_get(struct regulator *regulator);

/**
 * @brief Acquire a regulator.
 *
 * @param regulator Consumer descriptor with @c rdev set, see @ref DT_REGULATOR_GET_DEVICE.
 * @param rtype Acquisition type.
 *
 * @retval 0 On success.
 * @retval -EINVAL If @p regulator or its regulator device is NULL, @p rtype is invalid,
 *                 @p regulator was already acquired, or an exclusive acquisition is requested
 *                 while other consumers hold the regulator.
 * @retval -ENODEV If the regulator device is not ready.
 * @retval -EPERM If the regulator is held exclusively by another consumer.
 */
int regulator_get_type(struct regulator *regulator, enum regulator_get_type rtype);

/**
 * @brief Enable a regulator on behalf of a consumer.
 *
 * The regulator device is enabled when the first consumer enables it. Calls are reference
 * counted per consumer and per regulator device.
 *
 * @param regulator Consumer descriptor.
 *
 * @retval 0 On success, or if the regulator is always on or cannot be switched.
 * @retval -EINVAL If @p regulator is NULL.
 * @retval -ENODEV If the regulator device is NULL or not configured.
 * @retval -ENOSYS If the regulator device has no driver API.
 * @retval -errno Other negative errno code from the driver.
 */
int regulator_enable(struct regulator *regulator);

/**
 * @brief Check if a regulator is enabled.
 *
 * @param regulator Consumer descriptor.
 *
 * @retval true If the regulator is enabled.
 * @retval false If the regulator is disabled or @p regulator is NULL.
 */
bool regulator_is_enabled(struct regulator *regulator);

/**
 * @brief Disable a regulator on behalf of a consumer.
 *
 * The regulator device is disabled when the last consumer disables it.
 *
 * @param regulator Consumer descriptor.
 *
 * @retval 0 On success, or if the regulator is always on.
 * @retval -EINVAL If @p regulator is NULL or the consumer's enable count is zero.
 * @retval -ENODEV If the regulator device is NULL or not configured.
 * @retval -ENOSYS If the regulator device has no driver API.
 * @retval -errno Other negative errno code from the driver.
 */
int regulator_disable(struct regulator *regulator);

/**
 * @brief Obtain the number of supported voltage levels.
 *
 * @param regulator Consumer descriptor.
 *
 * @return Number of voltage levels, or 0 if unsupported or @p regulator is NULL.
 */
unsigned int regulator_count_voltages(struct regulator *regulator);

/**
 * @brief Obtain a supported voltage level.
 *
 * @param regulator Consumer descriptor.
 * @param idx Voltage level index.
 * @param[out] volt_uv Where the voltage (uV) is stored.
 *
 * @retval 0 On success.
 * @retval -EINVAL If @p regulator is NULL or listing is not supported.
 * @retval -ENODEV If the regulator device is NULL.
 * @retval -errno Other negative errno code from the driver.
 */
int regulator_list_voltage(struct regulator *regulator, unsigned int idx, int32_t *volt_uv);

/**
 * @brief Set the output voltage range requested by a consumer.
 *
 * The request is merged with the ranges requested by all other consumers of the regulator and
 * with the devicetree limits, and the regulator is programmed with the merged range.
 *
 * @param regulator Consumer descriptor.
 * @param min_uv Minimum acceptable voltage (uV).
 * @param max_uv Maximum acceptable voltage (uV).
 *
 * @retval 0 On success.
 * @retval -EINVAL If @p regulator is NULL, the range is outside the devicetree limits, or it
 *                 conflicts with the ranges requested by other consumers.
 * @retval -ENODEV If the regulator device is NULL or not configured.
 * @retval -ENOSYS If voltage control is not supported.
 * @retval -errno Other negative errno code from the driver.
 */
int regulator_set_voltage(struct regulator *regulator, int32_t min_uv, int32_t max_uv);

/**
 * @brief Obtain the output voltage.
 *
 * @param regulator Consumer descriptor.
 * @param[out] volt_uv Where the voltage (uV) is stored.
 *
 * @retval 0 On success.
 * @retval -EINVAL If @p regulator is NULL.
 * @retval -ENODEV If the regulator device is NULL.
 * @retval -ENOSYS If the driver does not support reading the voltage.
 * @retval -errno Other negative errno code from the driver.
 */
int regulator_get_voltage(const struct regulator *regulator, int32_t *volt_uv);

/**
 * @brief Obtain the number of supported current limits.
 *
 * @param regulator Consumer descriptor.
 *
 * @return Number of current limits, or 0 if unsupported or @p regulator is NULL.
 */
unsigned int regulator_count_current_limits(const struct regulator *regulator);

/**
 * @brief Obtain a supported current limit.
 *
 * @param regulator Consumer descriptor.
 * @param idx Current limit index.
 * @param[out] current_ua Where the current limit (uA) is stored.
 *
 * @retval 0 On success.
 * @retval -EINVAL If @p regulator is NULL or listing is not supported.
 * @retval -ENODEV If the regulator device is NULL.
 * @retval -errno Other negative errno code from the driver.
 */
int regulator_list_current_limit(const struct regulator *regulator, unsigned int idx,
				 int32_t *current_ua);

/**
 * @brief Set the operating mode.
 *
 * @param regulator Consumer descriptor.
 * @param mode Operating mode, driver specific.
 *
 * @retval 0 On success.
 * @retval -EINVAL If @p regulator is NULL.
 * @retval -ENODEV If the regulator device is NULL or not configured.
 * @retval -ENOSYS If mode selection is not supported.
 * @retval -ENOTSUP If the mode is not allowed by the devicetree.
 * @retval -errno Other negative errno code from the driver.
 */
int regulator_set_mode(struct regulator *regulator, regulator_mode_t mode);

/**
 * @brief Obtain the operating mode.
 *
 * @param regulator Consumer descriptor.
 * @param[out] mode Where the mode is stored.
 *
 * @retval 0 On success.
 * @retval -EINVAL If @p regulator is NULL.
 * @retval -ENODEV If the regulator device is NULL.
 * @retval -ENOSYS If the driver does not support reading the mode.
 * @retval -errno Other negative errno code from the driver.
 */
int regulator_get_mode(const struct regulator *regulator, regulator_mode_t *mode);

/**
 * @brief Set the current limit.
 *
 * @param regulator Consumer descriptor.
 * @param min_ua Minimum acceptable current limit (uA).
 * @param max_ua Maximum acceptable current limit (uA).
 *
 * @retval 0 On success.
 * @retval -EINVAL If @p regulator is NULL or the range is outside the devicetree limits.
 * @retval -ENODEV If the regulator device is NULL or not configured.
 * @retval -ENOSYS If current limiting is not supported.
 * @retval -errno Other negative errno code from the driver.
 */
int regulator_set_current_limit(const struct regulator *regulator, int32_t min_ua, int32_t max_ua);

/**
 * @brief Obtain the current limit.
 *
 * @param regulator Consumer descriptor.
 * @param[out] curr_ua Where the current limit (uA) is stored.
 *
 * @retval 0 On success.
 * @retval -EINVAL If @p regulator is NULL.
 * @retval -ENODEV If the regulator device is NULL.
 * @retval -ENOSYS If the driver does not support reading the current limit.
 * @retval -errno Other negative errno code from the driver.
 */
int regulator_get_current_limit(const struct regulator *regulator, int32_t *curr_ua);

/**
 * @brief Check if a voltage within a window is supported.
 *
 * @param regulator Consumer descriptor.
 * @param min_uv Minimum voltage (uV).
 * @param max_uv Maximum voltage (uV).
 *
 * @retval true If the voltage is supported.
 * @retval false If the voltage is not supported or @p regulator is NULL.
 */
bool regulator_is_supported_voltage(struct regulator *regulator, int32_t min_uv, int32_t max_uv);

/**
 * @brief Enable or disable active discharge.
 *
 * @param regulator Consumer descriptor.
 * @param active_discharge True to enable active discharge.
 *
 * @retval 0 On success.
 * @retval -EINVAL If @p regulator is NULL.
 * @retval -ENODEV If the regulator device is NULL.
 * @retval -ENOSYS If active discharge is not supported.
 * @retval -errno Other negative errno code from the driver.
 */
int regulator_set_active_discharge(struct regulator *regulator, bool active_discharge);

/**
 * @brief Obtain the active discharge state.
 *
 * @param regulator Consumer descriptor.
 * @param[out] active_discharge Where the state is stored.
 *
 * @retval 0 On success.
 * @retval -EINVAL If @p regulator is NULL.
 * @retval -ENODEV If the regulator device is NULL.
 * @retval -ENOSYS If active discharge is not supported.
 * @retval -errno Other negative errno code from the driver.
 */
int regulator_get_active_discharge(struct regulator *regulator, bool *active_discharge);

/**
 * @brief Obtain the active error flags.
 *
 * @param regulator Consumer descriptor.
 * @param[out] flags Where the error flags are stored.
 *
 * @retval 0 On success.
 * @retval -EINVAL If @p regulator is NULL.
 * @retval -ENODEV If the regulator device is NULL.
 * @retval -ENOSYS If error flags are not supported.
 * @retval -errno Other negative errno code from the driver.
 */
int regulator_get_error_flags(const struct regulator *regulator, regulator_error_flags_t *flags);

/** @} */

#endif /* CONFIG_REGULATOR_CONSUMER */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_DRIVERS_REGULATOR_REGULATOR_CONSUMER_H_ */
