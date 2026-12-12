/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_ARCH_HEXAGON_INCLUDE_HEXAGON_ASM_CPU_H_
#define ZEPHYR_ARCH_HEXAGON_INCLUDE_HEXAGON_ASM_CPU_H_

#ifdef _ASMLANGUAGE

#include <offsets_short.h>

.macro LOAD_CURR_CPU rd
#ifdef CONFIG_SMP
	\rd = memw(gp+#__struct_z_hexagon_gp_block_cpu_OFFSET)
#else
	\rd = ##_kernel
	\rd = add(\rd, #___kernel_t_cpus_OFFSET)
#endif
.endm

.macro LOAD_CURRENT rd
#ifdef CONFIG_SMP
	\rd = memw(gp+#__struct_z_hexagon_gp_block_current_OFFSET)
#else
	\rd = ##_kernel
	\rd = memw(\rd+#(___kernel_t_cpus_OFFSET + ___cpu_t_current_OFFSET))
#endif
.endm

#endif /* _ASMLANGUAGE */

#endif /* ZEPHYR_ARCH_HEXAGON_INCLUDE_HEXAGON_ASM_CPU_H_ */
