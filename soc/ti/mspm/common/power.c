/*
 * Copyright (c) 2025 Linumiz GmbH
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <cmsis_core.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/pm.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include <soc_sysctl.h>

LOG_MODULE_DECLARE(soc, CONFIG_SOC_LOG_LEVEL);

#define MSPM_SYSCTL_ADDR DT_REG_ADDR(DT_NODELABEL(sysctl))

#define PM_CLK_WAIT_RETRIES 1000U

static inline void sysctl_update(uint32_t offset, uint32_t mask, uint32_t val)
{
	mm_reg_t addr = MSPM_SYSCTL_ADDR + offset;

	sys_write32((sys_read32(addr) & ~mask) | (val & mask), addr);
}

static inline void sysctl_wait_clkstatus(uint32_t mask, uint32_t expect)
{
	mm_reg_t addr = MSPM_SYSCTL_ADDR + SYSCTL_CLKSTATUS_OFFSET;
	uint32_t retries = PM_CLK_WAIT_RETRIES;

	while (((sys_read32(addr) & mask) != expect) && (retries > 0U)) {
		retries--;
	}
}

#if !defined(CONFIG_SOC_SERIES_MSPM33C)
#define MCLK_FROM_HSCLK DT_SAME_NODE(DT_CLOCKS_CTLR(DT_NODELABEL(mclk)), DT_NODELABEL(hsclk))

static inline void sysosc_enable(void)
{
	sysctl_update(SYSCTL_SYSOSCCFG_OFFSET, SYSCTL_SYSOSCCFG_DISABLE, 0);
}

static inline void sysosc_disable(void)
{
	sysctl_update(SYSCTL_SYSOSCCFG_OFFSET, SYSCTL_SYSOSCCFG_DISABLE, SYSCTL_SYSOSCCFG_DISABLE);
}

/* MCLK from LFCLK. SYSOSC must be left enabled or disabled by the caller. */
static inline void mclk_to_lfclk(void)
{
	sysctl_update(SYSCTL_MCLKCFG_OFFSET, SYSCTL_MCLKCFG_USEHSCLK, 0);
	sysctl_wait_clkstatus(SYSCTL_CLKSTATUS_HSCLKMUX, 0);

	sysctl_update(SYSCTL_MCLKCFG_OFFSET, SYSCTL_MCLKCFG_USELFCLK, SYSCTL_MCLKCFG_USELFCLK);
	sysctl_wait_clkstatus(SYSCTL_CLKSTATUS_CURMCLKSEL, SYSCTL_CLKSTATUS_CURMCLKSEL);
}

/* MCLK back to the boot time source. SYSOSC must already be enabled. */
static inline void mclk_restore(void)
{
	sysctl_update(SYSCTL_MCLKCFG_OFFSET, SYSCTL_MCLKCFG_USELFCLK, 0);
	sysctl_wait_clkstatus(SYSCTL_CLKSTATUS_CURMCLKSEL, 0);

	if (MCLK_FROM_HSCLK) {
		sysctl_update(SYSCTL_MCLKCFG_OFFSET, SYSCTL_MCLKCFG_USEHSCLK,
			      SYSCTL_MCLKCFG_USEHSCLK);
		sysctl_wait_clkstatus(SYSCTL_CLKSTATUS_HSCLKMUX, SYSCTL_CLKSTATUS_HSCLKMUX);
	}
}
#endif /* !CONFIG_SOC_SERIES_MSPM33C */

enum mspm0_run_substate {
	MSPM0_RUN_SLEEP0 = 1, /* MCLK from SYSOSC */
	MSPM0_RUN_SLEEP1,     /* MCLK from LFCLK, SYSOSC on */
	MSPM0_RUN_SLEEP2,     /* MCLK from LFCLK, SYSOSC off */
};

enum mspm0_stop_substate {
	MSPM0_STOP0 = 1, /* SYSOSC keeps running */
	MSPM0_STOP1,     /* SYSOSC gear-shifted to 4 MHz */
	MSPM0_STOP2,     /* SYSOSC disabled */
};

enum mspm0_standby_substate {
	MSPM0_STANDBY0 = 1, /* ULPCLK/LFCLK stays available to all PD0 peripherals */
	MSPM0_STANDBY1,     /* ULPCLK/LFCLK gated to PD0, only TIMG0/1 and RTC clocked */
};

