/* SPDX-FileCopyrightText: Copyright 2026 NXP */
/* SPDX-License-Identifier: Apache-2.0 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_NXP_MRCC_CLOCK_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_NXP_MRCC_CLOCK_H_

#define MRCC_NO_SEL (-1)
#define MRCC_NO_DIV (-1)

#define MRCC_GATE_BIT_MASK  0x1f
#define MRCC_GATE_REG_SHIFT 5
#define MRCC_REG_MASK       0x1ff

#define MRCC_IP_INSTANCE_SHIFT 14
#define MRCC_IP_PERIPH_SHIFT   22
#define MRCC_IP_FIELD_MASK     0xff

#define MRCC_PERIPH_LPUART 1
#define MRCC_PERIPH_CTIMER 2
#define MRCC_PERIPH_LPI2C  3
#define MRCC_PERIPH_LPSPI  4
#define MRCC_PERIPH_I3C    5
#define MRCC_PERIPH_LPTMR  6
#define MRCC_PERIPH_ADC    7
#define MRCC_PERIPH_CMP_F  8
#define MRCC_PERIPH_CMP_RR 9
#define MRCC_PERIPH_WWDT   10
#define MRCC_PERIPH_SLCD   11
#define MRCC_PERIPH_TSI    12

#define MRCC_CFG_TAG           0x80000000U
#define MRCC_CFG_MUX_MASK      0x7
#define MRCC_CFG_MUX_SHIFT     9
#define MRCC_CFG_DIV_REG_SHIFT 12
#define MRCC_CFG_DIVISOR_SHIFT 21
#define MRCC_CFG_DIVISOR_MASK  0x1f
#define MRCC_CFG_MAX_DIVISOR   16

/* Deliberately exceeds the width of one devicetree cell. */
#define MRCC_CFG_INVALID 0x100000000

#define MRCC_REG_VALID(reg) ((reg) > 0 && (reg) <= MRCC_REG_MASK && ((reg) & 3) == 0)

#define MRCC_CLK_GATE(reg, bit)                                                                    \
	((MRCC_REG_VALID(reg) && (bit) >= 0 && (bit) <= MRCC_GATE_BIT_MASK)                        \
		 ? (((reg) << MRCC_GATE_REG_SHIFT) | (bit))                                        \
		 : 0)

#define MRCC_CLK_RATE(periph, instance)                                                            \
	(((periph) > 0 && (periph) <= MRCC_IP_FIELD_MASK && (instance) >= 0 &&                     \
	  (instance) <= MRCC_IP_FIELD_MASK)                                                        \
		 ? (((periph) << MRCC_IP_PERIPH_SHIFT) | ((instance) << MRCC_IP_INSTANCE_SHIFT))   \
		 : MRCC_CFG_INVALID)

#define MRCC_CLK_IP(reg, bit, periph, instance)                                                    \
	(MRCC_CLK_GATE(reg, bit) ? (MRCC_CLK_GATE(reg, bit) | MRCC_CLK_RATE(periph, instance))     \
				 : MRCC_CFG_INVALID)

#define MRCC_CLK_CFG(sel, mux, div, divisor)                                                       \
	((((sel) == MRCC_NO_SEL && (mux) == 0) ||                                                  \
	  (MRCC_REG_VALID(sel) && (mux) >= 0 && (mux) <= MRCC_CFG_MUX_MASK)) &&                    \
			 (((div) == MRCC_NO_DIV && (divisor) == 0) ||                              \
			  (MRCC_REG_VALID(div) && (divisor) >= 1 &&                                \
			   (divisor) <= MRCC_CFG_MAX_DIVISOR))                                     \
		 ? (MRCC_CFG_TAG | ((sel) & MRCC_REG_MASK) | ((mux) << MRCC_CFG_MUX_SHIFT) |       \
		    (((div) & MRCC_REG_MASK) << MRCC_CFG_DIV_REG_SHIFT) |                          \
		    ((divisor) << MRCC_CFG_DIVISOR_SHIFT))                                         \
		 : MRCC_CFG_INVALID)

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_NXP_MRCC_CLOCK_H_ */
