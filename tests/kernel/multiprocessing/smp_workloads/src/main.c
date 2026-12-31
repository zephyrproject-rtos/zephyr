/*
 * SPDX-FileCopyrightText: Copyright Felipe Neves <ryukokki.felipe@gmail.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include "workload.h"

/* Owned images are either pinned (no balance) or balanced (no PIN_ONLY). */
BUILD_ASSERT(!IS_ENABLED(CONFIG_SMP_CPU_OWNED_RUNQ) ||
	     IS_ENABLED(CONFIG_SMP_CPU_OWNED_RUNQ_LOAD_BALANCE) !=
		     IS_ENABLED(CONFIG_SCHED_CPU_MASK_PIN_ONLY));

static void check_workload(enum workload kind)
{
	static uint32_t cycles[32];
	uint32_t peak = 0U;
	int rc = run_workload(kind, ARRAY_SIZE(cycles), cycles);

	zassert_ok(rc, "workload failed: %d", rc);
	/* Only correctness gates the test. Cycle counts depend on the platform. */
	for (size_t i = 0U; i < ARRAY_SIZE(cycles); i++) {
		peak = MAX(peak, cycles[i]);
	}
	TC_PRINT("%zu rounds, peak %u cycles\n", ARRAY_SIZE(cycles), peak);
}

ZTEST(smp_workloads, test_local_handoff)
{
	check_workload(HANDOFF_LOCAL);
}

ZTEST(smp_workloads, test_remote_handoff)
{
	check_workload(HANDOFF_REMOTE);
}

ZTEST(smp_workloads, test_rotating_affinity)
{
	check_workload(ROTATE_AFFINITY);
}

ZTEST(smp_workloads, test_equal_priority_yield)
{
	check_workload(YIELD_PAIR);
}

ZTEST(smp_workloads, test_unpinned_rendezvous)
{
	check_workload(RENDEZVOUS);
}

ZTEST(smp_workloads, test_private_state_4k)
{
	check_workload(PRIVATE_4K);
}

ZTEST(smp_workloads, test_private_state_32k)
{
	check_workload(PRIVATE_32K);
}

ZTEST(smp_workloads, test_private_state_256k)
{
	check_workload(PRIVATE_256K);
}

ZTEST(smp_workloads, test_parallel_compute)
{
	check_workload(COMPUTE);
}

ZTEST(smp_workloads, test_asymmetric_oversubscription)
{
	check_workload(ASYMMETRIC);
}

ZTEST(smp_workloads, test_ipi_multicast)
{
	check_workload(IPI_MULTICAST);
}

ZTEST_SUITE(smp_workloads, NULL, NULL, NULL, NULL, NULL);
