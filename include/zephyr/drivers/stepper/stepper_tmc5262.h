/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Analog Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Extended API of the unified TMC5262 / TMC2262 / TMC3241 stepper driver
 *
 * The standard Zephyr stepper API (@ref stepper.h and @ref stepper_ctrl.h) covers
 * enable, disable, microstepping, motion and events. This header adds the chip-level
 * diagnostics functions that have no equivalent in the generic API. It takes the chip
 * (parent) device, i.e. the node with compatible "adi,tmc5262", "adi,tmc2262" or
 * "adi,tmc3241", and must be called from thread context.
 *
 * Event callbacks (stepper_set_event_cb(), stepper_ctrl_set_event_cb()) all run in the system
 * work queue thread, never in an interrupt. Fault events also report an unexpected chip reset
 * after which the cached configuration was re-applied.
 *
 * Stopping the ramp generator (stepper_ctrl_stop(), stepper_disable(), sleep): TZEROWAIT is
 * raised to its maximum, XTARGET is set to XACTUAL and the generator decelerates with
 * DMAX/D1/D2. At standstill XTARGET is set to XACTUAL again and TZEROWAIT is restored, so the
 * motor neither overshoots back nor moves again. STEPPER_CTRL_EVENT_STOPPED is reported at
 * that point. A new move or run cancels a stop that is still completing.
 * stepper_ctrl_set_microstep_interval() and stepper_ctrl_configure_ramp() called during that
 * time update the ramp (and the cached values) but leave TZEROWAIT at its maximum until
 * standstill, so the motor cannot reverse.
 *
 * STEP/DIR operation (TMC2262, or a ramp variant with step-source = "step-dir"): the motion
 * comes from a separate stepper_ctrl, usually zephyr,gpio-step-dir-stepper-ctrl. That controller
 * only reads the step width and the active edge from the "stepper-driver" child of this driver
 * and has no link back, so stepper_disable() and the PM suspend action cannot stop it and it
 * keeps generating STEP pulses. As for every other STEP/DIR driver of Zephyr, the application
 * stops the motion controller first with stepper_ctrl_stop() and then disables the driver.
 * The driver cannot see motion commands that go to the STEP/DIR controller, so an unexpected
 * chip reset is detected by stepper_enable() or by the event callback (stepper_set_event_cb(),
 * fault event), not before every motion command.
 *
 * Recovery actions: after a reset (GSTAT.reset) the driver re-applies its cached configuration
 * on the next enable. Thermal and short-circuit faults need application intervention (remove
 * the cause, then call stepper_enable(), which clears the latched fault).
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_STEPPER_STEPPER_TMC5262_H_
#define ZEPHYR_INCLUDE_DRIVERS_STEPPER_STEPPER_TMC5262_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/sys/util.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup stepper_tmc5262 TMC5262 / TMC2262 / TMC3241 extended API
 * @ingroup stepper_interface_ext
 * @{
 */

/** Bits of @ref tmc5262_drv_status.valid. A set bit means the field is meaningful. */
enum tmc5262_status_valid {
	/** Per-coil flags (ol, s2g, s2vs a/b) are valid, otherwise only the "a" member is used
	 *  and it holds the combined flag.
	 */
	TMC5262_STATUS_PER_COIL = BIT(0),
	/** @ref tmc5262_drv_status.stealth is valid (StealthChop+ variants) */
	TMC5262_STATUS_STEALTH = BIT(1),
	/** @ref tmc5262_drv_status.seq_stopped is valid */
	TMC5262_STATUS_SEQ_STOPPED = BIT(2),
	/** @ref tmc5262_drv_status.ov is valid */
	TMC5262_STATUS_OV = BIT(3),
};

/** Variant independent decoded DRV_STATUS. */
struct tmc5262_drv_status {
	/** @ref tmc5262_status_valid */
	uint32_t valid;
	/** Motor standstill detected (DRV_STATUS.stst) */
	bool standstill;
	/** Open load phase A (or combined). Informative only, may be falsely reported. */
	bool open_load_a;
	/** Open load phase B (per-coil variants only). Informative only. */
	bool open_load_b;
	/** Short to ground phase A (or combined) */
	bool short_gnd_a;
	/** Short to ground phase B (per-coil variants only) */
	bool short_gnd_b;
	/** Short to supply phase A (or combined) */
	bool short_vs_a;
	/** Short to supply phase B (per-coil variants only) */
	bool short_vs_b;
	/** Overtemperature pre-warning */
	bool otpw;
	/** Overtemperature shutdown */
	bool ot;
	/** StallGuard2/StallGuard+ stall flag */
	bool stall;
	/** StealthChop+ active (valid if TMC5262_STATUS_STEALTH) */
	bool stealth;
	/** Overvoltage */
	bool ov;
	/** Sequencer stopped by ENCA emergency stop */
	bool seq_stopped;
	/** Scaled coil current (CoolStep) */
	uint8_t cs_actual;
	/** StallGuard result (10 bit) */
	uint16_t sg_result;
};

/**
 * @brief Read and decode DRV_STATUS using the variant layout.
 * @param dev Chip device
 * @param status Decoded status
 * @retval 0 on success
 * @retval -EINVAL if @p status is NULL
 * @retval -EIO on SPI failure
 */
int tmc5262_get_drv_status(const struct device *dev, struct tmc5262_drv_status *status);

/**
 * @brief Read the supply voltage and the die temperature from the on-chip ADC.
 *
 * One read of ADC_VSUPPLY_TEMP, so both values come from the same sample.
 *
 * @param dev Chip device
 * @param mv Supply voltage in mV, or NULL
 * @param mdegc Die temperature in milli-degrees Celsius, or NULL
 * @retval 0 on success
 * @retval -ENODEV if the chip is asleep
 * @retval -EIO on SPI failure
 */
int tmc5262_read_adc(const struct device *dev, int32_t *mv, int32_t *mdegc);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_STEPPER_STEPPER_TMC5262_H_ */
