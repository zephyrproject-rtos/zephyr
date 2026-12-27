/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>
#include <pie_insn.inc>

/* Save area layout, 16-byte aligned:
 *   0: Q0 to Q7, 16 bytes each
 * 128: QACC_L_L, QACC_L_H, QACC_H_L, QACC_H_H, 16 bytes each
 * 192: UA_STATE, 16 bytes
 * 208: XACC, 5 bytes
 * 213: SAR_BYTES in bits 7:4, FFT_BIT_WIDTH in bits 3:0
 * 214: SAR
 */

GTEXT(z_riscv_esp_pie_save)
GTEXT(z_riscv_esp_pie_restore)

SECTION_FUNC(exception.other, z_riscv_esp_pie_save)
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

SECTION_FUNC(exception.other, z_riscv_esp_pie_restore)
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
