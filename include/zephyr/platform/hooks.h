/*
 * Copyright (c) 2024 Intel Corporation
 * Copyright (c) 2026 Aerlync Labs, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef ZEPHYR_INCLUDE_PLATFORM_HOOKS_H_
#define ZEPHYR_INCLUDE_PLATFORM_HOOKS_H_

/**
 * @file
 * @brief SoC and Board hooks
 *
 * This header file contains function prototypes for the interfaces between
 * Zephyr's architecture and initialization code and SoC/board-specific logic
 * that resides under boards/ and soc/
 *
 * @note These are all standard SoC and board interfaces that are exported from
 * SoC/board-specific logic to OS internal logic. These should never be accessed
 * directly from application code but may be freely used within the OS.
 */

#if defined(CONFIG_SOC_EARLY_RESET_HOOK) || defined(__DOXYGEN__)
/**
 * @brief SoC hook executed before data RAM initialization, at the beginning
 * of the reset vector.
 *
 * This hook is implemented by the SoC and can be used to perform any
 * SoC-specific initialization. Refer to :kconfig:option:`SOC_EARLY_RESET_HOOK`
 * and relevant architecture zephyr-rtos startup implementation for more details.
 */
void soc_early_reset_hook(void);
#else
#define soc_early_reset_hook() do { } while (0)
#endif

#if defined(CONFIG_SOC_RESET_HOOK) || defined(__DOXYGEN__)
/**
 * @brief SoC hook executed at the beginning of the reset vector.
 *
 * This hook is implemented by the SoC and can be used to perform any
 * SoC-specific initialization.
 */
void soc_reset_hook(void);
#else
#define soc_reset_hook() do { } while (0)
#endif

#if defined(CONFIG_SELF_TEST_STARTUP_HOOK) || defined(__DOXYGEN__)
/**
 * @brief Self-test start-up hook, called before the C runtime is set up.
 *
 * Called on Cortex-M from the reset path after soc_reset_hook() and after interrupts are masked at
 * the default priority, before z_prep_c(). The application provides it. It may only use local
 * variables, constant data and noinit memory, and runs on the initial main stack.
 *
 * If it does not return 0, the reset path stops in an endless loop with interrupts masked and
 * Zephyr does not start. Put the outputs in their safe state before returning a failure. A running
 * watchdog still resets the device.
 *
 * An NMI during the hook or in the endless loop stops the CPU in a loop that sleeps on WFI. With
 * CONFIG_RUNTIME_NMI the NMI handler is called through a pointer in .data, so this does not hold
 * while a RAM test in the hook has overwritten that pointer.
 *
 * @return 0 to start Zephyr, any other value to stop.
 */
int self_test_startup_hook(void);
#endif

#if defined(CONFIG_SOC_PREP_HOOK) || defined(__DOXYGEN__)
/**
 * @brief SoC hook executed after the reset vector.
 *
 * This hook is implemented by the SoC and can be used to perform any
 * SoC-specific initialization.
 */
void soc_prep_hook(void);
#else
#define soc_prep_hook() do { } while (0)
#endif

#if defined(CONFIG_SOC_EARLY_INIT_HOOK) || defined(__DOXYGEN__)
/**
 * @brief SoC hook executed before the kernel and devices are initialized.
 *
 * This hook is implemented by the SoC and can be used to perform any
 * SoC-specific initialization.
 */
void soc_early_init_hook(void);
#else
#define soc_early_init_hook() do { } while (0)
#endif

#if defined(CONFIG_SOC_LATE_INIT_HOOK) || defined(__DOXYGEN__)
/**
 * @brief SoC hook executed after the kernel and devices are initialized.
 *
 * This hook is implemented by the SoC and can be used to perform any
 * SoC-specific initialization.
 */
void soc_late_init_hook(void);
#else
#define soc_late_init_hook() do { } while (0)
#endif

#if defined(CONFIG_SOC_PER_CORE_INIT_HOOK) || defined(__DOXYGEN__)
/**
 * @brief SoC per-core initialization
 *
 * This hook is implemented by the SoC and can be used to perform any
 * SoC-specific per-core initialization
 */
void soc_per_core_init_hook(void);
#else
#define soc_per_core_init_hook() do { } while (0)
#endif

#if defined(CONFIG_SOC_FATAL_CPU_PARK_HOOK) || defined(__DOXYGEN__)
/**
 * @brief SoC hook executed on a CPU parked after a fatal error.
 *
 * This hook is implemented by the SoC and can be used to perform any
 * SoC-specific sequence on a CPU that is parked because another CPU is
 * halting the system, for example to enter a custom low-power state.
 *
 * It is called with interrupts locked, after the CPU has been counted as
 * parked, from an exception handler, a thread, or the scheduler IPI handler.
 * It must not assume a particular context and must not leave interrupts
 * unlocked.
 *
 * The CPU halting the system keeps running while this hook does, so the hook
 * must not:
 * - perform a blocking operation,
 * - wait for a lock the halting CPU may hold, for instance after a fault
 *   inside a critical section,
 * - hold a lock when it returns or enters a low-power state.
 *
 * If it returns, the CPU spins in the default park loop.
 */
void soc_fatal_cpu_park_hook(void);
#else
#define soc_fatal_cpu_park_hook() do { } while (0)
#endif

#if defined(CONFIG_SOC_SPURIOUS_IRQ_HOOK) || defined(__DOXYGEN__)
/**
 * @brief SoC hook executed on a spurious interrupt.
 *
 * This hook is implemented by the SoC and is called after the spurious
 * interrupt has been logged and before the fatal error is raised.
 */
void soc_spurious_irq_hook(void);
#else
#define soc_spurious_irq_hook() do { } while (0)
#endif

#if defined(CONFIG_BOARD_EARLY_INIT_HOOK) || defined(__DOXYGEN__)
/**
 * @brief Board hook executed before the kernel starts.
 *
 * This is called before the kernel has started. This hook
 * is implemented by the board and can be used to perform any board-specific
 * initialization.
 */
void board_early_init_hook(void);
#else
#define board_early_init_hook() do { } while (0)
#endif

#if defined(CONFIG_BOARD_LATE_INIT_HOOK) || defined(__DOXYGEN__)
/**
 * @brief Board hook executed after the kernel starts.
 *
 * This is called after the kernel has started, but before the main function is
 * called. This hook is implemented by the board and can be used to perform
 * any board-specific initialization.
 */
void board_late_init_hook(void);
#else
#define board_late_init_hook() do { } while (0)
#endif

#endif /* ZEPHYR_INCLUDE_PLATFORM_HOOKS_H_ */
