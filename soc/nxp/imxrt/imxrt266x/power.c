/* SPDX-FileCopyrightText: Copyright 2026 NXP */
/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/arch/arch_interface.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/power_domain/pdcon_power_domain.h>
#include <zephyr/drivers/regulator/nxp_pmu_powercon.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/pm.h>
#include <zephyr/sys/util.h>

#include <fsl_clock.h>
#include <fsl_power.h>

LOG_MODULE_REGISTER(soc_power, CONFIG_SOC_LOG_LEVEL);

#define POWER_SUBSTATE_ID(label) DT_PROP(DT_NODELABEL(label), substate_id)

/* Compile out the profile path when no regulator has a low-power request. */
#define COUNT_LP_PROFILES(output) DT_CHILD_NUM_STATUS_OKAY(output) +
#define HAS_LP_PROFILES                                                                            \
	(IS_ENABLED(CONFIG_REGULATOR_NXP_PMU_POWERCON) &&                                          \
	 (DT_FOREACH_CHILD(DT_NODELABEL(pmu_powercon), COUNT_LP_PROFILES) 0) > 0)

static pdcon_event_t sleep_event(const struct device *pd_dev)
{
	/* PDCON prepares devices first. Only this standby request can remove power. */
	return pdcon_pd_is_off_ready(pd_dev) ? kPDCON_EventPowerOff : kPDCON_EventNoneOrActive;
}

/*
 * Device PM has finished suspending devices and gating their root clocks.
 * POWERCON supplies the Active defaults. PDCON supplies the requested
 * standby events for this transition. PDRUNCFG stays unchanged.
 */
struct standby_requests {
	power_pmu_state_t active_pmu;
	uint32_t active_sources;
	uint32_t active_roots;
	pdcon_event_t npu_event;
	pdcon_event_t comm_event;
	pdcon_event_t media_event;
};

static int get_standby_requests(struct standby_requests *requests)
{
	/* A missing driver or disabled domain leaves the corresponding supply on. */
	if (IS_ENABLED(CONFIG_POWER_DOMAIN_NXP_PDCON)) {
		requests->npu_event = sleep_event(DEVICE_DT_GET_OR_NULL(DT_NODELABEL(pd_npu)));
		requests->comm_event = sleep_event(DEVICE_DT_GET_OR_NULL(DT_NODELABEL(pd_comm)));
		requests->media_event = sleep_event(DEVICE_DT_GET_OR_NULL(DT_NODELABEL(pd_media)));
	}

	/* A preempted regulator writer cannot finish while the idle thread waits. */
	if (POWER_TryLockRunRegulatorCtrl() != kStatus_Success) {
		return -EBUSY;
	}
	requests->active_pmu.word = POWERCON_GetPmucfgActive(SYSCON__POWERCON_SOC_CTRL);
	requests->active_sources = POWERCON_GetCsrccfgActive(SYSCON__POWERCON_SOC_CTRL);
	requests->active_roots = POWERCON_GetRcgcfgActive(SYSCON__POWERCON_SOC_CTRL);
	POWER_UnlockRunRegulatorCtrl();

	return 0;
}

static inline bool root_clock_enabled(const struct standby_requests *requests,
				      power_root_clock_t root)
{
	return ((requests->active_roots & BIT(root)) != 0U) ? true : false;
}

/*
 * Both HAL types use these clock fields. Keep the seven fixed sources on
 * and inherit the direct LDOA/LDOQ requests and root gates from Active.
 * The HAL also enables the two WAKE roots for Deep Sleep.
 */
