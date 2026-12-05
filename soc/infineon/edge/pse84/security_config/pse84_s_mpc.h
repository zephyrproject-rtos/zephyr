/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
 * SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef pse84_s_mpc_h
#define pse84_s_mpc_h
#include <stdbool.h>
#include <stdint.h>

#include <infineon_kconfig.h>
#include <cy_device.h>
#include <cy_mpc.h>

cy_rslt_t cy_mpc_init(void);
int cy_mpc_rram_init(void);

#endif /* #ifndef pse84_s_mpc_h */
