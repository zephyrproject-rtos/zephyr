/*
 * Copyright (c) 2015 Intel Corporation.
 * Copyright (c) 2021 Nordic Semiconductor ASA
 * Copyright (c) 2026 NXP.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Header file for the Device Runtime Power Management API.
 * @ingroup subsys_pm_device_runtime
 */

#ifndef ZEPHYR_INCLUDE_PM_DEVICE_RUNTIME_H_
#define ZEPHYR_INCLUDE_PM_DEVICE_RUNTIME_H_

#include <zephyr/device.h>
#include <zephyr/kernel.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Device Runtime Power Management API
 * @defgroup subsys_pm_device_runtime Device Runtime
 * @since 3.0
 * @version 1.0.1
 * @ingroup subsys_pm
 * @{
 */

#if defined(CONFIG_PM_DEVICE_RUNTIME) || defined(__DOXYGEN__)
/**
 * @brief Automatically enable device runtime based on devicetree properties
 *
 * @note Must not be called from application code. See the
 * zephyr,pm-device-runtime-auto property in pm.yaml and z_sys_init_run_level.
 *
 * @param dev Device instance.
 *
 * @return 0 if the device runtime PM is enabled successfully or it has not
 * been requested for this device in devicetree, negative errno value on failure.
 */
int pm_device_runtime_auto_enable(const struct device *dev);

/**
 * @brief Enable device runtime PM
 *
 * This function will enable runtime PM on the given device. If the device is
 * in #PM_DEVICE_STATE_ACTIVE state, the device will be suspended.
 *
 * A power-domain reference held by pm_device_runtime_disable() is released
 * after the device is suspended. If suspension or release fails, runtime PM
 * stays disabled and the reference is retained. On release failure, the core
 * attempts to restore the device's previous state.
 *
 * @note Quiesce device users and wait for outstanding runtime PM calls before
 * re-enabling runtime PM.
 *
 * @pre_kernel_ok
 *
 * @param dev Device instance.
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -EBUSY Device is busy.
 * @retval -ENOTSUP Device does not support PM.
 *
 * @see pm_device_init_suspended()
 */
int pm_device_runtime_enable(const struct device *dev);

/**
 * @brief Disable device runtime PM
 *
 * If the device needs resuming, it will be resumed. For a device on a
 * runtime-managed power domain, this function obtains a reference to the
 * domain if needed before resuming the device. The reference is held until
 * runtime PM is re-enabled on the device.
 *
 * If the operation fails, runtime PM remains enabled. The core attempts to
 * release any newly acquired or unused domain reference; a failed release is
 * retained for retry.
 *
 * @note To switch both a power domain and its children out of runtime PM,
 * release the children's references to the domain before disabling it, then
 * disable the children. Re-enable the children before re-enabling the domain.
 * References taken directly on the domain do not prevent this switch.
 *
 * @pre_kernel_ok
 *
 * @param dev Device instance.
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -EAGAIN A power domain could not power on a device or runtime PM was
 * disabled on the domain while a reference was being acquired.
 * @retval -EBUSY A child holds or is acquiring a runtime PM reference to this power domain.
 * @retval -ENOTSUP Device does not support PM.
 * @retval -EWOULDBLOCK The runtime-managed domain of an ISR-safe device is not ISR-safe.
 */
int pm_device_runtime_disable(const struct device *dev);

/**
 * @brief Resume a device based on usage count.
 *
 * If runtime PM is not enabled or not available, no reference is taken.
 * Otherwise, the usage count is incremented on success. A suspended device
 * is resumed even if its usage count is already nonzero. If resume fails,
 * the usage count and device state are left unchanged.
 *
 * If releasing a power-domain reference after a failed resume also fails,
 * the reference is retained for retry.
 *
 * If the device is still being suspended as a result of calling
 * pm_device_runtime_put_async(), this function will wait for the operation to
 * finish to then resume the device.
 *
 * @note It is safe to use this function in contexts where blocking is not
 * allowed, e.g. ISR, provided the device PM implementation does not block.
 *
 * @pre_kernel_ok
 *
 * @param dev Device instance.
 *
 * @return 0 on success (including when runtime PM is not enabled or not
 * available), negative errno value on failure.
 * @retval -EWOULDBLOCK Call would block but it is not allowed (e.g. in ISR).
 */
int pm_device_runtime_get(const struct device *dev);

/**
 * @brief Suspend a device based on usage count.
 *
 * This function will suspend the device if the device is no longer required
 * (usage count equal to 0). If the device's suspend action fails, its usage
 * count and state are left unchanged.
 *
 * A power-domain reference that could not be released remains held for a later
 * get/put cycle on its owner. References already released in the domain
 * hierarchy are not restored.
 *
 * Power-domain release errors are logged but are not returned for regular
 * devices. For ISR-safe devices, such an error can be returned even if the
 * device's own reference was released.
 *
 * If the device is already suspended when its last reference is released,
 * no suspend action is run, but the core still attempts to release any held
 * power-domain reference.
 *
 * @pre_kernel_ok
 *
 * @param dev Device instance.
 *
 * @return 0 on success (including when runtime PM is not enabled or not
 * available), negative errno value on failure.
 * @retval -EALREADY No usage reference to release.
 *
 * @see pm_device_runtime_put_async()
 */
int pm_device_runtime_put(const struct device *dev);

/**
 * @brief Suspend a device based on usage count (asynchronously).
 *
 * This function will schedule the device suspension if the device is no longer
 * required (usage count equal to 0). In all other cases, usage count will be
 * decremented (down to 0).
 *
 * If the deferred operation fails to release a power-domain reference, the core
 * logs the error and retains the reference as described in pm_device_runtime_put().
 *
 * If the device is already suspended when its last reference is released,
 * no suspend action is run. For a regular device, the deferred operation
 * still attempts to release any held power-domain reference.
 *
 * @note When asynchronous runtime PM is available, this function is equivalent
 * to pm_device_runtime_put() for ISR-safe devices and in pre-kernel mode,
 * and ignores @p delay in both cases.
 *
 * @pre_kernel_ok @async @isr_ok
 *
 * @param dev Device instance.
 * @param delay Minimum amount of time before triggering the action.
 *
 * @return 0 on success (including when runtime PM is not enabled or not
 * available), negative errno value on failure.
 * @retval -EBUSY Device is busy.
 * @retval -EALREADY No usage reference to release.
 * @retval -ENOSYS Asynchronous runtime PM support is disabled.
 *
 * @see pm_device_runtime_put()
 */
int pm_device_runtime_put_async(const struct device *dev, k_timeout_t delay);

/**
 * @brief Check if device runtime is enabled for a given device.
 *
 * @pre_kernel_ok
 *
 * @param dev Device instance.
 *
 * @retval true Device has device runtime PM enabled.
 * @retval false Device has device runtime PM disabled.
 *
 * @see pm_device_runtime_enable()
 */
bool pm_device_runtime_is_enabled(const struct device *dev);

/**
 * @brief Return the current device usage counter.
 *
 * @param dev Device instance.
 *
 * @return The current usage counter.
 * @retval -ENOTSUP Device is not using runtime PM.
 * @retval -ENOSYS Runtime PM is not enabled in this build
 *                 (CONFIG_PM_DEVICE_RUNTIME is disabled).
 */
int pm_device_runtime_usage(const struct device *dev);

#else

static inline int pm_device_runtime_auto_enable(const struct device *dev)
{
	ARG_UNUSED(dev);
	return 0;
}

static inline int pm_device_runtime_enable(const struct device *dev)
{
	ARG_UNUSED(dev);
	return 0;
}

static inline int pm_device_runtime_disable(const struct device *dev)
{
	ARG_UNUSED(dev);
	return 0;
}

static inline int pm_device_runtime_get(const struct device *dev)
{
	ARG_UNUSED(dev);
	return 0;
}

static inline int pm_device_runtime_put(const struct device *dev)
{
	ARG_UNUSED(dev);
	return 0;
}

static inline int pm_device_runtime_put_async(const struct device *dev,
		k_timeout_t delay)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(delay);
	return 0;
}