#define STANDBY_CLOCKS(requests)                                                                   \
	.enableLdoa0V8ClockSource =                                                                \
		(((requests)->active_sources & CLOCK_CGUANA_FSM_LDOA) != 0U) ? true : false,       \
	.enableFro192MClockSource = true, .enableFro12MClockSource = true,                         \
	.enableMainPllClockSource = true, .enableCorePllClockSource = true,                        \
	.enableSysPllClockSource = true,                                                           \
	.enableLdoq0V8ClockSource =                                                                \
		(((requests)->active_sources & CLOCK_CGUANA_FSM_LDOQ) != 0U) ? true : false,       \
	.enableSxoscClockSource = true, .enableFro12MLpClockSource = true,                         \
	.enableComputeRootClock = root_clock_enabled(requests, kPOWER_RootClock_COMPUTE_SS),       \
	.enableMainRootClock = root_clock_enabled(requests, kPOWER_RootClock_MAIN_SS),             \
	.enableWakeRootClock = root_clock_enabled(requests, kPOWER_RootClock_WAKE_SS),             \
	.enableCommRootClock = root_clock_enabled(requests, kPOWER_RootClock_COMM_SS),             \
	.enableMediaRootClock = root_clock_enabled(requests, kPOWER_RootClock_MEDIA_SS),           \
	.enableAudioRootClock = root_clock_enabled(requests, kPOWER_RootClock_AUDIO_SS),           \
	.enableWake1MRootClock = root_clock_enabled(requests, kPOWER_RootClock_WAKE_SS_1MHz),      \
	.enableWake2MRootClock = root_clock_enabled(requests, kPOWER_RootClock_WAKE_SS_2MHz)

/* Sleep mirrors the Active PMU requests. Only the DCDC bit needs enum conversion. */
static void prepare_sleep(const struct standby_requests *requests, power_sleep_config_t *config)
{
	const power_pmu_state_t pmu = requests->active_pmu;

	*config = (power_sleep_config_t){
		.setCpuDomainEvent = kPDCON_EventNoneOrActive,
		.setNpuDomainEvent = requests->npu_event,
		.setCommDomainEvent = requests->comm_event,
		.setMediaDomainEvent = requests->media_event,
		.setPmuMode = pmu.pmuMode,
		.setCoreLevel = pmu.coreLvl,
		.setDcdcMode = pmu.dcdcMode != 0U ? kPMU_DcdcModePWM : kPMU_DcdcModePFM,
		.setLdo0V8Mode = pmu.ldo0V8Mode,
		.setLdo1V8Mode = pmu.ldo1V8Mode,
		.setLdoVdda1V8Mode = pmu.ldoVdda1V8Mode,
		.enableHqref = (pmu.hqref != 0U) ? true : false,
		.enableSensors = pmu.word & GENMASK(5, 0),
		STANDBY_CLOCKS(requests),
	};
}

/* An LDO selects a preprogrammed trim bank. Off is encoded in the mode field. */
static uint8_t ldo_mode(const struct pmu_powercon_lp_profile *lp)
{
	if (lp == NULL) {
		return kPMU_LdoModeLP;
	}
	if (lp->output == PMU_POWERCON_LP_OFF) {
		return kPMU_LdoModeOff;
	}
	return lp->mode == PMU_POWERCON_LP_MODE_UNSPECIFIED ? kPMU_LdoModeLP : lp->mode;
}

/* The sensor enables are independent of the LDO mode bits in PMUCFG_STBY. */
static void apply_sensor(power_deep_sleep_config_t *config, uint8_t bit,
			 const struct pmu_powercon_lp_profile *lp)
{
	if (lp == NULL) {
		return;
	}
	if (lp->output == PMU_POWERCON_LP_OFF || lp->sensor == PMU_POWERCON_LP_OFF) {
		config->enableSensors &= ~BIT(bit);
	} else if (lp->sensor == PMU_POWERCON_LP_ON) {
		config->enableSensors |= BIT(bit);
	}
}

/*
 * Look up only the selected state. These requests change the standby
 * fields without writing Run registers or taking regulator references.
 */
