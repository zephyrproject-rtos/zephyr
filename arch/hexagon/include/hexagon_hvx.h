/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_ARCH_HEXAGON_INCLUDE_HEXAGON_HVX_H_
#define ZEPHYR_ARCH_HEXAGON_INCLUDE_HEXAGON_HVX_H_

#include <stdbool.h>
#include <zephyr/kernel.h>

#define HEXAGON_HVX_VLEN 128U

/*
 * Cause 0x16 handler. @p irqs_enabled tells whether the trapping code had
 * interrupts enabled. Returns true if the faulting packet can run again,
 * false if HVX can't be used here and the exception is fatal.
 */
bool z_hexagon_hvx_trap(bool irqs_enabled);

/* Free @p thread's context and saved state, interrupts must be locked */
void z_hexagon_hvx_thread_release(struct k_thread *thread);

/*
 * Set XE for _current. Called from z_hexagon_arch_switch() after _current
 * is the new thread, and when the outermost ISR returns.
 */
void z_hexagon_hvx_switch(void);

/* Turn HVX off for an ISR, so any HVX use in it traps */
void z_hexagon_hvx_isr_enter(void);

/* In hvx_context.S */
void z_hexagon_hvx_save(struct _hvx_context *buf);
void z_hexagon_hvx_restore(const struct _hvx_context *buf);
void z_hexagon_hvx_zero(void);

#endif /* ZEPHYR_ARCH_HEXAGON_INCLUDE_HEXAGON_HVX_H_ */
