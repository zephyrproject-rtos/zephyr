/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SOC_BRCM_BCM2712_SOC_IRQ_H_
#define ZEPHYR_SOC_BRCM_BCM2712_SOC_IRQ_H_

#include <zephyr/devicetree.h>
#include <zephyr/devicetree/map.h>
#include <zephyr/drivers/interrupt_controller/gic.h>
#include <zephyr/dt-bindings/interrupt-controller/arm-gic.h>
#include <zephyr/sys/util.h>

/* GICv2 interrupt ID field of GICC_IAR. */
#define BCM2712_GIC_INTID_MASK   0x3ffU
#define BCM2712_MIP_MAX_CHANNELS 64U

/* clang-format off */
#define MIP_ENTRY_ASSERT(node_id, prop, i) \
	BUILD_ASSERT(DT_SAME_NODE(DT_MAP_ENTRY_PARENT_BY_IDX(node_id, prop, i), \
				  DT_INST(0, arm_gic)), "MIP interrupt-map must target the GIC"); \
	BUILD_ASSERT(DT_MAP_ENTRY_PARENT_SPECIFIER_BY_IDX(node_id, prop, i, 0) == GIC_SPI, \
		     "MIP interrupt-map must target SPIs"); \
	BUILD_ASSERT((DT_MAP_ENTRY_CHILD_SPECIFIER_BY_IDX(node_id, prop, i, 1) == \
		      IRQ_TYPE_EDGE) && \
		     (DT_MAP_ENTRY_PARENT_SPECIFIER_BY_IDX(node_id, prop, i, 2) == \
		      IRQ_TYPE_EDGE), \
		     "MIP interrupt-map must use edge-triggered interrupts"); \
	BUILD_ASSERT(DT_MAP_ENTRY_PARENT_SPECIFIER_BY_IDX(node_id, prop, i, 1) <= \
		     (GIC_SPI_MAX_INTID - GIC_SPI_INT_BASE), \
		     "MIP interrupt-map SPI exceeds GIC SPI range"); \
	BUILD_ASSERT((DT_MAP_ENTRY_PARENT_SPECIFIER_BY_IDX(node_id, prop, i, 1) + \
		      GIC_SPI_INT_BASE) < CONFIG_NUM_IRQS, \
		     "MIP interrupt-map SPI exceeds CONFIG_NUM_IRQS");

#define MIP_ENTRY_ASSERTS(inst) \
	DT_FOREACH_MAP_ENTRY(DT_DRV_INST(inst), interrupt_map, MIP_ENTRY_ASSERT)

#define MIP_CASE_INTID(node_id, prop, i) \
	case DT_MAP_ENTRY_PARENT_SPECIFIER_BY_IDX(node_id, prop, i, 1) + GIC_SPI_INT_BASE: \
		break;
#define MIP_CASE_CHANNEL(node_id, prop, i) \
	case DT_MAP_ENTRY_CHILD_SPECIFIER_BY_IDX(node_id, prop, i, 0): \
		break;
#define MIP_INTID_CASES(inst) DT_FOREACH_MAP_ENTRY(DT_DRV_INST(inst), interrupt_map, MIP_CASE_INTID)
#define MIP_INTID_VALIDATE(val) \
	switch (val) { \
	default: \
		break; \
	DT_INST_FOREACH_STATUS_OKAY(MIP_INTID_CASES) \
	}
#define MIP_CHANNEL_CASES(inst) \
	switch (val) { \
	default: \
		break; \
	DT_FOREACH_MAP_ENTRY(DT_DRV_INST(inst), interrupt_map, MIP_CASE_CHANNEL) \
	}
#define MIP_INTID_ROUTE(node_id, prop, i, inst) \
	[DT_MAP_ENTRY_PARENT_SPECIFIER_BY_IDX(node_id, prop, i, 1) + GIC_SPI_INT_BASE] = { \
		.instance_id = (inst) + 1U, \
		.channel = DT_MAP_ENTRY_CHILD_SPECIFIER_BY_IDX(node_id, prop, i, 0), \
	},
#define MIP_INTID_ROUTES(inst) \
	DT_FOREACH_MAP_ENTRY_VARGS(DT_DRV_INST(inst), interrupt_map, MIP_INTID_ROUTE, inst)
#define MIP_INSTANCE_DEVICE(inst) [inst] = DEVICE_DT_INST_GET(inst),

#if defined(CONFIG_RP1_IRQ)
#define BCM2712_RP1_IRQ_NODE  DT_INST(0, raspberrypi_rp1_intc)
#define BCM2712_RP1_PCIE_NODE DT_PARENT(DT_PARENT(BCM2712_RP1_IRQ_NODE))
#define BCM2712_RP1_MIP_NODE  DT_MAP_ENTRY_PARENT_BY_IDX(BCM2712_RP1_IRQ_NODE, interrupt_map, 0)

#define RP1_ASSERT_ENTRY(node_id, prop, i) \
	BUILD_ASSERT(DT_SAME_NODE(DT_MAP_ENTRY_PARENT_BY_IDX(node_id, prop, i), \
				  BCM2712_RP1_MIP_NODE), \
		     "RP1 routes must target the same MIP"); \
	BUILD_ASSERT(DT_MAP_ENTRY_PARENT_SPECIFIER_BY_IDX(node_id, prop, i, 0) < \
			     BCM2712_MIP_MAX_CHANNELS, \
		     "RP1 MIP channel out of range"); \
	BUILD_ASSERT(DT_MAP_ENTRY_CHILD_SPECIFIER_BY_IDX(node_id, prop, i, 0) < UINT8_MAX, \
		     "RP1 local vector exceeds uint8_t");

#define RP1_CHANNEL_LINE_ENTRY(node_id, prop, i) \
	[DT_MAP_ENTRY_PARENT_SPECIFIER_BY_IDX(node_id, prop, i, 0)] = \
		DT_MAP_ENTRY_CHILD_SPECIFIER_BY_IDX(node_id, prop, i, 0) + 1U,
#endif /* CONFIG_RP1_IRQ */
/* clang-format on */

#endif /* ZEPHYR_SOC_BRCM_BCM2712_SOC_IRQ_H_ */
