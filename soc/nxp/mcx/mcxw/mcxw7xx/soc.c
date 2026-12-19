/*
 * Copyright 2023-2024, 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/arch/cpu.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/linker/sections.h>
#include <zephyr/logging/log.h>

#include <soc.h>

#include <fsl_ccm32k.h>
#include <fsl_common.h>
#include <fsl_clock.h>
#include <fsl_cmc.h>
#include <fsl_spc.h>

LOG_MODULE_REGISTER(soc, CONFIG_SOC_LOG_LEVEL);

#if defined(CONFIG_SOC_VENDOR_NXP_NBU_DEBUG) && defined(CONFIG_ARM_ON_ENTER_CPU_IDLE_HOOK) &&      \
	!defined(CONFIG_PM)
#include "fwk_nbu_dbg.h"
#include "soc_common.h"
#endif

#define MCXW7_CMC_ADDR (CMC_Type *)DT_REG_ADDR(DT_INST(0, nxp_cmc))
#define MCXW7_SPC_ADDR (SPC_Type *)DT_REG_ADDR(DT_INST(0, nxp_spc))

extern uint32_t SystemCoreClock;
extern void nxp_nbu_init(void);

#ifdef CONFIG_NXP_MCXW7XX_BOOT_HEADER
extern char z_main_stack[];
extern char _flash_used[];

extern void z_arm_reset(void);
extern void z_arm_nmi(void);
extern void z_arm_hard_fault(void);
extern void z_arm_mpu_fault(void);
extern void z_arm_bus_fault(void);
extern void z_arm_usage_fault(void);
extern void z_arm_secure_fault(void);
extern void z_arm_svc(void);
extern void z_arm_debug_monitor(void);
extern void z_arm_pendsv(void);
extern void sys_clock_isr(void);
extern void z_arm_exc_spurious(void);

#ifdef CONFIG_USE_SWITCH
#define PENDSV_VEC z_arm_exc_spurious
#else
#define PENDSV_VEC z_arm_pendsv
#endif

__imx_boot_ivt_section void (*const image_vector_table[])(void) = {
	(void (*)())(z_main_stack + CONFIG_MAIN_STACK_SIZE), /* 0x00 */
	z_arm_reset,                                         /* 0x04 */
	z_arm_nmi,                                           /* 0x08 */
	z_arm_hard_fault,                                    /* 0x0C */
	z_arm_mpu_fault,                                     /* 0x10 */
	z_arm_bus_fault,                                     /* 0x14 */
	z_arm_usage_fault,                                   /* 0x18 */
#if defined(CONFIG_ARM_SECURE_FIRMWARE)
	z_arm_secure_fault, /* 0x1C */
#else
	z_arm_exc_spurious,
#endif                                               /* CONFIG_ARM_SECURE_FIRMWARE */
	(void (*)())((uintptr_t)_flash_used),        /* 0x20, imageLength. */
	0,                                           /* 0x24, imageType (Plain Image) */
	0,                                           /* 0x28, authBlockOffset/crcChecksum */
	z_arm_svc,                                   /* 0x2C */
	z_arm_debug_monitor,                         /* 0x30 */
	(void (*)())((uintptr_t)image_vector_table), /* 0x34, imageLoadAddress. */
	PENDSV_VEC,                                /* 0x38 */
#if defined(CONFIG_SYS_CLOCK_EXISTS) && defined(CONFIG_CORTEX_M_SYSTICK_INSTALL_ISR)
	sys_clock_isr, /* 0x3C */
#else
	z_arm_exc_spurious,
#endif
};
#endif /* CONFIG_NXP_MCXW7XX_BOOT_HEADER */

#if !defined(CONFIG_SOC_MCXW70AC) && !defined(CONFIG_TRUSTED_EXECUTION_NONSECURE)
static void vbat_init(void)
{
	VBAT_Type *base = (VBAT_Type *)DT_REG_ADDR(DT_NODELABEL(vbat));

	/* Write 1 to Clear POR detect status bit.
	 *
	 * Clearing this bit is acknowledement
	 * that software has recognized a power on reset.
	 *
	 * This avoids also niche issues with NVIC read/write
	 * when searching for available interrupt lines.
	 */
	base->STATUSA |= VBAT_STATUSA_POR_DET_MASK;
};
#endif