static int apply_deep_sleep_lp_profiles(power_deep_sleep_config_t *config)
{
	struct pmu_powercon_lp_profiles lp;
	int ret;

	ret = pmu_powercon_get_lp_profiles(DEVICE_DT_GET(DT_NODELABEL(pmu_powercon)),
					   PM_STATE_SUSPEND_TO_IDLE, POWER_SUBSTATE_ID(deep_sleep),
					   &lp);
	if (ret != 0) {
		return ret;
	}

	/* DCDC stays on. Only the coarse voltage and PFM/PWM selection are banked. */
	if (lp.dcdc != NULL) {
		if (lp.dcdc->mode != PMU_POWERCON_LP_MODE_UNSPECIFIED) {
			config->setDcdcMode = lp.dcdc->mode;
		}
		if (lp.dcdc->voltage_uv != 0) {
			config->setCoreLevel = lp.dcdc_core_level;
		}
	}

	config->setLdo0V8Mode = ldo_mode(lp.ldo0v8);
	config->setLdo1V8Mode = ldo_mode(lp.ldo1v8);
	config->setLdoVdda1V8Mode = ldo_mode(lp.ldovdda);

	apply_sensor(config, 1U, lp.ldo0v8);
	apply_sensor(config, 2U, lp.ldo1v8);
	apply_sensor(config, 3U, lp.ldovdda);
	apply_sensor(config, 4U, lp.dcdc);

	/* LDOA and LDOQ have direct requests in CSRCCFG_STBY. Their trims are shared. */
	if (lp.ldoa != NULL && lp.ldoa->output != PMU_POWERCON_LP_UNSPECIFIED) {
		config->enableLdoa0V8ClockSource =
			(lp.ldoa->output == PMU_POWERCON_LP_ON) ? true : false;
	}
	if (lp.ldoq != NULL && lp.ldoq->output != PMU_POWERCON_LP_UNSPECIFIED) {
		config->enableLdoq0V8ClockSource =
			(lp.ldoq->output == PMU_POWERCON_LP_ON) ? true : false;
	}
	return 0;
}

/*
 * Deep Sleep starts with PMU LP and all three LDOs in LP. Only explicit
 * board requests override these defaults. Retain the CPU stack, code and
 * cache data. WAKE SRAM stays active. WAKE eDMA users configure TCD RAM separately.
 */
static int prepare_deep_sleep(const struct standby_requests *requests,
			      power_deep_sleep_config_t *config)
{
	const power_pmu_state_t pmu = requests->active_pmu;

	*config = (power_deep_sleep_config_t){
		.setCpuDomainEvent = kPDCON_EventNoneOrActive,
		.setNpuDomainEvent = requests->npu_event,
		.setCommDomainEvent = requests->comm_event,
		.setMediaDomainEvent = requests->media_event,
		.setPmuMode = kPMU_ModeLP,
		.setCoreLevel = pmu.coreLvl,
		.setDcdcMode = pmu.dcdcMode != 0U ? kPMU_DcdcModePWM : kPMU_DcdcModePFM,
		.setLdo0V8Mode = kPMU_LdoModeLP,
		.setLdo1V8Mode = kPMU_LdoModeLP,
		.setLdoVdda1V8Mode = kPMU_LdoModeLP,
		.enableHqref = (pmu.hqref != 0U) ? true : false,
		.enableSensors = pmu.word & GENMASK(5, 0),
		STANDBY_CLOCKS(requests),

		.setWakeSramMode = kMEMCON_PowerModeActive,
		.setComputeSram01Mode = kMEMCON_PowerModeRetention,
		.setOcram0M23Mode = kMEMCON_PowerModeRetention,
		.setOcram0M4Mode = kMEMCON_PowerModeRetention,
		.setOcram0M5Mode = kMEMCON_PowerModeRetention,
		.setOcram1M0Mode = kMEMCON_PowerModeRetention,
		.setOcram1M1Mode = kMEMCON_PowerModeRetention,
		.setOcram2M0Mode = kMEMCON_PowerModeRetention,
		.setOcram2M1Mode = kMEMCON_PowerModeRetention,
		.setLlcCacheMode = kMEMCON_PowerModeRetention,
		.setAudio8KbMode = kMEMCON_PowerModeRetention,
		.setM85TcmMode = kMEMCON_PowerModeRetention,
		.setNpuTcmMode = kMEMCON_PowerModeRetention,
		.setCommTcmMode = kMEMCON_PowerModeRetention,
		.setMediaTcmMode = kMEMCON_PowerModeRetention,
	};

	if (HAS_LP_PROFILES) {
		return apply_deep_sleep_lp_profiles(config);
	}
	return 0;
}

