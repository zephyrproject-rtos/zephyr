/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Static definitions and arm64 build-time validation of the virtual machines
 * generated from the devicetree by scripts/zvisor/dts/generate.py.
 */

#include <limits.h>
#include <stdint.h>

#include <zephyr/arch/arm64/cpu.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/interrupt_controller/gic.h>
#include <zephyr/drivers/timer/arm_arch_timer.h>
#include <zephyr/dt-bindings/interrupt-controller/arm-gic.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>
#include <zephyr/zvisor/internal/vm.h>

#include "zvisor_priv.h"

#define ZVISOR_ARM64_GIRQ_HAS(id, cell)	     IS_ENABLED(CONCAT(id, _VAL_, cell, _EXISTS))
#define ZVISOR_ARM64_GIRQ_VAL(id, cell)                                                            \
	COND_CODE_1(CONCAT(id, _VAL_, cell, _EXISTS), (CONCAT(id, _VAL_, cell)), (0U))
#define ZVISOR_ARM64_GIRQ_COMPAT(id, compat)	  IS_ENABLED(CONCAT(id, _COMPAT_, compat))
#define ZVISOR_ARM64_GIRQ_NODE_COMPAT(id, compat) IS_ENABLED(CONCAT(id, _NODE_COMPAT_, compat))

#define ZVISOR_ARCH_HOST_REG_CHECK(node_id, idx)                                                   \
	BUILD_ASSERT(IS_ALIGNED((uint64_t)DT_REG_ADDR_BY_IDX(node_id, idx) |                       \
				(uint64_t)DT_REG_SIZE_BY_IDX(node_id, idx),                        \
				CONFIG_MMU_PAGE_SIZE),                                             \
		     "host reserved-memory reg is not page-aligned");

#define ZVISOR_ARCH_VCPU_CHECK(vcpuid, pcpuid)                                                     \
	BUILD_ASSERT((uint64_t)(vcpuid) <= 0xFFFFFFULL && ((uint64_t)(vcpuid) & 0xffULL) < 16ULL,  \
		     "virtual CPU reg exceeds vGICv3 affinity or SGI target range");               \
	BUILD_ASSERT(((uint64_t)(pcpuid) & ~MPIDR_AFF_MASK) == 0ULL &&                             \
		     MPIDR_AFFLVL((uint64_t)(pcpuid), 0) < 16ULL,                                  \
		     "physical CPU reg has unsupported MPIDR or SGI target bits")

#define ZVISOR_ARCH_REGION_CHECK(gpa, hpa, size)                                                   \
	BUILD_ASSERT(IS_ALIGNED((uint64_t)(gpa) | (uint64_t)(hpa) | (uint64_t)(size),              \
				CONFIG_MMU_PAGE_SIZE),                                             \
		     "guest region is not page-aligned");                                          \
	BUILD_ASSERT((uint64_t)(size) <= BIT64(ARM64_STAGE2_IPA_BITS) &&                           \
		     (uint64_t)(gpa) <= BIT64(ARM64_STAGE2_IPA_BITS) - (uint64_t)(size),           \
		     "guest address exceeds stage 2 IPA width");                                   \
	BUILD_ASSERT((uint64_t)(size) <= BIT64(48) &&                                              \
		     (uint64_t)(hpa) <= BIT64(48) - (uint64_t)(size),                              \
		     "host physical address exceeds 48-bit stage 2 output limit")

#define ZVISOR_ARCH_VDEV_CHECK_arm_gic_v3(num_vcpus, num_regs)                                     \
	BUILD_ASSERT((num_regs) == 2U, "vGICv3 must declare distributor and redistributor regs")

#define ZVISOR_ARCH_VDEV_CHECK(compat, num_vcpus, num_regs)                                        \
	CONCAT(ZVISOR_ARCH_VDEV_CHECK_, compat)(num_vcpus, num_regs)

#define ZVISOR_ARCH_VDEV_REG_CHECK_arm_gic_v3_0(num_vcpus, base, size)                             \
	BUILD_ASSERT((uint64_t)(size) >= ARM64_VGIC3_DIST_SIZE && (uint64_t)(size) <= UINT32_MAX,  \
		     "vGICv3 distributor reg size out of range")

#define ZVISOR_ARCH_VDEV_REG_CHECK_arm_gic_v3_1(num_vcpus, base, size)                             \
	BUILD_ASSERT((uint64_t)(size) == (uint64_t)(num_vcpus) * ARM64_VGIC3_RDIST_SIZE,           \
		     "vGICv3 redistributor reg size must match num_vcpus * 128 KiB")