static inline bool pm_device_runtime_is_enabled(const struct device *dev)
{
	ARG_UNUSED(dev);
	return false;
}

static inline int pm_device_runtime_usage(const struct device *dev)
{
	ARG_UNUSED(dev);
	return -ENOSYS;
}

#endif

/**
 * @brief Writes a "failed to resume" debug message to the log.
 *
 * @details Writes a "failed to resume" debug message to the log using the
 * device name as reference, meant to be used in pm_device_runtime_get() checks.
 *
 * @param dev pointer to a struct device.
 * @param ... optional return code for pm_device_runtime_get().
 *	      Only the first argument is used; all others will be discarded.
 */
#define LOG_DBG_PM_DEVICE_RUNTIME_GET(dev, ...) \
	COND_CODE_1(IS_EQ(NUM_VA_ARGS(__VA_ARGS__), 0), \
		    (LOG_DBG("Failed to resume %s", (dev) ? (dev)->name : "(null)")), \
		    (LOG_DBG("Failed to resume %s (%d)", (dev) ? (dev)->name : "(null)", \
			     GET_ARGS_FIRST_N(1, __VA_ARGS__))))

/**
 * @brief Writes a "failed to resume" warning message to the log.
 *
 * @details Writes a "failed to resume" warning message to the log using the
 * device name as reference, meant to be used in pm_device_runtime_get() checks.
 *
 * @param dev pointer to a struct device.
 * @param ... optional return code for pm_device_runtime_get().
 *	      Only the first argument is used; all others will be discarded.
 */
