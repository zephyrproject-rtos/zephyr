/*
 * Copyright (c) 2015 Intel Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Header file for the Device Power Management API.
 * @ingroup subsys_pm_device
 */

#ifndef ZEPHYR_INCLUDE_PM_DEVICE_H_
#define ZEPHYR_INCLUDE_PM_DEVICE_H_

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/state.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/iterable_sections.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Device Power Management API
 * @defgroup subsys_pm_device Device
 * @since 2.7
 * @version 1.0.0
 * @ingroup subsys_pm
 * @{
 */

/** @cond INTERNAL_HIDDEN */

struct device;

/** @brief Device PM flags. */
enum pm_device_flag {
	/** Indicate if the device is busy or not. */
	PM_DEVICE_FLAG_BUSY,
	/** Indicate if the device failed to power up. */
	PM_DEVICE_FLAG_TURN_ON_FAILED,
	/** Indicate if the device has claimed a power domain */
	PM_DEVICE_FLAG_PD_CLAIMED,
	/**
	 * Indicates whether or not the device is capable of waking the system
	 * up.
	 */
	PM_DEVICE_FLAG_WS_CAPABLE,
	/** Indicates if the device is being used as wakeup source. */
	PM_DEVICE_FLAG_WS_ENABLED,
	/** Indicates if device runtime is enabled  */
	PM_DEVICE_FLAG_RUNTIME_ENABLED,
	/** Indicates if the device is used as a power domain */
	PM_DEVICE_FLAG_PD,
	/** Indicates if device runtime PM should be automatically enabled */
	PM_DEVICE_FLAG_RUNTIME_AUTO,
	/** Indicates that device runtime PM supports suspending and resuming from any context. */
	PM_DEVICE_FLAG_ISR_SAFE,
	/** Indicates the device was suspended by its power domain and must be resumed by it. */
	PM_DEVICE_FLAG_PD_SUSPENDED,
};

/** @endcond */

/** @brief Flag indicating that runtime PM API for the device can be called from any context.
 *
 * If @ref PM_DEVICE_ISR_SAFE flag is used for device definition, it indicates that PM actions
 * are synchronous and can be executed from any context. This approach can be used for cases where
 * suspending and resuming is short as it is executed in the critical section. This mode requires
 * less resources (~80 byte less RAM) and allows to use device runtime PM from any context
 * (including interrupts).
 */
#define PM_DEVICE_ISR_SAFE 1

/** @brief Device power states. */
enum pm_device_state {
	/**
	 * @brief Device hardware is powered, and the device is needed by the system.
	 *
	 * @details The device should be enabled in this state. Any device driver API
	 * may be called in this state.
	 */
	PM_DEVICE_STATE_ACTIVE,
	/**
	 * @brief Device hardware is powered, but the device is not needed by the
	 * system.
	 *
	 * @details The device should be put into its lowest internal power state,
	 * commonly named "disabled" or "stopped".
	 *
	 * If a device has been specified as this device's power domain, and said
	 * device is no longer needed by the system, this device will be
	 * transitioned into the @ref PM_DEVICE_STATE_OFF state, followed by the
	 * power domain device being transitioned to the
	 * @ref PM_DEVICE_STATE_SUSPENDED state.
	 *
	 * A device driver may be deinitialized in this state. Once the device
	 * driver has been deinitialized, we implicitly move to the
	 * @ref PM_DEVICE_STATE_OFF state as the device hardware may lose power,
	 * with no device driver to respond to the corresponding
	 * @ref PM_DEVICE_ACTION_TURN_OFF action.
	 *
	 * @note This state is NOT a "low-power"/"partially operable" state,
	 * those are configured using device driver specific APIs, and apply only
	 * while the device is in the @ref PM_DEVICE_STATE_ACTIVE state.
	 */
	PM_DEVICE_STATE_SUSPENDED,
	/**
	 * @brief Device hardware is powered, but the device has been scheduled to
	 * be suspended, as it is no longer needed by the system.
	 *
	 * @details This state is used when delegating suspension of a device to
	 * the PM subsystem, optionally with residency to avoid unnecessary
	 * suspend/resume cycles, resulting from a call to
	 * @ref pm_device_runtime_put_async. The device will be unscheduled in case
	 * the device becomes needed by the system.
	 *
	 * No device driver API calls must occur in this state.
	 *
	 * @note that this state is opaque to the device driver (no
	 * @ref pm_device_action is called as this state is entered) and is used
	 * solely by PM_DEVICE_RUNTIME.
	 */
	PM_DEVICE_STATE_SUSPENDING,
	/**
	 * @brief Device hardware is not powered. This is the initial state from
	 * which a device driver is initialized.
	 *
	 * @details When a device driver is initialized, we do not know the state
	 * of the device. As a result, the @ref PM_DEVICE_ACTION_TURN_ON action
	 * should be able to transition the device from any internal state into
	 * @ref PM_DEVICE_STATE_SUSPENDED, since no guarantees can be made across
	 * resets. This is typically achieved through toggling a reset pin or
	 * triggering a software reset through a register write before performing
	 * any additional configuration needed to meet the requirements of
	 * @ref PM_DEVICE_STATE_SUSPENDED. For devices where this is not possible,
	 * the device driver must presume the device is in either the
	 * @ref PM_DEVICE_STATE_OFF or @ref PM_DEVICE_STATE_SUSPENDED state at
	 * time of initialization, as these are the states within which device
	 * drivers may be deinitialized.
	 *
	 * If a device has been specified as this device's power domain, and said
	 * device becomes needed by the system, the power domain device will be
	 * transitioned into the @ref PM_DEVICE_STATE_ACTIVE state, followed by this
	 * device being transitioned to the
	 * @ref PM_DEVICE_STATE_SUSPENDED state.
	 */
	PM_DEVICE_STATE_OFF
};

/** @brief Device PM actions. */
enum pm_device_action {
	/** Suspend. */
	PM_DEVICE_ACTION_SUSPEND,
	/** Resume. */
	PM_DEVICE_ACTION_RESUME,
	/**
	 * Turn off.
	 * @brief Action triggered only by a power domain.
	 *
	 * @details This action serves as a notification to the device that its power
	 * domain is about to be powered off. After this action completes,
	 * the device must have disabled IRQs, released resources, and be
	 * fully prepared for power loss.
	 *
	 * The actual power domain power-off timing is platform-specific and
	 * may occur immediately, be deferred, or be handled as part of a
	 * system-level power transition. This action only indicates that
	 * the device should prepare for potential power loss.
	 */
	PM_DEVICE_ACTION_TURN_OFF,
	/**
	 * Turn on.
	 * @brief Action triggered only by a power domain.
	 *
	 * @details This action serves as a notification to the device that its power
	 * domain has been powered on.
	 */
	PM_DEVICE_ACTION_TURN_ON,
};

/**
 * @brief Device PM action callback.
 *
 * @param dev Device instance.
 * @param action Requested action.
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -ENOTSUP Requested action is not supported.
 */
typedef int (*pm_device_action_cb_t)(const struct device *dev,
				     enum pm_device_action action);

/**
 * @brief Device PM action failed callback
 *
 * @param dev Device that failed the action.
 * @param err Return code of action failure.
 *
 * @return True to continue iteration, false to halt iteration.
 */
typedef bool (*pm_device_action_failed_cb_t)(const struct device *dev,
					 int err);

/**
 * @brief Device PM info
 *
 * Structure holds fields which are common for two PM devices: generic and
 * synchronous.
 */
struct pm_device_base {
	/** Device PM status flags. */
	atomic_t flags;
	/** Device power state */
	enum pm_device_state state;
	/** Device PM action callback */
	pm_device_action_cb_t action_cb;
#if defined(CONFIG_PM_DEVICE_RUNTIME) || defined(__DOXYGEN__)
	/** Device usage count */
	uint32_t usage;
#endif /* CONFIG_PM_DEVICE_RUNTIME */
#ifdef CONFIG_PM_DEVICE_POWER_DOMAIN
	/** Power Domain it belongs */
	const struct device *domain;
#endif /* CONFIG_PM_DEVICE_POWER_DOMAIN */
#if defined(CONFIG_PM_DEVICE_WAKEUP_POWER_STATES) || defined(__DOXYGEN__)
	/**
	 * States this device cannot wake the system from, or NULL if there are
	 * none.
	 */
	const struct pm_state_constraints *no_wakeup_states;
#endif /* CONFIG_PM_DEVICE_WAKEUP_POWER_STATES */
};

/**
 * @brief Runtime PM info for device with generic PM.
 *
 * Generic PM involves suspending and resuming operations which can be blocking,
 * long lasting or asynchronous. Runtime PM API is limited when used from
 * interrupt context.
 */
struct pm_device {
	/** Base info. */
	struct pm_device_base base;
#if defined(CONFIG_PM_DEVICE_RUNTIME) || defined(__DOXYGEN__)
	/** Pointer to the device */
	const struct device *dev;
	/** Lock to synchronize the get/put operations */
	struct k_sem lock;
#if defined(CONFIG_PM_DEVICE_RUNTIME_ASYNC) || defined(__DOXYGEN__)
	/** Event var to listen to the sync request events */
	struct k_event event;
	/** Work object for asynchronous calls */
	struct k_work_delayable work;
#endif /* CONFIG_PM_DEVICE_RUNTIME_ASYNC */
#endif /* CONFIG_PM_DEVICE_RUNTIME */
};

/**
 * @brief Runtime PM info for device with synchronous PM.
 *
 * Synchronous PM can be used with devices which suspend and resume operations can
 * be performed in the critical section as they are short and non-blocking.
 * Runtime PM API can be used from any context in that case.
 */
struct pm_device_isr {
	/** Base info. */
	struct pm_device_base base;
#if defined(CONFIG_PM_DEVICE_RUNTIME) || defined(__DOXYGEN__)
	/** Lock to synchronize the synchronous get/put operations */
	struct k_spinlock lock;
#endif
};

/* Base part must be the first element. */
BUILD_ASSERT(offsetof(struct pm_device, base) == 0);
BUILD_ASSERT(offsetof(struct pm_device_isr, base) == 0);

/** @cond INTERNAL_HIDDEN */

#ifdef CONFIG_PM_DEVICE_RUNTIME_ASYNC
#define Z_PM_DEVICE_RUNTIME_INIT(obj)			\
	.lock = Z_SEM_INITIALIZER(obj.lock, 1, 1),	\
	.event = Z_EVENT_INITIALIZER(obj.event),
#elif CONFIG_PM_DEVICE_RUNTIME
#define Z_PM_DEVICE_RUNTIME_INIT(obj)			\
	.lock = Z_SEM_INITIALIZER(obj.lock, 1, 1),
#else
#define Z_PM_DEVICE_RUNTIME_INIT(obj)
#endif /* CONFIG_PM_DEVICE_RUNTIME */

#ifdef CONFIG_PM_DEVICE_POWER_DOMAIN
#define	Z_PM_DEVICE_POWER_DOMAIN_INIT(_node_id)			\
	.domain = DEVICE_DT_GET_OR_NULL(DT_PHANDLE(_node_id,	\
				   power_domains)),
#else
#define Z_PM_DEVICE_POWER_DOMAIN_INIT(obj)
#endif /* CONFIG_PM_DEVICE_POWER_DOMAIN */

#ifdef CONFIG_PM_DEVICE_WAKEUP_POWER_STATES
/*
 * The elements one property contributes, each one followed by a comma so that
 * the two properties concatenate, or nothing at all when the node does not have
 * the property or has it empty: DT_FOREACH_PROP_ELEM_SEP() may not be reached
 * with one the node lacks, and an empty one would leave a lone comma.
 * Z_PM_STATE_CONSTRAINT_REF() is the same element that
 * PM_STATE_CONSTRAINTS_LIST_DEFINE() builds its list from.
 */
#define Z_PM_DEVICE_WS_ELEMS(node_id, prop)					\
	IF_ENABLED(DT_PROP_HAS_IDX(node_id, prop, 0),				\
		   (DT_FOREACH_PROP_ELEM_SEP(node_id, prop,			\
					     Z_PM_STATE_CONSTRAINT_REF, (,)),))

/*
 * A state that removes the device's power is a state it cannot wake the system
 * from, so zephyr,disabling-power-states feeds the list too and a node only has
 * to name a state once.
 */
#define Z_PM_DEVICE_WS_ANY(node_id)						\
	UTIL_OR(DT_PROP_HAS_IDX(node_id, zephyr_disabling_power_states, 0),	\
		DT_PROP_HAS_IDX(node_id, zephyr_wakeup_disabling_power_states, 0))

/* Each Z_PM_DEVICE_WS_ELEMS() ends with a comma, so the two run together. */
#define Z_PM_DEVICE_WS_LIST_DEFINE(node_id, obj)				\
	static const struct pm_state_constraint _CONCAT(obj, _ws_list)[] = {	\
		Z_PM_DEVICE_WS_ELEMS(node_id, zephyr_disabling_power_states)	\
		Z_PM_DEVICE_WS_ELEMS(node_id,					\
				     zephyr_wakeup_disabling_power_states)	\
	};									\
	static const struct pm_state_constraints _CONCAT(obj, _ws) = {		\
		.list = _CONCAT(obj, _ws_list),					\
		.count = ARRAY_SIZE(_CONCAT(obj, _ws_list)),			\
	}

/**
 * @brief Define the list of states a device cannot wake the system from.
 *
 * Expands to nothing when the node names no such state, in which case
 * #Z_PM_DEVICE_WS_INIT leaves the pointer NULL.
 *
 * @param node_id Devicetree node for the initialized device (can be invalid).
 * @param obj Name of the #pm_device_base structure being initialized.
 */
#define Z_PM_DEVICE_WS_DEFINE(node_id, obj)					\
	COND_CODE_1(Z_PM_DEVICE_WS_ANY(node_id),				\
		    (Z_PM_DEVICE_WS_LIST_DEFINE(node_id, obj);), ())

#define Z_PM_DEVICE_WS_INIT(node_id, obj)					\
	.no_wakeup_states = COND_CODE_1(Z_PM_DEVICE_WS_ANY(node_id),		\
					(&_CONCAT(obj, _ws)), (NULL)),
#else
#define Z_PM_DEVICE_WS_DEFINE(node_id, obj)
#define Z_PM_DEVICE_WS_INIT(node_id, obj)
#endif /* CONFIG_PM_DEVICE_WAKEUP_POWER_STATES */

/**
 * @brief Utility macro to initialize #pm_device_base flags
 *
 * @param node_id Devicetree node for the initialized device (can be invalid).
 */
#define Z_PM_DEVICE_FLAGS(node_id)					 \
	(COND_CODE_1(							 \
		 DT_NODE_EXISTS(node_id),				 \
		 ((DT_PROP_OR(node_id, wakeup_source, 0)		 \
			 << PM_DEVICE_FLAG_WS_CAPABLE) |		 \
		  (DT_PROP_OR(node_id, zephyr_pm_device_runtime_auto, 0) \
			 << PM_DEVICE_FLAG_RUNTIME_AUTO) |		 \
		  (DT_NODE_HAS_COMPAT(node_id, power_domain) <<		 \
			 PM_DEVICE_FLAG_PD)),				 \
		 (0)))

/**
 * @brief Utility macro to initialize #pm_device.
 *
 * @note #DT_PROP_OR is used to retrieve the wakeup_source property because
 * it may not be defined on all devices.
 *
 * @param obj Name of the #pm_device_base structure being initialized.
 * @param node_id Devicetree node for the initialized device (can be invalid).
 * @param pm_action_cb Device PM control callback function.
 * @param _flags Additional flags passed to the structure.
 */
#define Z_PM_DEVICE_BASE_INIT(obj, node_id, pm_action_cb, _flags)	     \
	{								     \
		.flags = ATOMIC_INIT(Z_PM_DEVICE_FLAGS(node_id) | (_flags)), \
		.state = PM_DEVICE_STATE_ACTIVE,			     \
		.action_cb = pm_action_cb,				     \
		Z_PM_DEVICE_POWER_DOMAIN_INIT(node_id)			     \
		Z_PM_DEVICE_WS_INIT(node_id, obj)			     \
	}

/**
 * @brief Utility macro to initialize #pm_device_rt.
 *
 * @note #DT_PROP_OR is used to retrieve the wakeup_source property because
 * it may not be defined on all devices.
 *
 * @param obj Name of the #pm_device_base structure being initialized.
 * @param node_id Devicetree node for the initialized device (can be invalid).
 * @param pm_action_cb Device PM control callback function.
 */
#define Z_PM_DEVICE_INIT(obj, node_id, pm_action_cb, isr_safe)			\
	{									\
		.base = Z_PM_DEVICE_BASE_INIT(obj, node_id, pm_action_cb,	\
				isr_safe ? BIT(PM_DEVICE_FLAG_ISR_SAFE) : 0),	\
		COND_CODE_1(isr_safe, (), (Z_PM_DEVICE_RUNTIME_INIT(obj)))	\
	}

/**
 * Get the name of device PM resources.
 *
 * @param dev_id Device id.
 */
#define Z_PM_DEVICE_NAME(dev_id) _CONCAT(__pm_device_, dev_id)

#ifdef CONFIG_PM
/**
 * @brief Define device PM slot.
 *
 * This macro defines a pointer to a device in the pm_device_slots region.
 * When invoked for each device with PM, it will effectively result in a device
 * pointer array with the same size of the actual devices with PM enabled. This
 * is used internally by the PM subsystem to keep track of suspended devices
 * during system power transitions.
 *
 * @param dev_id Device id.
 */
#define Z_PM_DEVICE_DEFINE_SLOT(dev_id)					\
	static STRUCT_SECTION_ITERABLE_ALTERNATE(pm_device_slots, device, \
			_CONCAT(__pm_slot_, dev_id))
#else
#define Z_PM_DEVICE_DEFINE_SLOT(dev_id)
#endif /* CONFIG_PM */

#ifdef CONFIG_PM_DEVICE
/**
 * Define device PM resources for the given node identifier.
 *
 * @param node_id Node identifier (DT_INVALID_NODE if not a DT device).
 * @param dev_id Device id.
 * @param pm_action_cb PM control callback.
 */
#define Z_PM_DEVICE_DEFINE(node_id, dev_id, pm_action_cb, isr_safe)		\
	Z_PM_DEVICE_DEFINE_SLOT(dev_id);					\
	Z_PM_DEVICE_WS_DEFINE(node_id, Z_PM_DEVICE_NAME(dev_id))		\
	static struct COND_CODE_1(isr_safe, (pm_device_isr), (pm_device))	\
		Z_PM_DEVICE_NAME(dev_id) =					\
		Z_PM_DEVICE_INIT(Z_PM_DEVICE_NAME(dev_id), node_id,		\
				 pm_action_cb, isr_safe)

/**
 * Get a reference to the device PM resources.
 *
 * @param dev_id Device id.
 */
#define Z_PM_DEVICE_GET(dev_id) ((struct pm_device_base *)&Z_PM_DEVICE_NAME(dev_id))

#else
#define Z_PM_DEVICE_DEFINE(node_id, dev_id, pm_action_cb, isr_safe)
#define Z_PM_DEVICE_GET(dev_id) NULL
#endif /* CONFIG_PM_DEVICE */

/** @endcond */

/**
 * Define device PM resources for the given device name.
 *
 * @note This macro is a no-op if @kconfig{CONFIG_PM_DEVICE} is not enabled.
 *
 * @param dev_id Device id.
 * @param pm_action_cb PM control callback.
 * @param ... Optional flag to indicate that ISR safe. Use @ref PM_DEVICE_ISR_SAFE or 0.
 *
 * @see #PM_DEVICE_DT_DEFINE, #PM_DEVICE_DT_INST_DEFINE
 */
#define PM_DEVICE_DEFINE(dev_id, pm_action_cb, ...)			\
	Z_PM_DEVICE_DEFINE(DT_INVALID_NODE, dev_id, pm_action_cb,	\
			COND_CODE_1(IS_EMPTY(__VA_ARGS__), (0), (__VA_ARGS__)))

/**
 * Define device PM resources for the given node identifier.
 *
 * @note This macro is a no-op if @kconfig{CONFIG_PM_DEVICE} is not enabled.
 *
 * @param node_id Node identifier.
 * @param pm_action_cb PM control callback.
 * @param ... Optional flag to indicate that device is isr_ok. Use @ref PM_DEVICE_ISR_SAFE or 0.
 *
 * @see #PM_DEVICE_DT_INST_DEFINE, #PM_DEVICE_DEFINE
 */
#define PM_DEVICE_DT_DEFINE(node_id, pm_action_cb, ...) \
	Z_PM_DEVICE_DEFINE(node_id, Z_DEVICE_DT_DEV_ID(node_id), pm_action_cb, \
			COND_CODE_1(IS_EMPTY(__VA_ARGS__), (0), (__VA_ARGS__)))

/**
 * Define device PM resources for the given instance.
 *
 * @note This macro is a no-op if @kconfig{CONFIG_PM_DEVICE} is not enabled.
 *
 * @param idx Instance index.
 * @param pm_action_cb PM control callback.
 * @param ... Optional flag to indicate that device is isr_ok. Use @ref PM_DEVICE_ISR_SAFE or 0.
 *
 * @see #PM_DEVICE_DT_DEFINE, #PM_DEVICE_DEFINE
 */
#define PM_DEVICE_DT_INST_DEFINE(idx, pm_action_cb, ...)		\
	Z_PM_DEVICE_DEFINE(DT_DRV_INST(idx),				\
			   Z_DEVICE_DT_DEV_ID(DT_DRV_INST(idx)),	\
			   pm_action_cb,				\
			   COND_CODE_1(IS_EMPTY(__VA_ARGS__), (0), (__VA_ARGS__)))

/**
 * Define device PM resources for the given node, taking the power management
 * properties from a different node.
 *
 * Use this where the properties describing a device's power behaviour belong to
 * another node: a device may be one mode of a hardware block, with the block
 * being what a power state disables and what a wakeup is routed to. The device
 * keeps its own identity, so PM_DEVICE_DT_GET() is still passed @p node_id.
 *
 * @note This macro is a no-op if @kconfig{CONFIG_PM_DEVICE} is not enabled.
 *
 * @param node_id Devicetree node for the device.
 * @param prop_node_id Devicetree node holding the power management properties.
 * @param pm_action_cb PM control callback.
 * @param ... Optional flag to indicate that device is isr_ok. Use @ref PM_DEVICE_ISR_SAFE or 0.
 */
#define PM_DEVICE_DT_DEFINE_FROM(node_id, prop_node_id, pm_action_cb, ...)	\
	Z_PM_DEVICE_DEFINE(prop_node_id,					\
			   Z_DEVICE_DT_DEV_ID(node_id),				\
			   pm_action_cb,				\
			   COND_CODE_1(IS_EMPTY(__VA_ARGS__), (0), (__VA_ARGS__)))

/**
 * Define device PM resources for the given instance, taking the power
 * management properties from a different node.
 *
 * @note This macro is a no-op if @kconfig{CONFIG_PM_DEVICE} is not enabled.
 *
 * @param idx Instance index.
 * @param prop_node_id Devicetree node holding the power management properties.
 * @param pm_action_cb PM control callback.
 * @param ... Optional flag to indicate that device is isr_ok. Use @ref PM_DEVICE_ISR_SAFE or 0.
 *
 * @see #PM_DEVICE_DT_DEFINE_FROM
 */
#define PM_DEVICE_DT_INST_DEFINE_FROM(idx, prop_node_id, pm_action_cb, ...)	\
	PM_DEVICE_DT_DEFINE_FROM(DT_DRV_INST(idx), prop_node_id, pm_action_cb,	\
			   COND_CODE_1(IS_EMPTY(__VA_ARGS__), (0), (__VA_ARGS__)))

/**
 * @brief Obtain a reference to the device PM resources for the given device.
 *
 * @param dev_id Device id.
 *
 * @return Reference to the device PM resources (NULL if device
 * @kconfig{CONFIG_PM_DEVICE} is disabled).
 */
#define PM_DEVICE_GET(dev_id) \
	Z_PM_DEVICE_GET(dev_id)

/**
 * @brief Obtain a reference to the device PM resources for the given node.
 *
 * @param node_id Node identifier.
 *
 * @return Reference to the device PM resources (NULL if device
 * @kconfig{CONFIG_PM_DEVICE} is disabled).
 */
#define PM_DEVICE_DT_GET(node_id) \
	PM_DEVICE_GET(Z_DEVICE_DT_DEV_ID(node_id))

/**
 * @brief Obtain a reference to the device PM resources for the given instance.
 *
 * @param idx Instance index.
 *
 * @return Reference to the device PM resources (NULL if device
 * @kconfig{CONFIG_PM_DEVICE} is disabled).
 */
#define PM_DEVICE_DT_INST_GET(idx) \
	PM_DEVICE_DT_GET(DT_DRV_INST(idx))

/**
 * @brief Get name of device PM state
 *
 * @param state State id which name should be returned
 */
const char *pm_device_state_str(enum pm_device_state state);

/**
 * @brief Run a pm action on a device.
 *
 * This function calls the device PM control callback so that the device does
 * the necessary operations to execute the given action.
 *
 * @param dev Device instance.
 * @param action Device pm action.
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -ENOTSUP Requested action is not supported from the device's
 *         current state.
 * @retval -EALREADY Device is already in the state implied by the requested action.
 * @retval -EBUSY Device is changing its state.
 * @retval -ENOSYS Device does not support PM.
 * @retval -EPERM Device has power state locked.
 */
int pm_device_action_run(const struct device *dev,
		enum pm_device_action action);

/**
 * @brief Run a pm action on all children of a device.
 *
 * This function calls all child devices PM control callback so that the device
 * does the necessary operations to execute the given action.
 *
 * @param dev Device instance.
 * @param action Device pm action.
 * @param failure_cb Function to call if a child fails the action, can be NULL.
 */
void pm_device_children_action_run(const struct device *dev,
		enum pm_device_action action,
		pm_device_action_failed_cb_t failure_cb);

#if defined(CONFIG_PM_DEVICE) || defined(__DOXYGEN__)
/**
 * @brief Obtain the power state of a device.
 *
 * @param dev Device instance.
 * @param state Pointer where device power state will be stored.
 *
 * @retval 0 on success.
 * @retval -ENOSYS Device does not implement power management.
 */
int pm_device_state_get(const struct device *dev,
			enum pm_device_state *state);

/**
 * @brief Initialize a device state to #PM_DEVICE_STATE_SUSPENDED.
 *
 * By default device state is initialized to #PM_DEVICE_STATE_ACTIVE. However
 * in order to save power some drivers may choose to only initialize the device
 * to the suspended state, or actively put the device into the suspended state.
 * This function can therefore be used to notify the PM subsystem that the
 * device is in #PM_DEVICE_STATE_SUSPENDED instead of the default.
 *
 * @param dev Device instance.
 */
static inline void pm_device_init_suspended(const struct device *dev)
{
	struct pm_device_base *pm = dev->pm_base;

	pm->state = PM_DEVICE_STATE_SUSPENDED;
}

/**
 * @brief Initialize a device state to #PM_DEVICE_STATE_OFF.
 *
 * By default device state is initialized to #PM_DEVICE_STATE_ACTIVE. In
 * general, this makes sense because the device initialization function will
 * resume and configure a device, leaving it operational. However, when power
 * domains are enabled, the device may be connected to a switchable power
 * source, in which case it won't be powered at boot. This function can
 * therefore be used to notify the PM subsystem that the device is in
 * #PM_DEVICE_STATE_OFF instead of the default.
 *
 * @param dev Device instance.
 */
static inline void pm_device_init_off(const struct device *dev)
{
	struct pm_device_base *pm = dev->pm_base;

	pm->state = PM_DEVICE_STATE_OFF;
}

/**
 * @brief Mark a device as busy.
 *
 * Devices marked as busy will not be suspended when the system goes into
 * low-power states. This can be useful if, for example, the device is in the
 * middle of a transaction.
 *
 * @param dev Device instance.
 *
 * @see pm_device_busy_clear()
 */
void pm_device_busy_set(const struct device *dev);

/**
 * @brief Clear a device busy status.
 *
 * @param dev Device instance.
 *
 * @see pm_device_busy_set()
 */
void pm_device_busy_clear(const struct device *dev);

/**
 * @brief Check if any device is busy.
 *
 * @retval false No device is busy.
 * @retval true One or more devices are busy.
 */
bool pm_device_is_any_busy(void);

/**
 * @brief Check if a device is busy.
 *
 * @param dev Device instance.
 *
 * @retval false Device is not busy.
 * @retval true Device is busy.
 */
bool pm_device_is_busy(const struct device *dev);

/**
 * @brief Enable or disable a device as a wake up source.
 *
 * A device marked as a wake up source will not be suspended when the system
 * goes into low-power modes, thus allowing to use it as a wake up source for
 * the system.
 *
 * @param dev Device instance.
 * @param enable @c true to enable or @c false to disable
 *
 * @retval true Wakeup source was successfully enabled.
 * @retval false Wakeup source was not successfully enabled.
 */
bool pm_device_wakeup_enable(const struct device *dev, bool enable);

/**
 * @brief Check if a device is enabled as a wake up source.
 *
 * @param dev Device instance.
 *
 * @retval true Wakeup source is enabled.
 * @retval false Wakeup source is not enabled.
 */
bool pm_device_wakeup_is_enabled(const struct device *dev);

/**
 * @brief Check if a device is wake up capable
 *
 * @param dev Device instance.
 *
 * @retval true Device is wake up capable.
 * @retval false Device is not wake up capable.
 */
bool pm_device_wakeup_is_capable(const struct device *dev);

/**
 * @brief Check if a device can wake the system from a given power state
 *
 * Answers whether @p dev, when enabled as a wake up source, can wake the
 * system from @p state / @p substate_id. It is false for a state named by the
 * device's `zephyr,wakeup-disabling-power-states`, and for a state named by its
 * `zephyr,disabling-power-states`, since a device that has lost its power
 * cannot wake the system.
 *
 * @param dev Device instance.
 * @param state Power state.
 * @param substate_id Power substate id.
 *
 * @retval true Device can wake the system up from specified state.
 * @retval false Device cannot wake the system up from specified state.
 */
bool pm_device_wakeup_is_capable_from_state(const struct device *dev,
					    enum pm_state state,
					    uint8_t substate_id);

/**
 * @brief Check if the device is on a switchable power domain.
 *
 * @param dev Device instance.
 *
 * @retval true Device is on a switchable power domain.
 * @retval false Device is not on a switchable power domain.
 */
bool pm_device_on_power_domain(const struct device *dev);

/**
 * @brief Add a device to a power domain.
 *
 * This function adds a device to a given power domain.
 *
 * @param dev Device to be added to the power domain.
 * @param domain Power domain.
 *
 * @retval 0 on success.
 * @retval -EALREADY Device is already part of the power domain.
 * @retval -ENOSYS Application was built without power domain support.
 * @retval -ENOSPC No space available in the power domain to add the device.
 */
int pm_device_power_domain_add(const struct device *dev,
			       const struct device *domain);

/**
 * @brief Remove a device from a power domain.
 *
 * This function removes a device from a given power domain.
 *
 * @param dev Device to be removed from the power domain.
 * @param domain Power domain.
 *
 * @retval 0 on success.
 * @retval -ENOSYS Application was built without power domain support.
 * @retval -ENOENT Device is not in the given domain.
 */
int pm_device_power_domain_remove(const struct device *dev,
				  const struct device *domain);

/**
 * @brief Check if the device is currently powered.
 *
 * @param dev Device instance.
 *
 * @retval true Device is currently powered, or is assumed to be powered
 * (i.e. it does not support PM or is not under a PM domain).
 * @retval false Device is not currently powered.
 */
bool pm_device_is_powered(const struct device *dev);

/**
 * @brief Move a device driver into its initial device power state.
 *
 * @details This function uses the device driver's internal PM hook to
 * move the device from the OFF state to the initial power state expected
 * by the system.
 *
 * The initial power state expected by the system is:
 *
 * - ACTIVE if CONFIG_PM_DEVICE=n or (CONFIG_PM_DEVICE=y and
 *   CONFIG_PM_DEVICE_RUNTIME=n) or (CONFIG_PM_DEVICE_RUNTIME=y and
 *   !pm_device_runtime_is_enabled(dev)).
 * - SUSPENDED if CONFIG_PM_DEVICE_RUNTIME=y and device's parent power domain is ACTIVE.
 * - OFF if CONFIG_PM_DEVICE_RUNTIME=y and device's parent power domain is SUSPENDED.
 *
 * @note This function must be called at the end of a driver's init
 * function.
 *
 * @param dev Device instance.
 * @param action_cb Device PM control callback function.
 * @return 0 on success, negative errno value on failure.
 */
int pm_device_driver_init(const struct device *dev, pm_device_action_cb_t action_cb);

/**
 * @brief Prepare PM device for device driver deinit
 *
 * @details Ensures device is either SUSPENDED or OFF. If CONFIG_PM_DEVICE=y,
 * the function checks whether power management has moved the device to
 * either the SUSPENDED or OFF states. If CONFIG_PM_DEVICE=n, the function
 * uses the device driver's internal PM hook to move the device to the
 * SUSPENDED state.
 *
 * @note This function must be called at the beginning of a driver's deinit
 * function.
 *
 * @param dev Device instance.
 * @param action_cb Device PM control callback function.
 * @return 0 on success, negative errno value on failure.
 * @retval -EBUSY Device is not SUSPENDED nor OFF.
 */
int pm_device_driver_deinit(const struct device *dev, pm_device_action_cb_t action_cb);
#else
static inline int pm_device_state_get(const struct device *dev,
				      enum pm_device_state *state)
{
	ARG_UNUSED(dev);

	*state = PM_DEVICE_STATE_ACTIVE;

	return 0;
}

static inline void pm_device_init_suspended(const struct device *dev)
{
	ARG_UNUSED(dev);
}
static inline void pm_device_init_off(const struct device *dev)
{
	ARG_UNUSED(dev);
}
static inline void pm_device_busy_set(const struct device *dev)
{
	ARG_UNUSED(dev);
}
static inline void pm_device_busy_clear(const struct device *dev)
{
	ARG_UNUSED(dev);
}
static inline bool pm_device_is_any_busy(void) { return false; }
static inline bool pm_device_is_busy(const struct device *dev)
{
	ARG_UNUSED(dev);
	return false;
}
static inline bool pm_device_wakeup_enable(const struct device *dev,
					   bool enable)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(enable);
	return false;
}
static inline bool pm_device_wakeup_is_enabled(const struct device *dev)
{
	ARG_UNUSED(dev);
	return false;
}
static inline bool pm_device_wakeup_is_capable(const struct device *dev)
{
	ARG_UNUSED(dev);
	return false;
}

