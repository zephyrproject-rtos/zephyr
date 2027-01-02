/*
 * Copyright (c) 2016 Intel Corporation.
 * Copyright (c) 2020-2021 Vestas Wind Systems A/S
 * Copyright (c) 2025 Basalte bv
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @ingroup pwm_interface
 * @brief Main header file for PWM (Pulse Width Modulation) driver API.
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_PWM_H_
#define ZEPHYR_INCLUDE_DRIVERS_PWM_H_

/**
 * @brief Interfaces for Pulse Width Modulation (PWM) controllers.
 * @defgroup pwm_interface PWM
 * @since 1.0
 * @version 1.0.0
 * @ingroup io_interfaces
 * @{
 *
 * @defgroup pwm_interface_ext Device-specific PWM API extensions
 *
 * @{
 * @}
 */

#include <errno.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/sys/clock.h>
#include <zephyr/sys/math_extras.h>
#include <zephyr/sys/slist.h>
#include <zephyr/toolchain.h>

#include <zephyr/dt-bindings/pwm/pwm.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @name PWM capture configuration flags
 * @anchor PWM_CAPTURE_FLAGS
 * @{
 */

/** @cond INTERNAL_HIDDEN */
/* Bit 0 is used for PWM_POLARITY_NORMAL/PWM_POLARITY_INVERTED */
#define PWM_CAPTURE_TYPE_SHIFT		1U
#define PWM_CAPTURE_TYPE_MASK		(3U << PWM_CAPTURE_TYPE_SHIFT)
#define PWM_CAPTURE_MODE_SHIFT		3U
#define PWM_CAPTURE_MODE_MASK		(1U << PWM_CAPTURE_MODE_SHIFT)
/** @endcond */

/** PWM pin capture captures period. */
#define PWM_CAPTURE_TYPE_PERIOD		(1U << PWM_CAPTURE_TYPE_SHIFT)

/** PWM pin capture captures pulse width. */
#define PWM_CAPTURE_TYPE_PULSE		(2U << PWM_CAPTURE_TYPE_SHIFT)

/** PWM pin capture captures both period and pulse width. */
#define PWM_CAPTURE_TYPE_BOTH		(PWM_CAPTURE_TYPE_PERIOD | \
					 PWM_CAPTURE_TYPE_PULSE)

/** PWM pin capture captures a single period/pulse width. */
#define PWM_CAPTURE_MODE_SINGLE		(0U << PWM_CAPTURE_MODE_SHIFT)

/** PWM pin capture captures period/pulse width continuously. */
#define PWM_CAPTURE_MODE_CONTINUOUS	(1U << PWM_CAPTURE_MODE_SHIFT)

/** @} */

/**
 * @name PWM event types
 * @anchor PWM_EVENT_TYPES
 * @{
 */

#define PWM_EVENT_TYPE_SHIFT		0U

/** Configure the event to trigger at the end of each PWM period */
#define PWM_EVENT_TYPE_PERIOD		(1U << PWM_EVENT_TYPE_SHIFT)

/** Configure the event to trigger at a fault. These can be used to
 * react to error events that caused a change of behaviour of the PWM
 * peripheral (often disabling the output). These error events can have
 * an internal (e.g., oscillator malfunction) or external (e.g., pio)
 * source
 */
#define PWM_EVENT_TYPE_FAULT		(2U << PWM_EVENT_TYPE_SHIFT)

/** Configure the event to trigger at a compare/capture match. This fires
 * when the counter reaches the compare value (output compare mode) or
 * when an external edge is captured (input capture mode).
 */
#define PWM_EVENT_TYPE_COMPARE_CAPTURE	(4U << PWM_EVENT_TYPE_SHIFT)

/** @} */

/**
 * @brief Provides a type to hold PWM configuration flags.
 *
 * The lower 8 bits are used for standard flags.
 * The upper 8 bits are reserved for SoC specific flags.
 *
 * @see @ref PWM_CAPTURE_FLAGS.
 */

typedef uint16_t pwm_flags_t;

/**
 * @brief Provides a type to hold PWM events.
 *
 * @see @ref PWM_EVENT_TYPES.
 */

typedef uint16_t pwm_events_t;

/**
 * @brief Container for PWM information specified in devicetree.
 *
 * This type contains a pointer to a PWM device, channel number (controlled by
 * the PWM device), the PWM signal period in nanoseconds and the flags
 * applicable to the channel. Note that not all PWM drivers support flags. In
 * such case, flags will be set to 0.
 *
 * @see PWM_DT_SPEC_GET_BY_NAME
 * @see PWM_DT_SPEC_GET_BY_NAME_OR
 * @see PWM_DT_SPEC_GET_BY_IDX
 * @see PWM_DT_SPEC_GET_BY_IDX_OR
 * @see PWM_DT_SPEC_GET
 * @see PWM_DT_SPEC_GET_OR
 */
struct pwm_dt_spec {
	/** PWM device instance. */
	const struct device *dev;
	/** Channel number. */
	uint32_t channel;
	/** Period in nanoseconds. */
	uint32_t period;
	/** Flags. */
	pwm_flags_t flags;
};

