/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Xiaomi Corporation
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef NATIVE_SIM_DUAL_STACK_HOST_H_
#define NATIVE_SIM_DUAL_STACK_HOST_H_

#include <stdbool.h>
#include <stdint.h>

#include "nsi_utils.h"

__hostcall bool probe_pthread_stack(uintptr_t *host_address);

#endif /* NATIVE_SIM_DUAL_STACK_HOST_H_ */
