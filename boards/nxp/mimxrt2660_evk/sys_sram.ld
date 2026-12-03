/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#define SYS_SRAM DT_NODELABEL(sys_sram)

#if DT_NODE_EXISTS(SYS_SRAM) && \
	(DT_SAME_NODE(DT_CHOSEN(zephyr_sram), SYS_SRAM) || !DT_NODE_HAS_STATUS_OKAY(SYS_SRAM))
#define ASSERT_BANK_EMPTY(node) \
	ASSERT(SIZEOF(LINKER_DT_NODE_REGION_NAME_TOKEN(node)) == 0, \
	       "Cannot allocate bank sections when sys_sram is chosen or disabled")
#define CHECK_BANK(node) \
	IF_ENABLED(DT_NODE_HAS_COMPAT(node, zephyr_memory_region), (ASSERT_BANK_EMPTY(node)))
DT_FOREACH_CHILD_STATUS_OKAY(SYS_SRAM, CHECK_BANK)
#endif
