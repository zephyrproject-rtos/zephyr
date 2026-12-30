/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <inttypes.h>

#include <zephyr/arch/cpu.h>
#include <zephyr/arch/exception.h>
#include <zephyr/arch/arm64/lib_helpers.h>
#include <zephyr/fatal.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <kernel_arch_func.h>

#include "zvisor_priv.h"

LOG_MODULE_DECLARE(zvisor, CONFIG_ZVISOR_LOG_LEVEL);

#define EC_SERROR		0x2fU
#define SERROR_IDS		BIT64(24)
#define SERROR_AET(esr)		(((esr) >> 10) & 0x7U)
#define SERROR_AET_UEO		2U
#define SERROR_AET_UER		3U
#define SERROR_AET_CE		6U
#define SPSR_MODE_AARCH32	BIT64(4)

static struct zvisor_arch_caps cpu_caps[CONFIG_MP_MAX_NUM_CPUS];
static bool cpu_probed[CONFIG_MP_MAX_NUM_CPUS];

void z_arm64_zvisor_cpu_probe(void)
{
	unsigned int cpu = arch_curr_cpu()->id;
	struct zvisor_arch_caps caps = {0};
	bool el2_ok = GET_EL(read_currentel()) == MODE_EL2 &&
		      (read_hcr_el2() & HCR_E2H_BIT) == 0U;
	bool sgi_ok = MPIDR_AFFLVL(GET_MPIDR(), 0) < 16U;

	arm64_vcpu_host_save(cpu);

	if (el2_ok) {
		if (arm64_stage2_cpu_probe(&caps.hpa_bits)) {
			caps.features |= ZVISOR_ARCH_CAP_MMU;
		}
		caps.features |= ZVISOR_ARCH_CAP_TIMER;
		if (sgi_ok) {
			caps.features |= ZVISOR_ARCH_CAP_SMP_POWER;
			if (arm64_vgic3_cpu_probe()) {
				caps.features |= ZVISOR_ARCH_CAP_IRQ;
			}
		}
	}

	cpu_caps[cpu] = caps;
	cpu_probed[cpu] = true;
}

int zvisor_arch_cpu_get(uint64_t pcpuid)
{
	return z_arm64_cpu_id_get(pcpuid);
}

int zvisor_arch_cpu_caps_get(unsigned int cpu, struct zvisor_arch_caps *caps)
{
	if (!cpu_probed[cpu]) {
		return -EINVAL;
	}

	*caps = cpu_caps[cpu];

	return 0;
}

static int stage2_region_type(enum zvisor_region_type region_type,
			      enum arm64_stage2_type *stage2_type)
{
	switch (region_type) {
	case ZVISOR_REGION_RAM:
		*stage2_type = ARM64_STAGE2_RAM;
		return 0;
	case ZVISOR_REGION_RAM_SHARED:
		*stage2_type = ARM64_STAGE2_RAM_NOEXEC;
		return 0;
	case ZVISOR_REGION_MMIO_PASSTHROUGH:
		*stage2_type = ARM64_STAGE2_DEVICE;
		return 0;
	default:
		return -EINVAL;
	}
}

int zvisor_arch_vm_init(const struct zvisor_vm *vm)
{
	struct arm64_vgic3 *gic = vm->data->arch->gic;

	for (unsigned int i = 0; i < vm->num_vcpus; i++) {
		gic->cpus[i].gic = gic;
		gic->cpus[i].id = i;
		gic->cpus[i].pcpu = vm->vcpus[i].cpu;
		gic->cpus[i].affinity = vm->vcpus[i].vcpuid;
		gic->cpus[i].mpidr = vm->vcpus[i].pcpuid;
	}

	for (unsigned int i = 0; i < vm->num_regions; i++) {
		const struct zvisor_region *region = &vm->regions[i];
		enum arm64_stage2_type type;
		int err = stage2_region_type(region->type, &type);

		if (err == 0) {
			err = arm64_stage2_map(&vm->data->arch->stage2, region->gpa, region->hpa,
					       region->size, type);
		}
		if (err != 0) {
			return err;
		}
	}

	return 0;
}

void zvisor_arch_vm_reset(const struct zvisor_vm *vm)
{
	struct arm64_vgic3 *gic = vm->data->arch->gic;

	arm64_vgic3_reset_begin(gic);
	for (unsigned int i = 0; i < vm->num_passthroughs; i++) {
		arm64_vgic3_assign_irq(gic, vm->passthroughs[i].guest_irq,
				       vm->passthroughs[i].host_irq);
	}
	arm64_vgic3_reset_end(gic);
}

void zvisor_arch_vcpu_init(struct zvisor_vcpu *vcpu)
{
	ARG_UNUSED(vcpu);

	arm64_vgic3_cpu_init();
	arm64_vtimer_init();
}

void zvisor_arch_vcpu_kick(struct zvisor_vcpu *vcpu)
{
	arm64_vgic3_cpu_kick(arm64_vcpu_gic(vcpu));
}

