/*
 * Copyright (c) 2021 Carlo Caione <ccaione@baylibre.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_ARCH_ARM64_LIB_HELPERS_H_
#define ZEPHYR_INCLUDE_ARCH_ARM64_LIB_HELPERS_H_

#ifndef _ASMLANGUAGE

#include <zephyr/arch/arm64/cpu.h>
#include <stdint.h>

/** @cond INTERNAL_HIDDEN */

/* All the macros need a memory clobber */

#define read_sysreg(reg)						\
({									\
	uint64_t reg_val;						\
	/* Read the system register */					\
	__asm__ volatile ("mrs %0, " STRINGIFY(reg)			\
			  : "=r" (reg_val) :: "memory");		\
	reg_val;							\
})

#define write_sysreg(val, reg)						\
({									\
	uint64_t reg_val = (val);					\
	/* Write the value to the system register */			\
	__asm__ volatile ("msr " STRINGIFY(reg) ", %0"			\
			  :: "r" (reg_val) : "memory");			\
})

#define zero_sysreg(reg)						\
({									\
	/* Write zero to the system register */				\
	__asm__ volatile ("msr " STRINGIFY(reg) ", xzr"			\
			  ::: "memory");				\
})

#define MAKE_REG_HELPER(reg)						\
	static ALWAYS_INLINE uint64_t read_##reg(void)			\
	{								\
		return read_sysreg(reg);				\
	}								\
	static ALWAYS_INLINE void write_##reg(uint64_t val)		\
	{								\
		write_sysreg(val, reg);					\
	}								\
	static ALWAYS_INLINE void zero_##reg(void)			\
	{								\
		zero_sysreg(reg);					\
	}

