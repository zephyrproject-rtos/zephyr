/*
 * Copyright (c) 2023, 2024 Arm Limited (or its affiliates).
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel/thread_stack.h>
#include <zephyr/kernel.h>
#include <zephyr/arch/arm/cortex_a_r/lib_helpers.h>
#include <zephyr/arch/cache.h>
#include <zephyr/drivers/interrupt_controller/gic.h>
#include <zephyr/drivers/pm_cpu_ops.h>
#include <ipi.h>
#include "boot.h"
#include <zephyr/toolchain/gcc.h>
#include <zephyr/platform/hooks.h>

#define INV_MPID	UINT32_MAX

#define SGI_SCHED_IPI	0
#define SGI_MMCFG_IPI	1
#define SGI_FPU_IPI	2

K_KERNEL_STACK_ARRAY_DECLARE(z_interrupt_stacks,
				   CONFIG_MP_MAX_NUM_CPUS,
				   CONFIG_ISR_STACK_SIZE);

K_KERNEL_STACK_ARRAY_DECLARE(z_arm_fiq_stack,
			    CONFIG_MP_MAX_NUM_CPUS,
			    CONFIG_ARMV7_FIQ_STACK_SIZE);

K_KERNEL_STACK_ARRAY_DECLARE(z_arm_abort_stack,
			    CONFIG_MP_MAX_NUM_CPUS,
			    CONFIG_ARMV7_EXCEPTION_STACK_SIZE);

K_KERNEL_STACK_ARRAY_DECLARE(z_arm_undef_stack,
			    CONFIG_MP_MAX_NUM_CPUS,
			    CONFIG_ARMV7_EXCEPTION_STACK_SIZE);

K_KERNEL_STACK_ARRAY_DECLARE(z_arm_svc_stack,
			    CONFIG_MP_MAX_NUM_CPUS,
			    CONFIG_ARMV7_SVC_STACK_SIZE);

K_KERNEL_STACK_ARRAY_DECLARE(z_arm_sys_stack,
			    CONFIG_MP_MAX_NUM_CPUS,
			    CONFIG_ARMV7_SVC_STACK_SIZE);

#if DT_HAS_CHOSEN(zephyr_primary_cpu)
/*
 * A waiting core writes mpid with its data cache off. Keep the boot parameters
 * in cache lines of their own, so that no other data written by the primary
 * core shares them and writes a stale copy back over them.
 */
#if defined(CONFIG_DCACHE_LINE_SIZE) && (CONFIG_DCACHE_LINE_SIZE > 0)
#define BOOT_PARAMS_ALIGN CONFIG_DCACHE_LINE_SIZE
#else
#define BOOT_PARAMS_ALIGN 64
#endif
#define BOOT_PARAMS_ATTR __aligned(BOOT_PARAMS_ALIGN)
#else
#define BOOT_PARAMS_ATTR
#endif

struct BOOT_PARAMS_ATTR boot_params {
	uint32_t mpid;
	char *irq_sp;
	char *fiq_sp;
	char *abt_sp;
	char *udf_sp;
	char *svc_sp;
	char *sys_sp;
	uint8_t voting[CONFIG_MP_MAX_NUM_CPUS];
	arch_cpustart_t fn;
	void *arg;
	int cpu_num;
};

/* Offsets used in reset.S */
BUILD_ASSERT(offsetof(struct boot_params, mpid) == BOOT_PARAM_MPID_OFFSET);
BUILD_ASSERT(offsetof(struct boot_params, irq_sp) == BOOT_PARAM_IRQ_SP_OFFSET);
BUILD_ASSERT(offsetof(struct boot_params, fiq_sp) == BOOT_PARAM_FIQ_SP_OFFSET);
BUILD_ASSERT(offsetof(struct boot_params, abt_sp) == BOOT_PARAM_ABT_SP_OFFSET);
BUILD_ASSERT(offsetof(struct boot_params, udf_sp) == BOOT_PARAM_UDF_SP_OFFSET);
BUILD_ASSERT(offsetof(struct boot_params, svc_sp) == BOOT_PARAM_SVC_SP_OFFSET);
BUILD_ASSERT(offsetof(struct boot_params, sys_sp) == BOOT_PARAM_SYS_SP_OFFSET);
BUILD_ASSERT(offsetof(struct boot_params, voting) == BOOT_PARAM_VOTING_OFFSET);

#if DT_HAS_CHOSEN(zephyr_primary_cpu)
BUILD_ASSERT(DT_SAME_NODE(DT_PARENT(DT_CHOSEN(zephyr_primary_cpu)), DT_PATH(cpus)) &&
		     DT_NODE_HAS_STATUS_OKAY(DT_CHOSEN(zephyr_primary_cpu)),
	     "zephyr,primary-cpu must be an enabled CPU node");

/*
 * Not initialized: a waiting core sets mpid to -1 itself (reset.S), and on an
 * XIP image it is read before z_prep_c() could initialize it.
 */