#define LOG_WRN_PM_DEVICE_RUNTIME_GET(dev, ...) \
	COND_CODE_1(IS_EQ(NUM_VA_ARGS(__VA_ARGS__), 0), \
		    (LOG_WRN("Failed to resume %s", (dev) ? (dev)->name : "(null)")), \
		    (LOG_WRN("Failed to resume %s (%d)", (dev) ? (dev)->name : "(null)", \
			     GET_ARGS_FIRST_N(1, __VA_ARGS__))))

/**
 * @brief Writes a "failed to resume" error message to the log.
 *
 * @details Writes a "failed to resume" error message to the log using the
 * device name as reference, meant to be used in pm_device_runtime_get() checks.
 *
 * @param dev pointer to a struct device.
 * @param ... optional return code for pm_device_runtime_get().
 *	      Only the first argument is used; all others will be discarded.
 */
#define LOG_ERR_PM_DEVICE_RUNTIME_GET(dev, ...) \
	COND_CODE_1(IS_EQ(NUM_VA_ARGS(__VA_ARGS__), 0), \
		    (LOG_ERR("Failed to resume %s", (dev) ? (dev)->name : "(null)")), \
		    (LOG_ERR("Failed to resume %s (%d)", (dev) ? (dev)->name : "(null)", \
			     GET_ARGS_FIRST_N(1, __VA_ARGS__))))

/**
 * @brief Writes a "failed to suspend" debug message to the log.
 *
 * @details Writes a "failed to suspend" debug message to the log using the
 * device name as reference, meant to be used in pm_device_runtime_put() checks.
 *
 * @param dev pointer to a struct device.
 * @param ... optional return code for pm_device_runtime_put().
 *	      Only the first argument is used; all others will be discarded.
 */
#define LOG_DBG_PM_DEVICE_RUNTIME_PUT(dev, ...) \
	COND_CODE_1(IS_EQ(NUM_VA_ARGS(__VA_ARGS__), 0), \
		    (LOG_DBG("Failed to suspend %s", (dev) ? (dev)->name : "(null)")), \
		    (LOG_DBG("Failed to suspend %s (%d)", (dev) ? (dev)->name : "(null)", \
			     GET_ARGS_FIRST_N(1, __VA_ARGS__))))

