/*
 * Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief API for querying CPU identity and raw identification registers.
 * @ingroup arch_cpuid
 */

#ifndef ZEPHYR_INCLUDE_ARCH_CPUID_H_
#define ZEPHYR_INCLUDE_ARCH_CPUID_H_

#include <stddef.h>
#include <stdint.h>

#if defined(CONFIG_ARM64)
#include <zephyr/arch/arm64/cpuid.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup arch_cpuid Architectural CPU identification
 * @ingroup io_interfaces
 *
 * Query a CPU's startup snapshot with @kconfig{CONFIG_ARCH_CPUID} enabled.
 * Use arch_proc_id() to identify the current CPU.
 *
 * @since 4.6
 * @version 0.1.0
 * @{
 */

/**
 * @brief Select the CPU executing this query.
 *
 * On SMP systems, the calling thread may migrate between queries.
 * Use an explicit CPU index to query the same CPU across multiple calls.
 */
#define ARCH_CPUID_CPU_CURRENT UINT32_MAX

/**
 * @brief CPU information decoded from stored identification data.
 *
 * Non-NULL name pointers refer to borrowed, immutable strings that remain
 * valid for the lifetime of the running image.
 */
struct arch_cpuid_info {
	uint32_t cpu_index;       /**< Zephyr logical CPU index used for queries. */
	uint64_t hardware_id;     /**< Hardware ID of this CPU. May differ from cpu_index. */
	uint64_t model_id;        /**< Architecture-defined model ID. CPUs may share this ID. */
	const char *core_name;    /**< Model name, or NULL if not recognized. */
	const char *profile_name; /**< Architecture profile, or NULL if not known. */
	const char *vendor_name;  /**< Implementer name, or NULL if not recognized. */
	uint8_t pa_bits;          /**< Physical address width in bits, or zero if unknown. */
#if defined(CONFIG_ARCH_HAS_CPUID_INFO_EXT) || defined(__DOXYGEN__)
	/** Optional architecture-specific fields. See @kconfig{CONFIG_ARCH_HAS_CPUID_INFO_EXT}. */
	struct arch_cpuid_info_ext arch;
#endif
};

/**
 * @brief Retrieve decoded CPU information from the startup snapshot.
 *
 * Requires supervisor mode. Unprivileged calls return -EPERM before argument
 * validation and leave the result storage unchanged.
 *
 * @param cpu_index Zephyr logical CPU index or @ref ARCH_CPUID_CPU_CURRENT.
 * @param[out] info Caller-owned result storage. Must not be NULL.
 *
 * @retval 0 CPU information retrieved, including any unknown fields.
 * @retval -EPERM Caller is an unprivileged thread.
 * @retval -EINVAL Invalid argument.
 * @retval -EAGAIN CPU identification data has not yet been stored.
 */
int arch_cpuid_info_get(uint32_t cpu_index, struct arch_cpuid_info *info);

/** Storage for a raw entry name, including its terminating NUL. */
#define ARCH_CPUID_RAW_NAME_MAX 48U

/** One raw identification entry, owned entirely by the caller. */
struct arch_cpuid_raw {
	char name[ARCH_CPUID_RAW_NAME_MAX]; /**< NUL-terminated architecture-specific identifier. */
	uint64_t value;                     /**< Stored, undecoded register value. */
};

/**
 * @brief Retrieve a raw identification entry from the CPU's startup snapshot.
 *
 * Requires @kconfig{CONFIG_ARCH_CPUID}. Indices enumerate a CPU's stored
 * entries consecutively in an order that is stable for the image lifetime.
 * Architectures may provide named indices for individual registers.
 * ARCH_CPUID_RAW_MAX_COUNT is an upper bound on the number of exported entries.
 * Stop at -ENOENT when fewer entries are available. A zero value is a valid entry.
 * The returned name remains valid independently of later calls.
 *
 * Resolve ARCH_CPUID_CPU_CURRENT once using arch_cpuid_info_get() and use
 * the returned logical CPU index when enumerating, to avoid mixing CPUs after
 * thread migration. Stored entries remain readable after a CPU goes offline.
 *
 * Requires supervisor mode. Unprivileged calls return -EPERM before argument
 * validation. Result storage is unchanged on every error.
 *
 * @param cpu_index Zephyr logical CPU index or @ref ARCH_CPUID_CPU_CURRENT.
 * @param index Zero-based position in the exported raw entry list.
 * @param[out] entry Caller-owned result storage; must not be NULL.
 *
 * @retval 0 Entry retrieved.
 * @retval -EPERM Caller is an unprivileged thread.
 * @retval -EINVAL Invalid CPU index or NULL result pointer.
 * @retval -EAGAIN CPU identification data has not yet been stored.
 * @retval -ENOENT No entry at the requested index.
 */
int arch_cpuid_raw_get(uint32_t cpu_index, size_t index, struct arch_cpuid_raw *entry);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_ARCH_CPUID_H_ */
