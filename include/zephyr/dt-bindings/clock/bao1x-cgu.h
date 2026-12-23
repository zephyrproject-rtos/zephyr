/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_BAO1X_CGU_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_BAO1X_CGU_H_

/* The clocks that the clock generator of the bao1x divides from its top clock */
#define BAO1X_CGU_FCLK   0 /* BIO */
#define BAO1X_CGU_ACLK   1 /* CPU, AXI and SRAM */
#define BAO1X_CGU_HCLK   2 /* AHB, DMA and security engine */
#define BAO1X_CGU_ICLK   3 /* interfaces */
#define BAO1X_CGU_PCLK   4 /* APB, timers and watchdog */
#define BAO1X_CGU_AOCLK  5 /* always-on domain */
#define BAO1X_CGU_PERCLK 6 /* peripherals of the uDMA */
#define BAO1X_CGU_PKECLK 7 /* public key engine, from the second output of the PLL */

/*
 * A gate: a bit of the gate register of the group of ACLK, HCLK, ICLK or PCLK. A set bit
 * lets the clock through.
 */
#define BAO1X_CGU_GATE(clock, bit) (0x100 | ((clock) << 4) | (bit))

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_BAO1X_CGU_H_ */
