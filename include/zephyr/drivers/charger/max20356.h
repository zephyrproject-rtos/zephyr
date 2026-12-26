/*
 * Copyright (c) 2026 Analog Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_CHARGER_MAX20356_H_
#define ZEPHYR_INCLUDE_DRIVERS_CHARGER_MAX20356_H_

/**
 * @file
 * @ingroup charger_interface_max20356
 * @brief ADI MAX20356 PMIC charger driver custom properties.
 */

#include <zephyr/drivers/charger.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup charger_interface_max20356 MAX20356 Charger interface
 * @ingroup charger_interface_ext
 * @brief Custom charger properties for the ADI MAX20356 PMIC.
 * @{
 */

/** MAX20356 charger custom properties. Extends enum charger_property. */
enum max20356_charger_prop {
	/**
	 * CC2 constant-charge (fast-charge) current in µA (ChgCur1/CC2IFChg).
	 * Shares the CC1 current encoding and range, 4000..500000 µA.
	 * Value is carried in charger_propval.custom_uint.
	 */
	MAX20356_CHARGER_PROP_CC2_CURRENT_UA = CHARGER_PROP_CUSTOM_BEGIN,
};

/**
 * @brief Rewrite the charger configuration that a CHGIN edge resets.
 *
 * On parts whose UsbOkselect OTP option is CHGIN Rise, a CHGIN rising edge
 * resets the charger registers to their OTP defaults. This writes the parent's
 * settings through mfd_max20356_reapply_config(), then the charge enable state
 * last set with charger_charge_enable() (or read at init), the charger's
 * devicetree register settings, and the last requested CC1 and CC2 currents
 * and battery regulation voltage.
 *
 * With adi,reset-on-chgin-rise and CONFIG_MFD_MAX20356_TRIGGER, the driver calls
 * this on each insertion. Otherwise the application calls it after detecting one.
 *
 * @param dev MAX20356 charger device.
 *
 * @retval 0 On success.
 * @retval -errno Negative errno propagated from the I2C bus.
 */
int charger_max20356_reapply_config(const struct device *dev);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_CHARGER_MAX20356_H_ */
