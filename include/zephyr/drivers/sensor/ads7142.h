/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Swarovski Optik AG & Co. KG
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Custom sensor channels and attributes of the TI ADS7142 driver.
 *
 * Manual mode: sensor_sample_fetch() converts, sensor_channel_get() returns
 * the result.
 *
 * Autonomous mode: sensor_sample_fetch() returns -ENOTSUP. On each alert the
 * driver reads the pre-alert buffer, so sensor_channel_get() returns the
 * value that tripped the alert, also from inside the trigger handler. Only
 * the channels that tripped are updated, the others keep the value of their
 * own last alert. Before the first alert it returns 0 V.
 *
 * Each channel alerts once: after its alert the driver masks it until
 * monitoring is restarted with sensor_trigger_set() and a handler. The other
 * channel keeps being monitored.
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_SENSOR_ADS7142_H_
#define ZEPHYR_INCLUDE_DRIVERS_SENSOR_ADS7142_H_

#include <zephyr/drivers/sensor.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Texas Instruments ADS7142 Nanopower Dual-Channel Sensor Monitor
 * @defgroup ads7142_interface ADS7142
 * @ingroup sensor_interface_ext_ti
 * @{
 */

/** ADS7142 custom sensor channels. Extends enum sensor_channel. */
enum sensor_channel_ads7142 {
	/** Voltage on AIN0 in volts. One sensor_value. */
	SENSOR_CHAN_ADS7142_VOLTAGE_CH0 = SENSOR_CHAN_PRIV_START,
	/**
	 * Voltage on AIN1 in volts. One sensor_value.
	 *
	 * Only available if the devicetree node has the dual-channel property,
	 * otherwise sensor_channel_get() returns -ENOTSUP.
	 */
	SENSOR_CHAN_ADS7142_VOLTAGE_CH1,
};

/** ADS7142 custom sensor attributes. Extends enum sensor_attribute. */
enum sensor_attribute_ads7142 {
	/**
	 * Source of the most recent alert on the given channel (read only,
	 * sensor_attr_get()). val1 = 1 high threshold, -1 low threshold,
	 * 0 none; val2 = 0.
	 *
	 * Set when the channel trips and kept until monitoring is restarted
	 * with sensor_trigger_set() and a handler. Stopping with a NULL
	 * handler keeps it, so it can still be read after monitoring was
	 * stopped.
	 *
	 * Since each channel alerts only once per start, this is also the
	 * set of masked channels.
	 */
	SENSOR_ATTR_ADS7142_ALERT_SOURCE = SENSOR_ATTR_PRIV_START,
};

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_SENSOR_ADS7142_H_ */
