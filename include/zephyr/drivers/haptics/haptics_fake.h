/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Aditya Raj
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Fake haptics driver API functions.
 * @ingroup haptics_fake
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_HAPTICS_HAPTICS_FAKE_H_
#define ZEPHYR_INCLUDE_DRIVERS_HAPTICS_HAPTICS_FAKE_H_

#include <zephyr/drivers/haptics.h>
#include <zephyr/fff.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Fake haptics driver
 * @defgroup haptics_fake Fake haptics driver
 * @ingroup io_emulators
 * @ingroup haptics_interface
 *
 * @driver_fake{haptics_interface,CONFIG_HAPTICS_FAKE,zephyr\,fake-haptics}
 *
 * @code{.c}
 * const struct device *dev = DEVICE_DT_GET(DT_NODELABEL(fake_haptics));
 *
 * fake_haptics_start_output_fake.return_val = -EIO;
 *
 * zassert_equal(-EIO, haptics_start_output(dev));
 * zassert_equal(1, fake_haptics_start_output_fake.call_count);
 * @endcode
 *
 * @{
 */

/** @fake_of{haptics_driver_api::start_output} */
DECLARE_FAKE_VALUE_FUNC(int, fake_haptics_start_output, const struct device *);

/** @fake_of{haptics_driver_api::stop_output} */
DECLARE_FAKE_VALUE_FUNC(int, fake_haptics_stop_output, const struct device *);

/** @fake_of{haptics_driver_api::select_source} */
DECLARE_FAKE_VALUE_FUNC(int, fake_haptics_select_source, const struct device *,
			const enum haptics_source, const union haptics_config *const);

/** @fake_of{haptics_driver_api::calibrate} */
DECLARE_FAKE_VALUE_FUNC(int, fake_haptics_calibrate, const struct device *, const uint32_t);

/** @fake_of{haptics_driver_api::trigger} */
DECLARE_FAKE_VALUE_FUNC(int, fake_haptics_trigger, const struct device *, const uint32_t,
			const enum haptics_trigger_type);

/** @fake_of{haptics_driver_api::monitor_get} */
DECLARE_FAKE_VALUE_FUNC(int, fake_haptics_monitor_get, const struct device *,
			const enum haptics_monitor, const enum haptics_monitor_type,
			struct sensor_value *const);

/** @fake_of{haptics_driver_api::monitor_set} */
DECLARE_FAKE_VALUE_FUNC(int, fake_haptics_monitor_set, const struct device *,
			const enum haptics_monitor, const bool);

/** @fake_of{haptics_driver_api::register_error_callback} */
DECLARE_FAKE_VALUE_FUNC(int, fake_haptics_register_error_callback, const struct device *,
			haptics_error_callback_t, void *const);

/** @fake_of{haptics_driver_api::set_level} */
DECLARE_FAKE_VALUE_FUNC(int, fake_haptics_set_level, const struct device *,
			const enum haptics_source, const union haptics_config *const,
			const uint32_t);

/** @fake_of{haptics_driver_api::set_trigger} */
DECLARE_FAKE_VALUE_FUNC(int, fake_haptics_set_trigger, const struct device *, const uint32_t,
			const uint32_t, const enum haptics_source,
			const union haptics_config *const, const uint32_t);

/** @fake_of{haptics_driver_api::stream_samples} */
DECLARE_FAKE_VALUE_FUNC(int, fake_haptics_stream_samples, const struct device *,
			const uint8_t *const, const size_t);

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_HAPTICS_HAPTICS_FAKE_H_ */
