/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Hexagon architecture inline function implementations
 */

#ifndef ZEPHYR_INCLUDE_ARCH_HEXAGON_ARCH_INLINES_H_
#define ZEPHYR_INCLUDE_ARCH_HEXAGON_ARCH_INLINES_H_

#include <stddef.h>
#include <zephyr/kernel_structs.h>

/*
 * Per-CPU data that GP points to on SMP. Kernel code is built with -G0,
 * which leaves GP free, and HVM keeps it per VCPU. The low 6 bits of GP
 * are read-only, hence the alignment. User code can write GP, so
 * USERSPACE on SMP would have to reload it on event entry.
 */
struct z_hexagon_gp_block {
	_cpu_t *cpu;
	struct k_thread *current;
	/* ISR nesting count. _cpu_t.nested is unused on SMP. */
	uint32_t nested;
	/* Zephyr CPU number, not the HVM VCPU id */
	uint32_t id;
} __aligned(64);

extern struct z_hexagon_gp_block z_hexagon_gp_blocks[CONFIG_MP_MAX_NUM_CPUS];

/* Read a GP block field in one load, so a migration can't split it */
#define Z_HEXAGON_GP_LOAD(field)                                                                   \
	({                                                                                         \
		__typeof__(((struct z_hexagon_gp_block *)NULL)->field) _val;                       \
                                                                                                   \
		__asm__ volatile("%0 = memw(gp+#%1)"                                               \
				 : "=r"(_val)                                                      \
				 : "n"(offsetof(struct z_hexagon_gp_block, field)));               \
		_val;                                                                              \
	})

/**
 * @brief Return the current CPU's kernel data.
 *
 * @return Pointer to the current CPU's _cpu_t.
 */
static ALWAYS_INLINE _cpu_t *arch_curr_cpu(void)
{
	if (!IS_ENABLED(CONFIG_SMP)) {
		return &_kernel.cpus[0];
	}

	return Z_HEXAGON_GP_LOAD(cpu);
}

#ifdef CONFIG_ARCH_HAS_CUSTOM_CURRENT_IMPL
static ALWAYS_INLINE struct k_thread *arch_current_thread(void)
{
	return Z_HEXAGON_GP_LOAD(current);
}

static ALWAYS_INLINE void arch_current_thread_set(struct k_thread *thread)
{
	__asm__ volatile("memw(gp+#%0) = %1"
			 :
			 : "n"(offsetof(struct z_hexagon_gp_block, current)), "r"(thread)
			 : "memory");
}
#endif

/**
 * @brief Return the ID of the current CPU.
 *
 * @return Zephyr CPU number, always 0 without SMP.
 */
static ALWAYS_INLINE uint32_t arch_proc_id(void)
{
	if (!IS_ENABLED(CONFIG_SMP)) {
		return 0U;
	}

	return Z_HEXAGON_GP_LOAD(id);
}

/**
 * @brief Return the number of CPUs.
 *
 * @return Number of CPUs on the system.
 */
static ALWAYS_INLINE unsigned int arch_num_cpus(void)
{
	return CONFIG_MP_MAX_NUM_CPUS;
}

#endif /* ZEPHYR_INCLUDE_ARCH_HEXAGON_ARCH_INLINES_H_ */
