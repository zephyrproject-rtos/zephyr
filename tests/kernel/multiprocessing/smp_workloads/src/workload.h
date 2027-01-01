/*
 * SPDX-FileCopyrightText: Copyright Felipe Neves <ryukokki.felipe@gmail.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TESTS_KERNEL_MULTIPROCESSING_SMP_WORKLOADS_WORKLOAD_H_
#define TESTS_KERNEL_MULTIPROCESSING_SMP_WORKLOADS_WORKLOAD_H_

#include <zephyr/kernel.h>

enum workload {
	HANDOFF_LOCAL,
	HANDOFF_REMOTE,
	ROTATE_AFFINITY,
	YIELD_PAIR,
	RENDEZVOUS,
	PRIVATE_4K,
	PRIVATE_32K,
	PRIVATE_256K,
	COMPUTE,
	ASYMMETRIC,
	IPI_MULTICAST,
};

/* Runs are serialized. The caller owns one cycle count per completed round. */
int run_workload(enum workload kind, uint32_t rounds, uint32_t *cycles);

#endif /* TESTS_KERNEL_MULTIPROCESSING_SMP_WORKLOADS_WORKLOAD_H_ */
