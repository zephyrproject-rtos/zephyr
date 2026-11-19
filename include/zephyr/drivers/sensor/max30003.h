/*
 * Copyright (c) 2026 Nainaiu Rakhaine
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Extended public API for the MAX30003 ECG analog front end.
 *
 * Configuration comes from the devicetree; SENSOR_ATTR_SAMPLING_FREQUENCY and
 * SENSOR_ATTR_GAIN can be changed at runtime with sensor_attr_set().
 *
 * Newest sample: sensor_sample_fetch() then sensor_channel_get() with
 * SENSOR_CHAN_VOLTAGE (input-referred volts) or the custom channels below.
 * Continuous recording: sensor_stream() with SENSOR_TRIG_FIFO_WATERMARK
 * (CONFIG_SENSOR_MAX30003_STREAM); the decoder reports SENSOR_CHAN_VOLTAGE
 * for every sample in the FIFO.
 *
 * sensor_sample_fetch() and sensor_read() empty the FIFO and keep only the
 * newest sample. Do not use them while a stream runs: it would miss samples.
 *
 * @ingroup max30003_interface
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_SENSOR_MAX30003_H_
#define ZEPHYR_INCLUDE_DRIVERS_SENSOR_MAX30003_H_

/**
 * @brief Maxim (Analog Devices) MAX30003 ECG analog front end
 * @defgroup max30003_interface MAX30003
 * @ingroup sensor_interface_ext_adi
 * @since 4.6
 * @version 0.1.0
 * @{
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/sys/util_macro.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Custom channels. */
enum sensor_channel_max30003 {
	/** Newest ECG sample, signed ADC counts (-131072 .. 131071) in val1. */
	SENSOR_CHAN_MAX30003_ECG_RAW = SENSOR_CHAN_PRIV_START,
	/** Last R-to-R interval in milliseconds. */
	SENSOR_CHAN_MAX30003_RR_INTERVAL,
	/** Heart rate in beats per minute, from the last R-to-R interval. */
	SENSOR_CHAN_MAX30003_HEART_RATE,
	/** DC lead-off status: MAX30003_LEAD_OFF_* bits in val1. */
	SENSOR_CHAN_MAX30003_LEAD_OFF,
};

/** Custom attributes. */
enum sensor_attribute_max30003 {
	/**
	 * Internal calibration source: val1 = 1 disconnects the electrodes and
	 * applies a 1 Hz, 0.5 mV square wave; val1 = 0 reconnects them.
	 * max30003_calibration_start() gives full control.
	 */
	SENSOR_ATTR_MAX30003_CALIBRATION = SENSOR_ATTR_PRIV_START,
};

/**
 * Custom triggers. Level conditions (lead-off, lead-on, fast recovery, PLL
 * unlock) fire once when they start; the driver re-arms them when the
 * condition clears.
 */
enum sensor_trigger_type_max30003 {
	/** A new R-to-R interval is ready (RRINT). */
	SENSOR_TRIG_MAX30003_RR = SENSOR_TRIG_PRIV_START,
	/** DC lead-off detected (DCLOFFINT). */
	SENSOR_TRIG_MAX30003_LEAD_OFF,
	/** Electrodes attached while in standby (LONINT). */
	SENSOR_TRIG_MAX30003_LEAD_ON,
	/** Fast recovery mode started (FSTINT). */
	SENSOR_TRIG_MAX30003_FAST_RECOVERY,
	/** PLL lost lock: check FCLK (PLLINT). */
	SENSOR_TRIG_MAX30003_PLL_UNLOCK,
};

/**
 * @name Status bits
 * STATUS register layout, returned by max30003_read_status().
 * @{
 */