/**
 * @brief Writes a "failed to suspend" warning message to the log.
 *
 * @details Writes a "failed to suspend" warning message to the log using the
 * device name as reference, meant to be used in pm_device_runtime_put() checks.
 *
 * @param dev pointer to a struct device.
 * @param ... optional return code for pm_device_runtime_put().
 *	      Only the first argument is used; all others will be discarded.
 */
#define LOG_WRN_PM_DEVICE_RUNTIME_PUT(dev, ...) \
	COND_CODE_1(IS_EQ(NUM_VA_ARGS(__VA_ARGS__), 0), \
		    (LOG_WRN("Failed to suspend %s", (dev) ? (dev)->name : "(null)")), \
		    (LOG_WRN("Failed to suspend %s (%d)", (dev) ? (dev)->name : "(null)", \
			     GET_ARGS_FIRST_N(1, __VA_ARGS__))))

/**
 * @brief Writes a "failed to suspend" error message to the log.
 *
 * @details Writes a "failed to suspend" error message to the log using the
 * device name as reference, meant to be used in pm_device_runtime_put() checks.
 *
 * @param dev pointer to a struct device.
 * @param ... optional return code for pm_device_runtime_put().
 *	      Only the first argument is used; all others will be discarded.
 */
#define LOG_ERR_PM_DEVICE_RUNTIME_PUT(dev, ...) \
	COND_CODE_1(IS_EQ(NUM_VA_ARGS(__VA_ARGS__), 0), \
		    (LOG_ERR("Failed to suspend %s", (dev) ? (dev)->name : "(null)")), \
		    (LOG_ERR("Failed to suspend %s (%d)", (dev) ? (dev)->name : "(null)", \
			     GET_ARGS_FIRST_N(1, __VA_ARGS__))))

/**
 * @brief Writes a "failed to resume" debug message to the log for the logging instance.
 *
 * @details Writes a "failed to resume" debug message to the log using the
 * device name as reference, meant to be used in pm_device_runtime_get() checks.
 *
 * @param _log_inst pointer to the log structure associated with the instance.
 * @param dev pointer to a struct device.
 * @param ... optional return code for pm_device_runtime_get().
 *	      Only the first argument is used; all others will be discarded.
 */
#define LOG_INST_DBG_PM_DEVICE_RUNTIME_GET(_log_inst, dev, ...) \
	COND_CODE_1(IS_EQ(NUM_VA_ARGS(__VA_ARGS__), 0), \
		    (LOG_INST_DBG(_log_inst, "Failed to resume %s", \
				  (dev) ? (dev)->name : "(null)")), \
		    (LOG_INST_DBG(_log_inst, "Failed to resume %s (%d)", \
				  (dev) ? (dev)->name : "(null)", \
				  GET_ARGS_FIRST_N(1, __VA_ARGS__))))

/**
 * @brief Writes a "failed to resume" warning message to the log for the logging instance.
 *
 * @details Writes a "failed to resume" warning message to the log using the
 * device name as reference, meant to be used in pm_device_runtime_get() checks.
 *
 * @param _log_inst pointer to the log structure associated with the instance.
 * @param dev pointer to a struct device.
 * @param ... optional return code for pm_device_runtime_get().
 *	      Only the first argument is used; all others will be discarded.
 */
#define LOG_INST_WRN_PM_DEVICE_RUNTIME_GET(_log_inst, dev, ...) \
	COND_CODE_1(IS_EQ(NUM_VA_ARGS(__VA_ARGS__), 0), \
		    (LOG_INST_WRN(_log_inst, "Failed to resume %s", \
				  (dev) ? (dev)->name : "(null)")), \
		    (LOG_INST_WRN(_log_inst, "Failed to resume %s (%d)", \
				  (dev) ? (dev)->name : "(null)", \
				  GET_ARGS_FIRST_N(1, __VA_ARGS__))))

/**
 * @brief Writes a "failed to resume" error message to the log for the logging instance.
 *
 * @details Writes a "failed to resume" error message to the log using the
 * device name as reference, meant to be used in pm_device_runtime_get() checks.
 *
 * @param _log_inst pointer to the log structure associated with the instance.
 * @param dev pointer to a struct device.
 * @param ... optional return code for pm_device_runtime_get().
 *	      Only the first argument is used; all others will be discarded.
 */
