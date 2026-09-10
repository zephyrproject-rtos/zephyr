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
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/mspm0_clock_control.h>
#include <zephyr/drivers/syscon.h>
#include <zephyr/logging/log.h>

#include <soc_sysctl.h>

LOG_MODULE_DECLARE(soc, CONFIG_SOC_LOG_LEVEL);

static const struct device *const sysctl_dev = DEVICE_DT_GET(DT_NODELABEL(sysctl));

#if !defined(CONFIG_SOC_SERIES_MSPM33C)
static const struct device *const ckm_dev = DEVICE_DT_GET(DT_NODELABEL(ckm));

static int mclk_set_source(enum mspm0_clock_source source)
{
	struct mspm0_sys_clock mclk = {.clk = MSPM0_CLOCK_MCLK};

	return clock_control_configure(ckm_dev, (clock_control_subsys_t)&mclk, &source);
}

static int sysosc_enable(void)
{
	struct mspm0_sys_clock sysosc = {.clk = MSPM0_CLOCK_SYSOSC};

	return clock_control_on(ckm_dev, (clock_control_subsys_t)&sysosc);
}

static int sysosc_disable(void)
{
	struct mspm0_sys_clock sysosc = {.clk = MSPM0_CLOCK_SYSOSC};

	return clock_control_off(ckm_dev, (clock_control_subsys_t)&sysosc);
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

		/* restore based on boot time configuration */
		if (DT_SAME_NODE(DT_CLOCKS_CTLR(DT_NODELABEL(mclk)), DT_NODELABEL(hsclk))) {
			mclk_set_source(MSPM0_CLOCK_SRC_HSCLK);
		} else {
			mclk_set_source(MSPM0_CLOCK_SRC_SYSOSC);
		}
		break;
	case MSPM0_RUN_SLEEP1:
		sysosc_enable();
		mclk_set_source(MSPM0_CLOCK_SRC_LFCLK);
		break;
	case MSPM0_RUN_SLEEP2:
		mclk_set_source(MSPM0_CLOCK_SRC_LFCLK);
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
	syscon_write_reg(sysctl_dev, SYSCTL_PMODECFG_OFFSET, SYSCTL_PMODECFG_DSLEEP_VAL_STOP);
	SCB->SCR |= SCB_SCR_SLEEPDEEP_Msk;

#if defined(CONFIG_SOC_SERIES_MSPM33C)
	/* MSPM33C's STOP mode never touches SYSOSC: there is only one STOP policy. */
	ARG_UNUSED(state);
#else
	switch (state) {
	case MSPM0_STOP0:
		syscon_update_bits(sysctl_dev, SYSCTL_SYSOSCCFG_OFFSET,
				   SYSCTL_SYSOSCCFG_USE4MHZSTOP | SYSCTL_SYSOSCCFG_DISABLESTOP, 0);
		break;
	case MSPM0_STOP1:
		syscon_update_bits(sysctl_dev, SYSCTL_SYSOSCCFG_OFFSET,
				   SYSCTL_SYSOSCCFG_USE4MHZSTOP | SYSCTL_SYSOSCCFG_DISABLESTOP,
				   SYSCTL_SYSOSCCFG_USE4MHZSTOP);
		break;
	case MSPM0_STOP2:
		syscon_update_bits(sysctl_dev, SYSCTL_SYSOSCCFG_OFFSET,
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
	syscon_write_reg(sysctl_dev, SYSCTL_PMODECFG_OFFSET, SYSCTL_PMODECFG_DSLEEP_VAL_STANDBY);
	SCB->SCR |= SCB_SCR_SLEEPDEEP_Msk;

	switch (state) {
	case MSPM0_STANDBY0:
		syscon_update_bits(sysctl_dev, SYSCTL_MCLKCFG_OFFSET, SYSCTL_MCLKCFG_STOPCLKSTBY,
				   0);
		break;
	case MSPM0_STANDBY1:
		syscon_update_bits(sysctl_dev, SYSCTL_MCLKCFG_OFFSET, SYSCTL_MCLKCFG_STOPCLKSTBY,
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