/**
 * @brief Static initializer for a struct pwm_dt_spec
 *
 * This returns a static initializer for a struct pwm_dt_spec given a devicetree
 * node identifier and an index.
 *
 * Example devicetree fragment:
 *
 * @code{.dts}
 *    n: node {
 *        pwms = <&pwm1 1 1000 PWM_POLARITY_NORMAL>,
 *               <&pwm2 3 2000 PWM_POLARITY_INVERTED>;
 *        pwm-names = "alpha", "beta";
 *    };
 * @endcode
 *
 * Example usage:
 *
 * @code{.c}
 *    const struct pwm_dt_spec spec =
 *        PWM_DT_SPEC_GET_BY_NAME(DT_NODELABEL(n), alpha);
 *
 *    // Initializes 'spec' to:
 *    // {
 *    //         .dev = DEVICE_DT_GET(DT_NODELABEL(pwm1)),
 *    //         .channel = 1,
 *    //         .period = 1000,
 *    //         .flags = PWM_POLARITY_NORMAL,
 *    // }
 * @endcode
 *
 * The device (dev) must still be checked for readiness, e.g. using
 * device_is_ready(). It is an error to use this macro unless the node exists,
 * has the 'pwms' property, and that 'pwms' property specifies a PWM controller,
 * a channel, a period in nanoseconds and optionally flags.
 *
 * @param node_id Devicetree node identifier.
 * @param name Lowercase-and-underscores name of a pwms element as defined by
 *             the node's pwm-names property.
 *
 * @return Static initializer for a struct pwm_dt_spec for the property.
 *
 * @see PWM_DT_SPEC_INST_GET_BY_NAME
 */
#define PWM_DT_SPEC_GET_BY_NAME(node_id, name)				       \
	{								       \
		.dev = DEVICE_DT_GET(DT_PWMS_CTLR_BY_NAME(node_id, name)),     \
		.channel = DT_PWMS_CHANNEL_BY_NAME(node_id, name),	       \
		.period = DT_PWMS_PERIOD_BY_NAME(node_id, name),	       \
		.flags = DT_PWMS_FLAGS_BY_NAME(node_id, name),		       \
	}

/**
 * @brief Static initializer for a struct pwm_dt_spec from a @c DT_DRV_COMPAT
 *        instance.
 *
 * @param inst @c DT_DRV_COMPAT instance number
 * @param name Lowercase-and-underscores name of a pwms element as defined by
 *             the node's pwm-names property.
 *
 * @return Static initializer for a struct pwm_dt_spec for the property.
 *
 * @see PWM_DT_SPEC_GET_BY_NAME
 */
#define PWM_DT_SPEC_INST_GET_BY_NAME(inst, name)			       \
	PWM_DT_SPEC_GET_BY_NAME(DT_DRV_INST(inst), name)

/**
 * @brief Like PWM_DT_SPEC_GET_BY_NAME(), with a fallback to a default value.
 *
 * If the devicetree node identifier 'node_id' refers to a node with a property
 * 'pwms', this expands to <tt>PWM_DT_SPEC_GET_BY_NAME(node_id, name)</tt>. The
 * @p default_value parameter is not expanded in this case. Otherwise, this
 * expands to @p default_value.
 *
 * @param node_id Devicetree node identifier.
 * @param name Lowercase-and-underscores name of a pwms element as defined by
 *             the node's pwm-names property
 * @param default_value Fallback value to expand to.
 *
 * @return Static initializer for a struct pwm_dt_spec for the property,
 *         or @p default_value if the node or property do not exist.
 *
 * @see PWM_DT_SPEC_INST_GET_BY_NAME_OR
 */
#define PWM_DT_SPEC_GET_BY_NAME_OR(node_id, name, default_value)	       \
	COND_CODE_1(DT_NODE_HAS_PROP(node_id, pwms),			       \
		    (PWM_DT_SPEC_GET_BY_NAME(node_id, name)),		       \
		    (default_value))

/**
 * @brief Like PWM_DT_SPEC_INST_GET_BY_NAME(), with a fallback to a default
 *        value.
 *
 * @param inst @c DT_DRV_COMPAT instance number
 * @param name Lowercase-and-underscores name of a pwms element as defined by
 *             the node's pwm-names property.
 * @param default_value Fallback value to expand to.
 *
 * @return Static initializer for a struct pwm_dt_spec for the property,
 *         or @p default_value if the node or property do not exist.
 *
 * @see PWM_DT_SPEC_GET_BY_NAME_OR
 */
#define PWM_DT_SPEC_INST_GET_BY_NAME_OR(inst, name, default_value)	       \
	PWM_DT_SPEC_GET_BY_NAME_OR(DT_DRV_INST(inst), name, default_value)

/**
 * @brief Static initializer for a struct pwm_dt_spec
 *
 * This returns a static initializer for a struct pwm_dt_spec given a devicetree
 * node identifier and an index.
 *
 * Example devicetree fragment:
 *
 * @code{.dts}
 *    n: node {
 *        pwms = <&pwm1 1 1000 PWM_POLARITY_NORMAL>,
 *               <&pwm2 3 2000 PWM_POLARITY_INVERTED>;
 *    };
 * @endcode
 *
 * Example usage:
 *
 * @code{.c}
 *    const struct pwm_dt_spec spec =
 *        PWM_DT_SPEC_GET_BY_IDX(DT_NODELABEL(n), 1);
 *
 *    // Initializes 'spec' to:
 *    // {
 *    //         .dev = DEVICE_DT_GET(DT_NODELABEL(pwm2)),
 *    //         .channel = 3,
 *    //         .period = 2000,
 *    //         .flags = PWM_POLARITY_INVERTED,
 *    // }
 * @endcode
 *
 * The device (dev) must still be checked for readiness, e.g. using
 * device_is_ready(). It is an error to use this macro unless the node exists,
 * has the 'pwms' property, and that 'pwms' property specifies a PWM controller,
 * a channel, a period in nanoseconds and optionally flags.
 *
 * @param node_id Devicetree node identifier.
 * @param idx Logical index into 'pwms' property.
 *
 * @return Static initializer for a struct pwm_dt_spec for the property.
 *
 * @see PWM_DT_SPEC_INST_GET_BY_IDX
 */