void soc_early_init_hook(void)
{
#if !defined(CONFIG_TRUSTED_EXECUTION_NONSECURE)
	unsigned int oldLevel; /* old interrupt lock level */

	/* disable interrupts */
	oldLevel = irq_lock();

#if defined(CONFIG_SOC_MCXW727C)
	/* Open TRDC access to the peripherals this SoC uses before any of the
	 * register accesses below. MCXW72-only (per-NPI MBC layout differs).
	 *
	 * This runs as early as Zephyr can reach: soc_reset_hook and SystemInit
	 * have already executed by this point, and SystemInit, unconditionally
	 * writes SPC0 (glitch-detect config) and, when DISABLE_WDOG is set, WDOG0.
	 * Zephyr cannot program TRDC before those accesses because its own boot code
	 * must already be fetching from code flash and running from the ECC TCM
	 * banks to get here.
	 *
	 * Handoff for a TRDC-locked Sentinel boot: Sentinel must pre-grant the
	 * minimal blocks the pre-hook path touches - code flash (execution),
	 * the ECC TCM RAM banks, SPC0 and WDOG0 - before it starts this image.
	 * nxp_mcxw72_trdc_init() then opens the full peripheral set the kernel
	 * and enabled drivers need for the rest of boot.
	 */
	nxp_mcxw72_trdc_init();
#endif

#if defined(CONFIG_PM) || defined(CONFIG_POWEROFF)
	/*
	 * A wakeup from Power Down or Deep Power Down goes through a reset: release
	 * the peripheral and IO pad isolation, and clear the low-power requests
	 * left from the entry.
	 */
	if ((CMC_GetSystemResetStatus(MCXW7_CMC_ADDR) & kCMC_WakeUpReset) != 0U) {
		SPC_ClearPeriphIOIsolationFlag(MCXW7_SPC_ADDR);
		for (uint32_t i = 0U; i < SPC_PD_STATUS_COUNT; i++) {
			SPC_ClearPowerDomainLowPowerRequestFlag(MCXW7_SPC_ADDR,
								(spc_power_domain_id_t)i);
		}
		SPC_ClearLowPowerRequest(MCXW7_SPC_ADDR);
	}
#endif

#ifdef CONFIG_SOC_MCXW70AC
	/* This is temporarily placed in the SoC layer.
	 * Once TSTMR support is available, this logic should be moved to the
	 * dedicated TSTMR implementation.
	 */
	CLOCK_EnableClock(kCLOCK_Tstmr0);
	CLOCK_EnableClock(kCLOCK_Fro_hf_div);
#endif

#ifndef CONFIG_SOC_MCXW70AC
	/* Smart power switch initialization */
	vbat_init();
#endif

	/* Apply the active-mode DCDC output voltage from device tree. This is
	 * required (independently of CONFIG_PM) to reach the configured BLE TX
	 * power, and is a no-op when no voltage is configured.
	 */
	nxp_mcxw7x_dcdc_init();

	if (IS_ENABLED(CONFIG_PM)) {
		nxp_mcxw7x_power_init();
	}

	/* restore interrupt state */
	irq_unlock(oldLevel);
#endif /* ! CONFIG_TRUSTED_EXECUTION_NONSECURE */
}

static int soc_nbu_init(void)
{
#if !defined(CONFIG_TRUSTED_EXECUTION_NONSECURE)
#if defined(CONFIG_NXP_NBU)
	nxp_nbu_init();
#elif defined(CONFIG_PM) && defined(CONFIG_SOC_MCXW70AC)
	/* Hold the NBU CM3 in reset as not used. The radio domain low-power entry
	 * is requested for each low-power state in pm_state_set().
	 */
	RFMC->RF2P4GHZ_CTRL |= RFMC_RF2P4GHZ_CTRL_CPU_RST_MASK;
#elif defined(CONFIG_PM)
	/* Shutdown NBU as not used */

	/* Reset all RFMC registers and put the NBU CM3 in reset */
	RFMC->CTRL |= RFMC_CTRL_RFMC_RST(0x1U);
	/* Wait for a few microseconds before releasing the NBU reset,
	 * without this the system may hang in the loop waiting for FRO clock valid
	 */
	k_busy_wait(31U);
	/* Release NBU reset */
	RFMC->CTRL &= ~RFMC_CTRL_RFMC_RST_MASK;

	/* NBU was probably in low power before the RFMC reset, so we need to wait for the FRO clock
	 * to be valid before accessing RF_CMC
	 */
	while ((RFMC->RF2P4GHZ_STAT & RFMC_RF2P4GHZ_STAT_FRO_CLK_VLD_STAT_MASK) == 0U) {
		;
	}

	/* Force low power entry request to the radio domain */
	RF_CMC1->RADIO_LP |= RF_CMC1_RADIO_LP_CK(0x2);
	RFMC->RF2P4GHZ_CTRL |= RFMC_RF2P4GHZ_CTRL_LP_ENTER(0x1U);
#endif
#if !defined(CONFIG_SOC_MCXW716C)
	/* Allow wakeup from the debugger */
	RFMC->RF2P4GHZ_CFG |= RFMC_RF2P4GHZ_CFG_FORCE_DBG_PWRUP_ACK_MASK;
	CMC_EnableDebugOperation(MCXW7_CMC_ADDR, true);
#endif
#endif /* ! CONFIG_TRUSTED_EXECUTION_NONSECURE */
	return 0;
}

/* soc_nbu_init may call k_busy_wait, which requires the system timer to be initialized
 * (available by early PRE_KERNEL_2).
 */
SYS_INIT(soc_nbu_init, PRE_KERNEL_2, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);

/*
 * With CONFIG_PM, pm_policy_next_state() (power.c) already checks the NBU
 * state on each idle entry, including the k_cpu_idle() fallback taken when
 * it returns no state, so the idle hook is only needed without PM.
 * A state forced with pm_state_force() skips the policy and the NBU check.
 */

/*
 * Called by k_cpu_idle() / k_cpu_atomic_idle() before WFI. Check the NBU
 * state (fault, assert, warning) register only; a report, if any, is
 * deferred to a work item. Skip WFI when a report was scheduled.
 */
#if defined(CONFIG_SOC_VENDOR_NXP_NBU_DEBUG) && defined(CONFIG_ARM_ON_ENTER_CPU_IDLE_HOOK) &&      \
	!defined(CONFIG_PM)
bool z_arm_on_enter_cpu_idle(void)
{
	NBUDBG_StateCheck();

	return !nxp_nbu_dbg_report_pending();
}
#endif /* CONFIG_SOC_VENDOR_NXP_NBU_DEBUG && CONFIG_ARM_ON_ENTER_CPU_IDLE_HOOK && !CONFIG_PM */
