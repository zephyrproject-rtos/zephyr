/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_ARCH_RISCV_CUSTOM_ESPRESSIF_PIE_CONTEXT_H_
#define ZEPHYR_ARCH_RISCV_CUSTOM_ESPRESSIF_PIE_CONTEXT_H_

#define ESP_CSR_LOOP0_START 0x7C6
#define ESP_CSR_LOOP0_END   0x7C7
#define ESP_CSR_LOOP0_COUNT 0x7C8
#define ESP_CSR_LOOP1_START 0x7C9
#define ESP_CSR_LOOP1_END   0x7CA
#define ESP_CSR_LOOP1_COUNT 0x7CB
#define ESP_CSR_EXT_ILL     0x7F0
#define ESP_CSR_HWLP_STATE  0x7F1
#define ESP_CSR_PIE_STATE   0x7F2

/* State in bits 1:0 of the state CSRs: 0 off, 1 initial, 2 clean, 3 dirty */
#define ESP_COPROC_STATE_MASK    3
#define ESP_COPROC_STATE_OFF     0
#define ESP_COPROC_STATE_INITIAL 1
#define ESP_COPROC_STATE_CLEAN   2

/* EXT_ILL bit set by an illegal instruction exception raised by PIE */
#define ESP_EXT_ILL_PIE 4

#ifdef CONFIG_RISCV_CUSTOM_ESPRESSIF_PIE_SHARING

#define ESP_PIE_ESF_MEMBERS                                                                        \
	unsigned long pie_state;                                                                   \
	unsigned long hwlp_state;                                                                  \
	unsigned long loop0_start;                                                                 \
	unsigned long loop0_end;                                                                   \
	unsigned long loop0_count;                                                                 \
	unsigned long loop1_start;                                                                 \
	unsigned long loop1_end;                                                                   \
	unsigned long loop1_count

#define ESP_PIE_ESF_INIT ESP_COPROC_STATE_OFF, ESP_COPROC_STATE_OFF, 0, 0, 0, 0, 0, 0

#define ESP_PIE_GEN_OFFSET_SYMS()                                                                  \
	GEN_OFFSET_SYM(soc_esf_t, pie_state);                                                      \
	GEN_OFFSET_SYM(soc_esf_t, hwlp_state);                                                     \
	GEN_OFFSET_SYM(soc_esf_t, loop0_start);                                                    \
	GEN_OFFSET_SYM(soc_esf_t, loop0_end);                                                      \
	GEN_OFFSET_SYM(soc_esf_t, loop0_count);                                                    \
	GEN_OFFSET_SYM(soc_esf_t, loop1_start);                                                    \
	GEN_OFFSET_SYM(soc_esf_t, loop1_end);                                                      \
	GEN_OFFSET_SYM(soc_esf_t, loop1_count)

#endif /* CONFIG_RISCV_CUSTOM_ESPRESSIF_PIE_SHARING */

#if defined(CONFIG_RISCV_CUSTOM_ESPRESSIF_PIE_SHARING) && !defined(_ASMLANGUAGE)

struct k_thread;
struct z_riscv_esp_pie_context;

extern struct k_thread *z_riscv_esp_pie_owner;

void z_riscv_esp_pie_save(struct z_riscv_esp_pie_context *ctx);
void z_riscv_esp_pie_restore(const struct z_riscv_esp_pie_context *ctx);

#endif

#endif /* ZEPHYR_ARCH_RISCV_CUSTOM_ESPRESSIF_PIE_CONTEXT_H_ */
