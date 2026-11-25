/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/devicetree.h>
#include <zephyr/sys/barrier.h>
#include <kernel_internal.h>
#include <kernel_arch_func.h>
#include <hexagon_vm.h>

BUILD_ASSERT(CONFIG_MP_MAX_NUM_CPUS <= HEXAGON_VM_MAX_VCPUS, "more CPUs than HVM VCPUs");
BUILD_ASSERT(CONFIG_MP_MAX_NUM_CPUS <= DT_CHILD_NUM_STATUS_OKAY(DT_PATH(cpus)),
	     "more CPUs than devicetree cpu nodes");

#ifdef CONFIG_SMP
struct z_hexagon_gp_block z_hexagon_gp_blocks[CONFIG_MP_MAX_NUM_CPUS];
struct z_hexagon_gp_block *z_hexagon_start_gp_block;
#endif

static struct {
	arch_cpustart_t fn;
	void *arg;
	char *stack;
} start_args;

FUNC_NORETURN void z_hexagon_secondary_entry(void);
FUNC_NORETURN void z_hexagon_secondary_c(void);

#ifdef CONFIG_SMP
int arch_smp_init(void)
{
	return 0;
}
#endif

void arch_cpu_start(int cpu_num, k_thread_stack_t *stack, int sz, arch_cpustart_t fn, void *arg)
{
	char *top = (char *)ROUND_DOWN((uintptr_t)K_KERNEL_STACK_BUFFER(stack) + sz,
				       ARCH_STACK_PTR_ALIGN);

	start_args.fn = fn;
	start_args.arg = arg;
	start_args.stack = K_KERNEL_STACK_BUFFER(stack);
	if (IS_ENABLED(CONFIG_SMP)) {
		z_hexagon_start_gp_block = &z_hexagon_gp_blocks[cpu_num];
		z_hexagon_start_gp_block->cpu = &_kernel.cpus[cpu_num];
		z_hexagon_start_gp_block->id = (uint32_t)cpu_num;
	}

	barrier_dmem_fence_full();

	if (hexagon_vm_start(z_hexagon_secondary_entry, top) < 0) {
		printk("vmstart failed for CPU %d\n", cpu_num);
		k_panic();
	}
}

FUNC_NORETURN FUNC_NO_STACK_PROTECTOR void z_hexagon_secondary_c(void)
{
	if (IS_ENABLED(CONFIG_THREAD_LOCAL_STORAGE)) {
		z_hexagon_boot_tls_init(start_args.stack);
	}

	start_args.fn(start_args.arg);
	CODE_UNREACHABLE;
}
