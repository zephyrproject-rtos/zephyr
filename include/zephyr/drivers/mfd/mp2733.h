/*
 * Copyright 2026 Testo SE & Co. KGaA
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @ingroup mfd_interface_mp2733
 * @brief Header file for the MPS MP2733 MFD driver.
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_MFD_MP2733_H_
#define ZEPHYR_INCLUDE_DRIVERS_MFD_MP2733_H_

#include <zephyr/device.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup mfd_interface_mp2733 MFD MP2733 Interface
 * @ingroup mfd_interfaces
 * @brief MPS MP2733 battery charger interface.
 * @since 4.6
 * @version 0.1.0
 * @{
 */

/**
 * @brief USB connection type detected by the MP2733.
 *
 * Values derived from VIN_STAT (REG0C bits[7:5]).
 */
enum mp2733_usb_type {
	/** No input source detected */
	MP2733_USB_TYPE_NONE = 0,
	/** Input source detected but type is not yet identified */
	MP2733_USB_TYPE_UNKNOWN,
	/** Apple 1 A divider */
	MP2733_USB_TYPE_APPLE_1A,
	/** Apple 2.1 A divider (BC 1.2 DCP + 2.1 A identification) */
	MP2733_USB_TYPE_APPLE_2P1A,
	/** Apple 2.4 A divider */
	MP2733_USB_TYPE_APPLE_2P4A,
	/** Standard Downstream Port (SDP) */
	MP2733_USB_TYPE_SDP,
	/** Charge Downstream Port (CDP) */
	MP2733_USB_TYPE_CDP,
	/** Dedicated Charging Port (DCP, BC 1.2) */
	MP2733_USB_TYPE_DCP,
};

/**
 * @brief ADC conversion mode.
 */
enum mp2733_adc_mode {
	/** ADC disabled, no conversions */
	MP2733_ADC_DISABLE = 0,
	/** Single-shot conversion (start, read, stop) */
	MP2733_ADC_ONCE,
	/** Continuous conversion (runs until disabled) */
	MP2733_ADC_CONTINUOUS,
};

/**
 * @brief Safety timer state.
 */
enum mp2733_timer_state {
	/** Timer is within normal bounds */
	MP2733_TMR_STATE_NORMAL = 0,
	/** Timer has expired */
	MP2733_TMR_STATE_TIMER_EXPIRED,
};

/*---------------------------------------------------------------------------*
 * ADC reading                                                               *
 *---------------------------------------------------------------------------*/

/**
 * @brief Read the battery voltage ADC.
 *
 * @param dev MP2733 MFD device
 * @param[out] vbat_uv Battery voltage in microvolts
 *
 * @retval 0 on success
 * @retval <0 on I2C failure
 */
int mfd_mp2733_get_vbat_adc(const struct device *dev, uint32_t *vbat_uv);

/**
 * @brief Read the battery current ADC.
 *
 * @param dev MP2733 MFD device
 * @param[out] ibat_ua Battery current in microamps (positive = charging)
 *
 * @retval 0 on success
 * @retval <0 on I2C failure
 */
int mfd_mp2733_get_ibat_adc(const struct device *dev, int32_t *ibat_ua);

/**
 * @brief Read the input (VBUS) voltage ADC.
 *
 * @param dev MP2733 MFD device
 * @param[out] vbus_uv Input voltage in microvolts
 *
 * @retval 0 on success
 * @retval <0 on I2C failure
 */
int mfd_mp2733_get_vbus_adc(const struct device *dev, uint32_t *vbus_uv);

/**
 * @brief Read the input (VBUS) current ADC.
 *
 * @param dev MP2733 MFD device
 * @param[out] ibus_ua Input current in microamps
 *
 * @retval 0 on success
 * @retval <0 on I2C failure
 */
int mfd_mp2733_get_ibus_adc(const struct device *dev, int32_t *ibus_ua);

/*---------------------------------------------------------------------------*
 * USB type                                                                  *
 *---------------------------------------------------------------------------*/

/**
 * @brief Read the detected USB input type.
 *
 * @param dev MP2733 MFD device
 * @param[out] type USB type
 *
 * @retval 0 on success
 * @retval <0 on I2C failure
 */
int mfd_mp2733_get_usb_type(const struct device *dev, enum mp2733_usb_type *type);

/*---------------------------------------------------------------------------*
 * Safety timer                                                              *
 *---------------------------------------------------------------------------*/

/**
 * @brief Read the charger safety timer status.
 *
 * @param dev MP2733 MFD device
 * @param[out] state Timer state
 *
 * @retval 0 on success
 * @retval <0 on I2C failure
 */
int mfd_mp2733_get_safety_timer_status(const struct device *dev,
				       enum mp2733_timer_state *state);

/*---------------------------------------------------------------------------*
 * ADC mode                                                                  *
 *---------------------------------------------------------------------------*/

/**
 * @brief Get the current ADC conversion mode.
 *
 * @param dev MP2733 MFD device
 * @param[out] mode ADC mode
 *
 * @retval 0 on success
 * @retval <0 on I2C failure
 */
int mfd_mp2733_get_adc_mode(const struct device *dev, enum mp2733_adc_mode *mode);

/**
 * @brief Set the ADC conversion mode.
 *
 * @param dev MP2733 MFD device
 * @param mode ADC mode
 *
 * @retval 0 on success
 * @retval <0 on I2C failure
 */
int mfd_mp2733_set_adc_mode(const struct device *dev, enum mp2733_adc_mode mode);

/*---------------------------------------------------------------------------*
 * Interrupt notification                                                    *
 *---------------------------------------------------------------------------*/

/**
 * @brief Callback for MP2733 interrupt notification.
 *
 * @param mfd MP2733 MFD device
 * @param status_reg Raw REG0C status register value
 */
typedef void (*mfd_mp2733_int_notify_t)(const struct device *mfd, uint8_t status_reg);

/**
 * @brief Register an interrupt notification callback.
 *
 * The MFD fires this callback from its work handler when the MP2733's INT
 * pin signals a status change. The handler is called with the raw REG0C
 * status byte so the subscriber can extract the bits it cares about.
 *
 * @param dev MP2733 MFD device
 * @param notify Callback function, or NULL to unregister
 */
void mfd_mp2733_register_int_notify(const struct device *dev,
				    mfd_mp2733_int_notify_t notify);

/*---------------------------------------------------------------------------*
 * Watchdog                                                                  *
 *---------------------------------------------------------------------------*/

/**
 * @brief Reset the I2C watchdog timer.
 *
 * Writes REG08h bit 3 (WDT_RESET) to reload the watchdog timer.
 * Must be called periodically when the watchdog is enabled, otherwise
 * the charger stops charging when the timer expires.
 *
 * @param dev MP2733 MFD device
 *
 * @retval 0 on success
 * @retval <0 on I2C failure
 */
int mfd_mp2733_feed_watchdog(const struct device *dev);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_MFD_MP2733_H_ */