#define ZVISOR_ARCH_VDEV_REG_CHECK(compat, reg_idx, num_vcpus, base, size)                         \
	BUILD_ASSERT(IS_ALIGNED((uint64_t)(base) | (uint64_t)(size), CONFIG_MMU_PAGE_SIZE),        \
		     "virtual device reg is not page-aligned");                                    \
	BUILD_ASSERT((uint64_t)(size) <= BIT64(ARM64_STAGE2_IPA_BITS) &&                           \
		     (uint64_t)(base) <= BIT64(ARM64_STAGE2_IPA_BITS) - (uint64_t)(size),          \
		     "virtual device address exceeds stage 2 IPA width");                          \
	CONCAT(ZVISOR_ARCH_VDEV_REG_CHECK_, compat, _, reg_idx)(num_vcpus, base, size)

#define ZVISOR_ARCH_MMIO_REGION_arm_gic_v3_0(n, _base, _size)                                      \
	{                                                                                          \
		.base = (_base),                                                                   \
		.size = (_size),                                                                   \
		.dev_data = &gic_##n,                                                              \
		.access = arm64_vgic3_dist_mmio,                                                   \
	}

#define ZVISOR_ARCH_MMIO_REGION_arm_gic_v3_1(n, _base, _size)                                      \
	{                                                                                          \
		.base = (_base),                                                                   \
		.size = (_size),                                                                   \
		.dev_data = &gic_##n,                                                              \
		.access = arm64_vgic3_rdist_mmio,                                                  \
	}

#define ZVISOR_ARCH_MMIO_REGION(n, compat, reg_idx, _base, _size)                                  \
	CONCAT(ZVISOR_ARCH_MMIO_REGION_, compat, _, reg_idx)(n, _base, _size)

#define ZVISOR_ARCH_GUEST_IRQ_NUM(gid)                                                             \
	(ZVISOR_ARM64_GIRQ_VAL(gid, type) == GIC_SPI                                               \
		 ? GIC_SPI_INT_BASE + ZVISOR_ARM64_GIRQ_VAL(gid, irq)                              \
		 : GIC_PPI_INT_BASE + ZVISOR_ARM64_GIRQ_VAL(gid, irq))

#define ZVISOR_ARCH_GUEST_IRQ_ID(gid) ZVISOR_ARCH_GUEST_IRQ_NUM(gid)

#define ZVISOR_ARCH_GUEST_IRQ_CHECK(gid, idx)                                                      \
	BUILD_ASSERT(!ZVISOR_ARM64_GIRQ_NODE_COMPAT(gid, arm_armv8_timer) || (idx) != 2U ||        \
		     (ZVISOR_ARM64_GIRQ_HAS(gid, type) && ZVISOR_ARM64_GIRQ_HAS(gid, irq) &&       \
		      ZVISOR_ARM64_GIRQ_VAL(gid, type) == GIC_PPI &&                               \
		      ZVISOR_ARCH_GUEST_IRQ_NUM(gid) == ARM_TIMER_VIRTUAL_IRQ),                    \
		     "guest virtual timer PPI must match host ARM_TIMER_VIRTUAL_IRQ")

