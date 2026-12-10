/*
 * Copyright (c) 2026 Process Mission
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef USER_DOMAIN_COMMON_H
#define USER_DOMAIN_COMMON_H

#include <stdbool.h>
#include <stdint.h>

/* Set by a suite before provoking a fault that must be fatal. */
extern volatile bool expect_fault;

extern volatile unsigned int last_fault_reason;
extern volatile uint64_t last_fault_spsr;
extern volatile uint64_t last_fault_far;

#if defined(CONFIG_ARM64)
struct arch_esf;
bool z_arm64_do_demand_paging(struct arch_esf *esf, uint64_t esr, uint64_t far);
#endif

#endif
