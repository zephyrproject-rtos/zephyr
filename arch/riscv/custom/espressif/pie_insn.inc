/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_ARCH_RISCV_CUSTOM_ESPRESSIF_PIE_INSN_INC_
#define ZEPHYR_ARCH_RISCV_CUSTOM_ESPRESSIF_PIE_INSN_INC_

/* Espressif PIE and hardware loop instructions emitted as raw words, with
 * the register and offset operands named in each macro fixed in the word.
 */

/* esp.vld.128.ip q<qu>, a0, 16 */
.macro esp_vld_128_ip_a0_16 qu
	.if (\qu) > 7
	.error "PIE Q register out of range"
	.endif
	.4byte 0x0311009f | ((\qu) << 10)
.endm

/* esp.vst.128.ip q<qu>, a0, 16 */
.macro esp_vst_128_ip_a0_16 qu
	.if (\qu) > 7
	.error "PIE Q register out of range"
	.endif
	.4byte 0x8311009f | ((\qu) << 10)
.endm

/* esp.ld.qacc.l.l.128.ip a0, 16 */
.macro esp_ld_qacc_l_l_128_ip_a0_16
	.4byte 0x0011021f
.endm

/* esp.ld.qacc.l.h.128.ip a0, 16 */
.macro esp_ld_qacc_l_h_128_ip_a0_16
	.4byte 0x0001021f
.endm

/* esp.ld.qacc.h.l.128.ip a0, 16 */
.macro esp_ld_qacc_h_l_128_ip_a0_16
	.4byte 0x0811021f
.endm

/* esp.ld.qacc.h.h.128.ip a0, 16 */
.macro esp_ld_qacc_h_h_128_ip_a0_16
	.4byte 0x0801021f
.endm

/* esp.st.qacc.l.l.128.ip a0, 16 */
.macro esp_st_qacc_l_l_128_ip_a0_16
	.4byte 0x1011021f
.endm

/* esp.st.qacc.l.h.128.ip a0, 16 */
.macro esp_st_qacc_l_h_128_ip_a0_16
	.4byte 0x1001021f
.endm

/* esp.st.qacc.h.l.128.ip a0, 16 */
.macro esp_st_qacc_h_l_128_ip_a0_16
	.4byte 0x1811021f
.endm

/* esp.st.qacc.h.h.128.ip a0, 16 */
.macro esp_st_qacc_h_h_128_ip_a0_16
	.4byte 0x1801021f
.endm

/* esp.ld.ua.state.ip a0, 16 */
.macro esp_ld_ua_state_ip_a0_16
	.4byte 0x0011051f
.endm

/* esp.st.ua.state.ip a0, 16 */
.macro esp_st_ua_state_ip_a0_16
	.4byte 0x1011051f
.endm

/* esp.ld.xacc.ip a0, 0 */
.macro esp_ld_xacc_ip_a0_0
	.4byte 0x0011031f
.endm

/* esp.st.u.xacc.ip a0, 0 */
.macro esp_st_u_xacc_ip_a0_0
	.4byte 0x0011019f
.endm

/* esp.movx.r.sar a1 */
.macro esp_movx_r_sar_a1
	.4byte 0x80c0219b
.endm

/* esp.movx.w.sar a1 */
.macro esp_movx_w_sar_a1
	.4byte 0x90c1a01b
.endm

/* esp.movx.r.sar.bytes a1 */
.macro esp_movx_r_sar_bytes_a1
	.4byte 0x88c0219b
.endm

/* esp.movx.w.sar.bytes a1 */
.macro esp_movx_w_sar_bytes_a1
	.4byte 0x98c1a01b
.endm

/* esp.movx.r.fft.bit.width a1 */
.macro esp_movx_r_fft_bit_width_a1
	.4byte 0x8480219b
.endm

/* esp.movx.w.fft.bit.width a1 */
.macro esp_movx_w_fft_bit_width_a1
	.4byte 0x9481a01b
.endm

/* esp.lp.setup 0, a0, <end>, with <end> a label later in the same section
 * and no relaxable instruction in between.
 */
.macro esp_lp_setup_0_a0 end
	.4byte 0x0005402b | ((((\end) - .) >> 1) << 20)
.endm

#endif /* ZEPHYR_ARCH_RISCV_CUSTOM_ESPRESSIF_PIE_INSN_INC_ */