#define ZVISOR_ARCH_PASSTHROUGH_IRQ_CHECK(gid, hnode, hidx, hcascaded)                             \
	BUILD_ASSERT(ZVISOR_ARM64_GIRQ_COMPAT(gid, arm_gic) &&                                     \
		     !IS_ENABLED(CONCAT(gid, _CASCADED)),                                          \
		     "guest interrupt controller must be a direct GIC");                           \
	BUILD_ASSERT(ZVISOR_ARM64_GIRQ_HAS(gid, type) && ZVISOR_ARM64_GIRQ_HAS(gid, irq) &&        \
		     ZVISOR_ARM64_GIRQ_HAS(gid, flags),                                            \
		     "guest interrupt specifier is incomplete");                                   \
	BUILD_ASSERT(ZVISOR_ARM64_GIRQ_VAL(gid, type) == GIC_SPI,                                  \
		     "guest assigned device interrupts must be GIC SPIs");                         \
	BUILD_ASSERT((ZVISOR_ARM64_GIRQ_VAL(gid, flags) & IRQ_TYPE_LEVEL) != 0U &&                 \
		     (ZVISOR_ARM64_GIRQ_VAL(gid, flags) & IRQ_TYPE_EDGE) == 0U,                    \
		     "guest assigned device interrupts must be level-triggered");                  \
	BUILD_ASSERT(ZVISOR_ARM64_GIRQ_VAL(gid, irq) < ARM64_VGIC3_MAX_SPIS,                       \
		     "raise ZVISOR_ARM64_VGIC3_MAX_SPIS");                                         \
	BUILD_ASSERT(DT_NODE_HAS_COMPAT(DT_IRQ_INTC_BY_IDX(hnode, hidx), arm_gic) &&               \
		     (hcascaded) == 0,                                                             \
		     "host interrupt controller must be a direct GIC");                            \
	BUILD_ASSERT(DT_IRQ_HAS_CELL_AT_IDX(hnode, hidx, type) &&                                  \
		     DT_IRQ_HAS_CELL_AT_IDX(hnode, hidx, flags),                                   \
		     "host interrupt specifier is incomplete");                                    \
	BUILD_ASSERT(COND_CODE_1(DT_IRQ_HAS_CELL_AT_IDX(hnode, hidx, type),                        \
				 (DT_IRQ_BY_IDX(hnode, hidx, type)), (UINT32_MAX)) == GIC_SPI,     \
		     "host assigned device interrupts must be GIC SPIs");                          \
	BUILD_ASSERT(GIC_IS_SPI(DT_IRQN_BY_IDX(hnode, hidx)) &&                                    \
		     DT_IRQN_BY_IDX(hnode, hidx) < CONFIG_NUM_IRQS,                                \
		     "host assigned device interrupt out of range");                               \
	BUILD_ASSERT((COND_CODE_1(DT_IRQ_HAS_CELL_AT_IDX(hnode, hidx, flags),                      \
				  (DT_IRQ_BY_IDX(hnode, hidx, flags)), (0U)) &                     \
		      (IRQ_TYPE_LEVEL | IRQ_TYPE_EDGE)) == IRQ_TYPE_LEVEL,                         \
		     "host assigned device interrupts must be level-triggered");                   \
	BUILD_ASSERT(ZVISOR_ARM64_GIRQ_VAL(gid, flags) ==                                          \
		     COND_CODE_1(DT_IRQ_HAS_CELL_AT_IDX(hnode, hidx, flags),                       \
				 (DT_IRQ_BY_IDX(hnode, hidx, flags)), (0U)),                       \
		     "guest and host interrupt flags must match")

#define ZVISOR_ARCH_PASSTHROUGH_IRQ_CONNECT(hnode, hidx, isr, arg)                                 \
	IRQ_CONNECT(DT_IRQN_BY_IDX(hnode, hidx),                                                   \
		    COND_CODE_1(DT_IRQ_HAS_CELL_AT_IDX(hnode, hidx, priority),                     \
				(DT_IRQ_BY_IDX(hnode, hidx, priority)), (IRQ_DEFAULT_PRIORITY)),   \
		    isr, arg,                                                                      \
		    COND_CODE_1(DT_IRQ_HAS_CELL_AT_IDX(hnode, hidx, flags),                        \
				(DT_IRQ_BY_IDX(hnode, hidx, flags)), (0U)))

#define ZVISOR_VM_STACK_SIZE CONFIG_ZVISOR_VCPU_STACK_SIZE

#define ZVISOR_ARCH_REGION_TABLES(gpa, hpa, size) ARM64_STAGE2_TABLES(gpa, hpa, size)

#define ZVISOR_ARCH_VM_DEFINE(n, num_vcpus, num_tables)                                            \
	BUILD_ASSERT((uint64_t)(n) + 1ULL <= UINT8_MAX, "too many VMs for 8-bit VMID");            \
	BUILD_ASSERT((uint64_t)(num_tables) + 1ULL <= UINT16_MAX, "too many stage 2 tables");      \
	static struct zvisor_vcpu_arch vcpu_arch_##n[num_vcpus];                                   \
	static struct arm64_vgic3_cpu gic_cpus_##n[num_vcpus];                                     \
	static struct arm64_vgic3 gic_##n = {.cpus = gic_cpus_##n, .num_cpus = (num_vcpus)};       \
	ARM64_STAGE2_TABLES_DEFINE(stage2_tables_##n, num_tables);                                 \
	static struct zvisor_vm_arch vm_arch_##n = {                                               \
		.stage2 = ARM64_STAGE2_INIT(stage2_tables_##n, (n) + 1),                           \
		.gic = &gic_##n,                                                                   \
	}

#define ZVISOR_ARCH_VM_INIT(n)	    (&vm_arch_##n)
#define ZVISOR_ARCH_VCPU_INIT(n, i) (&vcpu_arch_##n[i])

#include "zvisor_vms.inc"
