/*
 * Copyright 2023 Google LLC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Main header file for Input driver API
 * @ingroup input_interface
 */

#ifndef ZEPHYR_INCLUDE_INPUT_INPUT_H_
#define ZEPHYR_INCLUDE_INPUT_INPUT_H_

/**
 * @brief Interfaces for input devices.
 * @defgroup input_interface Input
 * @since 3.4
 * @version 0.2.0
 * @ingroup io_interfaces
 * @{
 *
 * @defgroup input_interface_ext Device-specific Input API extensions
 * @brief Interfaces for input devices with extended functionality beyond the standard Input API.
 * @{
 * @}
 */

#include <stdint.h>
#include <zephyr/device.h>
#include <zephyr/dt-bindings/input/input-event-codes.h>
#include <zephyr/kernel.h>
#include <zephyr/kernel/dedicated_workq.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/sys/util.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Common input driver data.
 *
 * This structure **must** be placed first in every input driver's data
 * structure.
 */
struct input_common_data {
	/** True if an event has been reported since the last sync. */
	bool sync_pending;
};

/**
 * @brief Input event structure.
 *
 * This structure represents a single input event, for example a key or button
 * press for a single button, or an absolute or relative coordinate for a
 * single axis.
 */
struct input_event {
	/** Device generating the event or NULL. */
	const struct device *dev;
	/** Event type (see @ref INPUT_EV_CODES). */
	uint16_t type;
	/**
	 * Event code (see @ref INPUT_SYN_CODES, @ref INPUT_KEY_CODES,
	 * @ref INPUT_BTN_CODES, @ref INPUT_ABS_CODES, @ref INPUT_REL_CODES,
	 * @ref INPUT_MSC_CODES).
	 */
	uint16_t code;
	/** Event value. */
	int32_t value;
};

/**
 * @brief Report a new input event with an explicit timeout.
 *
 * This causes all the callbacks for the specified device to be executed,
 * either synchronously or through the input thread if utilized.
 *
 * @param dev Device generating the event or NULL.
 * @param type Event type (see @ref INPUT_EV_CODES).
 * @param code Event code (see @ref INPUT_SYN_CODES, @ref INPUT_KEY_CODES,
 *        @ref INPUT_BTN_CODES, @ref INPUT_ABS_CODES, @ref INPUT_REL_CODES,
 *        @ref INPUT_MSC_CODES).
 * @param value Event value.
 * @param timeout Timeout for reporting the event, ignored if
 *                @kconfig{CONFIG_INPUT_MODE_SYNCHRONOUS} is used.
 * @retval 0 if the message has been processed.
 * @retval <0 negative if @kconfig{CONFIG_INPUT_MODE_THREAD} is enabled and the
 *         message failed to be enqueued.
 */
int input_report_timeout(const struct device *dev,
			 uint16_t type, uint16_t code, int32_t value,
			 k_timeout_t timeout);

/**
 * @brief Report a new input event. Uses @ref K_FOREVER as timeout.
 *
 * @see input_report_timeout() for more details.
 */
static inline int input_report(const struct device *dev,
			       uint16_t type, uint16_t code, int32_t value)
{
	return input_report_timeout(dev, type, code, value, K_FOREVER);
}

/**
 * @brief Report a new @ref INPUT_EV_KEY input event, note that value is
 * converted to either 0 or 1. Uses @ref K_FOREVER as timeout.
 *
 * @see input_report() for more details.
 */
static inline int input_report_key(const struct device *dev,
				   uint16_t code, int32_t value)
{
	return input_report(dev, INPUT_EV_KEY, code, !!value);
}

/**
 * @brief Report a new @ref INPUT_EV_REL input event. Uses @ref K_FOREVER as
 * timeout.
 *
 * @see input_report() for more details.
 */
static inline int input_report_rel(const struct device *dev,
				   uint16_t code, int32_t value)
{
	return input_report(dev, INPUT_EV_REL, code, value);
}

/**
 * @brief Report a new @ref INPUT_EV_ABS input event. Uses @ref K_FOREVER as
 * timeout.
 *
 * @see input_report() for more details.
 */
static inline int input_report_abs(const struct device *dev,
				   uint16_t code, int32_t value)
{
	return input_report(dev, INPUT_EV_ABS, code, value);
}

/**
 * @brief Report a new @ref INPUT_EV_SYN synchronization event.
 *
 * Indicates that the device reached a stable state and marks the end of a
 * group of related input events. If @p dev has a driver data structure
 * starting with @ref input_common_data, the sync event is skipped
 * automatically if no event has been reported since the last sync. This is a
 * no-op when @kconfig{CONFIG_INPUT_SYNC} is disabled.
 *
 * Multi-touch drivers should report all contact slots, positions, and states
 * for a scan before calling this function once to end the scan.
 *
 * @see input_report() for more details.
 */
static inline int input_sync(const struct device *dev)
{
	if (!IS_ENABLED(CONFIG_INPUT_SYNC)) {
		return 0;
	}

	return input_report(dev, INPUT_EV_SYN, INPUT_SYN_REPORT, 0);
}

/**
 * @brief Returns true if the input queue is empty.
 *
 * This can be used to batch input event processing until the whole queue has
 * been emptied. Always returns true if @kconfig{CONFIG_INPUT_MODE_SYNCHRONOUS}
 * is enabled.
 */
bool input_queue_empty(void);

/**
 * @brief Input callback structure.
 */
struct input_callback {
	/** @ref device pointer or NULL. */
	const struct device *dev;
	/** The callback function. */
	void (*callback)(struct input_event *evt, void *user_data);
	/** User data pointer. */
	void *user_data;
};

/**
 * @brief Register a callback structure for input events with a custom name.
 *
 * Same as @ref INPUT_CALLBACK_DEFINE but allows specifying a custom name
 * for the callback structure. Useful if multiple callbacks are used for the
 * same callback function.
 */
#define INPUT_CALLBACK_DEFINE_NAMED(_dev, _callback, _user_data, name)         \
	static const STRUCT_SECTION_ITERABLE(input_callback,                   \
					     _input_callback__##name) = {      \
		.dev = _dev,                                                   \
		.callback = _callback,                                         \
		.user_data = _user_data,                                       \
	}

/**
 * @brief Register a callback structure for input events.
 *
 * The @p _dev field can be used to only invoke callback for events generated
 * by a specific device. Setting dev to NULL causes callback to be invoked for
 * every event.
 *
 * @param _dev @ref device pointer or NULL.
 * @param _callback The callback function.
 * @param _user_data Pointer to user specified data.
 */
#define INPUT_CALLBACK_DEFINE(_dev, _callback, _user_data)                     \
	INPUT_CALLBACK_DEFINE_NAMED(_dev, _callback, _user_data, _callback)

/** @cond INTERNAL_HIDDEN */
K_DEDICATED_WORK_QUEUE_DECLARE(input, INPUT);
/** @endcond */

#ifdef __cplusplus
}
#endif

/** @} */

#endif /* ZEPHYR_INCLUDE_INPUT_INPUT_H_ */