volatile struct boot_params __noinit arm_cpu_boot_params;
#else
volatile struct boot_params arm_cpu_boot_params = {
	.mpid = -1,
	.irq_sp = (char *)z_interrupt_stacks[0] + K_KERNEL_STACK_RESERVED + CONFIG_ISR_STACK_SIZE,
	.fiq_sp =
		(char *)z_arm_fiq_stack[0] + K_KERNEL_STACK_RESERVED + CONFIG_ARMV7_FIQ_STACK_SIZE,
	.abt_sp = (char *)z_arm_abort_stack[0] + K_KERNEL_STACK_RESERVED +
		  CONFIG_ARMV7_EXCEPTION_STACK_SIZE,
	.udf_sp = (char *)z_arm_undef_stack[0] + K_KERNEL_STACK_RESERVED +
		  CONFIG_ARMV7_EXCEPTION_STACK_SIZE,
	.svc_sp =
		(char *)z_arm_svc_stack[0] + K_KERNEL_STACK_RESERVED + CONFIG_ARMV7_SVC_STACK_SIZE,
	.sys_sp =
		(char *)z_arm_sys_stack[0] + K_KERNEL_STACK_RESERVED + CONFIG_ARMV7_SYS_STACK_SIZE,
};
#endif

const uint32_t cpu_node_list[] = {
	DT_FOREACH_CPU_STATUS_OKAY_SEP(DT_REG_ADDR, (,))};

/* cpu_map saves the mapping of core id and mpid */
static uint32_t cpu_map[CONFIG_MP_MAX_NUM_CPUS] = {
	[0 ... (CONFIG_MP_MAX_NUM_CPUS - 1)] = INV_MPID
};

#ifdef CONFIG_ARM_MPU
extern int z_arm_mpu_init(void);
extern int z_arm_configure_static_mpu_regions(void);
#elif defined(CONFIG_ARM_AARCH32_MMU)
extern int z_arm_mmu_init(bool is_primary_core);
#endif

/*
 * Publish the MPID of the core to start: the waiting core leaves reset.S once
 * it reads its own MPID.
 */
static void publish_boot_mpid(uint32_t mpid)
{
	arm_cpu_boot_params.mpid = mpid;

#ifdef CONFIG_DCACHE
	/*
	 * The secondary core starts with the MMU and the data cache disabled, so
	 * the parameters have to reach the point of coherency before it is
	 * released. CONFIG_DCACHE=n leaves the data cache off, so no maintenance
	 * is needed.
	 */
	if (arch_dcache_flush_range((void *)&arm_cpu_boot_params, sizeof(arm_cpu_boot_params)) !=
	    0) {
		printk("Failed to clean the boot parameters to memory\n");
		k_panic();
	}
#endif

	/*
	 * Guarantees completion of the cache flush above; with the data cache
	 * disabled it is the only thing ordering the mpid store before the
	 * secondary core is released.
	 */
	barrier_dsync_fence_full();
}

/* Called from Zephyr initialization */
void arch_cpu_start(int cpu_num, k_thread_stack_t *stack, int sz, arch_cpustart_t fn, void *arg)
{
	int cpu_count, i, j;
	uint32_t cpu_mpid = 0;
	uint32_t primary_core_mpid;

	/* Now it is on primary core */
	__ASSERT(arch_curr_cpu()->id == 0, "");
	primary_core_mpid = MPIDR_TO_CORE(GET_MPIDR());

	cpu_count = ARRAY_SIZE(cpu_node_list);
	__ASSERT(cpu_count == CONFIG_MP_MAX_NUM_CPUS,
		 "The count of CPU Cores nodes in dts is not equal to CONFIG_MP_MAX_NUM_CPUS\n");

	for (i = 0, j = 0; i < cpu_count; i++) {
		if (cpu_node_list[i] == primary_core_mpid) {
			continue;
		}
		if (j == cpu_num - 1) {
			cpu_mpid = cpu_node_list[i];
			break;
		}
		j++;
	}
	if (i == cpu_count) {
		printk("Can't find CPU Core %d from dts and failed to boot it\n", cpu_num);
		return;
	}

	/* Pass stack address to secondary core */
	arm_cpu_boot_params.irq_sp = K_KERNEL_STACK_BUFFER(stack) + sz;
	arm_cpu_boot_params.fiq_sp = K_KERNEL_STACK_BUFFER(z_arm_fiq_stack[cpu_num])
				     + CONFIG_ARMV7_FIQ_STACK_SIZE;
	arm_cpu_boot_params.abt_sp = K_KERNEL_STACK_BUFFER(z_arm_abort_stack[cpu_num])
				     + CONFIG_ARMV7_EXCEPTION_STACK_SIZE;
	arm_cpu_boot_params.udf_sp = K_KERNEL_STACK_BUFFER(z_arm_undef_stack[cpu_num])
				     + CONFIG_ARMV7_EXCEPTION_STACK_SIZE;
	arm_cpu_boot_params.svc_sp = K_KERNEL_STACK_BUFFER(z_arm_svc_stack[cpu_num])
				     + CONFIG_ARMV7_SVC_STACK_SIZE;
	arm_cpu_boot_params.sys_sp = K_KERNEL_STACK_BUFFER(z_arm_sys_stack[cpu_num])
				     + CONFIG_ARMV7_SYS_STACK_SIZE;

	arm_cpu_boot_params.fn = fn;
	arm_cpu_boot_params.arg = arg;
	arm_cpu_boot_params.cpu_num = cpu_num;

	/* we need the barrier here to make sure the above changes to
	 * arm_cpu_boot_params are completed before we set the mpid
	 */
	barrier_dsync_fence_full();

	/* store mpid last as this is our synchronization point */
	publish_boot_mpid(cpu_mpid);

#ifdef CONFIG_PM_CPU_OPS
	/*
	 * Platforms that hold secondaries powered off until requested need
	 * explicit power-on.
	 */
	if (pm_cpu_on(cpu_mpid, (uintptr_t)&__start)) {
		printk("Failed to boot secondary CPU core %d (MPID:%#x)\n",
			cpu_num, cpu_mpid);
		k_panic();
	}
#endif

	/* Wait secondary cores up, see arch_secondary_cpu_init */
	while (arm_cpu_boot_params.fn) {
#if DT_HAS_CHOSEN(zephyr_primary_cpu)
		/*
		 * The core sets mpid to -1 when it starts, which may be after
		 * the store above: publish again until it answers.
		 */
		publish_boot_mpid(cpu_mpid);
#else
		wfe();
#endif
	}

	cpu_map[cpu_num] = cpu_mpid;

	printk("Secondary CPU core %d (MPID:%#x) is up\n", cpu_num, cpu_mpid);
}

