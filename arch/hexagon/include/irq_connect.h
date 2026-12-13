/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_ARCH_HEXAGON_INCLUDE_IRQ_CONNECT_H_
#define ZEPHYR_ARCH_HEXAGON_INCLUDE_IRQ_CONNECT_H_

#ifdef CONFIG_GEN_ISR_TABLES

#define ARCH_IRQ_CONNECT(irq_p, priority_p, isr_p, isr_param_p, flags_p)                           \
	Z_ISR_DECLARE(irq_p, 0, isr_p, isr_param_p)

#else /* !CONFIG_GEN_ISR_TABLES */

#define ARCH_IRQ_CONNECT(irq_p, priority_p, isr_p, isr_param_p, flags_p)                           \
	arch_irq_connect_dynamic(irq_p, priority_p, isr_p, isr_param_p, flags_p)

#endif /* CONFIG_GEN_ISR_TABLES */

#define ARCH_IRQ_DIRECT_CONNECT(irq_p, priority_p, isr_p, flags_p)                                 \
	ARCH_IRQ_CONNECT(irq_p, priority_p, isr_p, NULL, flags_p)

#define ARCH_ISR_DIRECT_HEADER()                                                                   \
	do {                                                                                       \
	} while (false)

#define ARCH_ISR_DIRECT_FOOTER(swap) ARG_UNUSED(swap)

#define ARCH_ISR_DIRECT_PM()                                                                       \
	do {                                                                                       \
	} while (false)

#define ARCH_ISR_DIRECT_DECLARE(name)                                                              \
	static inline int name##_body(void);                                                       \
	void name(const void *unused)                                                              \
	{                                                                                          \
		int check_reschedule;                                                              \
                                                                                                   \
		ARG_UNUSED(unused);                                                                \
		ISR_DIRECT_HEADER();                                                               \
		check_reschedule = name##_body();                                                  \
		ISR_DIRECT_FOOTER(check_reschedule);                                               \
	}                                                                                          \
	static inline int name##_body(void)

#endif /* ZEPHYR_ARCH_HEXAGON_INCLUDE_IRQ_CONNECT_H_ */
