/*
 * Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Zephyr port of the CPC kernel objects (see port/silabs/inc/sli_cpc_kernel_types.h).
 */

#ifndef SLI_CPC_KERNEL_TYPES_H
#define SLI_CPC_KERNEL_TYPES_H

#include <zephyr/kernel.h>

typedef struct k_mutex sli_cpc_mutex_t;

typedef struct k_sem sli_cpc_sem_t;

typedef struct {
	K_KERNEL_STACK_MEMBER(stack, CONFIG_SILABS_CPC_THREAD_STACK_SIZE);
	struct k_thread thread;
} sli_cpc_thread_t;

#endif /* SLI_CPC_KERNEL_TYPES_H */