static inline bool pm_device_wakeup_is_capable_from_state(const struct device *dev,
							  enum pm_state state,
							  uint8_t substate_id)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(state);
	ARG_UNUSED(substate_id);
	return false;
}
static inline bool pm_device_on_power_domain(const struct device *dev)
{
	ARG_UNUSED(dev);
	return false;
}

static inline int pm_device_power_domain_add(const struct device *dev,
					     const struct device *domain)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(domain);
	return -ENOSYS;
}

static inline int pm_device_power_domain_remove(const struct device *dev,
						const struct device *domain)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(domain);
	return -ENOSYS;
}

static inline bool pm_device_is_powered(const struct device *dev)
{
	ARG_UNUSED(dev);
	return true;
}

static inline int pm_device_driver_init(const struct device *dev, pm_device_action_cb_t action_cb)
{
	int rc;

	/* When power management is not enabled, all drivers should initialise to active state */
	rc = action_cb(dev, PM_DEVICE_ACTION_TURN_ON);
	if ((rc < 0) && (rc != -ENOTSUP)) {
		return rc;
	}

	rc = action_cb(dev, PM_DEVICE_ACTION_RESUME);
	if (rc < 0) {
		return rc;
	}

	return 0;
}

static inline int pm_device_driver_deinit(const struct device *dev, pm_device_action_cb_t action_cb)
{
	return action_cb(dev, PM_DEVICE_ACTION_SUSPEND);
}

#endif /* CONFIG_PM_DEVICE */

/** @} */

#ifdef __cplusplus
}
#endif

#endif