void zvisor_arch_passthrough_isr(const void *arg)
{
	const struct zvisor_passthrough *irq = arg;

	arm64_vgic3_forward_irq(irq->vm->data->arch->gic, irq->guest_irq);
}

void arm64_vcpu_fault(struct zvisor_vcpu *vcpu, enum zvisor_fault_reason reason, uint64_t gpa)
{
	const struct arm64_vcpu_context *ctx = &vcpu->arch->ctx;
	struct zvisor_vm_fault fault = {
		.reason = reason,
		.pc = ctx->pc,
		.addr = gpa,
	};

	LOG_ERR("%s: CPU %#x: arm64 ESR 0x%" PRIx64 " FAR 0x%" PRIx64 " HPFAR 0x%" PRIx64,
		vcpu->vm->name, vcpu->vcpuid, ctx->esr, ctx->far, ctx->hpfar);
	zvisor_vm_fault_report(vcpu, &fault);
}

static bool serror_is_contained(uint64_t esr)
{
	uint64_t aet;

	if (GET_ESR_EC(esr) != EC_SERROR || (esr & SERROR_IDS) != 0U) {
		return false;
	}

	aet = SERROR_AET(esr);

	return aet == SERROR_AET_UEO || aet == SERROR_AET_UER || aet == SERROR_AET_CE;
}

void arm64_vcpu_suspend(struct zvisor_vcpu *vcpu)
{
	struct arm64_vgic3_cpu *gic = arm64_vcpu_gic(vcpu);
	/* An interrupt that comes after the checks stays pending and ends the WFI */
	unsigned int key = arch_irq_lock();

	arm64_vtimer_sync(&vcpu->arch->vtimer, gic);
	if (atomic_get(&vcpu->vm->data->exit_reason) == ZVISOR_EXIT_NONE &&
	    !arm64_vgic3_cpu_pending(gic)) {
		__asm__ volatile("dsb sy; wfi" : : : "memory");
		arm64_vtimer_sync(&vcpu->arch->vtimer, gic);
	}

	arch_irq_unlock(key);
}

void zvisor_arch_vcpu_run(struct zvisor_vcpu *vcpu)
{
	struct arm64_vgic3_cpu *gic = arm64_vcpu_gic(vcpu);

	arm64_vcpu_reset(&vcpu->arch->ctx, vcpu->vcpuid, vcpu->entry, vcpu->arg);
	arm64_stage2_activate(&vcpu->vm->data->arch->stage2);
	arm64_vgic3_cpu_reset(gic, BIT(ARM_TIMER_VIRTUAL_IRQ));
	arm64_vtimer_reset(&vcpu->arch->vtimer);

	while (true) {
		/* A kick after the check stays pending until the guest runs */
		unsigned int key = arch_irq_lock();
		uint64_t reason;

		if (atomic_get(&vcpu->vm->data->exit_reason) != ZVISOR_EXIT_NONE) {
			arch_irq_unlock(key);
			break;
		}

		arm64_vtimer_sync(&vcpu->arch->vtimer, gic);
		if (!arm64_vgic3_cpu_enter(gic)) {
			arch_irq_unlock(key);
			arch_nop();
			continue;
		}
		z_arm64_fpu_guest_prepare(&vcpu->arch->ctx.fp);

		reason = z_arm64_vcpu_enter(&vcpu->arch->ctx);

		arm64_vgic3_cpu_exit(gic);
		arm64_vtimer_sync(&vcpu->arch->vtimer, gic);

		/* The kernel takes the interrupt that ended the guest run here */
		arch_irq_unlock(key);

		if (reason == ARM64_VCPU_EXIT_FIQ) {
			EXCEPTION_DUMP("%s: CPU %#x: unexpected physical FIQ at PC 0x%" PRIx64,
				       vcpu->vm->name, vcpu->vcpuid, vcpu->arch->ctx.pc);
			k_panic();
		} else if (reason == ARM64_VCPU_EXIT_SERROR) {
			if (serror_is_contained(vcpu->arch->ctx.esr)) {
				arm64_vcpu_fault(vcpu, ZVISOR_FAULT_SERROR, 0);
			} else {
				EXCEPTION_DUMP("%s: CPU %#x: uncontained SError ESR 0x%" PRIx64
					       " PC 0x%" PRIx64,
					       vcpu->vm->name, vcpu->vcpuid, vcpu->arch->ctx.esr,
					       vcpu->arch->ctx.pc);
				k_panic();
			}
		} else if ((vcpu->arch->ctx.pstate & SPSR_MODE_AARCH32) != 0U) {
			arm64_vcpu_fault(vcpu, ZVISOR_FAULT_TRAP, 0);
		} else if (reason == ARM64_VCPU_EXIT_SYNC) {
			if (!arm64_trap_handle(vcpu)) {
				break;
			}
		} else {
			/* ARM64_VCPU_EXIT_IRQ was already handled on arch_irq_unlock() */
		}
	}

	arm64_vtimer_cleanup(&vcpu->arch->vtimer, gic);
	arm64_vgic3_cpu_cleanup(gic);
	arm64_vcpu_cleanup(vcpu->cpu, &vcpu->arch->ctx);
}
