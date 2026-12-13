/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Map logical CPUs to RISC-V harts and local interrupt registers.
 *
 * Zephyr numbers logical CPUs from zero. A CPU node's `reg` gives its
 * hardware hart ID. The timer or CLINT register index comes from the
 * order of targets for that interrupt in `interrupts-extended`, unless
 * the device specifies `riscv,hart-indexes`.
 */

#ifndef ZEPHYR_INCLUDE_ARCH_RISCV_HART_H_
#define ZEPHYR_INCLUDE_ARCH_RISCV_HART_H_

#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>

/** @cond INTERNAL_HIDDEN */

#define Z_RISCV_IRQ_HART_ID(node_id, i) DT_REG_ADDR(DT_PARENT(DT_IRQ_INTC_BY_IDX(node_id, i)))

#define Z_RISCV_IRQ_HART_NONLINEAR(i, node_id)                                                    \
	IF_ENABLED(DT_NODE_HAS_COMPAT(DT_IRQ_INTC_BY_IDX(node_id, i), riscv_cpu_intc),           \
		   (|| (Z_RISCV_IRQ_HART_ID(node_id, i) != (i))))

#define Z_RISCV_CHECK_HART_IRQ(i, node_id)                                                         \
	BUILD_ASSERT(DT_IRQ_BY_IDX(node_id, i, irq) != UINT32_MAX,                                 \
		     "Use riscv,hart-indexes for unused register slots");

#define Z_RISCV_HART_CONFLICT(j, node_id, prop, i)                                                 \
	|| (DT_IRQ_BY_IDX(node_id, j, irq) == DT_IRQ_BY_IDX(node_id, i, irq) &&                    \
	    (Z_RISCV_IRQ_HART_ID(node_id, j) == Z_RISCV_IRQ_HART_ID(node_id, i) ||                 \
	     DT_PROP_BY_IDX(node_id, prop, j) == DT_PROP_BY_IDX(node_id, prop, i)))

#define Z_RISCV_CHECK_HART_INDEX(node_id, prop, i, line, slots)                                    \
	IF_ENABLED(DT_IRQ_HAS_IDX(node_id, i),                                                     \
		   (BUILD_ASSERT(DT_IRQ_BY_IDX(node_id, i, irq) != (line) ||                       \
				 DT_PROP_BY_IDX(node_id, prop, i) < (slots),                       \
				 "riscv,hart-indexes exceeds register bank");                      \
		    BUILD_ASSERT(!(0 LISTIFY(i, Z_RISCV_HART_CONFLICT, (), node_id, prop, i)),     \
				 "Duplicate hart or register index in one interrupt bank");))

#define Z_RISCV_IRQ_HART(i, node_id, line)                                                         \
	IF_ENABLED(IS_EQ(DT_IRQ_BY_IDX(node_id, i, irq), line),                                    \
		   ({Z_RISCV_IRQ_HART_ID(node_id, i),                                              \
		     COND_CODE_1(DT_PROP_HAS_IDX(node_id, riscv_hart_indexes, i),                  \
				 (DT_PROP_BY_IDX(node_id, riscv_hart_indexes, i)),                 \
				 (UINT32_MAX))},))

/** A hardware hart and its index in a device-specific table or register bank. */
struct z_riscv_hart_target {
	uint32_t hartid; /**< Hardware hart ID from the CPU node. */
	uint32_t index;  /**< Device index, or UINT32_MAX to use the array position. */
};

/**
 * @brief Check whether the driver needs a hart-to-register mapping.
 *
 * In this example, `hlic1`, `hlic2` and `hlic3` belong to harts 1, 2 and 3.
 *
 * @code{.dts}
 *     &mtimer {
 *         interrupts-extended = <&hlic1 7 &hlic2 7 &hlic3 7>;
 *     };
 * @endcode
 *
 * Hart 3 uses MTIMECMP[2], so the driver needs a mapping. A timer
 * listing harts 0, 1 and 2 in order can use the IDs directly unless
 * `riscv,hart-indexes` is present. Explicit indexes always take precedence.
 *
 * The check compares each hart ID with its position in the full list.
 * A CLINT that interleaves software and timer interrupts can therefore
 * require a mapping even when the MSIP indexes match the hart IDs.
 *
 * @param node_id Device node identifier.
 * @return A constant expression usable in `#if`. It evaluates to 1 if
 *         explicit indexes are present or any hart ID differs from its
 *         interrupt specifier index. Otherwise it evaluates to 0.
 */
#define Z_RISCV_HART_MAP_REQUIRED(node_id)                                                         \
	(DT_NODE_HAS_PROP(node_id, riscv_hart_indexes)                                             \
	 LISTIFY(DT_NUM_IRQS(node_id), Z_RISCV_IRQ_HART_NONLINEAR, (), node_id))

/**
 * @brief Validate a device's interrupt targets and optional register indexes.
 *
 * Reject absent IRQs because the interrupt number identifies the bank.
 * If `riscv,hart-indexes` is present, require one index per interrupt
 * specifier, including targets of disabled CPUs. Each hart and index
 * must be unique within its bank. Only indexes for @p line are checked
 * against @p slots.
 *
 * @param node_id Device node identifier.
 * @param line Interrupt number for the register bank.
 * @param slots Number of registers in the bank.
 */