/* the C entry of secondary cores */
void arch_secondary_cpu_init(void)
{
	int cpu_num = arm_cpu_boot_params.cpu_num;
	arch_cpustart_t fn;
	void *arg;

	__ASSERT(arm_cpu_boot_params.mpid == MPIDR_TO_CORE(GET_MPIDR()), "");

	/* Initialize tpidrro_el0 with our struct _cpu instance address */
	write_tpidruro((uintptr_t)&_kernel.cpus[cpu_num]);

#ifdef CONFIG_ARM_MPU

	/*! TODO: Unify mpu and mmu initialization function
	 *  \todo Unify mpu and mmu initialization function
	 */
	if (z_arm_mpu_init() != 0) {
		/* Do not enable an invalid MPU configuration. */
		k_fatal_halt(K_ERR_KERNEL_PANIC);
	}
	if (z_arm_configure_static_mpu_regions() != 0) {
		k_fatal_halt(K_ERR_KERNEL_PANIC);
	}
#elif defined(CONFIG_ARM_AARCH32_MMU)
	z_arm_mmu_init(false);
#endif

#ifdef CONFIG_SMP
	arm_gic_secondary_init();

	irq_enable(SGI_SCHED_IPI);

	/*! TODO: FPU irq
	 *  \todo FPU irq
	 */
#endif

	soc_per_core_init_hook();

	fn = arm_cpu_boot_params.fn;
	arg = arm_cpu_boot_params.arg;
	barrier_dsync_fence_full();

	/*
	 * Secondary core clears .fn to announce its presence.
	 * Primary core is polling for this. We no longer own
	 * arm_cpu_boot_params afterwards.
	 */
	arm_cpu_boot_params.fn = NULL;
	barrier_dsync_fence_full();

	sev();

	fn(arg);
}

#ifdef CONFIG_SMP

static void send_ipi(unsigned int ipi, uint32_t cpu_bitmap)
{
	uint32_t mpidr = MPIDR_TO_CORE(GET_MPIDR());

	/*
	 * Send SGI to all cores except itself
	 */
	unsigned int num_cpus = arch_num_cpus();

	for (int i = 0; i < num_cpus; i++) {
		if ((cpu_bitmap & BIT(i)) == 0) {
			continue;
		}

		uint32_t target_mpidr = cpu_map[i];
		uint8_t aff0;

		if (mpidr == target_mpidr || target_mpidr == INV_MPID) {
			continue;
		}

		aff0 = MPIDR_AFFLVL(target_mpidr, 0);
		gic_raise_sgi(ipi, (uint64_t)target_mpidr, 1 << aff0);
	}
}

void sched_ipi_handler(const void *unused)
{
	ARG_UNUSED(unused);

	z_sched_ipi();
}

void arch_sched_broadcast_ipi(void)
{
	send_ipi(SGI_SCHED_IPI, IPI_ALL_CPUS_MASK);
}

void arch_sched_directed_ipi(uint32_t cpu_bitmap)
{
	send_ipi(SGI_SCHED_IPI, cpu_bitmap);
}

int arch_smp_init(void)
{
	cpu_map[0] = MPIDR_TO_CORE(GET_MPIDR());

	/*
	 * SGI0 is use for sched ipi, this might be changed to use Kconfig
	 * option
	 */
	IRQ_CONNECT(SGI_SCHED_IPI, IRQ_DEFAULT_PRIORITY, sched_ipi_handler, NULL, 0);
	irq_enable(SGI_SCHED_IPI);

	return 0;
}

#endif