#define PWM_DT_SPEC_GET_BY_IDX(node_id, idx)				       \
	{								       \
		.dev = DEVICE_DT_GET(DT_PWMS_CTLR_BY_IDX(node_id, idx)),       \
		.channel = DT_PWMS_CHANNEL_BY_IDX(node_id, idx),	       \
		.period = DT_PWMS_PERIOD_BY_IDX(node_id, idx),		       \
		.flags = DT_PWMS_FLAGS_BY_IDX(node_id, idx),		       \
	}

/**
 * @brief Static initializer for a struct pwm_dt_spec from a @c DT_DRV_COMPAT
 *        instance.
 *
 * @param inst @c DT_DRV_COMPAT instance number
 * @param idx Logical index into 'pwms' property.
 *
 * @return Static initializer for a struct pwm_dt_spec for the property.
 *
 * @see PWM_DT_SPEC_GET_BY_IDX
 */
#define PWM_DT_SPEC_INST_GET_BY_IDX(inst, idx)				       \
	PWM_DT_SPEC_GET_BY_IDX(DT_DRV_INST(inst), idx)

/**
 * @brief Like PWM_DT_SPEC_GET_BY_IDX(), with a fallback to a default value.
 *
 * If the devicetree node identifier 'node_id' refers to a node with a property
 * 'pwms', this expands to <tt>PWM_DT_SPEC_GET_BY_IDX(node_id, idx)</tt>. The
 * @p default_value parameter is not expanded in this case. Otherwise, this
 * expands to @p default_value.
 *
 * @param node_id Devicetree node identifier.
 * @param idx Logical index into 'pwms' property.
 * @param default_value Fallback value to expand to.
 *
 * @return Static initializer for a struct pwm_dt_spec for the property,
 *         or @p default_value if the node or property do not exist.
 *
 * @see PWM_DT_SPEC_INST_GET_BY_IDX_OR
 */
#define PWM_DT_SPEC_GET_BY_IDX_OR(node_id, idx, default_value)		       \
	COND_CODE_1(DT_NODE_HAS_PROP(node_id, pwms),			       \
		    (PWM_DT_SPEC_GET_BY_IDX(node_id, idx)),		       \
		    (default_value))

/**
 * @brief Like PWM_DT_SPEC_INST_GET_BY_IDX(), with a fallback to a default
 *        value.
 *
 * @param inst @c DT_DRV_COMPAT instance number
 * @param idx Logical index into 'pwms' property.
 * @param default_value Fallback value to expand to.
 *
 * @return Static initializer for a struct pwm_dt_spec for the property,
 *         or @p default_value if the node or property do not exist.
 *
 * @see PWM_DT_SPEC_GET_BY_IDX_OR
 */
#define PWM_DT_SPEC_INST_GET_BY_IDX_OR(inst, idx, default_value)	       \
	PWM_DT_SPEC_GET_BY_IDX_OR(DT_DRV_INST(inst), idx, default_value)

/**
 * @brief Equivalent to <tt>PWM_DT_SPEC_GET_BY_IDX(node_id, 0)</tt>.
 *
 * @param node_id Devicetree node identifier.
 *
 * @return Static initializer for a struct pwm_dt_spec for the property.
 *
 * @see PWM_DT_SPEC_GET_BY_IDX
 * @see PWM_DT_SPEC_INST_GET
 */
#define PWM_DT_SPEC_GET(node_id) PWM_DT_SPEC_GET_BY_IDX(node_id, 0)

/**
 * @brief Equivalent to <tt>PWM_DT_SPEC_INST_GET_BY_IDX(inst, 0)</tt>.
 *
 * @param inst @c DT_DRV_COMPAT instance number
 *
 * @return Static initializer for a struct pwm_dt_spec for the property.
 *
 * @see PWM_DT_SPEC_INST_GET_BY_IDX
 * @see PWM_DT_SPEC_GET
 */
#define PWM_DT_SPEC_INST_GET(inst) PWM_DT_SPEC_GET(DT_DRV_INST(inst))

/**
 * @brief Equivalent to
 *        <tt>PWM_DT_SPEC_GET_BY_IDX_OR(node_id, 0, default_value)</tt>.
 *
 * @param node_id Devicetree node identifier.
 * @param default_value Fallback value to expand to.
 *
 * @return Static initializer for a struct pwm_dt_spec for the property.
 *
 * @see PWM_DT_SPEC_GET_BY_IDX_OR
 * @see PWM_DT_SPEC_INST_GET_OR
 */
#define PWM_DT_SPEC_GET_OR(node_id, default_value)			       \
	PWM_DT_SPEC_GET_BY_IDX_OR(node_id, 0, default_value)

/**
 * @brief Equivalent to
 *        <tt>PWM_DT_SPEC_INST_GET_BY_IDX_OR(inst, 0, default_value)</tt>.
 *
 * @param inst @c DT_DRV_COMPAT instance number
 * @param default_value Fallback value to expand to.
 *
 * @return Static initializer for a struct pwm_dt_spec for the property.
 *
 * @see PWM_DT_SPEC_INST_GET_BY_IDX_OR
 * @see PWM_DT_SPEC_GET_OR
 */
#define PWM_DT_SPEC_INST_GET_OR(inst, default_value)			       \
	PWM_DT_SPEC_GET_OR(DT_DRV_INST(inst), default_value)

/**
 * @brief PWM capture callback handler function signature
 *
 * @note The callback handler will be called in interrupt context.
 *
 * @note @kconfig{CONFIG_PWM_CAPTURE} must be selected to enable PWM capture
 * support.
 *
 * @param[in] dev PWM device instance.
 * @param channel PWM channel.

 * @param period_cycles Captured PWM period width (in clock cycles). HW
 *                      specific.
 * @param pulse_cycles Captured PWM pulse width (in clock cycles). HW specific.
 * @param status Status for the PWM capture (0 if no error, negative errno
 *               otherwise. See pwm_capture_cycles() return value
 *               descriptions for details).
 * @param user_data User data passed to pwm_configure_capture()
 */