#define Z_RISCV_CHECK_HART_INDEXES(node_id, line, slots)                                           \
	LISTIFY(DT_NUM_IRQS(node_id), Z_RISCV_CHECK_HART_IRQ, (), node_id)                         \
	IF_ENABLED(DT_NODE_HAS_PROP(node_id, riscv_hart_indexes),                                  \
		   (BUILD_ASSERT(DT_PROP_LEN(node_id, riscv_hart_indexes) == DT_NUM_IRQS(node_id), \
				 "riscv,hart-indexes needs one index per interrupt specifier");    \
		    DT_FOREACH_PROP_ELEM_VARGS(node_id, riscv_hart_indexes,                        \
					       Z_RISCV_CHECK_HART_INDEX, line, slots)))

/**
 * @brief List the targets of one interrupt line in devicetree order.
 *
 * This CLINT lists a software interrupt (3) and a timer interrupt (7)
 * for each hart. Only software interrupts count toward the MSIP index.
 *
 * @code{.dts}
 *     &clint {
 *         interrupts-extended = <&hlic1 3 &hlic1 7
 *                                &hlic2 3 &hlic2 7
 *                                &hlic3 3 &hlic3 7>;
 *     };
 * @endcode
 *
 * @code{.c}
 *     static const struct z_riscv_hart_target targets[] = {
 *         Z_RISCV_HART_TARGETS(DT_NODELABEL(clint), RISCV_IRQ_MSOFT)
 *     };
 * @endcode
 *
 * The macro selects entries 0, 2 and 4 from `interrupts-extended`,
 * producing the following array.
 *
 * @code{.c}
 *     static const struct z_riscv_hart_target targets[] = {
 *         {1, UINT32_MAX},
 *         {2, UINT32_MAX},
 *         {3, UINT32_MAX},
 *     };
 * @endcode
 *
 * `UINT32_MAX` tells z_riscv_hart_index() to use the array position.
 * Hart 3 uses MSIP[2] even if hart 2 is disabled.
 *
 * Adding `riscv,hart-indexes = <0 0 1 1 3 3>;` to the same CLINT
 * node gives each target the index at its original interrupt position.
 *
 * @code{.c}
 *     static const struct z_riscv_hart_target targets[] = {
 *         {1, 0},
 *         {2, 1},
 *         {3, 3},
 *     };
 * @endcode
 *
 * Hart 3 now uses MSIP[3], leaving MSIP[2] unused.
 *
 * @param node_id Device node identifier.
 * @param line Interrupt number to select, as an integer literal.
 * @return Comma-terminated initializers for the selected interrupt line.
 */
#define Z_RISCV_HART_TARGETS(node_id, line)                                                        \
	LISTIFY(DT_NUM_IRQS(node_id), Z_RISCV_IRQ_HART, (), node_id, line)

/**
 * @brief Get the hardware hart ID of a logical CPU.
 *
 * Use the target CPU's hart ID when sending an IPI to another CPU.
 * On builds without per-CPU hart IDs, the only CPU is the caller.
 * Use the unmasked ID to match the CPU node's `reg` property.
 *
 * @param cpu Logical CPU number from 0 to `arch_num_cpus() - 1`.
 * @return Hardware hart ID of @p cpu.
 */
static inline uint32_t z_riscv_cpu_hart_id(uint32_t cpu)
{
#if defined(CONFIG_SMP) || (CONFIG_MP_MAX_NUM_CPUS > 1)
	return _kernel.cpus[cpu].arch.hartid;
#else
	ARG_UNUSED(cpu);
	return z_riscv_current_hart_id();
#endif
}

/**
 * @brief Look up a hart's index in a device-specific table or register bank.
 *
 * @param targets Hart IDs with explicit or positional indexes.
 * @param count Number of entries in @p targets.
 * @param hartid Hardware hart ID of the target CPU.
 * @return Explicit index or the position in the target array.
 *         A missing target is a fatal devicetree error.
 */
static inline uint32_t z_riscv_hart_index(const struct z_riscv_hart_target *targets,
					 size_t count, uint32_t hartid)
{
	for (size_t i = 0U; i < count; i++) {
		if (targets[i].hartid == hartid) {
			return targets[i].index == UINT32_MAX ? i : targets[i].index;
		}
	}

	/* Never direct an interrupt to another hart on a missing match. */
	k_panic();
	CODE_UNREACHABLE;
}

/**
 * @brief Map each logical CPU to its register index for one device.
 *
 * Call once during device initialization, before starting secondary CPUs.
 * In the CLINT example without explicit indexes, if hart 3 boots as
 * logical CPU 0 it uses MSIP[2] and `map[0]` is 2.
 *
 * @param[out] map Storage for at least arch_num_cpus() register indices.
 * @param targets Hart IDs with explicit or positional indexes.
 * @param count Number of entries in @p targets.
 */
static inline void z_riscv_hart_map_init(uint32_t *map, const struct z_riscv_hart_target *targets,
					 size_t count)
{
	for (uint32_t cpu = 0U; cpu < arch_num_cpus(); cpu++) {
		map[cpu] = z_riscv_hart_index(targets, count, z_riscv_cpu_hart_id(cpu));
	}
}

/** @endcond */

#endif /* ZEPHYR_INCLUDE_ARCH_RISCV_HART_H_ */
