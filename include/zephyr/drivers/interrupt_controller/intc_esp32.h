/*
 * Copyright (c) 2021-2025 Espressif Systems (Shanghai) Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_INTERRUPT_CONTROLLER_INTC_ESP32_H_
#define ZEPHYR_INCLUDE_DRIVERS_INTERRUPT_CONTROLLER_INTC_ESP32_H_

#include <stdint.h>
#include <stdbool.h>

/* ESP_INTR_FLAG_*, shared with the flags cell of the devicetree consumers */
#include <zephyr/dt-bindings/interrupt-controller/espressif-intmux-common.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Pseudo-sources for the per-core internal interrupts that do not pass through
 * the interrupt matrix, as used by the HAL.
 */
#define ETS_INTERNAL_TIMER0_INTR_SOURCE         -1 /* Xtensa timer 0 interrupt source */
#define ETS_INTERNAL_TIMER1_INTR_SOURCE         -2 /* Xtensa timer 1 interrupt source */
#define ETS_INTERNAL_TIMER2_INTR_SOURCE         -3 /* Xtensa timer 2 interrupt source */
#define ETS_INTERNAL_SW0_INTR_SOURCE            -4 /* Software int source 1 */
#define ETS_INTERNAL_SW1_INTR_SOURCE            -5 /* Software int source 2 */
#define ETS_INTERNAL_PROFILING_INTR_SOURCE      -6 /* Int source for profiling */

/* Interrupt handler and handle types used by the HAL */
typedef void (*intr_handler_t)(void *arg);

typedef struct intr_handle_data_t intr_handle_data_t;
typedef intr_handle_data_t *intr_handle_t;

/**
 * @brief Disable the interrupts that cannot run with the flash cache disabled.
 *
 * Called by the HAL around every flash operation (spi_flash/cache_utils.c).
 */
void esp_intr_noniram_disable(void);

/**
 * @brief Re-enable the interrupts disabled by esp_intr_noniram_disable().
 */
void esp_intr_noniram_enable(void);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_INTERRUPT_CONTROLLER_INTC_ESP32_H_ */