typedef void (*pwm_capture_callback_handler_t)(const struct device *dev,
					       uint32_t channel,
					       uint32_t period_cycles,
					       uint32_t pulse_cycles,
					       int status, void *user_data);

/**
 * @brief Callback handler signature for capturing multiple PWM samples.
 *
 * The callback may run in interrupt context and must not block or disable the
 * capture channel. The sample pointers are valid only while the callback
 * executes; copy the values if they are needed afterward.
 *
 * @note @kconfig{CONFIG_PWM_CAPTURE_MULTIPLE} must be selected to enable
 * this API.
 *
 * @param[in] dev PWM device instance.
 * @param channel PWM channel.
 * @param[in] period_cycles Pointer to captured PWM period samples (clock cycles).
 * @param[in] pulse_cycles Pointer to captured PWM pulse samples (clock cycles).
 * @param count Number of valid samples in period_cycles and pulse_cycles.
 * @param status Status for the PWM capture (0 if no error, negative errno
 *               otherwise). -EOVERFLOW indicates lost captures; samples may
 *               still be provided, but their continuity is not guaranteed.
 * @param user_data User data passed to pwm_configure_capture_multiple().
 */
typedef void (*pwm_capture_multiple_callback_handler_t)(const struct device *dev, uint32_t channel,
						     const uint32_t *period_cycles,
						     const uint32_t *pulse_cycles, size_t count,
						     int status, void *user_data);

/**
 * @brief Configuration structure for capturing multiple PWM samples.
 *
 * This structure holds configuration for capturing multiple PWM samples,
 * with the application buffers for period and pulse samples.
 * The buffers must remain valid until capture is disabled.
 *
 * @note @kconfig{CONFIG_PWM_CAPTURE_MULTIPLE} must be selected to enable
 * this API.
 */
struct pwm_capture_multiple {
	/** PWM channel to capture. */
	uint32_t channel;
	/** PWM capture flags. */
	pwm_flags_t flags;
	/** Buffer for captured PWM period samples, in clock cycles. */
	uint32_t *period_buf;
	/** Buffer for captured PWM pulse width samples, in clock cycles. */
	uint32_t *pulse_buf;
	/** Number of samples available in each capture buffer. */
	size_t count;
	/** Callback invoked when samples are ready or an error occurs. */
	pwm_capture_multiple_callback_handler_t callback;
	/** User data passed to the callback. */
	void *user_data;
};

struct pwm_event_callback;

/**
 * @brief PWM event callback handler function signature.
 *
 * @note The callback handler can be called in an interrupt context.
 *
 * @note @kconfig{CONFIG_PWM_EVENT} must be selected to enable PWM event
 * support.
 *
 * @param[in] dev PWM device instance.
 * @param callback Original struct pwm_event_callback owning this handler.
 * @param channel PWM channel.
 * @param events Event mask. See @ref PWM_EVENT_TYPES.
 *
 */
typedef void (*pwm_event_callback_handler_t)(const struct device *dev,
					     struct pwm_event_callback *callback, uint32_t channel,
					     pwm_events_t events);

/**
 * @brief PWM event callback structure
 *
 * Used to register an event callback in the driver instance callback list.
 * As many callbacks as needed can be added as long as each of them
 * are unique pointers of struct pwm_event_callback.
 * Beware such structure should not be allocated on stack.
 *
 * Note: to help setting it, see pwm_init_event_callback().
 *
 */
struct pwm_event_callback {
	/** @cond INTERNAL_HIDDEN */
	sys_snode_t node;
	/** @endcond */

	/** Actual callback function being called when relevant. */
	pwm_event_callback_handler_t handler;

	/** Channel the callback is interested in. */
	uint32_t channel;

	/** A mask of events the callback is interested in. */
	pwm_events_t event_mask;
};

/**
 * @def_driverbackendgroup{PWM,pwm_interface}
 * @{
 */

/**
 * @brief Callback API to configure PWM pin period and pulse width.
 * See @a pwm_set_cycles() for argument description.
 */
typedef int (*pwm_set_cycles_t)(const struct device *dev, uint32_t channel,
				uint32_t period_cycles, uint32_t pulse_cycles,
				pwm_flags_t flags);

/**
 * @brief Callback API to obtain PWM cycles per second (frequency).
 * See @a pwm_get_cycles_per_sec() for argument description.
 */
typedef int (*pwm_get_cycles_per_sec_t)(const struct device *dev,
					uint32_t channel, uint64_t *cycles);

#if defined(CONFIG_PWM_CAPTURE) || defined(__DOXYGEN__)
/**
 * @brief Callback API to configure PWM capture.
 * See @a pwm_configure_capture() for argument description.
 */
typedef int (*pwm_configure_capture_t)(const struct device *dev,
				       uint32_t channel, pwm_flags_t flags,
				       pwm_capture_callback_handler_t cb,
				       void *user_data);

#if defined(CONFIG_PWM_CAPTURE_MULTIPLE) || defined(__DOXYGEN__)
/**
 * @brief Callback API to configure multiple-sample PWM capture.
 * See @a pwm_configure_capture_multiple() for argument description.
 */
typedef int (*pwm_configure_capture_multiple_t)(const struct device *dev,
					const struct pwm_capture_multiple *capture_multiple_cfg);
#endif /* CONFIG_PWM_CAPTURE_MULTIPLE */

/**
 * @brief Callback API to enable PWM capture.
 * See @a pwm_enable_capture() for argument description.
 */
typedef int (*pwm_enable_capture_t)(const struct device *dev, uint32_t channel);

/**
 * @brief Callback API to disable PWM capture.
 * See @a pwm_disable_capture() for argument description.
 */
