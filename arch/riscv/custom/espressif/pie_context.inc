/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <pie_context.h>

#ifdef CONFIG_RISCV_CUSTOM_ESPRESSIF_PIE_SHARING

/* Disable PIE and the hardware loops for the exception, and save the
 * interrupted context's state and loop registers in its esf.
 */
.macro __esp_pie_save_context esf, tmp
	csrrw \tmp, ESP_CSR_PIE_STATE, zero
	andi \tmp, \tmp, ESP_COPROC_STATE_MASK
	sw \tmp, __soc_esf_t_pie_state_OFFSET(\esf)
	csrr \tmp, ESP_CSR_HWLP_STATE
	andi \tmp, \tmp, ESP_COPROC_STATE_MASK
	sw \tmp, __soc_esf_t_hwlp_state_OFFSET(\esf)
	beqz \tmp, 1f
	csrr \tmp, ESP_CSR_LOOP0_START
	sw \tmp, __soc_esf_t_loop0_start_OFFSET(\esf)
	csrr \tmp, ESP_CSR_LOOP0_END
	sw \tmp, __soc_esf_t_loop0_end_OFFSET(\esf)
	csrr \tmp, ESP_CSR_LOOP0_COUNT
	sw \tmp, __soc_esf_t_loop0_count_OFFSET(\esf)
	csrr \tmp, ESP_CSR_LOOP1_START
	sw \tmp, __soc_esf_t_loop1_start_OFFSET(\esf)
	csrr \tmp, ESP_CSR_LOOP1_END
	sw \tmp, __soc_esf_t_loop1_end_OFFSET(\esf)
	csrr \tmp, ESP_CSR_LOOP1_COUNT
	sw \tmp, __soc_esf_t_loop1_count_OFFSET(\esf)
	csrw ESP_CSR_HWLP_STATE, zero
1:
.endm

/* Restore the hardware loops of the resumed context. PIE is enabled only
 * when it was enabled in that context and the current thread still owns
 * the PIE registers.
 */
.macro __esp_pie_restore_context esf, tmp, tmp2
	lw \tmp, __soc_esf_t_hwlp_state_OFFSET(\esf)
	csrw ESP_CSR_HWLP_STATE, \tmp
	beqz \tmp, 1f
	lw \tmp2, __soc_esf_t_loop0_start_OFFSET(\esf)
	csrw ESP_CSR_LOOP0_START, \tmp2
	lw \tmp2, __soc_esf_t_loop0_end_OFFSET(\esf)
	csrw ESP_CSR_LOOP0_END, \tmp2
	lw \tmp2, __soc_esf_t_loop0_count_OFFSET(\esf)
	csrw ESP_CSR_LOOP0_COUNT, \tmp2
	lw \tmp2, __soc_esf_t_loop1_start_OFFSET(\esf)
	csrw ESP_CSR_LOOP1_START, \tmp2
	lw \tmp2, __soc_esf_t_loop1_end_OFFSET(\esf)
	csrw ESP_CSR_LOOP1_END, \tmp2
	lw \tmp2, __soc_esf_t_loop1_count_OFFSET(\esf)
	csrw ESP_CSR_LOOP1_COUNT, \tmp2
	csrw ESP_CSR_HWLP_STATE, \tmp
1:
	lw \tmp, __soc_esf_t_pie_state_OFFSET(\esf)
	beqz \tmp, 2f
	la \tmp, z_riscv_esp_pie_owner
	lw \tmp, 0(\tmp)
	la \tmp2, _kernel
	lw \tmp2, (___kernel_t_cpus_OFFSET + ___cpu_t_current_OFFSET)(\tmp2)
	xor \tmp, \tmp, \tmp2
	/* ESP_COPROC_STATE_INITIAL when the owner resumes, else off */
	seqz \tmp, \tmp
2:
	csrw ESP_CSR_PIE_STATE, \tmp
.endm

#endif /* CONFIG_RISCV_CUSTOM_ESPRESSIF_PIE_SHARING */
