/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: Copyright 2026 NXP */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_NXP_MRCC_CLOCK_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_NXP_MRCC_CLOCK_H_

#define MRCC_NO_SEL (-1)
#define MRCC_NO_DIV (-1)

#define MRCC_GATE_BIT_MASK  0x1f
#define MRCC_GATE_REG_SHIFT 5
#define MRCC_REG_MASK       0x1ff

#define MRCC_CFG_TAG           0x80000000U
#define MRCC_CFG_MUX_MASK      0x7
#define MRCC_CFG_MUX_SHIFT     9
#define MRCC_CFG_DIV_REG_SHIFT 12
#define MRCC_CFG_DIVISOR_SHIFT 21
#define MRCC_CFG_DIVISOR_MASK  0x1f
#define MRCC_CFG_MAX_DIVISOR   16

/* Deliberately exceeds the width of one devicetree cell. */
#define MRCC_CFG_INVALID 0x100000000

#define MRCC_REG_VALID(reg)                                                    \
	((reg) > 0 && (reg) <= MRCC_REG_MASK && ((reg) & 3) == 0)

#define MRCC_CLK_GATE(reg, bit)                                                \
	((MRCC_REG_VALID(reg) && (bit) >= 0 &&                                \
	  (bit) <= MRCC_GATE_BIT_MASK) ?                                      \
		 (((reg) << MRCC_GATE_REG_SHIFT) | (bit)) : 0)

#define MRCC_CLK_CFG(sel, mux, div, divisor)                                   \
	((((sel) == MRCC_NO_SEL && (mux) == 0) ||                             \
	  (MRCC_REG_VALID(sel) && (mux) >= 0 &&                               \
	   (mux) <= MRCC_CFG_MUX_MASK)) &&                                    \
	 (((div) == MRCC_NO_DIV && (divisor) == 0) ||                          \
	  (MRCC_REG_VALID(div) && (divisor) >= 1 &&                            \
	   (divisor) <= MRCC_CFG_MAX_DIVISOR)) ?                              \
		 (MRCC_CFG_TAG | ((sel) & MRCC_REG_MASK) |                     \
		  ((mux) << MRCC_CFG_MUX_SHIFT) |                            \
		  (((div) & MRCC_REG_MASK) << MRCC_CFG_DIV_REG_SHIFT) |       \
		  ((divisor) << MRCC_CFG_DIVISOR_SHIFT)) : MRCC_CFG_INVALID)

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_NXP_MRCC_CLOCK_H_ */