typedef int (*pwm_disable_capture_t)(const struct device *dev,
				     uint32_t channel);
#endif /* CONFIG_PWM_CAPTURE */

#if defined(CONFIG_PWM_EVENT) || defined(__DOXYGEN__)
/**
 * @brief Callback API to manage event callbacks.
 * See @a pwm_add_event_callback() and @a pwm_remove_event_callback() for argument description.
 */
typedef int (*pwm_manage_event_callback_t)(const struct device *dev,
					   struct pwm_event_callback *callback, bool set);
#endif /* CONFIG_PWM_EVENT */

/**
 * @driver_ops{PWM}
 */
__subsystem struct pwm_driver_api {
	/**
	 * @driver_ops_mandatory @copybrief pwm_set_cycles
	 */
	pwm_set_cycles_t set_cycles;
	/**
	 * @driver_ops_mandatory @copybrief pwm_get_cycles_per_sec
	 */
	pwm_get_cycles_per_sec_t get_cycles_per_sec;
#if defined(CONFIG_PWM_CAPTURE) || defined(__DOXYGEN__)
	/**
	 * @driver_ops_optional @copybrief pwm_configure_capture
	 * @kconfig_dep{CONFIG_PWM_CAPTURE}
	 */
	pwm_configure_capture_t configure_capture;
#if defined(CONFIG_PWM_CAPTURE_MULTIPLE) || defined(__DOXYGEN__)
	/**
	 * @driver_ops_optional @copybrief pwm_configure_capture_multiple
	 * @kconfig_dep{CONFIG_PWM_CAPTURE_MULTIPLE}
	 */
	pwm_configure_capture_multiple_t configure_capture_multiple;
#endif /* CONFIG_PWM_CAPTURE_MULTIPLE */
	/**
	 * @driver_ops_optional @copybrief pwm_enable_capture
	 * @kconfig_dep{CONFIG_PWM_CAPTURE}
	 */
	pwm_enable_capture_t enable_capture;
	/**
	 * @driver_ops_optional @copybrief pwm_disable_capture
	 * @kconfig_dep{CONFIG_PWM_CAPTURE}
	 */
	pwm_disable_capture_t disable_capture;
#endif /* CONFIG_PWM_CAPTURE */
#if defined(CONFIG_PWM_EVENT) || defined(__DOXYGEN__)
	/**
	 * @driver_ops_optional @copybrief pwm_add_event_callback
	 * @kconfig_dep{CONFIG_PWM_EVENT}
	 */
	pwm_manage_event_callback_t manage_event_callback;
#endif /* CONFIG_PWM_EVENT */
};

/**
 * @}
 */

/**
 * @brief Set the period and pulse width for a single PWM output.
 *
 * The PWM period and pulse width will synchronously be set to the new values
 * without glitches in the PWM signal, but the call will not block for the
 * change to take effect.
 *
 * @note Not all PWM controllers support synchronous, glitch-free updates of the
 * PWM period and pulse width. Depending on the hardware, changing the PWM
 * period and/or pulse width may cause a glitch in the generated PWM signal.
 *
 * @note Some multi-channel PWM controllers share the PWM period across all
 * channels. Depending on the hardware, changing the PWM period for one channel
 * may affect the PWM period for the other channels of the same PWM controller.
 *
 * Passing 0 as @p pulse will cause the pin to be driven to a constant
 * inactive level.
 * Passing a non-zero @p pulse equal to @p period will cause the pin
 * to be driven to a constant active level.
 *
 * @param[in] dev PWM device instance.
 * @param channel PWM channel.
 * @param period Period (in clock cycles) set to the PWM. HW specific.
 * @param pulse Pulse width (in clock cycles) set to the PWM. HW specific.
 * @param flags Flags for pin configuration.
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -EINVAL Pulse width exceeds period.
 */
__syscall int pwm_set_cycles(const struct device *dev, uint32_t channel,
			     uint32_t period, uint32_t pulse,
			     pwm_flags_t flags);

static inline int z_impl_pwm_set_cycles(const struct device *dev,
					uint32_t channel, uint32_t period,
					uint32_t pulse, pwm_flags_t flags)
{
	if (pulse > period) {
		return -EINVAL;
	}

	return DEVICE_API_GET(pwm, dev)->set_cycles(dev, channel, period, pulse, flags);
}

/**
 * @brief Get the clock rate (cycles per second) for a single PWM output.
 *
 * @param[in] dev PWM device instance.
 * @param channel PWM channel.
 * @param[out] cycles Pointer to the memory to store clock rate (cycles per
 *                    sec). HW specific.
 *
 * @return 0 on success, negative errno value on failure.
 */
__syscall int pwm_get_cycles_per_sec(const struct device *dev, uint32_t channel,
				     uint64_t *cycles);

static inline int z_impl_pwm_get_cycles_per_sec(const struct device *dev,
						uint32_t channel,
						uint64_t *cycles)
{
	return DEVICE_API_GET(pwm, dev)->get_cycles_per_sec(dev, channel, cycles);
}

/**
 * @brief Set the period and pulse width in nanoseconds for a single PWM output.
 *
 * @note Utility macros such as PWM_MSEC() can be used to convert from other
 * scales or units to nanoseconds, the units used by this function.
 *
 * @param[in] dev PWM device instance.
 * @param channel PWM channel.
 * @param period Period (in nanoseconds) set to the PWM.
 * @param pulse Pulse width (in nanoseconds) set to the PWM.
 * @param flags Flags for pin configuration (polarity).
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -ENOTSUP Requested period or pulse cycles are not supported.
 */
