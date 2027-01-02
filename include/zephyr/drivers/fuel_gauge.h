/*
 * Copyright 2022 Google LLC
 * Copyright 2023 Microsoft Corporation
 * Copyright (c) 2025 Philipp Steiner
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * Copyright (c) 2026 Analog Devices Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @ingroup fuel_gauge_interface
 * @brief Main header file for fuel gauge driver API.
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_FUEL_GAUGE_H_
#define ZEPHYR_INCLUDE_DRIVERS_FUEL_GAUGE_H_

/**
 * @brief Interfaces for fuel gauges.
 * @defgroup fuel_gauge_interface Fuel Gauge
 * @since 3.3
 * @version 0.10.0
 * @ingroup io_interfaces
 * @{
 */

#ifdef __cplusplus
extern "C" {
#endif /* __cplusplus */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>

enum fuel_gauge_prop_type {
	/** Runtime Dynamic Battery Parameters */
	/**
	 * Provide a 1 minute average of the current on the battery.
	 * Does not check for flags or whether those values are bad readings.
	 * See driver instance header for details on implementation and
	 * how the average is calculated. Units in uA negative=discharging
	 */
	FUEL_GAUGE_AVG_CURRENT_UA = 0,
	/** @deprecated Use FUEL_GAUGE_AVG_CURRENT_UA instead. */
	FUEL_GAUGE_AVG_CURRENT __deprecated = FUEL_GAUGE_AVG_CURRENT_UA,

	/** Battery current (uA); negative=discharging */
	FUEL_GAUGE_CURRENT_UA,
	/** @deprecated Use FUEL_GAUGE_CURRENT_UA instead. */
	FUEL_GAUGE_CURRENT __deprecated = FUEL_GAUGE_CURRENT_UA,
	/** Whether the battery underlying the fuel-gauge is cut off from charge */
	FUEL_GAUGE_CHARGE_CUTOFF,
	/** Cycle count in charge/discharge cycles */
	FUEL_GAUGE_CYCLE_COUNT,
	/** Connect state of battery */
	FUEL_GAUGE_CONNECT_STATE,
	/** General Error/Runtime Flags */
	FUEL_GAUGE_FLAGS,
	/** Full charge capacity in uAh. */
	FUEL_GAUGE_FULL_CHARGE_CAPACITY_UAH,
	/** @deprecated Use FUEL_GAUGE_FULL_CHARGE_CAPACITY_UAH instead. */
	FUEL_GAUGE_FULL_CHARGE_CAPACITY __deprecated = FUEL_GAUGE_FULL_CHARGE_CAPACITY_UAH,
	/** Is the battery physically present */
	FUEL_GAUGE_PRESENT_STATE,
	/** Remaining charge capacity in uAh. */
	FUEL_GAUGE_REMAINING_CAPACITY_UAH,
	/** @deprecated Use FUEL_GAUGE_REMAINING_CAPACITY_UAH instead. */
	FUEL_GAUGE_REMAINING_CAPACITY __deprecated = FUEL_GAUGE_REMAINING_CAPACITY_UAH,
	/** Remaining battery life time in minutes */
	FUEL_GAUGE_RUNTIME_TO_EMPTY_MINS,
	/** @deprecated Use FUEL_GAUGE_RUNTIME_TO_EMPTY_MINS instead. */
	FUEL_GAUGE_RUNTIME_TO_EMPTY __deprecated = FUEL_GAUGE_RUNTIME_TO_EMPTY_MINS,
	/** Remaining time in minutes until battery reaches full charge */
	FUEL_GAUGE_RUNTIME_TO_FULL_MINS,
	/** @deprecated Use FUEL_GAUGE_RUNTIME_TO_FULL_MINS instead. */
	FUEL_GAUGE_RUNTIME_TO_FULL __deprecated = FUEL_GAUGE_RUNTIME_TO_FULL_MINS,
	/** Retrieve word from SBS1.1 ManufacturerAccess */
	FUEL_GAUGE_SBS_MFR_ACCESS,
	/** Absolute state of charge (percent, 0-100) - expressed as % of design capacity */
	FUEL_GAUGE_ABSOLUTE_STATE_OF_CHARGE_PCT,
	/** @deprecated Use FUEL_GAUGE_ABSOLUTE_STATE_OF_CHARGE_PCT instead. */
	FUEL_GAUGE_ABSOLUTE_STATE_OF_CHARGE __deprecated = FUEL_GAUGE_ABSOLUTE_STATE_OF_CHARGE_PCT,
	/** Relative state of charge (percent, 0-100) - expressed as % of full charge capacity */
	FUEL_GAUGE_RELATIVE_STATE_OF_CHARGE_PCT,
	/** @deprecated Use FUEL_GAUGE_RELATIVE_STATE_OF_CHARGE_PCT instead. */
	FUEL_GAUGE_RELATIVE_STATE_OF_CHARGE __deprecated = FUEL_GAUGE_RELATIVE_STATE_OF_CHARGE_PCT,
	/** Temperature in 0.1 K */
	FUEL_GAUGE_TEMPERATURE_DK,
	/** @deprecated Use FUEL_GAUGE_TEMPERATURE_DK instead. */
	FUEL_GAUGE_TEMPERATURE __deprecated = FUEL_GAUGE_TEMPERATURE_DK,
	/** Battery voltage (uV) */
	FUEL_GAUGE_VOLTAGE_UV,
	/** @deprecated Use FUEL_GAUGE_VOLTAGE_UV instead. */
	FUEL_GAUGE_VOLTAGE __deprecated = FUEL_GAUGE_VOLTAGE_UV,
	/** Battery Mode (flags) */
	FUEL_GAUGE_SBS_MODE,
	/** Battery desired Max Charging Current (uA) */
	FUEL_GAUGE_CHARGE_CURRENT_UA,
	/** @deprecated Use FUEL_GAUGE_CHARGE_CURRENT_UA instead. */
	FUEL_GAUGE_CHARGE_CURRENT __deprecated = FUEL_GAUGE_CHARGE_CURRENT_UA,
	/** Battery desired Max Charging Voltage (uV) */
	FUEL_GAUGE_CHARGE_VOLTAGE_UV,
	/** @deprecated Use FUEL_GAUGE_CHARGE_VOLTAGE_UV instead. */
	FUEL_GAUGE_CHARGE_VOLTAGE __deprecated = FUEL_GAUGE_CHARGE_VOLTAGE_UV,
	/** Alarm, Status and Error codes (flags) */
	FUEL_GAUGE_STATUS,
	/** Design charge capacity in mAh. */
	FUEL_GAUGE_DESIGN_CAPACITY_MAH,
	/** @deprecated Use FUEL_GAUGE_DESIGN_CAPACITY_MAH instead. */
	FUEL_GAUGE_DESIGN_CAPACITY __deprecated = FUEL_GAUGE_DESIGN_CAPACITY_MAH,
	/** Design Voltage (mV) */
	FUEL_GAUGE_DESIGN_VOLTAGE_MV,
	/** @deprecated Use FUEL_GAUGE_DESIGN_VOLTAGE_MV instead. */
	FUEL_GAUGE_DESIGN_VOLTAGE __deprecated = FUEL_GAUGE_DESIGN_VOLTAGE_MV,
	/** AtRate (mA or 10 mW) */
	FUEL_GAUGE_SBS_ATRATE,
	/** AtRateTimeToFull (minutes) */
	FUEL_GAUGE_SBS_ATRATE_TIME_TO_FULL_MINS,
	/** @deprecated Use FUEL_GAUGE_SBS_ATRATE_TIME_TO_FULL_MINS instead. */
	FUEL_GAUGE_SBS_ATRATE_TIME_TO_FULL __deprecated = FUEL_GAUGE_SBS_ATRATE_TIME_TO_FULL_MINS,
	/** AtRateTimeToEmpty (minutes) */
	FUEL_GAUGE_SBS_ATRATE_TIME_TO_EMPTY_MINS,
	/** @deprecated Use FUEL_GAUGE_SBS_ATRATE_TIME_TO_EMPTY_MINS instead. */
	FUEL_GAUGE_SBS_ATRATE_TIME_TO_EMPTY __deprecated = FUEL_GAUGE_SBS_ATRATE_TIME_TO_EMPTY_MINS,
	/** AtRateOK (boolean) */
	FUEL_GAUGE_SBS_ATRATE_OK,
	/** Remaining Capacity Alarm (mAh or 10mWh) */
	FUEL_GAUGE_SBS_REMAINING_CAPACITY_ALARM,
	/** Remaining Time Alarm (minutes) */
	FUEL_GAUGE_SBS_REMAINING_TIME_ALARM_MINS,
	/** @deprecated Use FUEL_GAUGE_SBS_REMAINING_TIME_ALARM_MINS instead. */
	FUEL_GAUGE_SBS_REMAINING_TIME_ALARM __deprecated = FUEL_GAUGE_SBS_REMAINING_TIME_ALARM_MINS,
	/** Manufacturer of pack (1 byte length + 20 bytes data) */
	FUEL_GAUGE_MANUFACTURER_NAME,
	/** Name of pack (1 byte length + 20 bytes data) */
	FUEL_GAUGE_DEVICE_NAME,
	/** Chemistry (1 byte length + 4 bytes data) */
	FUEL_GAUGE_DEVICE_CHEMISTRY,
	/** Battery current direction (flags)*/
	FUEL_GAUGE_CURRENT_DIRECTION,
	/** Remaining state of charge alarm (percent, 0-100) */
	FUEL_GAUGE_STATE_OF_CHARGE_ALARM_PCT,
	/** @deprecated Use FUEL_GAUGE_STATE_OF_CHARGE_ALARM_PCT instead. */
	FUEL_GAUGE_STATE_OF_CHARGE_ALARM __deprecated = FUEL_GAUGE_STATE_OF_CHARGE_ALARM_PCT,
	/** Low Cell Voltage Alarm (uV) */
	FUEL_GAUGE_LOW_VOLTAGE_ALARM_UV,
	/** @deprecated Use FUEL_GAUGE_LOW_VOLTAGE_ALARM_UV instead. */
	FUEL_GAUGE_LOW_VOLTAGE_ALARM __deprecated = FUEL_GAUGE_LOW_VOLTAGE_ALARM_UV,
	/** High Cell Voltage Alarm (uV) */
	FUEL_GAUGE_HIGH_VOLTAGE_ALARM_UV,
	/** @deprecated Use FUEL_GAUGE_HIGH_VOLTAGE_ALARM_UV instead. */
	FUEL_GAUGE_HIGH_VOLTAGE_ALARM __deprecated = FUEL_GAUGE_HIGH_VOLTAGE_ALARM_UV,
	/** Low Cell Current Alarm (uA) */
	FUEL_GAUGE_LOW_CURRENT_ALARM_UA,
	/** @deprecated Use FUEL_GAUGE_LOW_CURRENT_ALARM_UA instead. */
	FUEL_GAUGE_LOW_CURRENT_ALARM __deprecated = FUEL_GAUGE_LOW_CURRENT_ALARM_UA,
	/** High Cell Current Alarm (uA) */
	FUEL_GAUGE_HIGH_CURRENT_ALARM_UA,
	/** @deprecated Use FUEL_GAUGE_HIGH_CURRENT_ALARM_UA instead. */
	FUEL_GAUGE_HIGH_CURRENT_ALARM __deprecated = FUEL_GAUGE_HIGH_CURRENT_ALARM_UA,
	/** Low Cell Temperature Alarm (dK) */
	FUEL_GAUGE_LOW_TEMPERATURE_ALARM_DK,
	/** @deprecated Use FUEL_GAUGE_LOW_TEMPERATURE_ALARM_DK instead. */
	FUEL_GAUGE_LOW_TEMPERATURE_ALARM __deprecated = FUEL_GAUGE_LOW_TEMPERATURE_ALARM_DK,
	/** High Cell Temperature Alarm (dK) */
	FUEL_GAUGE_HIGH_TEMPERATURE_ALARM_DK,
	/** @deprecated Use FUEL_GAUGE_HIGH_TEMPERATURE_ALARM_DK instead. */
	FUEL_GAUGE_HIGH_TEMPERATURE_ALARM __deprecated = FUEL_GAUGE_HIGH_TEMPERATURE_ALARM_DK,
	/** Low GPIO Voltage Alarm (uV) */
	FUEL_GAUGE_LOW_GPIO_ALARM_UV,
	/** @deprecated Use FUEL_GAUGE_LOW_GPIO_ALARM_UV instead. */
	FUEL_GAUGE_LOW_GPIO_ALARM __deprecated = FUEL_GAUGE_LOW_GPIO_ALARM_UV,
	/** High GPIO Voltage Alarm (uV) */
	FUEL_GAUGE_HIGH_GPIO_ALARM_UV,
	/** @deprecated Use FUEL_GAUGE_HIGH_GPIO_ALARM_UV instead. */
	FUEL_GAUGE_HIGH_GPIO_ALARM __deprecated = FUEL_GAUGE_HIGH_GPIO_ALARM_UV,
	/** GPIO Voltage (uV) */
	FUEL_GAUGE_GPIO_VOLTAGE_UV,
	/** @deprecated Use FUEL_GAUGE_GPIO_VOLTAGE_UV instead. */
	FUEL_GAUGE_GPIO_VOLTAGE __deprecated = FUEL_GAUGE_GPIO_VOLTAGE_UV,
	/** ADC Mode (flags) */
	FUEL_GAUGE_ADC_MODE,
	/** Coulomb Counter Config (flags)*/
	FUEL_GAUGE_CC_CONFIG,
	/** State of Health (SoH) (percent, 0-100)*/
	FUEL_GAUGE_STATE_OF_HEALTH,
	/** Thermistor Voltage Sense reading (uV)  */
	FUEL_GAUGE_THERM_VOLTAGE_UV,
	/** Charge drawn from the battery, counted by a coulomb counter (uAh) */
	FUEL_GAUGE_CONSUMED_CAPACITY_UAH,

	/** Full energy capacity in units of 10 uWh. */
	FUEL_GAUGE_FULL_ENERGY_10_UWH,
	/** Remaining energy capacity in units of 10 uWh. */
	FUEL_GAUGE_REMAINING_ENERGY_10_UWH,
	/** Design energy capacity in units of 10 uWh. */
	FUEL_GAUGE_DESIGN_ENERGY_10_UWH,

	/** Reserved to demark end of common fuel gauge properties */
	FUEL_GAUGE_COMMON_COUNT,
	/**
	 * Reserved to demark downstream custom properties - use this value as the actual value may
	 * change over future versions of this API
	 */
	FUEL_GAUGE_CUSTOM_BEGIN,

	/** Reserved to demark end of valid enum properties */
	FUEL_GAUGE_PROP_MAX = UINT16_MAX,
};

typedef uint16_t fuel_gauge_prop_t;

/**
 * @brief Type for custom signed integer property values.
 *
 * Used only by downstream custom properties (>= FUEL_GAUGE_CUSTOM_BEGIN).
 */
typedef int32_t fuel_gauge_custom_value_int_t;

/**
 * @brief Type for custom unsigned integer property values.
 *
 * Used only by downstream custom properties (>= FUEL_GAUGE_CUSTOM_BEGIN).
 */
typedef uint32_t fuel_gauge_custom_value_uint_t;

/**
 * @brief Type for custom boolean property values.
 *
 * Used only by downstream custom properties (>= FUEL_GAUGE_CUSTOM_BEGIN),
 * typically for feature/status flags.
 */
typedef bool fuel_gauge_custom_value_bool_t;

/** Property field to value/type union */
union fuel_gauge_prop_val {
	/* Fields have the format: */
	/* FUEL_GAUGE_PROPERTY_FIELD */
	/* type property_field; */

	/* Dynamic Battery Info */
	/**
	 * FUEL_GAUGE_AVG_CURRENT
	 * @deprecated Use @ref fuel_gauge_prop_val.avg_current_ua instead
	 */
	__deprecated int avg_current;
	/** FUEL_GAUGE_AVG_CURRENT_UA */
	int32_t avg_current_ua;
	/** FUEL_GAUGE_CHARGE_CUTOFF */
	bool cutoff;
	/**
	 * FUEL_GAUGE_CURRENT
	 * @deprecated Use @ref fuel_gauge_prop_val.current_ua instead
	 */
	__deprecated int current;
	/** FUEL_GAUGE_CURRENT_UA */
	int32_t current_ua;
	/** FUEL_GAUGE_CYCLE_COUNT */
	uint32_t cycle_count;
	/** FUEL_GAUGE_CONNECT_STATE */
	uint32_t connect_state;
	/** FUEL_GAUGE_FLAGS */
	uint32_t flags;
	/**
	 * FUEL_GAUGE_FULL_CHARGE_CAPACITY
	 * @deprecated Use @ref fuel_gauge_prop_val.full_charge_capacity_uah instead.
	 */
	__deprecated uint32_t full_charge_capacity;
	/** FUEL_GAUGE_FULL_CHARGE_CAPACITY_UAH */
	uint32_t full_charge_capacity_uah;
	/** FUEL_GAUGE_PRESENT_STATE */
	bool present_state;
	/**
	 * FUEL_GAUGE_REMAINING_CAPACITY
	 * @deprecated Use @ref fuel_gauge_prop_val.remaining_capacity_uah instead.
	 */
	__deprecated uint32_t remaining_capacity;
	/** FUEL_GAUGE_REMAINING_CAPACITY_UAH */
	uint32_t remaining_capacity_uah;
	/**
	 * FUEL_GAUGE_RUNTIME_TO_EMPTY
	 * @deprecated Use @ref fuel_gauge_prop_val.runtime_to_empty_mins instead
	 */
	__deprecated uint32_t runtime_to_empty;
	/** FUEL_GAUGE_RUNTIME_TO_EMPTY_MINS */
	uint32_t runtime_to_empty_mins;
	/**
	 * FUEL_GAUGE_RUNTIME_TO_FULL
	 * @deprecated Use @ref fuel_gauge_prop_val.runtime_to_full_mins instead
	 */
	__deprecated uint32_t runtime_to_full;
	/** FUEL_GAUGE_RUNTIME_TO_FULL_MINS */
	uint32_t runtime_to_full_mins;
	/** FUEL_GAUGE_SBS_MFR_ACCESS */
	uint16_t sbs_mfr_access_word;
	/**
	 * FUEL_GAUGE_ABSOLUTE_STATE_OF_CHARGE
	 * @deprecated Use @ref fuel_gauge_prop_val.absolute_state_of_charge_pct instead
	 */
	__deprecated uint8_t absolute_state_of_charge;
	/** FUEL_GAUGE_ABSOLUTE_STATE_OF_CHARGE_PCT */
	uint8_t absolute_state_of_charge_pct;
	/**
	 * FUEL_GAUGE_RELATIVE_STATE_OF_CHARGE
	 * @deprecated Use @ref fuel_gauge_prop_val.relative_state_of_charge_pct instead
	 */
	__deprecated uint8_t relative_state_of_charge;
	/** FUEL_GAUGE_RELATIVE_STATE_OF_CHARGE_PCT */
	uint8_t relative_state_of_charge_pct;
	/**
	 * FUEL_GAUGE_TEMPERATURE
	 * @deprecated Use @ref fuel_gauge_prop_val.temperature_dk instead
	 */
	__deprecated uint16_t temperature;
	/** FUEL_GAUGE_TEMPERATURE_DK */
	uint16_t temperature_dk;
	/**
	 * FUEL_GAUGE_VOLTAGE
	 * @deprecated Use @ref fuel_gauge_prop_val.voltage_uv instead
	 */
	__deprecated int voltage;
	/** FUEL_GAUGE_VOLTAGE_UV */
	int32_t voltage_uv;
	/** FUEL_GAUGE_SBS_MODE */
	uint16_t sbs_mode;
	/**
	 * FUEL_GAUGE_CHARGE_CURRENT
	 * @deprecated Use @ref fuel_gauge_prop_val.chg_current_ua instead
	 */
	__deprecated uint32_t chg_current;
	/** FUEL_GAUGE_CHARGE_CURRENT_UA */
	uint32_t chg_current_ua;
	/**
	 * FUEL_GAUGE_CHARGE_VOLTAGE
	 * @deprecated Use @ref fuel_gauge_prop_val.chg_voltage_uv instead
	 */
	__deprecated uint32_t chg_voltage;
	/** FUEL_GAUGE_CHARGE_VOLTAGE_UV */
	uint32_t chg_voltage_uv;
	/** FUEL_GAUGE_STATUS */
	uint16_t fg_status;
	/**
	 * FUEL_GAUGE_DESIGN_CAPACITY
	 * @deprecated Use @ref fuel_gauge_prop_val.design_cap_mah instead.
	 */
	__deprecated uint16_t design_cap;
	/** FUEL_GAUGE_DESIGN_CAPACITY_MAH */
	uint16_t design_cap_mah;
	/**
	 * FUEL_GAUGE_DESIGN_VOLTAGE
	 * @deprecated Use @ref fuel_gauge_prop_val.design_volt_mv instead
	 */
	__deprecated uint16_t design_volt;
	/** FUEL_GAUGE_DESIGN_VOLTAGE_MV */
	uint16_t design_volt_mv;
	/** FUEL_GAUGE_SBS_ATRATE */
	int16_t sbs_at_rate;
	/**
	 * FUEL_GAUGE_SBS_ATRATE_TIME_TO_FULL
	 * @deprecated Use @ref fuel_gauge_prop_val.sbs_at_rate_time_to_full_mins instead
	 */
	__deprecated uint16_t sbs_at_rate_time_to_full;
	/** FUEL_GAUGE_SBS_ATRATE_TIME_TO_FULL_MINS */
	uint16_t sbs_at_rate_time_to_full_mins;
	/**
	 * FUEL_GAUGE_SBS_ATRATE_TIME_TO_EMPTY
	 * @deprecated Use @ref fuel_gauge_prop_val.sbs_at_rate_time_to_empty_mins instead
	 */
	__deprecated uint16_t sbs_at_rate_time_to_empty;
	/** FUEL_GAUGE_SBS_ATRATE_TIME_TO_EMPTY_MINS */
	uint16_t sbs_at_rate_time_to_empty_mins;
	/** FUEL_GAUGE_SBS_ATRATE_OK */
	bool sbs_at_rate_ok;
	/** FUEL_GAUGE_SBS_REMAINING_CAPACITY_ALARM */
	uint16_t sbs_remaining_capacity_alarm;
	/**
	 * FUEL_GAUGE_SBS_REMAINING_TIME_ALARM
	 * @deprecated Use @ref fuel_gauge_prop_val.sbs_remaining_time_alarm_mins instead
	 */
	__deprecated uint16_t sbs_remaining_time_alarm;
	/** FUEL_GAUGE_SBS_REMAINING_TIME_ALARM_MINS */
	uint16_t sbs_remaining_time_alarm_mins;
	/** FUEL_GAUGE_CURRENT_DIRECTION */
	uint16_t current_direction;
	/**
	 * FUEL_GAUGE_STATE_OF_CHARGE_ALARM
	 * @deprecated Use @ref fuel_gauge_prop_val.state_of_charge_alarm_pct instead
	 */
	__deprecated uint8_t state_of_charge_alarm;
	/** FUEL_GAUGE_STATE_OF_CHARGE_ALARM_PCT */
	uint8_t state_of_charge_alarm_pct;
	/**
	 * FUEL_GAUGE_LOW_VOLTAGE_ALARM
	 * @deprecated Use @ref fuel_gauge_prop_val.low_voltage_alarm_uv instead
	 */
	__deprecated uint32_t low_voltage_alarm;
	/** FUEL_GAUGE_LOW_VOLTAGE_ALARM_UV */
	uint32_t low_voltage_alarm_uv;
	/**
	 * FUEL_GAUGE_HIGH_VOLTAGE_ALARM
	 * @deprecated Use @ref fuel_gauge_prop_val.high_voltage_alarm_uv instead
	 */
	__deprecated uint32_t high_voltage_alarm;
	/** FUEL_GAUGE_HIGH_VOLTAGE_ALARM_UV */
	uint32_t high_voltage_alarm_uv;
	/**
	 * FUEL_GAUGE_LOW_CURRENT_ALARM
	 * @deprecated Use @ref fuel_gauge_prop_val.low_current_alarm_ua instead
	 */
	__deprecated int32_t low_current_alarm;
	/** FUEL_GAUGE_LOW_CURRENT_ALARM_UA */
	int32_t low_current_alarm_ua;
	/**
	 * FUEL_GAUGE_HIGH_CURRENT_ALARM
	 * @deprecated Use @ref fuel_gauge_prop_val.high_current_alarm_ua instead
	 */
	__deprecated int32_t high_current_alarm;
	/** FUEL_GAUGE_HIGH_CURRENT_ALARM_UA */
	int32_t high_current_alarm_ua;
	/**
	 * FUEL_GAUGE_LOW_TEMPERATURE_ALARM
	 * @deprecated Use @ref fuel_gauge_prop_val.low_temperature_alarm_dk instead
	 */
	__deprecated uint16_t low_temperature_alarm;
	/** FUEL_GAUGE_LOW_TEMPERATURE_ALARM_DK */
	uint16_t low_temperature_alarm_dk;
	/**
	 * FUEL_GAUGE_HIGH_TEMPERATURE_ALARM
	 * @deprecated Use @ref fuel_gauge_prop_val.high_temperature_alarm_dk instead
	 */
	__deprecated uint16_t high_temperature_alarm;
	/** FUEL_GAUGE_HIGH_TEMPERATURE_ALARM_DK */
	uint16_t high_temperature_alarm_dk;
	/**
	 * FUEL_GAUGE_GPIO_VOLTAGE
	 * @deprecated Use @ref fuel_gauge_prop_val.gpio_voltage_uv instead
	 */
	__deprecated int32_t gpio_voltage;
	/** FUEL_GAUGE_GPIO_VOLTAGE_UV*/
	int32_t gpio_voltage_uv;
	/**
	 * FUEL_GAUGE_LOW_GPIO_ALARM
	 * @deprecated Use @ref fuel_gauge_prop_val.low_gpio_alarm_uv instead
	 */
	__deprecated int32_t low_gpio_alarm;
	/** FUEL_GAUGE_LOW_GPIO_ALARM_UV */
	int32_t low_gpio_alarm_uv;
	/**
	 * FUEL_GAUGE_HIGH_GPIO_ALARM
	 * @deprecated Use @ref fuel_gauge_prop_val.high_gpio_alarm_uv instead
	 */
	__deprecated int32_t high_gpio_alarm;
	/** FUEL_GAUGE_HIGH_GPIO_ALARM_UV */
	int32_t high_gpio_alarm_uv;
	/** FUEL_GAUGE_ADC_MODE */
	uint8_t adc_mode;
	/** FUEL_GAUGE_CC_CONFIG */
	uint8_t cc_config;
	/** FUEL_GAUGE_STATE_OF_HEALTH */
	uint8_t state_of_health;
	/** FUEL_GAUGE_THERM_VOLTAGE_UV */
	uint32_t therm_voltage_uv;
	/** FUEL_GAUGE_CONSUMED_CAPACITY_UAH */
	uint32_t consumed_capacity_uah;
	/** FUEL_GAUGE_FULL_ENERGY_10_UWH */
	uint32_t full_energy_10_uwh;
	/** FUEL_GAUGE_REMAINING_ENERGY_10_UWH */
	uint32_t remaining_energy_10_uwh;
	/** FUEL_GAUGE_DESIGN_ENERGY_10_UWH */
	uint32_t design_energy_10_uwh;
	/** Generic integer value for downstream custom properties */
	fuel_gauge_custom_value_int_t custom_int;
	/** Generic unsigned value for downstream custom properties */
	fuel_gauge_custom_value_uint_t custom_uint;
	/** Generic boolean value for downstream custom properties */
	fuel_gauge_custom_value_bool_t custom_bool;
};

/**
 * Data structures for reading SBS buffer properties
 */
#define SBS_GAUGE_MANUFACTURER_NAME_MAX_SIZE 20
#define SBS_GAUGE_DEVICE_NAME_MAX_SIZE       20
#define SBS_GAUGE_DEVICE_CHEMISTRY_MAX_SIZE  4

struct sbs_gauge_manufacturer_name {
	uint8_t manufacturer_name_length;
	char manufacturer_name[SBS_GAUGE_MANUFACTURER_NAME_MAX_SIZE];
} __packed;

struct sbs_gauge_device_name {
	uint8_t device_name_length;
	char device_name[SBS_GAUGE_DEVICE_NAME_MAX_SIZE];
} __packed;

struct sbs_gauge_device_chemistry {
	uint8_t device_chemistry_length;
	char device_chemistry[SBS_GAUGE_DEVICE_CHEMISTRY_MAX_SIZE];
} __packed;

/**
 * @def_driverbackendgroup{Fuel Gauge,fuel_gauge_interface}
 * @ingroup fuel_gauge_interface
 * @{
 */

/**
 * @brief Callback API for getting a fuel_gauge property.
 *
 * See fuel_gauge_get_property() for argument description
 */
typedef int (*fuel_gauge_get_property_t)(const struct device *dev, fuel_gauge_prop_t prop,
					 union fuel_gauge_prop_val *val);

/**
 * @brief Callback API for setting a fuel_gauge property.
 *
 * See fuel_gauge_set_property() for argument description
 */
typedef int (*fuel_gauge_set_property_t)(const struct device *dev, fuel_gauge_prop_t prop,
					 union fuel_gauge_prop_val val);

/**
 * @brief Callback API for getting a fuel_gauge buffer property.
 *
 * See fuel_gauge_get_buffer_property() for argument description
 */
typedef int (*fuel_gauge_get_buffer_property_t)(const struct device *dev,
						fuel_gauge_prop_t prop_type, void *dst,
						size_t dst_len);

/**
 * @brief Callback API for setting a fuel_gauge buffer property.
 *
 * See fuel_gauge_set_buffer_prop() for argument description
 */
typedef int (*fuel_gauge_set_buffer_property_t)(const struct device *dev,
						fuel_gauge_prop_t prop_type, const void *src,
						size_t src_len);

/**
 * @brief Callback API for doing a battery cutoff.
 *
 * See fuel_gauge_battery_cutoff() for argument description
 */
typedef int (*fuel_gauge_battery_cutoff_t)(const struct device *dev);

/* Caching is entirely on the onus of the client */

/**
 * @driver_ops{Fuel Gauge}
 */
__subsystem struct fuel_gauge_driver_api {
	/*
	 * Note: Historically this API allowed drivers to implement a custom multi-get/set property
	 * function, this was added so drivers could potentially optimize batch read with their
	 * specific chip. However, it was removed because of no existing concrete case upstream.
	 * If this need is demonstrated, we can add this back in as an API field.
	 */
	/** @driver_ops_optional @copybrief fuel_gauge_get_prop */
	fuel_gauge_get_property_t get_property;
	/** @driver_ops_optional @copybrief fuel_gauge_set_prop */
	fuel_gauge_set_property_t set_property;
	/** @driver_ops_optional @copybrief fuel_gauge_get_buffer_prop */
	fuel_gauge_get_buffer_property_t get_buffer_property;
	/** @driver_ops_optional @copybrief fuel_gauge_set_buffer_prop */
	fuel_gauge_set_buffer_property_t set_buffer_property;
	/** @driver_ops_optional @copybrief fuel_gauge_battery_cutoff */
	fuel_gauge_battery_cutoff_t battery_cutoff;
};

/** @} */

/**
 * @brief Fetch a battery fuel-gauge property
 *
 * @param dev Pointer to the battery fuel-gauge device
 * @param prop Type of property to be fetched from device
 * @param val pointer to a union fuel_gauge_prop_val where the property is read into from the
 * fuel gauge device.
 * @return 0 if successful, negative errno code if failure.
 */
__syscall int fuel_gauge_get_prop(const struct device *dev, fuel_gauge_prop_t prop,
				  union fuel_gauge_prop_val *val);

static inline int z_impl_fuel_gauge_get_prop(const struct device *dev, fuel_gauge_prop_t prop,
					     union fuel_gauge_prop_val *val)
{
	const struct fuel_gauge_driver_api *api = DEVICE_API_GET(fuel_gauge, dev);

	if (api->get_property == NULL) {
		return -ENOSYS;
	}

	return api->get_property(dev, prop, val);
}

/**
 * @brief Fetch multiple battery fuel-gauge properties. The default implementation is the same as
 * calling fuel_gauge_get_prop() multiple times. A driver may implement the `get_properties` field
 * of the fuel gauge driver APIs struct to override this implementation.
 *
 * @param dev Pointer to the battery fuel-gauge device
 * @param props Array of the type of property to be fetched from device, each index corresponds
 * to the same index of the vals input array.
 * @param vals Pointer to array of union fuel_gauge_prop_val where the property is read into from
 * the fuel gauge device. The vals array is not permuted.
 * @param len number of properties in props & vals array
 *
 * @return 0 if successful, negative errno code of first failing property
 */

__syscall int fuel_gauge_get_props(const struct device *dev, const fuel_gauge_prop_t *props,
				   union fuel_gauge_prop_val *vals, size_t len);
static inline int z_impl_fuel_gauge_get_props(const struct device *dev,
					      const fuel_gauge_prop_t *props,
					      union fuel_gauge_prop_val *vals, size_t len)
{
	int ret;

	for (size_t i = 0; i < len; i++) {
		ret = DEVICE_API_GET(fuel_gauge, dev)->get_property(dev, props[i], vals + i);

		if (ret) {
			return ret;
		}
	}

	return 0;
}

/**
 * @brief Set a battery fuel-gauge property
 *
 * @param dev Pointer to the battery fuel-gauge device
 * @param prop Type of property that's being set
 * @param val Value to set associated prop property.
 *
 * @return 0 if successful, negative errno code of first failing property
 */
__syscall int fuel_gauge_set_prop(const struct device *dev, fuel_gauge_prop_t prop,
				  union fuel_gauge_prop_val val);

static inline int z_impl_fuel_gauge_set_prop(const struct device *dev, fuel_gauge_prop_t prop,
					     union fuel_gauge_prop_val val)
{
	const struct fuel_gauge_driver_api *api = DEVICE_API_GET(fuel_gauge, dev);

	if (api->set_property == NULL) {
		return -ENOSYS;
	}

	return api->set_property(dev, prop, val);
}
/**
 * @brief Set a battery fuel-gauge property
 *
 * @param dev Pointer to the battery fuel-gauge device
 * @param props Array of the type of property to be set, each index corresponds
 * to the same index of the vals input array.
 * @param vals Pointer to array of union fuel_gauge_prop_val where the property is written
 * the fuel gauge device. The vals array is not permuted.
 * @param len number of properties in props array
 *
 * @return 0 if successful, negative errno code of first failing property.
 */
__syscall int fuel_gauge_set_props(const struct device *dev, const fuel_gauge_prop_t *props,
				   const union fuel_gauge_prop_val *vals, size_t len);

static inline int z_impl_fuel_gauge_set_props(const struct device *dev,
					      const fuel_gauge_prop_t *props,
					      const union fuel_gauge_prop_val *vals, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		int ret = fuel_gauge_set_prop(dev, props[i], vals[i]);

		if (ret) {
			return ret;
		}
	}

	return 0;
}