static void set_mode_run(uint8_t state)
{
#if defined(CONFIG_SOC_SERIES_MSPM33C)
	/* MSPM33C has a single combined RUN/SLEEP policy: no MCLK source tiering. */
	ARG_UNUSED(state);
#else
	switch (state) {
	case MSPM0_RUN_SLEEP0:
		sysosc_enable();
		mclk_restore();
		break;
	case MSPM0_RUN_SLEEP1:
		sysosc_enable();
		mclk_to_lfclk();
		break;
	case MSPM0_RUN_SLEEP2:
		mclk_to_lfclk();
		sysosc_disable();
		break;
	default:
		return;
	}
#endif /* !CONFIG_SOC_SERIES_MSPM33C */

	SCB->SCR &= ~SCB_SCR_SLEEPDEEP_Msk;
}

static void set_mode_stop(uint8_t state)
{
	sys_write32(SYSCTL_PMODECFG_DSLEEP_VAL_STOP, MSPM_SYSCTL_ADDR + SYSCTL_PMODECFG_OFFSET);
	SCB->SCR |= SCB_SCR_SLEEPDEEP_Msk;

#if defined(CONFIG_SOC_SERIES_MSPM33C)
	/* MSPM33C's STOP mode never touches SYSOSC: there is only one STOP policy. */
	ARG_UNUSED(state);
#else
	switch (state) {
	case MSPM0_STOP0:
		sysctl_update(SYSCTL_SYSOSCCFG_OFFSET,
			      SYSCTL_SYSOSCCFG_USE4MHZSTOP | SYSCTL_SYSOSCCFG_DISABLESTOP, 0);
		break;
	case MSPM0_STOP1:
		sysctl_update(SYSCTL_SYSOSCCFG_OFFSET,
			      SYSCTL_SYSOSCCFG_USE4MHZSTOP | SYSCTL_SYSOSCCFG_DISABLESTOP,
			      SYSCTL_SYSOSCCFG_USE4MHZSTOP);
		break;
	case MSPM0_STOP2:
		sysctl_update(SYSCTL_SYSOSCCFG_OFFSET,
			      SYSCTL_SYSOSCCFG_USE4MHZSTOP | SYSCTL_SYSOSCCFG_DISABLESTOP,
			      SYSCTL_SYSOSCCFG_DISABLESTOP);
		break;
	default:
		return;
	}
#endif /* !CONFIG_SOC_SERIES_MSPM33C */
}

static void set_mode_standby(uint8_t state)
{
	sys_write32(SYSCTL_PMODECFG_DSLEEP_VAL_STANDBY, MSPM_SYSCTL_ADDR + SYSCTL_PMODECFG_OFFSET);
	SCB->SCR |= SCB_SCR_SLEEPDEEP_Msk;

	switch (state) {
	case MSPM0_STANDBY0:
		sysctl_update(SYSCTL_MCLKCFG_OFFSET, SYSCTL_MCLKCFG_STOPCLKSTBY, 0);
		break;
	case MSPM0_STANDBY1:
		sysctl_update(SYSCTL_MCLKCFG_OFFSET, SYSCTL_MCLKCFG_STOPCLKSTBY,
			      SYSCTL_MCLKCFG_STOPCLKSTBY);
		break;
	default:
		return;
	}
}

static void enter_wfi(void)
{
#ifdef CONFIG_PM_STATE_SET_IRQ_UNLOCKED
	__WFI();
#else
	unsigned int key = arch_pm_state_set_prepare();

	__WFI();
	arch_pm_state_set_finish(key);
#endif /* CONFIG_PM_STATE_SET_IRQ_UNLOCKED */
}

void pm_state_set(enum pm_state state, uint8_t substate_id)
{
	switch (state) {
	case PM_STATE_RUNTIME_IDLE:
		set_mode_run(substate_id);
		break;
	case PM_STATE_SUSPEND_TO_IDLE:
		set_mode_stop(substate_id);
		break;
	case PM_STATE_STANDBY:
		set_mode_standby(substate_id);
		break;
	default:
		LOG_DBG("Unsupported power state %u", state);
		return;
	}

	enter_wfi();
}

void pm_state_exit_post_ops(enum pm_state state, uint8_t substate_id)
{
	set_mode_run(MSPM0_RUN_SLEEP0);
	irq_unlock(0);
}