static inline int pwm_set(const struct device *dev, uint32_t channel,
			  uint32_t period, uint32_t pulse, pwm_flags_t flags)
{
	int err;
	uint64_t pulse_cycles;
	uint64_t period_cycles;
	uint64_t cycles_per_sec;

	err = pwm_get_cycles_per_sec(dev, channel, &cycles_per_sec);
	if (err < 0) {
		return err;
	}

	period_cycles = (period * cycles_per_sec) / NSEC_PER_SEC;
	if (period_cycles > UINT32_MAX) {
		return -ENOTSUP;
	}

	pulse_cycles = (pulse * cycles_per_sec) / NSEC_PER_SEC;
	if (pulse_cycles > UINT32_MAX) {
		return -ENOTSUP;
	}

	return pwm_set_cycles(dev, channel, (uint32_t)period_cycles,
			      (uint32_t)pulse_cycles, flags);
}

/**
 * @brief Set the period and pulse width in nanoseconds from a struct
 *        pwm_dt_spec (with custom period).
 *
 * This is equivalent to:
 *
 *     pwm_set(spec->dev, spec->channel, period, pulse, spec->flags)
 *
 * The period specified in @p spec is ignored. This API call can be used when
 * the period specified in Devicetree needs to be changed at runtime.
 *
 * @param[in] spec PWM specification from devicetree.
 * @param period Period (in nanoseconds) set to the PWM.
 * @param pulse Pulse width (in nanoseconds) set to the PWM.
 *
 * @return A value from pwm_set().
 *
 * @see pwm_set_pulse_dt()
 */
static inline int pwm_set_dt(const struct pwm_dt_spec *spec, uint32_t period,
			     uint32_t pulse)
{
	return pwm_set(spec->dev, spec->channel, period, pulse, spec->flags);
}

/**
 * @brief Set the period and pulse width in nanoseconds from a struct
 *        pwm_dt_spec.
 *
 * This is equivalent to:
 *
 *     pwm_set(spec->dev, spec->channel, spec->period, pulse, spec->flags)
 *
 * @param[in] spec PWM specification from devicetree.
 * @param pulse Pulse width (in nanoseconds) set to the PWM.
 *
 * @return A value from pwm_set().
 *
 * @see pwm_set_pulse_dt()
 */
static inline int pwm_set_pulse_dt(const struct pwm_dt_spec *spec,
				   uint32_t pulse)
{
	return pwm_set(spec->dev, spec->channel, spec->period, pulse,
		       spec->flags);
}

/**
 * @brief Convert from PWM cycles to microseconds.
 *
 * @param[in] dev PWM device instance.
 * @param channel PWM channel.
 * @param cycles Cycles to be converted.
 * @param[out] usec Pointer to the memory to store calculated usec.
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -ERANGE Result is too large.
 */
static inline int pwm_cycles_to_usec(const struct device *dev, uint32_t channel,
				     uint32_t cycles, uint64_t *usec)
{
	int err;
	uint64_t temp;
	uint64_t cycles_per_sec;

	err = pwm_get_cycles_per_sec(dev, channel, &cycles_per_sec);
	if (err < 0) {
		return err;
	}

	if (u64_mul_overflow(cycles, (uint64_t)USEC_PER_SEC, &temp)) {
		return -ERANGE;
	}

	*usec = temp / cycles_per_sec;

	return 0;
}

/**
 * @brief Convert from PWM cycles to nanoseconds.
 *
 * @param[in] dev PWM device instance.
 * @param channel PWM channel.
 * @param cycles Cycles to be converted.
 * @param[out] nsec Pointer to the memory to store the calculated nsec.
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -ERANGE Result is too large.
 */
static inline int pwm_cycles_to_nsec(const struct device *dev, uint32_t channel,
				     uint32_t cycles, uint64_t *nsec)
{
	int err;
	uint64_t temp;
	uint64_t cycles_per_sec;

	err = pwm_get_cycles_per_sec(dev, channel, &cycles_per_sec);
	if (err < 0) {
		return err;
	}

	if (u64_mul_overflow(cycles, (uint64_t)NSEC_PER_SEC, &temp)) {
		return -ERANGE;
	}

	*nsec = temp / cycles_per_sec;

	return 0;
}

#if defined(CONFIG_PWM_CAPTURE) || defined(__DOXYGEN__)
/**
 * @brief Configure PWM period/pulse width capture for a single PWM input.
 *
 * After configuring PWM capture using this function, the capture can be
 * enabled/disabled using pwm_enable_capture() and
 * pwm_disable_capture().
 *
 * @note This API function cannot be invoked from user space due to the use of a
 * function callback. In user space, one of the simpler API functions
 * (pwm_capture_cycles(), pwm_capture_usec(), or
 * pwm_capture_nsec()) can be used instead.
 *
 * @kconfig_dep{CONFIG_PWM_CAPTURE}
 *
 * @param[in] dev PWM device instance.
 * @param channel PWM channel.
 * @param flags PWM capture flags
 * @param[in] cb Application callback handler function to be called upon capture
 * @param[in] user_data User data to pass to the application callback handler
 *                      function
 *
 * @retval 0 on success.
 * @retval -EINVAL Invalid function parameters were given.
 * @retval -ENOSYS PWM capture is not supported or the given flags are not
 *                 supported.
 * @retval -EIO IO error occurred while configuring.
 * @retval -EBUSY PWM capture is already in progress.
 */
static inline int pwm_configure_capture(const struct device *dev,
					uint32_t channel, pwm_flags_t flags,
					pwm_capture_callback_handler_t cb,
					void *user_data)
{
	const struct pwm_driver_api *api = DEVICE_API_GET(pwm, dev);

	if (api->configure_capture == NULL) {
		return -ENOSYS;
	}

	return api->configure_capture(dev, channel, flags, cb,
					      user_data);
}

