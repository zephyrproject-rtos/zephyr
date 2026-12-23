/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>
#include <pie_insn.inc>

/* Layout of struct pie_regs, see main.c:
 *   0: Q0 to Q7, 16 bytes each
 * 128: QACC_L_L, QACC_L_H, QACC_H_L, QACC_H_H, 16 bytes each
 * 192: UA_STATE, 16 bytes
 * 208: XACC, 5 bytes
 * 213: SAR_BYTES in bits 7:4, FFT_BIT_WIDTH in bits 3:0
 * 214: SAR
 */

GTEXT(pie_get)
SECTION_FUNC(TEXT, pie_get)
	.irp qu, 0, 1, 2, 3, 4, 5, 6, 7
	esp_vst_128_ip_a0_16 \qu
	.endr
	esp_st_qacc_l_l_128_ip_a0_16
	esp_st_qacc_l_h_128_ip_a0_16
	esp_st_qacc_h_l_128_ip_a0_16
	esp_st_qacc_h_h_128_ip_a0_16
	esp_st_ua_state_ip_a0_16
	esp_st_u_xacc_ip_a0_0
	esp_movx_r_sar_bytes_a1
	slli a2, a1, 4
	esp_movx_r_fft_bit_width_a1
	or a2, a2, a1
	sb a2, 5(a0)
	esp_movx_r_sar_a1
	sb a1, 6(a0)
	ret

GTEXT(pie_set)
SECTION_FUNC(TEXT, pie_set)
	.irp qu, 0, 1, 2, 3, 4, 5, 6, 7
	esp_vld_128_ip_a0_16 \qu
	.endr
	esp_ld_qacc_l_l_128_ip_a0_16
	esp_ld_qacc_l_h_128_ip_a0_16
	esp_ld_qacc_h_l_128_ip_a0_16
	esp_ld_qacc_h_h_128_ip_a0_16
	esp_ld_ua_state_ip_a0_16
	esp_ld_xacc_ip_a0_0
	lbu a1, 5(a0)
	esp_movx_w_fft_bit_width_a1
	srli a1, a1, 4
	esp_movx_w_sar_bytes_a1
	lbu a1, 6(a0)
	esp_movx_w_sar_a1
	ret

/*
 * hwlp_run - Run a hardware loop of a0 iterations, return the iterations done
 */
GTEXT(hwlp_run)
SECTION_FUNC(TEXT, hwlp_run)
	.option push
	.option norvc
	mv a1, zero
	esp_lp_setup_0_a0 1f
	nop
1:	addi a1, a1, 1
	mv a0, a1
	ret
	.option pop

/* Target of the hardware loop registers in the test. Never executed. */
GTEXT(hwlp_unused)
SECTION_FUNC(TEXT, hwlp_unused)
	.rept 64
	nop
	.endr
	ret
