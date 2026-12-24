/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Hexagon MMU page table usage and state held in kernel objects
 */

#ifndef ZEPHYR_INCLUDE_ARCH_HEXAGON_MMU_H_
#define ZEPHYR_INCLUDE_ARCH_HEXAGON_MMU_H_

#ifndef _ASMLANGUAGE

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/util_macro.h>

/* arch_page_info_get() flags */
#define ARCH_DATA_PAGE_LOADED     BIT(0)
#define ARCH_DATA_PAGE_ACCESSED   BIT(1)
#define ARCH_DATA_PAGE_DIRTY      BIT(2)
#define ARCH_DATA_PAGE_NOT_MAPPED BIT(3)

/* Backing store locations of anonymous pages never paged in */
#define ARCH_UNPAGED_ANON_ZERO   0xFFFFF000U
#define ARCH_UNPAGED_ANON_UNINIT 0xFFFFE000U

/** @brief Page table usage, see CONFIG_HEXAGON_MMU_TABLE_STATS. */
struct hexagon_mmu_table_stats {
	/** Memory domain tables in use, of CONFIG_HEXAGON_MAX_MEM_DOMAINS */
	uint32_t domain_tables;
	/** Peak of domain_tables */
	uint32_t domain_tables_peak;
	/** Private domain L2 tables in use, of CONFIG_HEXAGON_MMU_DOMAIN_L2_TABLES */
	uint32_t domain_l2_tables;
	/** Peak of domain_l2_tables */
	uint32_t domain_l2_tables_peak;
	/** Device L2 tables in use, of CONFIG_HEXAGON_MMU_DEVICE_L2_TABLES, never freed */
	uint32_t device_l2_tables;
	/** 4MB device blocks mapped because no device L2 table was left */
	uint32_t device_fallback_blocks;
};

/**
 * @brief Get page table usage.
 *
 * Read without locking.
 *
 * @param stats Filled with the current usage.
 */
void hexagon_mmu_table_stats_get(struct hexagon_mmu_table_stats *stats);

#ifdef CONFIG_USERSPACE

struct k_thread;
struct hexagon_domain_table;

/**
 * @brief Architecture-specific memory domain data.
 *
 * Page table from a static pool, mapping the partitions and the user
 * stacks. With MEM_DOMAIN_ISOLATED_STACKS only the stack of stack_owner is
 * mapped. stale is set when the table lost translations while not
 * installed. unmapped marks the partitions the core holds that got no L2
 * table.
 */
struct arch_mem_domain {
	struct hexagon_domain_table *table;
	struct k_thread *stack_owner;
	uint32_t unmapped[MAX(DIV_ROUND_UP(CONFIG_MAX_DOMAIN_PARTITIONS, 32), 1)];
	bool stale;
};

#endif /* CONFIG_USERSPACE */

#endif /* !_ASMLANGUAGE */

#endif /* ZEPHYR_INCLUDE_ARCH_HEXAGON_MMU_H_ */
