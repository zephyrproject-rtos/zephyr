/*
 * Copyright (c) 2019 Carlo Caione <ccaione@baylibre.com<
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Private kernel definitions (ARM64)
 *
 * This file contains private kernel function definitions and various
 * other definitions for the ARM Cortex-A processor architecture family.
 *
 * This file is also included by assembly language files which must #define
 * _ASMLANGUAGE before including this header file.  Note that kernel
 * assembly source files obtains structure offset values via "absolute symbols"
 * in the offsets.o module.
 */

#ifndef ZEPHYR_ARCH_ARM64_INCLUDE_KERNEL_ARCH_FUNC_H_
#define ZEPHYR_ARCH_ARM64_INCLUDE_KERNEL_ARCH_FUNC_H_

#include <kernel_arch_data.h>

#include <zephyr/platform/hooks.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef _ASMLANGUAGE

static ALWAYS_INLINE void arch_kernel_init(void)
{
	soc_per_core_init_hook();
}

static inline void arch_switch(void *switch_to, void **switched_from)
{
	extern void z_arm64_context_switch(struct k_thread *new_thread,
					   struct k_thread *old);
	struct k_thread *new_thread = switch_to;
	struct k_thread *old = CONTAINER_OF(switched_from, struct k_thread,
					    switch_handle);

	z_arm64_context_switch(new_thread, old);
}

extern void z_arm64_fatal_error(unsigned int reason, struct arch_esf *esf);
extern void z_arm64_sync_exc_fatal(unsigned int reason, struct arch_esf *esf);
extern void z_arm64_set_ttbr0(uint64_t ttbr0);
extern void z_arm64_mem_cfg_ipi(void);

#ifdef CONFIG_FPU_SHARING
static ALWAYS_INLINE uint64_t z_arm64_fpu_access_read(void)
{
	if (IS_ENABLED(CONFIG_ARM64_KERNEL_EL2)) {
		return (read_cptr_el2() & CPTR_TFP_BIT) != 0U ? 0U : CPACR_EL1_FPEN;
	}

	return read_cpacr_el1();
}

static ALWAYS_INLINE void z_arm64_fpu_access_write(uint64_t cpacr)
{
	if (IS_ENABLED(CONFIG_ARM64_KERNEL_EL2)) {
		uint64_t cptr = read_cptr_el2() & ~CPTR_TFP_BIT;

		write_cptr_el2((cpacr & CPACR_EL1_FPEN) != 0U ? cptr : cptr | CPTR_TFP_BIT);
	} else {
		write_cpacr_el1(cpacr);
	}
}

void arch_flush_local_fpu(void);
void arch_flush_fpu_ipi(unsigned int cpu);
#endif

struct z_arm64_fp_context;
void z_arm64_fpu_guest_prepare(struct z_arm64_fp_context *guest);
void z_arm64_fpu_guest_discard(struct z_arm64_fp_context *guest);

#ifdef CONFIG_ARM64_SAFE_EXCEPTION_STACK
void z_arm64_safe_exception_stack_init(void);
#endif

#ifdef CONFIG_SMP
int z_arm64_cpu_id_get(uint64_t mpidr);
#endif

void z_arm64_zvisor_cpu_probe(void);
void z_arm64_zvisor_ipi(unsigned int cpu);

#ifdef CONFIG_DEBUG_COREDUMP_SMP_FREEZE_CPUS
/*
 * arch_coredump_freeze_other_cpus()/arch_coredump_thaw_other_cpus() are the
 * generic hooks (declared in kernel_arch_interface.h) implemented in smp.c.
 *
 * Retrieve the raw live snapshot captured for the given CPU index.
 * Returns false if that CPU was never successfully frozen (self, never
 * booted, or timed out) -- in which case *esf, *sp and *thread are left
 * untouched. *sp is the pre-interrupt stack pointer computed at capture
 * time; it is NOT simply (*esf + sizeof(**esf)), since *esf points into
 * this snapshot's own storage, not the original stack.
 */
bool arm64_coredump_freeze_get_snapshot(unsigned int cpu,
					 const struct arch_esf **esf,
					 uintptr_t *sp,
					 struct k_thread **thread);
#endif /* CONFIG_DEBUG_COREDUMP_SMP_FREEZE_CPUS */

#endif /* _ASMLANGUAGE */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_ARCH_ARM64_INCLUDE_KERNEL_ARCH_FUNC_H_ */
