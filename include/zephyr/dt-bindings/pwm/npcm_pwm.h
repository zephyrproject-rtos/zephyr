/*
 * Copyright (c) 2024 Nuvoton Technology Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_PWM_NPCM_PWM_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_PWM_NPCM_PWM_H_

#include <zephyr/dt-bindings/dt-util.h>

/**
 * @name Nuvoton NPCM PWM flags
 * These flags can be used with pwm_set_cycles() and pwm_set() on a Nuvoton
 * NPCM PWM device, together with the `PWM_POLARITY_*` flags.
 *
 * In heartbeat mode the module ramps the duty cycle up and down by itself.
 * Set one of `NPCM_PWM_HB_VISUAL` and `NPCM_PWM_HB_STANDARD` and one of the
 * `NPCM_PWM_HB_TYPE_*` flags, which select a preset waveform. The module then
 * runs from the 32.768 kHz clock and the period and pulse arguments do not set
 * the waveform. A call without a heartbeat flag returns to normal operation.
 *
 * A module set with `NPCM_PWM_SYNC` stops. The next call without this flag, on
 * any module, starts all the stopped modules in phase.
 *
 * The flags are on the upper 8 bits of the pwm_flags_t.
 * @{
 */
/** Heartbeat example type a */
#define NPCM_PWM_HB_TYPE_A   BIT(8)
/** Heartbeat example type b */
#define NPCM_PWM_HB_TYPE_B   BIT(9)
/** Heartbeat example type c */
#define NPCM_PWM_HB_TYPE_C   BIT(10)
/** Heartbeat example type d */
#define NPCM_PWM_HB_TYPE_D   BIT(11)
/** Heartbeat example type d1 */
#define NPCM_PWM_HB_TYPE_D1  BIT(12)
/** PWMCTL HB_DC_CTL Visual */
#define NPCM_PWM_HB_VISUAL   BIT(13)
/** PWMCTL HB_DC_CTL Standard */
#define NPCM_PWM_HB_STANDARD BIT(14)
/** PWMCTL SYNC */
#define NPCM_PWM_SYNC        BIT(15)
/** @} */

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_PWM_NPCM_PWM_H_ */
