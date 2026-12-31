/*
 * Copyright (c) 2026 Muhammad Waleed Badar
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/drivers/pm_cpu_ops.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(spin_table, CONFIG_PM_CPU_OPS_LOG_LEVEL);

#define NUM_CPUS  ARRAY_SIZE(mpid_table)

/* Sentinel to detect a "spin-table" enable-method */
#define Z_ENABLE_METHOD_spin_table 1

#define CPU_IS_SPIN_TABLE(node_id)                                                                 \
	IS_ENABLED(UTIL_CAT(Z_ENABLE_METHOD_, DT_STRING_TOKEN(node_id, enable_method)))

#define SPIN_TABLE_RELEASE_ADDR(node_id)                                           \
	COND_CODE_1(CPU_IS_SPIN_TABLE(node_id),                                    \
		((((uint64_t)DT_PROP_BY_IDX(node_id, cpu_release_addr, 0) << 32) | \
		  (uint64_t)DT_PROP_BY_IDX(node_id, cpu_release_addr, 1))), (0))

/* Per-CPU MPID, indexed identically to release_addr[] below */
static const uint64_t mpid_table[] = {
	DT_FOREACH_CPU_STATUS_OKAY_SEP(DT_REG_ADDR, (,))};

/* Per-CPU spin-table release address; 0 for CPUs not using spin-table */
static const uint64_t release_addr[] = {
	DT_FOREACH_CPU_STATUS_OKAY_SEP(SPIN_TABLE_RELEASE_ADDR, (,))};

BUILD_ASSERT(ARRAY_SIZE(release_addr) == NUM_CPUS, "mpid_table/release_addr size mismatch");

int pm_cpu_on(unsigned long cpuid, uintptr_t entry_point)
{
	volatile uintptr_t *release;
	uint8_t *release_vaddr;
	uint64_t phys;

	LOG_DBG("Powering on CPU%lu at entry 0x%lx", cpuid, entry_point);

	for (size_t i = 0; i < NUM_CPUS; i++) {
		if (mpid_table[i] != cpuid) {
			continue;
		}

		phys = release_addr[i];
		if (phys == 0) {
			LOG_ERR("CPU%lu has no spin-table release address", cpuid);
			return -ENOTSUP;
		}

		k_mem_map_phys_bare(&release_vaddr, phys, sizeof(uintptr_t),
				    K_MEM_PERM_RW | K_MEM_CACHE_NONE);

		/* A native word: 32-bit ARM boot code waits on 32 bits only */
		release = (volatile uintptr_t *)release_vaddr;
		*release = entry_point;

		/* Unmap power controller registers */
		k_mem_unmap_phys_bare(release_vaddr, sizeof(uintptr_t));

		/* Ensure power-on request completes */
		barrier_dsync_fence_full();

		/* Send event to wake up the target CPU from WFE loop */
		__asm__ volatile("sev" ::: "memory");

		LOG_DBG("Released CPU%lu via physical address 0x%llx", cpuid, phys);
		return 0;
	}

	LOG_ERR("Unknown CPU ID: 0x%lx", cpuid);
	return -EINVAL;
}

int pm_cpu_off(void)
{
	/*
	 * Spin-table defines no standard mechanism for a core to park
	 * itself back into a wakeable state once released.
	 */
	return -ENOTSUP;
}

int pm_system_reset(uint8_t reset_type __unused)
{
	/* No system-level reset call is defined by the spin-table protocol. */
	return -ENOTSUP;
}
