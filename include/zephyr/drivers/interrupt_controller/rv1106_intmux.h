/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_INTERRUPT_CONTROLLER_RV1106_INTMUX_H_
#define ZEPHYR_INCLUDE_DRIVERS_INTERRUPT_CONTROLLER_RV1106_INTMUX_H_

#ifdef __cplusplus
extern "C" {
#endif

/* All functions take a Zephyr-encoded third-level IRQ. */
void rv1106_intmux_irq_enable(unsigned int irq);
void rv1106_intmux_irq_disable(unsigned int irq);
int rv1106_intmux_irq_is_enabled(unsigned int irq);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_INTERRUPT_CONTROLLER_RV1106_INTMUX_H_ */