#if defined(CONFIG_PWM_CAPTURE_MULTIPLE) || defined(__DOXYGEN__)
/**
 * @brief Configure multiple-sample PWM capture for a single PWM input.
 *
 * Use pwm_enable_capture() to start and pwm_disable_capture() to stop.
 *
 * The application-owned buffers must remain valid until capture is disabled.
 * Drivers may report a portion of the buffer, such as a half-buffer, rather
 * than the complete buffer. The callback may run in interrupt context and
 * must not block or disable the capture channel.
 *
 * @note @kconfig{CONFIG_PWM_CAPTURE_MULTIPLE} must be enabled.
 * @note This function cannot be called from user context because it installs a
 * callback pointer.
 *
 * @param[in] dev PWM device instance.
 * @param[in] capture_multiple_cfg Configuration for capturing multiple samples,
 *	      with the application buffers.
 *
 * @retval 0 on success.
 * @retval -EINVAL Invalid function parameters were given.
 * @retval -ENOSYS PWM capture is not supported or the given flags are not
 *                 supported.
 * @retval -EIO IO error occurred while configuring.
 * @retval -EBUSY PWM capture is already in progress.
 */
static inline int pwm_configure_capture_multiple(const struct device *dev,
					const struct pwm_capture_multiple *capture_multiple_cfg)
{
	const struct pwm_driver_api *api = DEVICE_API_GET(pwm, dev);

	if (api->configure_capture_multiple == NULL) {
		return -ENOSYS;
	}

	return api->configure_capture_multiple(dev, capture_multiple_cfg);
}
#endif /* CONFIG_PWM_CAPTURE_MULTIPLE */
#endif /* CONFIG_PWM_CAPTURE */

/**
 * @brief Enable PWM period/pulse width capture for a single PWM input.
 *
 * The PWM pin must be configured using pwm_configure_capture() prior to
 * calling this function.
 *
 * @note @kconfig{CONFIG_PWM_CAPTURE} must be selected for this function to be
 * available.
 *
 * @param[in] dev PWM device instance.
 * @param channel PWM channel.
 *
 * @retval 0 on success.
 * @retval -EINVAL Invalid function parameters were given.
 * @retval -ENOSYS PWM capture is not supported.
 * @retval -EIO IO error occurred while enabling PWM capture.
 * @retval -EBUSY PWM capture is already in progress.
 */
__syscall int pwm_enable_capture(const struct device *dev, uint32_t channel);

#ifdef CONFIG_PWM_CAPTURE
static inline int z_impl_pwm_enable_capture(const struct device *dev,
					    uint32_t channel)
{
	const struct pwm_driver_api *api = DEVICE_API_GET(pwm, dev);

	if (api->enable_capture == NULL) {
		return -ENOSYS;
	}

	return api->enable_capture(dev, channel);
}
#endif /* CONFIG_PWM_CAPTURE */

/**
 * @brief Disable PWM period/pulse width capture for a single PWM input.
 *
 * @kconfig_dep{CONFIG_PWM_CAPTURE}
 *
 * @param[in] dev PWM device instance.
 * @param channel PWM channel.
 *
 * @retval 0 on success.
 * @retval -EINVAL Invalid function parameters were given.
 * @retval -ENOSYS PWM capture is not supported.
 * @retval -EIO IO error occurred while disabling PWM capture.
 */
__syscall int pwm_disable_capture(const struct device *dev, uint32_t channel);

#ifdef CONFIG_PWM_CAPTURE
static inline int z_impl_pwm_disable_capture(const struct device *dev,
					     uint32_t channel)
{
	const struct pwm_driver_api *api = DEVICE_API_GET(pwm, dev);

	if (api->disable_capture == NULL) {
		return -ENOSYS;
	}

	return api->disable_capture(dev, channel);
}
#endif /* CONFIG_PWM_CAPTURE */

/**
 * @brief Capture a single PWM period/pulse width in clock cycles for a single
 *        PWM input.
 *
 * This API function wraps calls to pwm_configure_capture(),
 * pwm_enable_capture(), and pwm_disable_capture() and passes
 * the capture result to the caller. The function is blocking until either the
 * PWM capture is completed or a timeout occurs.
 *
 * @kconfig_dep{CONFIG_PWM_CAPTURE}
 *
 * @param[in] dev PWM device instance.
 * @param channel PWM channel.
 * @param flags PWM capture flags.
 * @param[out] period Pointer to the memory to store the captured PWM period
 *                    width (in clock cycles). HW specific.
 * @param[out] pulse Pointer to the memory to store the captured PWM pulse width
 *                   (in clock cycles). HW specific.
 * @param timeout Waiting period for the capture to complete. K_NO_WAIT is not
 *                supported.
 *
 * @retval 0 on success.
 * @retval -EINVAL A K_NO_WAIT timeout was given.
 * @retval -EBUSY PWM capture already in progress.
 * @retval -EAGAIN Waiting period timed out.
 * @retval -EIO IO error while capturing.
 * @retval -ERANGE Result is too large.
 */
__syscall int pwm_capture_cycles(const struct device *dev, uint32_t channel,
				 pwm_flags_t flags, uint32_t *period,
				 uint32_t *pulse, k_timeout_t timeout);

/**
 * @brief Capture a single PWM period/pulse width in microseconds for a single
 *        PWM input.
 *
 * This API function wraps calls to pwm_capture_cycles() and
 * pwm_cycles_to_usec() and passes the capture result to the caller. The
 * function is blocking until either the PWM capture is completed or a timeout
 * occurs.
 *
 * @kconfig_dep{CONFIG_PWM_CAPTURE}
 *
 * @param[in] dev PWM device instance.
 * @param channel PWM channel.
 * @param flags PWM capture flags.
 * @param[out] period Pointer to the memory to store the captured PWM period
 *                    width (in usec).
 * @param[out] pulse Pointer to the memory to store the captured PWM pulse width
 *                   (in usec).
 * @param timeout Waiting period for the capture to complete. K_NO_WAIT is not
 *                supported.
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -EINVAL A K_NO_WAIT timeout was given.
 * @retval -EBUSY PWM capture already in progress.
 * @retval -EAGAIN Waiting period timed out.
 * @retval -EIO IO error while capturing.
 * @retval -ERANGE Result is too large.
 */
