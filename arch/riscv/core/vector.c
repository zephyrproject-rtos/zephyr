/*
 * Copyright (c) 2026 Yuzuki Tsuru
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Vector context switching.
 *
 * Access to the vector unit is granted on demand, like FPU access in fpu.c:
 * the first vector instruction of a thread traps and its context is loaded
 * then. Unlike the FPU context, a modified vector context is written back when
 * its thread is switched out. A thread that is not running therefore always
 * has an up to date copy in memory and may resume on any CPU without having to
 * retrieve registers from another one with an IPI.
 *
 * The registers of a CPU hold the context of thread T if T is the
 * vector_owner of that CPU and the CPU is the vector_cpu of T, i.e. the last
 * one where T loaded its context.
 */

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>
#include <kernel_arch_interface.h>
#include <kernel_arch_func.h>

BUILD_ASSERT(IS_POWER_OF_TWO(CONFIG_RISCV_VECTOR_VLEN_MAX), "VLEN must be a power of two");

/* to be found in vector_context.S */
extern void z_riscv_vector_save(struct z_riscv_vector_context *ctx);
extern void z_riscv_vector_restore(const struct z_riscv_vector_context *ctx);

extern void z_riscv_fpu_trap(struct arch_esf *esf);

static void vector_disable(void)
{
	unsigned long status = z_riscv_status_read();

	__ASSERT((status & RV_STATUS_IE) == 0, "must be called with IRQs disabled");

	if ((status & MSTATUS_VS) != 0) {
		z_riscv_status_clear(MSTATUS_VS);

		/* remember its clean/dirty state */
		_current_cpu->arch.vector_state = (status & MSTATUS_VS);
	}
}

/* Write the live context back to its owner if it was modified. */
static void vector_flush(void)
{
	struct k_thread *owner = _current_cpu->arch.vector_owner;

	if (owner != NULL && _current_cpu->arch.vector_state == MSTATUS_VS_DIRTY) {
		z_riscv_status_set(MSTATUS_VS_CLEAN);
		z_riscv_vector_save(&owner->arch.saved_vector_context);
		z_riscv_status_clear(MSTATUS_VS);
		_current_cpu->arch.vector_state = MSTATUS_VS_CLEAN;
	}
}

/*
 * mstatus.VS value for the current thread when it is about to run at the given
 * exception depth. Exceptions always start without access, see
 * z_riscv_vector_trap().
 */
static unsigned long vector_access(unsigned int exc_update_level)
{
	if (_current->arch.exception_depth == exc_update_level &&
	    _current_cpu->arch.vector_owner == _current &&
	    _current->arch.vector_cpu == _current_cpu->id) {
		return _current_cpu->arch.vector_state;
	}

	return MSTATUS_VS_OFF;
}

static uint32_t faulting_insn(const struct arch_esf *esf)
{
#ifdef CONFIG_RISCV_S_MODE
	uint32_t insn = csr_read(stval);
#else
	uint32_t insn = csr_read(mtval);
#endif

#ifdef CONFIG_RISCV_NO_MTVAL_ON_FP_TRAP
	if (insn == 0U) {
		const uint16_t *pc = (const uint16_t *)esf->mepc;

		insn = pc[0];
		if ((insn & 0x3U) == 0x3U) {
			insn |= (uint32_t)pc[1] << 16;
		}
	}
#else
	ARG_UNUSED(esf);
#endif

	return insn;
}

static bool is_vector_insn(uint32_t insn)
{
	uint32_t funct3 = (insn >> 12) & 0x7U;
	uint32_t csr = insn >> 20;

	switch (insn & 0x7fU) {
	case 0x57: /* OP-V */
	case 0x77: /* OP-VE, vector cryptography */
		return true;
	case 0x07: /* LOAD-FP */
	case 0x27: /* STORE-FP */
		/* widths 1 to 4 are scalar floating-point accesses */
		return funct3 == 0U || funct3 >= 5U;
	case 0x73: /* SYSTEM */
		if ((funct3 & 0x3U) == 0U) {
			return false;
		}
		return csr == CSR_VSTART || csr == CSR_VXSAT || csr == CSR_VXRM ||
		       csr == CSR_VCSR || csr == CSR_VL || csr == CSR_VTYPE || csr == CSR_VLENB;
	default:
		return false;
	}
}

/*
 * Called on illegal instruction exceptions, before the exception depth is
 * incremented. Returns true if the instruction can be executed again.
 *
 * As with the FPU, an exception handler has no context of its own that could be
 * preserved. It gets access to the vector unit with interrupts disabled until
 * it returns.
 */
