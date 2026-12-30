/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_ARCH_ARM64_CORE_ZVISOR_ZVISOR_PRIV_H_
#define ZEPHYR_ARCH_ARM64_CORE_ZVISOR_ZVISOR_PRIV_H_

/* Exit reasons, set by the lower EL vectors */
#define ARM64_VCPU_EXIT_SYNC	0
#define ARM64_VCPU_EXIT_IRQ	1
#define ARM64_VCPU_EXIT_FIQ	2
#define ARM64_VCPU_EXIT_SERROR	3

/* Layout of struct arm64_vcpu_context */
#define CTX_X(n)		(8 * (n))
#define CTX_SP_EL0		CTX_X(31)
#define CTX_PC			CTX_X(32)
#define CTX_PSTATE		CTX_X(33)
#define CTX_TPIDR_EL0		CTX_X(34)
#define CTX_TPIDRRO_EL0		CTX_X(35)
#define CTX_TPIDR_EL1		CTX_X(36)
#define CTX_ESR			CTX_X(37)
#define CTX_FAR			CTX_X(38)
#define CTX_HPFAR		CTX_X(39)
#define CTX_PAR_EL1		CTX_X(40)
#define CTX_FP			CTX_X(42)

#ifndef _ASMLANGUAGE

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/arch/arm64/thread.h>
#include <zephyr/drivers/timer/arm_arch_timer.h>
#include <zephyr/sys/util.h>
#include <zephyr/zvisor/internal/vm.h>

#include "vgic3/vgic3.h"

/*
 * Guest registers that the hypervisor itself needs while it runs, and the
 * description of the last exit. The other EL1 registers stay in the CPU, which
 * runs no other vCPU.
 */
struct arm64_vcpu_context {
	uint64_t x[31];
	uint64_t sp_el0;
	uint64_t pc;
	uint64_t pstate;
	uint64_t tpidr_el0;
	uint64_t tpidrro_el0;
	uint64_t tpidr_el1;
	uint64_t esr;
	uint64_t far;
	uint64_t hpfar;
	uint64_t par_el1;
	struct z_arm64_fp_context fp;
};

/* Virtual timer state tracked on the owning physical CPU */
struct arm64_vtimer {
	bool asserted;
};

/* Guest physical address space */
struct arm64_stage2 {
	uint64_t (*tables)[512];	/* the first one is the root */
	uint16_t max_tables;
	uint16_t num_tables;
	uint16_t vmid;			/* not 0, the reset value of VTTBR_EL2 */
};

struct zvisor_vcpu_arch {
	struct arm64_vcpu_context ctx;
	struct arm64_vtimer vtimer;
};

struct zvisor_vm_arch {
	struct arm64_stage2 stage2;
	struct arm64_vgic3 *gic;
};

#define ARM64_STAGE2_IPA_BITS	39
#define ARM64_STAGE2_BLOCK	MB(2)

/* Number of tables that each cover 1 << shift bytes for a region */
#define ARM64_STAGE2_SPAN(gpa, size, shift)                                                        \
	(((((uint64_t)(gpa)) + ((uint64_t)(size)) - 1ULL) >> (shift)) -                            \
	 (((uint64_t)(gpa)) >> (shift)) + 1ULL)

/*
 * Number of level 3 tables for the parts that 2 MiB blocks cannot map. If the
 * guest and the host address have the same offset in a block, these are the
 * first and the last.
 */
#define ARM64_STAGE2_L3_TABLES(gpa, hpa, size)                                                     \
	(IS_ALIGNED((gpa) ^ (hpa), ARM64_STAGE2_BLOCK) ? MIN(ARM64_STAGE2_SPAN(gpa, size, 21), 2)  \
						       : ARM64_STAGE2_SPAN(gpa, size, 21))

/* Number of level 2 and level 3 tables for a region */
#define ARM64_STAGE2_TABLES(gpa, hpa, size)                                                        \
	(ARM64_STAGE2_SPAN(gpa, size, 30) +                                                        \
	 (IS_ALIGNED((gpa) | (hpa) | (size), ARM64_STAGE2_BLOCK)                                   \
		  ? 0ULL                                                                           \
		  : ARM64_STAGE2_L3_TABLES(gpa, hpa, size)))

#define ARM64_STAGE2_TABLES_DEFINE(name, num) static uint64_t name[1 + (num)][512] __aligned(4096)

#define ARM64_STAGE2_INIT(_tables, _vmid)                                                          \
	{                                                                                          \
		.tables = (_tables),                                                               \
		.max_tables = ARRAY_SIZE(_tables),                                                 \
		.num_tables = 1,                                                                   \
		.vmid = (_vmid),                                                                   \
	}

enum arm64_stage2_type {
	ARM64_STAGE2_RAM,		/* write-back cacheable */
	ARM64_STAGE2_RAM_NOEXEC,	/* write-back cacheable, not executable */
	ARM64_STAGE2_DEVICE,		/* nGnRE, not executable */
};

static inline struct arm64_vgic3_cpu *arm64_vcpu_gic(struct zvisor_vcpu *vcpu)
{
	return &vcpu->vm->data->arch->gic->cpus[vcpu->id];
}

/* Stage 2 address translation */
bool arm64_stage2_cpu_probe(uint8_t *hpa_bits);
int arm64_stage2_map(struct arm64_stage2 *stage2, uint64_t gpa, uint64_t hpa, size_t size,
		     enum arm64_stage2_type type);
void arm64_stage2_activate(const struct arm64_stage2 *stage2);

/* EL1/EL2 context switching */
void arm64_vcpu_host_save(unsigned int cpu);
void arm64_vcpu_reset(struct arm64_vcpu_context *ctx, uint64_t mpidr, uint64_t entry, uint64_t arg);
void arm64_vcpu_cleanup(unsigned int cpu, struct arm64_vcpu_context *ctx);
uint64_t z_arm64_vcpu_enter(struct arm64_vcpu_context *ctx);

/* Virtual timer interrupt forwarding (called on the owning physical CPU) */
void arm64_vtimer_init(void);
void arm64_vtimer_reset(struct arm64_vtimer *vtimer);
void arm64_vtimer_cleanup(struct arm64_vtimer *vtimer, struct arm64_vgic3_cpu *gic);
void arm64_vtimer_sync(struct arm64_vtimer *vtimer, struct arm64_vgic3_cpu *gic);

/* Trap, PSCI, system register, suspend and fault handling */
bool arm64_trap_handle(struct zvisor_vcpu *vcpu);
bool arm64_psci_handle(struct zvisor_vcpu *vcpu);
void arm64_sysreg_handle(struct zvisor_vcpu *vcpu);
void arm64_vcpu_suspend(struct zvisor_vcpu *vcpu);
void arm64_vcpu_fault(struct zvisor_vcpu *vcpu, enum zvisor_fault_reason reason, uint64_t gpa);

#endif /* _ASMLANGUAGE */

#endif /* ZEPHYR_ARCH_ARM64_CORE_ZVISOR_ZVISOR_PRIV_H_ */
