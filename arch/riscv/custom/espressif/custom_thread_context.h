/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_ARCH_RISCV_CUSTOM_ESPRESSIF_CUSTOM_THREAD_CONTEXT_H_
#define ZEPHYR_ARCH_RISCV_CUSTOM_ESPRESSIF_CUSTOM_THREAD_CONTEXT_H_

#include <zephyr/types.h>

#ifdef CONFIG_RISCV_CUSTOM_ESPRESSIF_PIE_SHARING

/* Espressif PIE registers: Q0-Q7, QACC, UA_STATE, XACC, SAR_BYTES,
 * FFT_BIT_WIDTH and SAR, 216 bytes in the layout of the save sequence.
 */
struct z_riscv_esp_pie_context {
	uint8_t regs[224];
} __aligned(16);

#define RISCV_CUSTOM_THREAD_MEMBERS struct z_riscv_esp_pie_context esp_pie_context

#define RISCV_CUSTOM_THREAD_ALIGNMENT 16

#endif /* CONFIG_RISCV_CUSTOM_ESPRESSIF_PIE_SHARING */

#endif /* ZEPHYR_ARCH_RISCV_CUSTOM_ESPRESSIF_CUSTOM_THREAD_CONTEXT_H_ */
