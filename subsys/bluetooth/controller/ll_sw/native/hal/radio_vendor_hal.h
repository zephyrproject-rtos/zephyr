/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_BLUETOOTH_CONTROLLER_LL_SW_NATIVE_HAL_RADIO_VENDOR_HAL_H_
#define ZEPHYR_SUBSYS_BLUETOOTH_CONTROLLER_LL_SW_NATIVE_HAL_RADIO_VENDOR_HAL_H_

#define RADIO_TXP_DEFAULT CONFIG_BT_CTLR_TX_PWR_DBM

/* Radio timer ISR interface referenced by the prepare pipeline, not implemented as
 * BT_CTLR_RADIO_TIMER_ISR is not supported.
 */
typedef void (*radio_tmr_isr_cb_t)(void *param, uint8_t chain);
uint32_t radio_tmr_isr_set(uint32_t start_us, radio_tmr_isr_cb_t cb, void *param);
uint32_t radio_tmr_isr_clear(void **param);
uint32_t radio_tmr_start_get(void);

#endif /* ZEPHYR_SUBSYS_BLUETOOTH_CONTROLLER_LL_SW_NATIVE_HAL_RADIO_VENDOR_HAL_H_ */
