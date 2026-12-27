/*
 * Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef SOC_RISCV_ESP32P4_SOC_OFFSETS_H
#define SOC_RISCV_ESP32P4_SOC_OFFSETS_H

#include <pie_context.h>

#ifdef CONFIG_RISCV_SOC_OFFSETS

#ifdef CONFIG_RISCV_CUSTOM_ESPRESSIF_PIE_SHARING
#define GEN_SOC_OFFSET_SYMS()                                                                      \
	GEN_OFFSET_SYM(soc_esf_t, mcause);                                                         \
	GEN_OFFSET_SYM(soc_esf_t, mintthresh);                                                     \
	ESP_PIE_GEN_OFFSET_SYMS()
#else
#define GEN_SOC_OFFSET_SYMS()                                                                      \
	GEN_OFFSET_SYM(soc_esf_t, mcause);                                                         \
	GEN_OFFSET_SYM(soc_esf_t, mintthresh)
#endif /* CONFIG_RISCV_CUSTOM_ESPRESSIF_PIE_SHARING */

#endif /* CONFIG_RISCV_SOC_OFFSETS */

#endif /* SOC_RISCV_ESP32P4_SOC_OFFSETS_H */
