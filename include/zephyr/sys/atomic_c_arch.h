/**
 * @file atomic_c_arch.h
 * @brief Architecture-specific atomic operations interface
 *
 * This header documents the functions that must be implemented by
 * architectures when CONFIG_ATOMIC_OPERATIONS_C_ARCH is enabled.
 *
 * IMPORTANT: All implementations must be SMP-safe if CONFIG_SMP is enabled.
 * Simple interrupt disabling is NOT sufficient for SMP configurations.
 *
 * Copyright (c) 2016 Intel Corporation
 * Copyright (c) 2011-2014 Wind River Systems, Inc.
 * Changes from Qualcomm Technologies, Inc. are provided under the following license:
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_SYS_ATOMIC_C_ARCH_H_
#define ZEPHYR_INCLUDE_SYS_ATOMIC_C_ARCH_H_

#include <zephyr/types.h>
#include <zephyr/sys/atomic.h>

#ifdef CONFIG_ATOMIC_OPERATIONS_C_ARCH

/**
 * @brief Atomic compare-and-swap operation
 * @param target Pointer to atomic variable
 * @param old_value Expected current value
 * @param new_value Value to set if comparison succeeds
 * @return 1 if swap occurred, 0 otherwise
 */
extern bool z_impl_atomic_cas(atomic_t *target,
			atomic_val_t old_value,
			atomic_val_t new_value);

/**
 * @brief Atomic pointer compare-and-swap operation
 * @param target Pointer to atomic pointer variable
 * @param old_value Expected current pointer value
 * @param new_value Pointer value to set if comparison succeeds
 * @return 1 if swap occurred, 0 otherwise
 */
extern bool z_impl_atomic_ptr_cas(atomic_ptr_t *target,
				void *old_value,
				void *new_value);

/**
 * @brief Atomic addition operation
 * @param target Pointer to atomic variable
 * @param value Value to add
 * @return Previous value before addition
 */
extern atomic_val_t z_impl_atomic_add(atomic_t *target, atomic_val_t value);

/**
 * @brief Atomic subtraction operation
 * @param target Pointer to atomic variable
 * @param value Value to subtract
 * @return Previous value before subtraction
 */
extern atomic_val_t z_impl_atomic_sub(atomic_t *target, atomic_val_t value);

/**
 * @brief Atomic set operation
 * @param target Pointer to atomic variable
 * @param value New value to set
 * @return Previous value
 */
extern atomic_val_t z_impl_atomic_set(atomic_t *target, atomic_val_t value);

/**
 * @brief Atomic pointer set operation
 * @param target Pointer to atomic pointer variable
 * @param value New pointer value to set
 * @return Previous pointer value
 */
extern void *z_impl_atomic_ptr_set(atomic_ptr_t *target, void *value);

/**
 * @brief Atomic bitwise OR operation
 * @param target Pointer to atomic variable
 * @param value Value to OR with current value
 * @return Previous value before OR operation
 */
extern atomic_val_t z_impl_atomic_or(atomic_t *target, atomic_val_t value);

/**
 * @brief Atomic bitwise XOR operation
 * @param target Pointer to atomic variable
 * @param value Value to XOR with current value
 * @return Previous value before XOR operation
 */
extern atomic_val_t z_impl_atomic_xor(atomic_t *target, atomic_val_t value);

/**
 * @brief Atomic bitwise AND operation
 * @param target Pointer to atomic variable
 * @param value Value to AND with current value
 * @return Previous value before AND operation
 */
extern atomic_val_t z_impl_atomic_and(atomic_t *target, atomic_val_t value);

/**
 * @brief Atomic bitwise NAND operation
 * @param target Pointer to atomic variable
 * @param value Value to NAND with current value
 * @return Previous value before NAND operation
 */
extern atomic_val_t z_impl_atomic_nand(atomic_t *target, atomic_val_t value);

/**
 * @brief Atomic read operation
 * @param target Pointer to atomic variable
 * @return Current value
 */
extern atomic_val_t atomic_get(const atomic_t *target);

/**
 * @brief Atomic pointer read operation
 * @param target Pointer to atomic pointer variable
 * @return Current pointer value
 */
extern void *atomic_ptr_get(const atomic_ptr_t *target);

#endif /* CONFIG_ATOMIC_OPERATIONS_C_ARCH */

#endif /* ZEPHYR_INCLUDE_SYS_ATOMIC_C_ARCH_H_ */