/**
 * @brief Fetch a battery fuel-gauge buffer property
 *
 * @param dev Pointer to the battery fuel-gauge device
 * @param prop_type Type of property to be fetched from device
 * @param dst byte array or struct that will hold the buffer data that is read from the fuel gauge
 * @param dst_len the length of the destination array in bytes
 *
 * @return return=0 if successful, return < 0 if getting property failed, return 0 on success
 */

__syscall int fuel_gauge_get_buffer_prop(const struct device *dev, fuel_gauge_prop_t prop_type,
					 void *dst, size_t dst_len);

static inline int z_impl_fuel_gauge_get_buffer_prop(const struct device *dev,
						    fuel_gauge_prop_t prop_type, void *dst,
						    size_t dst_len)
{
	const struct fuel_gauge_driver_api *api = DEVICE_API_GET(fuel_gauge, dev);

	if (api->get_buffer_property == NULL) {
		return -ENOSYS;
	}

	return api->get_buffer_property(dev, prop_type, dst, dst_len);
}

/**
 * @brief Set a battery fuel-gauge buffer property
 *
 * Writes a variable length buffer property, such as a configuration image or a manufacturer
 * defined data block, to the fuel gauge device.
 *
 * The source is an opaque, pointer-free byte buffer. When called from user mode, only the
 * @p src_len bytes starting at @p src are validated before they are handed to the driver, so
 * the buffer must not contain pointers that the driver dereferences.
 *
 * @param dev Pointer to the battery fuel-gauge device
 * @param prop_type Type of property that is written to the fuel gauge device
 * @param src Byte buffer holding the data that is written to the fuel gauge
 * @param src_len Length of the source buffer in bytes
 *
 * @return 0 if successful, negative errno code if failure.
 */