static void enter_sleep(void)
{
	struct standby_requests requests = {0};
	power_sleep_config_t config;
	unsigned int key;
	status_t status;

	if (get_standby_requests(&requests) != 0) {
		return;
	}
	prepare_sleep(&requests, &config);

	key = arch_pm_state_set_prepare();
	status = POWER_EnterSleep(&config);
	arch_pm_state_set_finish(key);
	if (status != kStatus_Success) {
		LOG_ERR("Sleep entry failed: %d", status);
	}
}

static void enter_deep_sleep(void)
{
	const clock_root_t root = kCLOCK_Root_CGU_MAIN_ROOTCLK;
	struct standby_requests requests = {0};
	power_deep_sleep_config_t config;
	uint32_t run_mux;
	uint32_t run_div;
	unsigned int key;
	status_t status;

	if (get_standby_requests(&requests) != 0 || prepare_deep_sleep(&requests, &config) != 0) {
		return;
	}

	/* Switching a slower Run source to COREPLL could raise the CPU frequency. */
	run_mux = CLOCK_GetRootClockMux(root);
	if (run_mux != kCLOCK_CGU_MAIN_ClockRoot_PLL_PFDX &&
	    run_mux != kCLOCK_CGU_MAIN_ClockRoot_COREPLL_OUT) {
		return;
	}

	key = arch_pm_state_set_prepare();

	/*
	 * The HAL switches to zero body bias before WFI and requires COREPLL
	 * until it restores the Run bias. Divide first so the M85 goes from
	 * 1 GHz to 500 MHz, then to 396 MHz on the 792 MHz COREPLL. Both XSPI
	 * roots stay on SYSPLL and all three PLLs remain requested.
	 */
	run_div = CLOCK_GetRootClockDiv(root);
	if (run_div < 2U) {
		CLOCK_SetRootClockDiv(root, 2U);
	}
	if (run_mux != kCLOCK_CGU_MAIN_ClockRoot_COREPLL_OUT) {
		CLOCK_SetRootClockMux(root, kCLOCK_CGU_MAIN_ClockRoot_COREPLL_OUT);
	}

	status = POWER_EnterDeepSleep(&config);

	/* Undo the switch in reverse order, including on rejected entry. */
	if (run_mux != kCLOCK_CGU_MAIN_ClockRoot_COREPLL_OUT) {
		CLOCK_SetRootClockMux(root, run_mux);
	}
	if (run_div < 2U) {
		CLOCK_SetRootClockDiv(root, run_div);
	}
	arch_pm_state_set_finish(key);
	if (status != kStatus_Success) {
		LOG_ERR("Deep Sleep entry failed: %d", status);
	}
}

void pm_state_set(enum pm_state state, uint8_t substate_id)
{
	unsigned int key;

	switch (state) {
	case PM_STATE_RUNTIME_IDLE:
		/* Wait leaves POWERCON in Run. */
		key = arch_pm_state_set_prepare();
		__WFI();
		arch_pm_state_set_finish(key);
		break;
	case PM_STATE_SUSPEND_TO_IDLE:
		switch (substate_id) {
		case POWER_SUBSTATE_ID(sleep):
			enter_sleep();
			break;
		case POWER_SUBSTATE_ID(deep_sleep):
			enter_deep_sleep();
			break;
		default:
			break;
		}
		break;
	default:
		break;
	}
}

void pm_state_exit_post_ops(enum pm_state state, uint8_t substate_id)
{
	ARG_UNUSED(state);
	ARG_UNUSED(substate_id);
}