#define LOG_INST_ERR_PM_DEVICE_RUNTIME_GET(_log_inst, dev, ...) \
	COND_CODE_1(IS_EQ(NUM_VA_ARGS(__VA_ARGS__), 0), \
		    (LOG_INST_ERR(_log_inst, "Failed to resume %s", \
				  (dev) ? (dev)->name : "(null)")), \
		    (LOG_INST_ERR(_log_inst, "Failed to resume %s (%d)", \
				  (dev) ? (dev)->name : "(null)", \
				  GET_ARGS_FIRST_N(1, __VA_ARGS__))))

/**
 * @brief Writes a "failed to suspend" debug message to the log for the logging instance.
 *
 * @details Writes a "failed to suspend" debug message to the log using the
 * device name as reference, meant to be used in pm_device_runtime_put() checks.
 *
 * @param _log_inst pointer to the log structure associated with the instance.
 * @param dev pointer to a struct device.
 * @param ... optional return code for pm_device_runtime_put().
 *	      Only the first argument is used; all others will be discarded.
 */
#define LOG_INST_DBG_PM_DEVICE_RUNTIME_PUT(_log_inst, dev, ...) \
	COND_CODE_1(IS_EQ(NUM_VA_ARGS(__VA_ARGS__), 0), \
		    (LOG_INST_DBG(_log_inst, "Failed to suspend %s", \
				  (dev) ? (dev)->name : "(null)")), \
		    (LOG_INST_DBG(_log_inst, "Failed to suspend %s (%d)", \
				  (dev) ? (dev)->name : "(null)", \
				  GET_ARGS_FIRST_N(1, __VA_ARGS__))))

/**
 * @brief Writes a "failed to suspend" warning message to the log for the logging instance.
 *
 * @details Writes a "failed to suspend" warning message to the log using the
 * device name as reference, meant to be used in pm_device_runtime_put() checks.
 *
 * @param _log_inst pointer to the log structure associated with the instance.
 * @param dev pointer to a struct device.
 * @param ... optional return code for pm_device_runtime_put().
 *	      Only the first argument is used; all others will be discarded.
 */
#define LOG_INST_WRN_PM_DEVICE_RUNTIME_PUT(_log_inst, dev, ...) \
	COND_CODE_1(IS_EQ(NUM_VA_ARGS(__VA_ARGS__), 0), \
		    (LOG_INST_WRN(_log_inst, "Failed to suspend %s", \
				  (dev) ? (dev)->name : "(null)")), \
		    (LOG_INST_WRN(_log_inst, "Failed to suspend %s (%d)", \
				  (dev) ? (dev)->name : "(null)", \
				  GET_ARGS_FIRST_N(1, __VA_ARGS__))))

/**
 * @brief Writes a "failed to suspend" error message to the log for the logging instance.
 *
 * @details Writes a "failed to suspend" error message to the log using the
 * device name as reference, meant to be used in pm_device_runtime_put() checks.
 *
 * @param _log_inst pointer to the log structure associated with the instance.
 * @param dev pointer to a struct device.
 * @param ... optional return code for pm_device_runtime_put().
 *	      Only the first argument is used; all others will be discarded.
 */
#define LOG_INST_ERR_PM_DEVICE_RUNTIME_PUT(_log_inst, dev, ...) \
	COND_CODE_1(IS_EQ(NUM_VA_ARGS(__VA_ARGS__), 0), \
		    (LOG_INST_ERR(_log_inst, "Failed to suspend %s", \
				  (dev) ? (dev)->name : "(null)")), \
		    (LOG_INST_ERR(_log_inst, "Failed to suspend %s (%d)", \
				  (dev) ? (dev)->name : "(null)", \
				  GET_ARGS_FIRST_N(1, __VA_ARGS__))))

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_PM_DEVICE_RUNTIME_H_ */