bool z_riscv_vector_trap(struct arch_esf *esf)
{
	uint32_t insn = faulting_insn(esf);

	if (!is_vector_insn(insn)) {
		return false;
	}

	if ((esf->mstatus & MSTATUS_VS) != 0) {
		/* Floating-point vector instructions need the FPU as well. */
		if ((esf->mstatus & MSTATUS_FS) == 0 && z_riscv_is_vector_fp_insn(insn)) {
			z_riscv_fpu_trap(esf);
			return true;
		}

		/* a genuine illegal instruction */
		return false;
	}

	vector_flush();

	if (_current->arch.exception_depth > 0) {
		_current_cpu->arch.vector_owner = NULL;

		/* the interrupted instruction may have left a non-zero vstart */
		z_riscv_status_set(MSTATUS_VS_INIT);
		csr_write(CSR_VSTART, 0);
		z_riscv_status_clear(MSTATUS_VS);

		esf->mstatus &= ~RV_STATUS_PIE;
		esf->mstatus |= MSTATUS_VS_INIT;
		return true;
	}

	z_riscv_status_set(MSTATUS_VS_INIT);
	z_riscv_vector_restore(&_current->arch.saved_vector_context);
	z_riscv_status_clear(MSTATUS_VS);

	_current_cpu->arch.vector_owner = _current;
	_current_cpu->arch.vector_state = MSTATUS_VS_CLEAN;
	_current->arch.vector_cpu = _current_cpu->id;
	esf->mstatus |= MSTATUS_VS_CLEAN;

	return true;
}

/* Deny access whenever an exception is entered. */
void z_riscv_vector_enter_exc(void)
{
	vector_disable();
}

/* Called on every exception exit except for those of z_riscv_vector_trap(). */
void z_riscv_vector_exit_exc(struct arch_esf *esf)
{
	esf->mstatus &= ~MSTATUS_VS;
	esf->mstatus |= vector_access(1);
}

#if defined(CONFIG_RISCV_S_MODE) && defined(CONFIG_IRQ_OFFLOAD)
/* Same as z_riscv_vector_exit_exc() for arch_irq_offload(), which has no ESF. */
void z_riscv_vector_irq_offload_exit(void)
{
	z_riscv_status_clear(MSTATUS_VS);
	z_riscv_status_set(vector_access(1));
}
#endif

/*
 * Called from z_riscv_switch() with _current being the new thread. This must
 * happen before the switch handle of the old thread is published: from then on
 * another CPU may run it and load its context from memory.
 */
void z_riscv_vector_thread_context_switch(void)
{
	vector_disable();
	vector_flush();
	z_riscv_status_set(vector_access(0));
}

/* VLEN of the boot CPU in bytes, set before the other CPUs are started */
static unsigned long boot_vlenb;

/*
 * Check the vector unit of the current CPU. This runs on secondary CPUs before
 * they have a current thread, hence no k_panic().
 */
void z_riscv_vector_init(void)
{
	unsigned long vlenb;

	z_riscv_status_set(MSTATUS_VS_INIT);
	if ((z_riscv_status_read() & MSTATUS_VS) == 0) {
		printk("CPU %d has no vector unit\n", _current_cpu->id);
		k_fatal_halt(K_ERR_KERNEL_PANIC);
	}

	vlenb = csr_read(CSR_VLENB);
	z_riscv_status_clear(MSTATUS_VS);

	/* a larger VLEN would overflow the save area in struct k_thread */
	if (vlenb > CONFIG_RISCV_VECTOR_VLEN_MAX / 8) {
		printk("VLEN of CPU %d is %lu, CONFIG_RISCV_VECTOR_VLEN_MAX is %d\n",
		       _current_cpu->id, vlenb * 8, CONFIG_RISCV_VECTOR_VLEN_MAX);
		k_fatal_halt(K_ERR_KERNEL_PANIC);
	}

	if (boot_vlenb == 0) {
		boot_vlenb = vlenb;
	}

	/* the layout of a saved context depends on VLEN */
	if (vlenb != boot_vlenb) {
		printk("VLEN of CPU %d is %lu, the boot CPU has %lu\n", _current_cpu->id,
		       vlenb * 8, boot_vlenb * 8);
		k_fatal_halt(K_ERR_KERNEL_PANIC);
	}

	/* the registers do not survive a power cycle of the CPU */
	_current_cpu->arch.vector_owner = NULL;
}

static int vector_boot_init(void)
{
	z_riscv_vector_init();

	return 0;
}

SYS_INIT(vector_boot_init, PRE_KERNEL_1, 0);