static inline int pwm_capture_usec(const struct device *dev, uint32_t channel,
				   pwm_flags_t flags, uint64_t *period,
				   uint64_t *pulse, k_timeout_t timeout)
{
	int err;
	uint32_t pulse_cycles;
	uint32_t period_cycles;

	err = pwm_capture_cycles(dev, channel, flags, &period_cycles,
				 &pulse_cycles, timeout);
	if (err < 0) {
		return err;
	}

	err = pwm_cycles_to_usec(dev, channel, period_cycles, period);
	if (err < 0) {
		return err;
	}

	err = pwm_cycles_to_usec(dev, channel, pulse_cycles, pulse);
	if (err < 0) {
		return err;
	}

	return 0;
}

/**
 * @brief Capture a single PWM period/pulse width in nanoseconds for a single
 *        PWM input.
 *
 * This API function wraps calls to pwm_capture_cycles() and
 * pwm_cycles_to_nsec() and passes the capture result to the caller. The
 * function is blocking until either the PWM capture is completed or a timeout
 * occurs.
 *
 * @kconfig_dep{CONFIG_PWM_CAPTURE}
 *
 * @param[in] dev PWM device instance.
 * @param channel PWM channel.
 * @param flags PWM capture flags.
 * @param[out] period Pointer to the memory to store the captured PWM period
 *                    width (in nsec).
 * @param[out] pulse Pointer to the memory to store the captured PWM pulse width
 *                   (in nsec).
 * @param timeout Waiting period for the capture to complete. K_NO_WAIT is not
 *                supported.
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -EINVAL A K_NO_WAIT timeout was given.
 * @retval -EBUSY PWM capture already in progress.
 * @retval -EAGAIN Waiting period timed out.
 * @retval -EIO IO error while capturing.
 * @retval -ERANGE Result is too large.
 */
static inline int pwm_capture_nsec(const struct device *dev, uint32_t channel,
				   pwm_flags_t flags, uint64_t *period,
				   uint64_t *pulse, k_timeout_t timeout)
{
	int err;
	uint32_t pulse_cycles;
	uint32_t period_cycles;

	err = pwm_capture_cycles(dev, channel, flags, &period_cycles,
				 &pulse_cycles, timeout);
	if (err < 0) {
		return err;
	}

	err = pwm_cycles_to_nsec(dev, channel, period_cycles, period);
	if (err < 0) {
		return err;
	}

	err = pwm_cycles_to_nsec(dev, channel, pulse_cycles, pulse);
	if (err < 0) {
		return err;
	}

	return 0;
}

#if defined(CONFIG_PWM_EVENT) || defined(__DOXYGEN__)
/**
 * @brief Helper to initialize a struct pwm_event_callback properly.
 *
 * @param callback A valid application's callback structure pointer.
 * @param handler A valid handler function pointer.
 * @param channel Relevant channel for the handler.
 * @param event_mask A bit mask of relevant events for the handler.
 *
 * @kconfig_dep{CONFIG_PWM_EVENT}
 */
static inline void pwm_init_event_callback(struct pwm_event_callback *callback,
					   pwm_event_callback_handler_t handler, uint32_t channel,
					   pwm_events_t event_mask)
{
	__ASSERT_NO_MSG(callback != NULL);
	__ASSERT_NO_MSG(handler != NULL);

	callback->handler = handler;
	callback->channel = channel;
	callback->event_mask = event_mask;
}

/**
 * @brief Add an application event callback.
 *
 * @note As many callbacks as needed can be added on a PWM device instance.
 *
 * @param[in] dev PWM device instance.
 * @param callback A valid applications callback structure pointer.
 *
 * @kconfig_dep{CONFIG_PWM_EVENT}
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -ENOSYS Driver does not manage event callbacks.
 */
static inline int pwm_add_event_callback(const struct device *dev,
					 struct pwm_event_callback *callback)
{
	const struct pwm_driver_api *api = DEVICE_API_GET(pwm, dev);

	if (api->manage_event_callback == NULL) {
		return -ENOSYS;
	}

	return api->manage_event_callback(dev, callback, true);
}

/**
 * @brief Remove an application event callback.
 *
 * @param[in] dev PWM device instance.
 * @param callback A valid applications callback structure pointer.
 *
 * @kconfig_dep{CONFIG_PWM_EVENT}
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -ENOSYS Driver does not manage event callbacks.
 */
static inline int pwm_remove_event_callback(const struct device *dev,
					    struct pwm_event_callback *callback)
{
	const struct pwm_driver_api *api = DEVICE_API_GET(pwm, dev);

	if (api->manage_event_callback == NULL) {
		return -ENOSYS;
	}

	return api->manage_event_callback(dev, callback, false);
}
#endif /* defined(CONFIG_PWM_EVENT) || defined(__DOXYGEN__) */

/**
 * @brief Validate that the PWM device is ready.
 *
 * @param spec PWM specification from devicetree
 *
 * @retval true The PWM device is ready for use.
 * @retval false The PWM device is not ready for use.
 */
static inline bool pwm_is_ready_dt(const struct pwm_dt_spec *spec)
{
	return device_is_ready(spec->dev);
}

#ifdef __cplusplus
}
#endif

/**
 * @}
 */

#include <zephyr/syscalls/pwm.h>

#endif /* ZEPHYR_INCLUDE_DRIVERS_PWM_H_ */
