/*
 * SPDX-FileCopyrightText: Copyright (C) 2023, Syntacore Ltd.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Adapted from psk-sc's SCR IPIC interface for Zephyr multilevel IRQs.
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_INTERRUPT_CONTROLLER_RISCV_IPIC_H_
#define ZEPHYR_INCLUDE_DRIVERS_INTERRUPT_CONTROLLER_RISCV_IPIC_H_

#ifdef __cplusplus
extern "C" {
#endif

/* All functions take a Zephyr-encoded second-level IRQ. */
void riscv_ipic_irq_enable(unsigned int irq);
void riscv_ipic_irq_disable(unsigned int irq);
int riscv_ipic_irq_is_enabled(unsigned int irq);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_INTERRUPT_CONTROLLER_RISCV_IPIC_H_ */