__syscall int fuel_gauge_set_buffer_prop(const struct device *dev, fuel_gauge_prop_t prop_type,
					 const void *src, size_t src_len);

static inline int z_impl_fuel_gauge_set_buffer_prop(const struct device *dev,
						    fuel_gauge_prop_t prop_type, const void *src,
						    size_t src_len)
{
	const struct fuel_gauge_driver_api *api = DEVICE_API_GET(fuel_gauge, dev);

	if (api->set_buffer_property == NULL) {
		return -ENOSYS;
	}

	return api->set_buffer_property(dev, prop_type, src, src_len);
}

/**
 * @brief Have fuel gauge cutoff its associated battery.
 *
 * @param dev Pointer to the battery fuel-gauge device
 *
 * @return return=0 if successful and battery cutoff is now in process, return < 0 if failed to do
 * battery cutoff.
 */
__syscall int fuel_gauge_battery_cutoff(const struct device *dev);

static inline int z_impl_fuel_gauge_battery_cutoff(const struct device *dev)
{
	const struct fuel_gauge_driver_api *api = DEVICE_API_GET(fuel_gauge, dev);

	if (api->battery_cutoff == NULL) {
		return -ENOSYS;
	}

	return api->battery_cutoff(dev);
}

/**
 * @}
 */

#ifdef __cplusplus
}
#endif /* __cplusplus */

#include <zephyr/syscalls/fuel_gauge.h>

#endif /* ZEPHYR_INCLUDE_DRIVERS_FUEL_GAUGE_H_ */