#define MAKE_REG_HELPER_EL123(reg) \
	MAKE_REG_HELPER(reg##_el1) \
	MAKE_REG_HELPER(reg##_el2) \
	MAKE_REG_HELPER(reg##_el3)

MAKE_REG_HELPER(ccsidr_el1);
MAKE_REG_HELPER(clidr_el1);
MAKE_REG_HELPER(cntfrq_el0);
MAKE_REG_HELPER(cnthctl_el2);
MAKE_REG_HELPER(cnthp_ctl_el2);
MAKE_REG_HELPER(cnthps_ctl_el2);
MAKE_REG_HELPER(cntv_ctl_el0)
MAKE_REG_HELPER(cntv_cval_el0)
MAKE_REG_HELPER(cntp_cval_el0)
MAKE_REG_HELPER(cntps_cval_el1)
MAKE_REG_HELPER(cntvct_el0);
MAKE_REG_HELPER(cntvoff_el2);
MAKE_REG_HELPER(currentel);
MAKE_REG_HELPER(csselr_el1);
MAKE_REG_HELPER(daif)
MAKE_REG_HELPER(hcr_el2);
MAKE_REG_HELPER(id_aa64pfr0_el1);
MAKE_REG_HELPER(id_aa64pfr1_el1);
MAKE_REG_HELPER(id_aa64mmfr0_el1);
MAKE_REG_HELPER(id_aa64isar0_el1);
MAKE_REG_HELPER(id_aa64isar1_el1);
MAKE_REG_HELPER(id_aa64isar2_el1);
MAKE_REG_HELPER(mpidr_el1);
MAKE_REG_HELPER(par_el1);
#if !defined(CONFIG_ARMV8_R)
MAKE_REG_HELPER(scr_el3);
#endif /* CONFIG_ARMV8_R */
MAKE_REG_HELPER(tpidrro_el0);
MAKE_REG_HELPER(tpidr_el1);
MAKE_REG_HELPER(vmpidr_el2);
MAKE_REG_HELPER(sp_el0);
MAKE_REG_HELPER(mdscr_el1);
MAKE_REG_HELPER(id_aa64dfr0_el1);

MAKE_REG_HELPER_EL123(actlr)
MAKE_REG_HELPER_EL123(cpacr)
MAKE_REG_HELPER_EL123(cptr)
MAKE_REG_HELPER_EL123(elr)
MAKE_REG_HELPER_EL123(esr)
MAKE_REG_HELPER_EL123(far)
MAKE_REG_HELPER_EL123(mair)
MAKE_REG_HELPER_EL123(sctlr)
MAKE_REG_HELPER_EL123(spsr)
MAKE_REG_HELPER_EL123(tcr)
MAKE_REG_HELPER_EL123(ttbr0)
MAKE_REG_HELPER_EL123(vbar)
MAKE_REG_HELPER_EL123(zcr)

#if defined(CONFIG_ARM_MPU)
/* Armv8-R aarch64 mpu registers */
#define mpuir_el1	S3_0_c0_c0_4
#define prselr_el1	S3_0_c6_c2_1
#define prbar_el1	S3_0_c6_c8_0
#define prlar_el1	S3_0_c6_c8_1

MAKE_REG_HELPER(mpuir_el1);
MAKE_REG_HELPER(prselr_el1);
MAKE_REG_HELPER(prbar_el1);
MAKE_REG_HELPER(prlar_el1);
#endif

/* Unmask debug exceptions on this CPU. */
static ALWAYS_INLINE void enable_debug_exceptions(void)
{
	__asm__ volatile ("msr DAIFClr, %0"
			  :: "i" (DAIFCLR_DBG_BIT) : "memory");
}

/* Mask debug exceptions on this CPU. */
static ALWAYS_INLINE void disable_debug_exceptions(void)
{
	__asm__ volatile ("msr DAIFSet, %0"
			  :: "i" (DAIFSET_DBG_BIT) : "memory");
}

/* Unmask SError exceptions on this CPU. */
static ALWAYS_INLINE void enable_serror_exceptions(void)
{
	__asm__ volatile ("msr DAIFClr, %0"
			  :: "i" (DAIFCLR_ABT_BIT) : "memory");
}

/* Mask SError exceptions on this CPU. */
static ALWAYS_INLINE void disable_serror_exceptions(void)
{
	__asm__ volatile ("msr DAIFSet, %0"
			  :: "i" (DAIFSET_ABT_BIT) : "memory");
}

/* Unmask IRQs on this CPU. */
static ALWAYS_INLINE void enable_irq(void)
{
	__asm__ volatile ("msr DAIFClr, %0"
			  :: "i" (DAIFCLR_IRQ_BIT) : "memory");
}

/* Mask IRQs on this CPU. */
static ALWAYS_INLINE void disable_irq(void)
{
	__asm__ volatile ("msr DAIFSet, %0"
			  :: "i" (DAIFSET_IRQ_BIT) : "memory");
}

/* Unmask FIQs on this CPU. */
static ALWAYS_INLINE void enable_fiq(void)
{
	__asm__ volatile ("msr DAIFClr, %0"
			  :: "i" (DAIFCLR_FIQ_BIT) : "memory");
}

/* Mask FIQs on this CPU. */
static ALWAYS_INLINE void disable_fiq(void)
{
	__asm__ volatile ("msr DAIFSet, %0"
			  :: "i" (DAIFSET_FIQ_BIT) : "memory");
}

/* Send an event to all CPUs. */
#define sev()	__asm__ volatile("sev" : : : "memory")
/* Wait for an event, or an interrupt. */
#define wfe()	__asm__ volatile("wfe" : : : "memory")
/* Wait for an interrupt. */
#define wfi()	__asm__ volatile("wfi" : : : "memory")
/* Wait for an event, at most until the virtual counter reaches v. */
#define wfet(v)	__asm__ volatile("msr S0_3_C1_C0_0, %0" :: "r"(v) : "memory")
/* Wait for an interrupt, at most until the virtual counter reaches v. */
#define wfit(v)	__asm__ volatile("msr S0_3_C1_C0_1, %0" :: "r"(v) : "memory")

static inline bool is_wfxt_implemented(void)
{
	return ((read_id_aa64isar2_el1() >> ID_AA64ISAR2_WFXT_SHIFT)
		& ID_AA64ISAR2_WFXT_MASK) != 0;
}

static inline bool is_el_implemented(unsigned int el)
{
	unsigned int shift;

	if (el > 3) {
		return false;
	}

	shift = ID_AA64PFR0_EL1_SHIFT * el;

	return (((read_id_aa64pfr0_el1() >> shift) & ID_AA64PFR0_ELX_MASK) != 0U);
}

static ALWAYS_INLINE uint32_t get_current_el(void)
{
	uint64_t el = (read_currentel() >> MODE_EL_SHIFT) & MODE_EL_MASK;

	return (uint32_t)el;
}

static inline bool is_el_highest_implemented(void)
{
	uint32_t el_highest;
	uint32_t curr_el;

	el_highest = (uint32_t)(read_id_aa64pfr0_el1() & 0xFFFFU);
	el_highest = (31U - __builtin_clz(el_highest)) / 4;

	curr_el = get_current_el();

	if (curr_el < el_highest) {
		return false;
	}

	return true;
}

static inline bool is_el2_sec_supported(void)
{
	return (((read_id_aa64pfr0_el1() >> ID_AA64PFR0_SEL2_SHIFT) &
		ID_AA64PFR0_SEL2_MASK) != 0U);
}

static inline bool is_in_secure_state(void)
{
	/* We cannot read SCR_EL3 from EL2 or EL1 */
	return !IS_ENABLED(CONFIG_ARMV8_A_NS);
}

static inline bool is_sve_implemented(void)
{
	return (((read_id_aa64pfr0_el1() >> ID_AA64PFR0_SVE_SHIFT) & ID_AA64PFR0_SVE_MASK) != 0U);
}

#if defined(CONFIG_ARM64_PMUV3)
MAKE_REG_HELPER(pmcr_el0);
MAKE_REG_HELPER(pmceid0_el0);
MAKE_REG_HELPER(pmccntr_el0);
MAKE_REG_HELPER(pmcntenset_el0);
MAKE_REG_HELPER(pmcntenclr_el0);
MAKE_REG_HELPER(pmovsclr_el0);
MAKE_REG_HELPER(pmuserenr_el0);
MAKE_REG_HELPER(pmselr_el0);
MAKE_REG_HELPER(pmxevtyper_el0);
MAKE_REG_HELPER(pmxevcntr_el0);
#endif /* CONFIG_ARM64_PMUV3 */

#ifdef CONFIG_ARM_PAC
/* PAC Key Register Helpers */
MAKE_REG_HELPER(apiakeylo_el1);
MAKE_REG_HELPER(apiakeyhi_el1);
MAKE_REG_HELPER(apibkeylo_el1);
MAKE_REG_HELPER(apibkeyhi_el1);
MAKE_REG_HELPER(apdakeylo_el1);
MAKE_REG_HELPER(apdakeyhi_el1);
MAKE_REG_HELPER(apdbkeylo_el1);
MAKE_REG_HELPER(apdbkeyhi_el1);
MAKE_REG_HELPER(apgakeylo_el1);
MAKE_REG_HELPER(apgakeyhi_el1);
#endif /* CONFIG_ARM_PAC */

/** @endcond */

#endif /* !_ASMLANGUAGE */

#endif /* ZEPHYR_INCLUDE_ARCH_ARM64_LIB_HELPERS_H_ */
