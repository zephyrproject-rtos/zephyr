/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_ARCH_HEXAGON_INCLUDE_KERNEL_ARCH_FUNC_H_
#define ZEPHYR_ARCH_HEXAGON_INCLUDE_KERNEL_ARCH_FUNC_H_

#ifndef _ASMLANGUAGE

#include <zephyr/kernel_structs.h>
#include <zephyr/types.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Stack protection functions */
#ifdef CONFIG_HW_STACK_PROTECTION
extern void z_arch_stack_protection_setup(struct k_thread *thread);
#ifdef CONFIG_USERSPACE
extern void z_hexagon_stack_protect_user_enter(struct k_thread *thread);
#endif
#endif

void z_hexagon_boot_tls_init(char *stack_bottom);

/* GP of the CPU being started, set by z_hexagon_secondary_entry */
extern struct z_hexagon_gp_block *z_hexagon_start_gp_block;

static ALWAYS_INLINE uint32_t *z_hexagon_curr_nested(void)
{
	struct z_hexagon_gp_block *block;

	if (!IS_ENABLED(CONFIG_SMP)) {
		return &_kernel.cpus[0].nested;
	}

	__asm__ volatile("%0 = gp" : "=r"(block));
	return &block->nested;
}

static inline bool arch_is_in_isr(void)
{
	if (!IS_ENABLED(CONFIG_SMP)) {
		return _kernel.cpus[0].nested != 0U;
	}

	return Z_HEXAGON_GP_LOAD(nested) != 0U;
}

/* Thread context switching */
extern void z_hexagon_arch_switch(void *switch_to, void **switched_from);
static ALWAYS_INLINE void arch_switch(void *switch_to, void **switched_from)
{
	z_hexagon_arch_switch(switch_to, switched_from);
}

/* Thread creation */
extern void arch_new_thread(struct k_thread *thread, k_thread_stack_t *stack, char *stack_ptr,
			   k_thread_entry_t entry, void *p1, void *p2, void *p3);

/* Thread abortion */
/* arch_thread_return_value_set is only needed for !CONFIG_USE_SWITCH */

/* Stack pointer manipulation */
extern char *arch_k_thread_stack_buffer(k_thread_stack_t *stack);

#ifndef CONFIG_MULTITHREADING
FUNC_NORETURN void z_hexagon_switch_to_main_no_multithreading(k_thread_entry_t main_entry,
							      void *p1, void *p2, void *p3);

#define ARCH_SWITCH_TO_MAIN_NO_MULTITHREADING z_hexagon_switch_to_main_no_multithreading
#endif /* !CONFIG_MULTITHREADING */

#ifdef __cplusplus
}
#endif

#endif /* _ASMLANGUAGE */

#endif /* ZEPHYR_ARCH_HEXAGON_INCLUDE_KERNEL_ARCH_FUNC_H_ */
