/*
 * SPDX-FileCopyrightText: 2026 Texas Instruments Incorporated
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_MISC_TI_MSPM0_EVENT_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_MISC_TI_MSPM0_EVENT_H_

/**
 * @name GEN_EVENT IMASK bits selecting what a publisher port sends
 *
 * @{
 */

/** Publish nothing on this port */
#define MSPM0_EVENT_NONE 0

/** GPTIMER (counter, PWM): counter reached zero */
#define MSPM0_TIMER_EVENT_ZERO   0x00000001
/** GPTIMER (counter, PWM): counter reached load value */
#define MSPM0_TIMER_EVENT_LOAD   0x00000002
/** GPTIMER (counter, PWM): compare channel n down-match */
#define MSPM0_TIMER_EVENT_CCD(n) (0x00000010 << (n))
/** GPTIMER (counter, PWM): compare channel n up-match */
#define MSPM0_TIMER_EVENT_CCU(n) (0x00000100 << (n))

/** ADC12: result register 0 loaded with new data */
#define MSPM0_ADC12_EVENT_MEMRES0 0x00000100

/** @} */

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_MISC_TI_MSPM0_EVENT_H_ */