#define MAX30003_STATUS_EINT      BIT(23) /**< FIFO reached the watermark */
#define MAX30003_STATUS_EOVF      BIT(22) /**< FIFO overflow */
#define MAX30003_STATUS_FSTINT    BIT(21) /**< fast recovery active */
#define MAX30003_STATUS_DCLOFFINT BIT(20) /**< DC lead-off detected */
#define MAX30003_STATUS_LONINT    BIT(11) /**< ultra-low-power lead-on */
#define MAX30003_STATUS_RRINT     BIT(10) /**< R-to-R interval ready */
#define MAX30003_STATUS_SAMP      BIT(9)  /**< sample synchronisation pulse */
#define MAX30003_STATUS_PLLINT    BIT(8)  /**< PLL unlocked */
#define MAX30003_STATUS_LDOFF_PH  BIT(3)  /**< ECGP above VMID + threshold */
#define MAX30003_STATUS_LDOFF_PL  BIT(2)  /**< ECGP below VMID - threshold */
#define MAX30003_STATUS_LDOFF_NH  BIT(1)  /**< ECGN above VMID + threshold */
#define MAX30003_STATUS_LDOFF_NL  BIT(0)  /**< ECGN below VMID - threshold */
/** @} */

/**
 * @name Lead-off bits (SENSOR_CHAN_MAX30003_LEAD_OFF)
 * @{
 */
#define MAX30003_LEAD_OFF_P_HIGH MAX30003_STATUS_LDOFF_PH /**< ECGP above VMID + threshold */
#define MAX30003_LEAD_OFF_P_LOW  MAX30003_STATUS_LDOFF_PL /**< ECGP below VMID - threshold */
#define MAX30003_LEAD_OFF_N_HIGH MAX30003_STATUS_LDOFF_NH /**< ECGN above VMID + threshold */
#define MAX30003_LEAD_OFF_N_LOW  MAX30003_STATUS_LDOFF_NL /**< ECGN below VMID - threshold */
/** @} */

/** Calibration source frequency (with a 32768 Hz master clock). */
enum max30003_cal_freq {
	MAX30003_CAL_256HZ, /**< 256 Hz. */
	MAX30003_CAL_64HZ, /**< 64 Hz. */
	MAX30003_CAL_16HZ, /**< 16 Hz. */
	MAX30003_CAL_4HZ, /**< 4 Hz. */
	MAX30003_CAL_1HZ, /**< 1 Hz. */
	MAX30003_CAL_0_25HZ, /**< 0.25 Hz. */
	MAX30003_CAL_0_0625HZ, /**< 0.0625 Hz. */
	MAX30003_CAL_0_015625HZ, /**< 0.015625 Hz. */
};

/** Calibration source settings for max30003_calibration_start(). */
struct max30003_calibration {
	/** true: +/- amplitude around VMID. false: 0 to +amplitude. */
	bool bipolar;
	/** true: 0.5 mV. false: 0.25 mV. */
	bool amplitude_0_5mv;
	/** Square wave frequency. */
	enum max30003_cal_freq freq;
	/**
	 * Time high (CNFG_CAL THIGH, 0 to 2047, see datasheet).
	 * 0 selects a 50 % duty cycle.
	 */
	uint16_t time_high;
};

/**
 * @brief Read the STATUS register.
 *
 * Includes flags consumed by the trigger handler since the previous call.
 *
 * @param dev MAX30003 device.
 * @param status MAX30003_STATUS_* bits.
 */
int max30003_read_status(const struct device *dev, uint32_t *status);

/**
 * @brief Apply the internal calibration signal.
 *
 * The electrodes are disconnected and the calibration source drives the
 * inputs. Use it for production test or to check the signal chain.
 *
 * @param dev MAX30003 device.
 * @param cal Source settings, or NULL for 1 Hz, 0.5 mV, bipolar, 50 %.
 */
int max30003_calibration_start(const struct device *dev, const struct max30003_calibration *cal);

/** @brief Remove the calibration signal and reconnect the electrodes. */
int max30003_calibration_stop(const struct device *dev);

/**
 * @brief Standby with lead-on detection.
 *
 * @p enable = true powers the ECG channel down (lowest power) and turns on
 * ultra-low-power lead-on detection: SENSOR_TRIG_MAX30003_LEAD_ON fires and
 * MAX30003_STATUS_LONINT is set when the electrodes touch the skin.
 * @p enable = false powers the ECG channel up and restarts conversions.
 */
int max30003_standby(const struct device *dev, bool enable);

#ifdef __cplusplus
}
#endif

/** @} */

#endif /* ZEPHYR_INCLUDE_DRIVERS_SENSOR_MAX30003_H_ */
