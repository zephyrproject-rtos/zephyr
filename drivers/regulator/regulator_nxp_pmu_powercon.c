/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nxp_pmu_powercon_regulator

#include <zephyr/drivers/regulator.h>
#include <zephyr/drivers/regulator/nxp_pmu_powercon.h>
#include <zephyr/dt-bindings/regulator/nxp_pmu_powercon.h>
#include <zephyr/irq.h>
#include <zephyr/logging/log.h>
#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/linear_range.h>
#include <fsl_power.h>

#define PMU_POWERCON_DCDC_OCL_WARN_STS                                                             \
	PMU_PMU_DIG_IRQ_STATUS_STS_PMU_DIG_BUCK_VDDCORE_OCL_WARN_IRQ_STS_MASK

LOG_MODULE_REGISTER(nxp_pmu_powercon, CONFIG_REGULATOR_LOG_LEVEL);

/*
 * One controller owns the shared register blocks and IRQ. Each enabled output
 * is a regulator device with its own policy, reference count and target state.
 * The SDK coordinates PMU/POWERCON writes and the P-channel transaction.
 *
 * The controller is the pmu-powercon DTS parent, not an output regulator.
 * PMU_POWERCON_CONTROLLER_DEFINE() below creates its config and device. The SDK
 * selects the PMU, POWERCON and CGUANA registers privately from the output ID.
 * DTS reg-names describe the hardware; no peripheral pointer is passed to Power.
 *
 * Regulator operations change Run settings. SoC PM reads the board's
 * low-power requests when preparing the standby configuration.
 */
struct pmu_powercon_controller_config {
	/* PMU provides fault status and one-time DCDC analog initialization. */
	PMU_Type *pmu;
	const struct device *const *outputs;
	size_t output_count;
	unsigned int irq;
};

/*
 * Fixed hardware capabilities, selected by the output node name. The SDK output
 * ID also selects the config union member; no separate runtime type is needed.
 * The voltage indices enumerate public API values, not raw register encodings.
 */
struct pmu_powercon_desc {
	power_regulator_t id;
	const struct linear_range *ranges;
	size_t range_count;
	/* Hardware capabilities; common.allowed_modes independently restricts board policy. */
	uint32_t modes;
	/* VMIN/VMAX positions match the PMU enable, live-status and latch banks. */
	uint32_t vmin_irq_mask;
	uint32_t vmax_irq_mask;
	int32_t current_ua;
};

/* DTS action-list bits, converted to PMU fault policy during initialization. */
enum pmu_powercon_sensor_action {
	PMU_POWERCON_ACTION_IRQ = BIT(0),
	PMU_POWERCON_ACTION_WARM_RESET = BIT(1),
	PMU_POWERCON_ACTION_COLD_RESET = BIT(2),
};

/* DTS voltage window and independent VMIN/VMAX IRQ or reset action masks. */
struct pmu_powercon_sensor_config {
	int32_t lower_uv;
	int32_t upper_uv;
	uint8_t vmin_actions;
	uint8_t vmax_actions;
	bool enabled;
	/* Reject threshold/action properties when nxp,sensor-enable is absent. */
	bool properties;
};

/* DCDC-only policy. A presence mask distinguishes omitted PWM fields from zero. */
struct pmu_powercon_dcdc_config {
	struct pmu_powercon_sensor_config sensor;
	uint32_t pwm_mask;
	uint32_t pwm_value;
	int32_t ovl_uv;
	uint8_t ovl_pulldown;
	uint8_t comparator_policy;
};

/* Main LDO policy; HP and LP use the same vin-supply input. */
struct pmu_powercon_ldo_config {
	struct pmu_powercon_sensor_config sensor;
	int32_t lp_init_uv;
	bool disable_current_limit;
};

struct pmu_powercon_regulator_config {
	/* Must be first: the common regulator layer casts dev->config to this type. */
	struct regulator_common_config common;
	/* Shared controller device, distinct from the upstream supply regulator. */
	const struct device *parent;
	/* Upstream regulator output from vin-supply, distinct from the controller. */
	const struct device *supply;
	const struct pmu_powercon_desc *desc;
	/* One immutable request per enabled low-power state. */
	const struct pmu_powercon_lp_profile *lp_profiles;
	size_t lp_profile_count;
	/* Board policy from DTS; CGU outputs use only the common configuration. */
	union {
		struct pmu_powercon_dcdc_config dcdc;
		struct pmu_powercon_ldo_config ldo;
	};
};

/*
 * Choices staged while a main LDO is Off and applied on its next enable.
 * This contains no enable state or consumer count. While On, voltage and mode
 * come from the SDK readback; common alone manages consumer references.
 */
struct pmu_powercon_target {
	uint32_t hp_uv;
	uint32_t lp_uv;
	regulator_mode_t mode;
};

/* Transient API target in public regulator units. Policy stays in const DTS
 * configuration; concrete SDK configuration is read and modified only at apply.
 */
struct pmu_powercon_request {
	uint32_t hp_uv;
	uint32_t lp_uv;
	regulator_mode_t mode;
	bool enabled;
};

/* Effective configuration and decoded trim targets; SDK Set owns FSM readiness. */
struct pmu_powercon_state {
	uint32_t hp_uv;
	uint32_t lp_uv;
	regulator_mode_t mode;
	bool enabled;
	bool sensor_enabled;
};

union pmu_powercon_sdk_config {
	pmu_dcdc_config_t dcdc;
	pmu_ldo_vdd0v8_config_t ldo0v8;
	pmu_ldo_vdd1v8_config_t ldo1v8;
	pmu_ldo_vdda1v8_config_t vdda;
	power_cgu_ldo_config_t cgu;
};

/* Stack-owned until common initialization and its final submission have completed. */
struct pmu_powercon_init_context {
	struct pmu_powercon_request target;
	bool applied;
};

struct pmu_powercon_regulator_data {
	/*
	 * Must be first: regulator_common.c casts dev->data to regulator_common_data.
	 * common.refcnt counts enable requests; common.lock protects that count when
	 * CONFIG_REGULATOR_THREAD_SAFE_REFCNT is enabled. Voltage requests have no
	 * per-consumer vote in the common layer.
	 */
	struct regulator_common_data common;
	struct pmu_powercon_target selected;
	struct pmu_powercon_init_context *init;
	/* Lifetime ownership of the input reference. */
	bool supply_acquired;
	/* Protects IRQ history against status queries; no scheduler service is needed. */
	struct k_spinlock fault_lock;
	regulator_error_flags_t fault_flags;
};

#define DCDC_MODES   (BIT(NXP_PMU_POWERCON_DCDC_MODE_PFM) | BIT(NXP_PMU_POWERCON_DCDC_MODE_PWM))
#define LDO_MODES    (BIT(NXP_PMU_POWERCON_LDO_MODE_HP) | BIT(NXP_PMU_POWERCON_LDO_MODE_LP))
#define DCDC_STEP_UV 25000U

/*
 * The twelve voltage indices cover 700 to 975 mV. They are independent of
 * the PMU's coarse code. For example, index 4 is 800 mV, which the hardware
 * accepts as code 0 or 23. Board limits can further restrict this range.
 */
static const struct linear_range dcdc_ranges[] = {
	LINEAR_RANGE_INIT(700000, DCDC_STEP_UV, 0, 11),
};

/* LDO_VDD_0V8: 800000, 840000 and 880000 microvolts in either HP or LP. */
static const struct linear_range ldo0v8_ranges[] = {
	LINEAR_RANGE_INIT(800000, 40000, 0, 2),
};

/* LDO_VDD_1V8 and LDO_VDDA_1V8 share the 1800000/1890000 microvolt table. */
static const struct linear_range ldo1v8_ranges[] = {
	LINEAR_RANGE_INIT(1800000, 90000, 0, 1),
};

/*
 * CGU LDOA_0V8 and LDOQ_0V8, without boost: 700000, 750000, 800000,
 * 825000, 850000, 900000, 950000 and 1000000 microvolts. The three ranges
 * form indices 0..7; the SDK converts a selected voltage to its CGU trim code.
 */
static const struct linear_range cgu_ranges[] = {
	LINEAR_RANGE_INIT(700000, 50000, 0, 2),
	LINEAR_RANGE_INIT(825000, 25000, 3, 4),
	LINEAR_RANGE_INIT(900000, 50000, 5, 7),
};

/*
 * A descriptor may be unreferenced when the output node is disabled. __unused
 * suppresses that compiler warning; it does not force the object into the image.
 * Only enabled outputs instantiate device/config/data and reference a descriptor.
 */
#define PMU_POWERCON_SENSOR_DESC(output) \
	.vmin_irq_mask = PMU_PMU_DIG_IRQ_EN_REG_PMU_DIG_SENSE_##output##_VMIN_ERROR_IRQ_EN_MASK, \
	.vmax_irq_mask = PMU_PMU_DIG_IRQ_EN_REG_PMU_DIG_SENSE_##output##_VMAX_ERROR_IRQ_EN_MASK

static const struct pmu_powercon_desc __unused dcdc_desc = {
	.id = kPOWER_RegulatorDcdc,
	.ranges = dcdc_ranges,
	.range_count = ARRAY_SIZE(dcdc_ranges),
	.modes = DCDC_MODES,
	PMU_POWERCON_SENSOR_DESC(VDDCORE),
};

/* LDO_VDD_0V8: separate HP/LP trims and a fixed 100 mA current limit. */
static const struct pmu_powercon_desc __unused ldo0v8_desc = {
	.id = kPOWER_RegulatorLdo0V8,
	.ranges = ldo0v8_ranges,
	.range_count = ARRAY_SIZE(ldo0v8_ranges),
	.modes = LDO_MODES,
	.current_ua = 100000,
	PMU_POWERCON_SENSOR_DESC(VDD0V8),
};

/* LDO_VDD_1V8: separate HP/LP trims and a fixed 200 mA current limit. */
static const struct pmu_powercon_desc __unused ldo1v8_desc = {
	.id = kPOWER_RegulatorLdo1V8,
	.ranges = ldo1v8_ranges,
	.range_count = ARRAY_SIZE(ldo1v8_ranges),
	.modes = LDO_MODES,
	.current_ua = 200000,
	PMU_POWERCON_SENSOR_DESC(VDD1V8),
};

/* LDO_VDDA_1V8: one trim shared by HP/LP and a fixed 200 mA current limit. */
static const struct pmu_powercon_desc __unused ldovdda_desc = {
	.id = kPOWER_RegulatorLdoVdda,
	.ranges = ldo1v8_ranges,
	.range_count = ARRAY_SIZE(ldo1v8_ranges),
	.modes = LDO_MODES,
	.current_ua = 200000,
	PMU_POWERCON_SENSOR_DESC(VDDA1V8),
};

static const struct pmu_powercon_desc __unused ldoa0v8_desc = {
	.id = kPOWER_RegulatorLdoa,
	.ranges = cgu_ranges,
	.range_count = ARRAY_SIZE(cgu_ranges),
};

static const struct pmu_powercon_desc __unused ldoq0v8_desc = {
	.id = kPOWER_RegulatorLdoq,
	.ranges = cgu_ranges,
	.range_count = ARRAY_SIZE(cgu_ranges),
};

static const struct regulator_driver_api pmu_powercon_api;

static int pmu_powercon_validate(const struct device *dev,
				 const struct pmu_powercon_request *target);

static int pmu_powercon_status(status_t status)
{
	switch (status) {
	case kStatus_Success:
		return 0;
	case kStatus_Busy:
		return -EBUSY;
	case kStatus_InvalidArgument:
		return -EINVAL;
	case kStatus_OutOfRange:
		return -ERANGE;
	case kStatus_Timeout:
		return -ETIMEDOUT;
	case kStatus_POWER_RegulatorUnsupported:
		return -ENOTSUP;
	default:
		return -EIO;
	}
}

/* Only the three main PMU LDOs have HP/LP mode and current-limit policy. */
static bool pmu_powercon_is_ldo(power_regulator_t id)
{
	return IN_RANGE(id, kPOWER_RegulatorLdo0V8, kPOWER_RegulatorLdoVdda);
}

/* Pass a config pointer without side effects; only the selected union member is read. */
#define PMU_POWERCON_SENSOR(config) \
	((config)->desc->id == kPOWER_RegulatorDcdc ? &(config)->dcdc.sensor : \
	 pmu_powercon_is_ldo((config)->desc->id) ? &(config)->ldo.sensor : NULL)

/* Copy mutable choices by value. Pass a target pointer without side effects. */
#define PMU_POWERCON_SAVE_TARGET(target) \
	((struct pmu_powercon_target){ \
		.hp_uv = (target)->hp_uv, \
		.lp_uv = (target)->lp_uv, \
		.mode = (target)->mode, \
	})

/* Common init stages only the standard voltage/mode/enable target. Vendor
 * policy is merged into a freshly read concrete SDK object when submitting it.
 */
static struct pmu_powercon_request pmu_powercon_policy(const struct device *dev)
{
	const struct pmu_powercon_regulator_config *config = dev->config;
	struct pmu_powercon_request target = {0};

	if (pmu_powercon_is_ldo(config->desc->id)) {
		target.lp_uv = config->ldo.lp_init_uv;
	}
	return target;
}

/*
 * Acquire SDK ownership across all outputs without reading or changing hardware.
 * The caller releases every successful acquisition, including on read/apply errors.
 * A failed acquisition owns nothing and must not release another caller's ownership.
 * Keep ownership through readback, target construction, SDK apply and completion.
 * Other runtime power/clock writers must participate in the same SDK ownership.
 * The check is nonblocking and uses the SDK's local atomic operations.
 */
static int pmu_powercon_acquire(void)
{
	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}
	return pmu_powercon_status(POWER_TryLockRunRegulatorCtrl());
}

/* Pair with a successful acquire after all protected accesses and bookkeeping.
 * SDK release is a barrier and one aligned word store; it leaves IRQ policy alone.
 */
static inline void pmu_powercon_release(void)
{
	POWER_UnlockRunRegulatorCtrl();
}

#define DCDC_FINE_STEP_UV 6250U

/* Codes 0 and 23 both select 800 mV. Use code 0 when programming either bank. */
static uint8_t pmu_powercon_dcdc_code(uint32_t coarse_uv)
{
	return coarse_uv == 800000U ? 0U : (coarse_uv - 225000U) / DCDC_STEP_UV;
}

static uint32_t pmu_powercon_dcdc_uv(uint8_t code, uint8_t fine_adj)
{
	uint32_t coarse_uv = code == 0U ? 800000U : 225000U + DCDC_STEP_UV * code;

	return coarse_uv + DCDC_FINE_STEP_UV * fine_adj;
}

/*
 * The caller holds the Run regulator lock. The HAL resolves the global
 * PMU_HP override before returning the effective mode. The two main LDOs
 * have separate HP and LP trims, while VDDA uses one trim in both modes.
 * Keep both bank values so that changing one leaves the other untouched.
 *
 * DCDC fine trim adds 6.25 mV per step to the coarse setting. Read the
 * actual voltage even if it falls between two advertised voltage indices.
 * For CGU outputs, enabled reports the direct request. Clock sources can
 * still require the rail independently of that request.
 */
static int pmu_powercon_read_state(power_regulator_t id, struct pmu_powercon_state *state)
{
	union pmu_powercon_sdk_config hw = {0};
	bool bypassed;
	int ret = pmu_powercon_status(POWER_GetRunSingleRegulatorConfig(id, &hw));

	if (ret != 0) {
		return ret;
	}
	state->sensor_enabled = false;
	switch (id) {
	case kPOWER_RegulatorDcdc:
		state->enabled = true;
		state->mode = hw.dcdc.mode;
		bypassed = hw.dcdc.bypassEn;
		state->sensor_enabled = hw.dcdc.sensorEnable;
		state->hp_uv = pmu_powercon_dcdc_uv(hw.dcdc.voutAdj, hw.dcdc.voutFineAdj);
		state->lp_uv = state->hp_uv;
		break;
	case kPOWER_RegulatorLdo0V8:
		state->mode = hw.ldo0v8.mode;
		state->enabled = hw.ldo0v8.mode != kPMU_LdoModeOff;
		bypassed = hw.ldo0v8.bypassEn;
		state->sensor_enabled = hw.ldo0v8.sensorEnable;
		state->hp_uv = 800000U + 40000U * (hw.ldo0v8.voltSel == 3U ? 4U :
							hw.ldo0v8.voltSel);
		state->lp_uv = 800000U + 40000U * (hw.ldo0v8.lpVoltSel == 3U ? 4U :
							hw.ldo0v8.lpVoltSel);
		break;
	case kPOWER_RegulatorLdo1V8:
		state->mode = hw.ldo1v8.mode;
		state->enabled = hw.ldo1v8.mode != kPMU_LdoModeOff;
		bypassed = hw.ldo1v8.bypassEn;
		state->sensor_enabled = hw.ldo1v8.sensorEnable;
		state->hp_uv = 1800000U + 90000U * (hw.ldo1v8.voltSel == 3U ? 4U :
							 hw.ldo1v8.voltSel);
		state->lp_uv = 1800000U + 90000U * (hw.ldo1v8.lpVoltSel == 3U ? 4U :
							 hw.ldo1v8.lpVoltSel);
		break;
	case kPOWER_RegulatorLdoVdda:
		state->mode = hw.vdda.mode;
		state->enabled = hw.vdda.mode != kPMU_LdoVdda1V8Off;
		bypassed = hw.vdda.bypassEn;
		state->sensor_enabled = hw.vdda.sensorEnable;
		state->hp_uv = 1800000U + 90000U * (hw.vdda.voltSel == 3U ? 4U :
							 hw.vdda.voltSel);
		state->lp_uv = state->hp_uv;
		break;
	default:
		state->mode = 0U;
		state->enabled = hw.cgu.enabled;
		bypassed = false;
		state->hp_uv = (uint32_t)hw.cgu.voltSel * 1000U;
		state->lp_uv = state->hp_uv;
		break;
	}
	return bypassed ? -ENOTSUP : 0;
}

static regulator_error_flags_t pmu_powercon_errors(const struct device *dev, uint32_t faults)
{
	const struct pmu_powercon_regulator_config *config = dev->config;
	regulator_error_flags_t errors = 0U;

	if ((faults & config->desc->vmin_irq_mask) != 0U) {
		errors |= REGULATOR_ERROR_UNDER_VOLTAGE;
	}
	if ((faults & config->desc->vmax_irq_mask) != 0U) {
		errors |= REGULATOR_ERROR_OVER_VOLTAGE;
	}
	if (config->desc->id == kPOWER_RegulatorDcdc &&
	    (faults & PMU_POWERCON_DCDC_OCL_WARN_STS) != 0U) {
		errors |= REGULATOR_ERROR_OVER_CURRENT;
	}
	return errors;
}

static uint32_t pmu_powercon_irq_mask(const struct device *dev)
{
	const struct pmu_powercon_regulator_config *config = dev->config;
	const struct pmu_powercon_sensor_config *sensor = PMU_POWERCON_SENSOR(config);

	if (sensor == NULL || !sensor->enabled) {
		return 0U;
	}
	return ((sensor->vmin_actions & PMU_POWERCON_ACTION_IRQ) != 0U ?
		config->desc->vmin_irq_mask : 0U) |
	       ((sensor->vmax_actions & PMU_POWERCON_ACTION_IRQ) != 0U ?
		config->desc->vmax_irq_mask : 0U);
}

static void pmu_powercon_capture(const struct device *dev, uint32_t mask)
{
	const struct pmu_powercon_regulator_config *config = dev->config;
	const struct pmu_powercon_controller_config *parent = config->parent->config;
	struct pmu_powercon_regulator_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->fault_lock);
	uint32_t captured = PMU_GetInterruptStatusFlags(parent->pmu) &
			    parent->pmu->PMU_DIG_IRQ_EN_REG & mask;

	if (captured != 0U) {
		/* Save before W1C; acknowledge only this output's configured IRQ faults. */
		data->fault_flags |= pmu_powercon_errors(dev, captured);
		PMU_ClearInterruptStatusFlags(parent->pmu, captured);
	}
	k_spin_unlock(&data->fault_lock, key);
}

/* Initialize PWM once under SDK ownership, including an initial PFM mode.
 * Merge the DTS presence mask into the boot word before filling the PMU config,
 * so omitted fields survive without a runtime Power PWM interface.
 */
static void pmu_powercon_init_pwm(const struct device *dev)
{
	const struct pmu_powercon_regulator_config *config = dev->config;
	const struct pmu_powercon_controller_config *parent = config->parent->config;
	uint32_t value = (parent->pmu->PMU_BUCK_VDDCORE_CTRL_PWM_REG & ~config->dcdc.pwm_mask) |
			 (config->dcdc.pwm_value & config->dcdc.pwm_mask);
	pmu_dcdc_pwm_config_t pwm;

#define PMU_POWERCON_READ_PWM(field, member)                                                       \
	pwm.member = FIELD_GET(PMU_PMU_BUCK_VDDCORE_CTRL_PWM_REG_BUCK_VDDCORE_##field##_MASK, value)
	PMU_POWERCON_READ_PWM(LOOPFILTER_RES_ADJ, loopFilterResAdj);
	PMU_POWERCON_READ_PWM(LOOPFILTER_CAP_ADJ, loopFilterCapAdj);
	PMU_POWERCON_READ_PWM(SAWTOOTH_ADJ, sawtoothAdj);
	PMU_POWERCON_READ_PWM(GM_ADJ, gmAdj);
	PMU_POWERCON_READ_PWM(GM_OVL_PULLUP_DIS, gmOvlPullupDis);
	PMU_POWERCON_READ_PWM(GM_INI_COND, gmIniCond);
	PMU_POWERCON_READ_PWM(IPK_OVR, ipkOvr);
	PMU_POWERCON_READ_PWM(PULSESKIP, pulseSkip);
	PMU_POWERCON_READ_PWM(MASK_PEAKP, maskPeakP);
	PMU_POWERCON_READ_PWM(MASK_SAWTOOTH, maskSawtooth);
	PMU_POWERCON_READ_PWM(SET_PWM, setPwm);
	PMU_POWERCON_READ_PWM(MASK_OCL, maskOcl);
	PMU_POWERCON_READ_PWM(MASK_ZCS, maskZcs);
	PMU_POWERCON_READ_PWM(DIS_PULSESKIPING, disPulseSkipping);
	PMU_POWERCON_READ_PWM(VOUT_STEPS, voutSteps);
#undef PMU_POWERCON_READ_PWM
	PMU_ConfigDcdcPwmMode(parent->pmu, &pwm);
}

/* Initialize DCDC analog and sensor policy under the caller's SDK ownership.
 * Preserve boot fields outside DTS policy, including thresholds while Off.
 */
static void pmu_powercon_init_dcdc(const struct device *dev, pmu_dcdc_config_t *cfg, uint32_t lower,
				   uint32_t upper)
{
	const struct pmu_powercon_regulator_config *config = dev->config;
	const struct pmu_powercon_controller_config *parent = config->parent->config;
	const struct pmu_powercon_sensor_config *sensor = PMU_POWERCON_SENSOR(config);

	uint32_t analog = parent->pmu->PMU_BUCK_VDDCORE_ANACTRL_SETTING_REG;
	uint32_t irq = parent->pmu->PMU_DIG_IRQ_EN_REG;
	uint32_t warm = parent->pmu->PMU_RESETCON_WARM_CTRL;
	uint32_t cold = parent->pmu->PMU_RESETCON_COLD_CTRL;

	cfg->ovlVthAdj = FIELD_GET(
		PMU_PMU_BUCK_VDDCORE_ANACTRL_SETTING_REG_BUCK_VDDCORE_OVL_VTH_ADJ_MASK, analog);
	cfg->vsensorVoutAdjEn = FIELD_GET(
		PMU_PMU_BUCK_VDDCORE_ANACTRL_SETTING_REG_BUCK_VDDCORE_VSENSOR_VOUT_ADJ_EN_MASK,
		analog);
	cfg->ovlPdEn = FIELD_GET(
		PMU_PMU_BUCK_VDDCORE_ANACTRL_SETTING_REG_BUCK_VDDCORE_OVL_PD_EN_MASK, analog);
	cfg->irqOnClkLost =
		(irq & PMU_PMU_DIG_IRQ_EN_REG_PMU_DIG_BUCK_VDDCORE_CLK_LOST_IRQ_EN_MASK) != 0U;
	cfg->warmResetOnClkLost =
		(warm & PMU_PMU_DIG_IRQ_EN_REG_PMU_DIG_BUCK_VDDCORE_CLK_LOST_IRQ_EN_MASK) != 0U;
	cfg->coldResetOnClkLost =
		(cold & PMU_PMU_DIG_IRQ_EN_REG_PMU_DIG_BUCK_VDDCORE_CLK_LOST_IRQ_EN_MASK) != 0U;
	cfg->irqOnUvlo = (irq & PMU_PMU_DIG_IRQ_EN_REG_PMU_DIG_BUCK_VDDCORE_IRQ_IRQ_EN_MASK) != 0U;
	cfg->warmResetOnUvlo =
		(warm & PMU_PMU_DIG_IRQ_EN_REG_PMU_DIG_BUCK_VDDCORE_IRQ_IRQ_EN_MASK) != 0U;
	cfg->coldResetOnUvlo =
		(cold & PMU_PMU_DIG_IRQ_EN_REG_PMU_DIG_BUCK_VDDCORE_IRQ_IRQ_EN_MASK) != 0U;
	cfg->irqOnOclWarn =
		(irq & PMU_PMU_DIG_IRQ_EN_REG_PMU_DIG_BUCK_VDDCORE_OCL_WARN_IRQ_EN_MASK) != 0U;
	cfg->warmResetOnOclWarn =
		(warm & PMU_PMU_DIG_IRQ_EN_REG_PMU_DIG_BUCK_VDDCORE_OCL_WARN_IRQ_EN_MASK) != 0U;
	cfg->coldResetOnOclWarn =
		(cold & PMU_PMU_DIG_IRQ_EN_REG_PMU_DIG_BUCK_VDDCORE_OCL_WARN_IRQ_EN_MASK) != 0U;
	cfg->voutFineAdj = 0U;
	if (config->dcdc.ovl_uv != 0) {
		cfg->ovlVthAdj = (config->dcdc.ovl_uv - 850000) / 25000 + 1;
	}
	if (config->dcdc.ovl_pulldown != 0U) {
		cfg->ovlPdEn = config->dcdc.ovl_pulldown == 1U;
	}
	if (config->dcdc.comparator_policy != 0U) {
		cfg->vsensorVoutAdjEn = config->dcdc.comparator_policy == 2U;
	}
	cfg->sensorLowerThres = (pmu_sensor_lower_thres_0v8_t)FIELD_GET(
		PMU_PMU_SENSOR_CTRL0_REG_PMU_SENSOR_VDD_CORE_LOWER_THRES_MASK,
		parent->pmu->PMU_SENSOR_CTRL0_REG);
	cfg->sensorUpperThres = (pmu_sensor_upper_thres_0v8_t)FIELD_GET(
		PMU_PMU_SENSOR_CTRL0_REG_PMU_SENSOR_VDD_CORE_UPPER_THRES_MASK,
		parent->pmu->PMU_SENSOR_CTRL0_REG);
	if (sensor->enabled) {
		cfg->sensorLowerThres = (pmu_sensor_lower_thres_0v8_t)lower;
		cfg->sensorUpperThres = (pmu_sensor_upper_thres_0v8_t)upper;
	}
	cfg->irqOnVminError =
		sensor->enabled && (sensor->vmin_actions & PMU_POWERCON_ACTION_IRQ) != 0U;
	cfg->warmResetOnVminError =
		sensor->enabled && (sensor->vmin_actions & PMU_POWERCON_ACTION_WARM_RESET) != 0U;
	cfg->coldResetOnVminError =
		sensor->enabled && (sensor->vmin_actions & PMU_POWERCON_ACTION_COLD_RESET) != 0U;
	cfg->irqOnVmaxError =
		sensor->enabled && (sensor->vmax_actions & PMU_POWERCON_ACTION_IRQ) != 0U;
	cfg->warmResetOnVmaxError =
		sensor->enabled && (sensor->vmax_actions & PMU_POWERCON_ACTION_WARM_RESET) != 0U;
	cfg->coldResetOnVmaxError =
		sensor->enabled && (sensor->vmax_actions & PMU_POWERCON_ACTION_COLD_RESET) != 0U;
	/* Runtime voltage changes preserve these analog and protection settings. */
	PMU_ConfigDcdc(parent->pmu, cfg);
	if (config->dcdc.pwm_mask != 0U) {
		pmu_powercon_init_pwm(dev);
	}
}

/* Initialize LDO0V8 sensor and limiter policy under the caller's SDK ownership.
 * Preserve boot fields outside DTS policy, including thresholds while Off.
 */
static void pmu_powercon_init_ldo0v8(const struct device *dev, pmu_ldo_vdd0v8_config_t *cfg,
				     uint32_t lower, uint32_t upper)
{
	const struct pmu_powercon_regulator_config *config = dev->config;
	const struct pmu_powercon_controller_config *parent = config->parent->config;
	const struct pmu_powercon_sensor_config *sensor = PMU_POWERCON_SENSOR(config);

	/* Initialize policy even while Off; runtime changes only the gate. */
	cfg->limitDisable = config->ldo.disable_current_limit;
	cfg->sensorLowerThres = (pmu_sensor_lower_thres_0v8_t)FIELD_GET(
		PMU_PMU_SENSOR_CTRL0_REG_PMU_SENSOR_VDD0V8_LOWER_THRES_MASK,
		parent->pmu->PMU_SENSOR_CTRL0_REG);
	cfg->sensorUpperThres = (pmu_sensor_upper_thres_0v8_t)FIELD_GET(
		PMU_PMU_SENSOR_CTRL0_REG_PMU_SENSOR_VDD0V8_UPPER_THRES_MASK,
		parent->pmu->PMU_SENSOR_CTRL0_REG);
	if (sensor->enabled) {
		cfg->sensorLowerThres = (pmu_sensor_lower_thres_0v8_t)lower;
		cfg->sensorUpperThres = (pmu_sensor_upper_thres_0v8_t)upper;
	}
	cfg->irqOnVminError =
		sensor->enabled && (sensor->vmin_actions & PMU_POWERCON_ACTION_IRQ) != 0U;
	cfg->warmResetOnVminError =
		sensor->enabled && (sensor->vmin_actions & PMU_POWERCON_ACTION_WARM_RESET) != 0U;
	cfg->coldResetOnVminError =
		sensor->enabled && (sensor->vmin_actions & PMU_POWERCON_ACTION_COLD_RESET) != 0U;
	cfg->irqOnVmaxError =
		sensor->enabled && (sensor->vmax_actions & PMU_POWERCON_ACTION_IRQ) != 0U;
	cfg->warmResetOnVmaxError =
		sensor->enabled && (sensor->vmax_actions & PMU_POWERCON_ACTION_WARM_RESET) != 0U;
	cfg->coldResetOnVmaxError =
		sensor->enabled && (sensor->vmax_actions & PMU_POWERCON_ACTION_COLD_RESET) != 0U;
	PMU_ConfigLdoVdd0V8(parent->pmu, cfg);
}

/* Initialize LDO1V8 sensor, monitor and limiter policy under the caller's SDK ownership.
 * Preserve boot fields outside DTS policy, including thresholds while Off.
 */
static void pmu_powercon_init_ldo1v8(const struct device *dev, pmu_ldo_vdd1v8_config_t *cfg,
				     uint32_t lower, uint32_t upper)
{
	const struct pmu_powercon_regulator_config *config = dev->config;
	const struct pmu_powercon_controller_config *parent = config->parent->config;
	const struct pmu_powercon_sensor_config *sensor = PMU_POWERCON_SENSOR(config);

	/* Initialize policy even while Off; runtime changes only the gate. */
	cfg->limitDisable = config->ldo.disable_current_limit;
	cfg->sensorLowerThres = (pmu_sensor_lower_thres_1v8_t)FIELD_GET(
		PMU_PMU_SENSOR_CTRL0_REG_PMU_SENSOR_VDD1V8_LOWER_THRES_MASK,
		parent->pmu->PMU_SENSOR_CTRL0_REG);
	cfg->sensorUpperThres = (pmu_sensor_upper_thres_1v8_t)FIELD_GET(
		PMU_PMU_SENSOR_CTRL0_REG_PMU_SENSOR_VDD1V8_UPPER_THRES_MASK,
		parent->pmu->PMU_SENSOR_CTRL0_REG);
	cfg->irqOnMonitorOk = (parent->pmu->PMU_DIG_IRQ_EN_REG &
			       PMU_PMU_DIG_IRQ_EN_REG_PMU_DIG_MONITOR_VDD1V8_OK_IRQ_EN_MASK) != 0U;
	cfg->warmResetOnMonitorOk =
		(parent->pmu->PMU_RESETCON_WARM_CTRL &
		 PMU_PMU_DIG_IRQ_EN_REG_PMU_DIG_MONITOR_VDD1V8_OK_IRQ_EN_MASK) != 0U;
	cfg->coldResetOnMonitorOk =
		(parent->pmu->PMU_RESETCON_COLD_CTRL &
		 PMU_PMU_DIG_IRQ_EN_REG_PMU_DIG_MONITOR_VDD1V8_OK_IRQ_EN_MASK) != 0U;
	if (sensor->enabled) {
		cfg->sensorLowerThres = (pmu_sensor_lower_thres_1v8_t)lower;
		cfg->sensorUpperThres = (pmu_sensor_upper_thres_1v8_t)upper;
	}
	cfg->irqOnVminError =
		sensor->enabled && (sensor->vmin_actions & PMU_POWERCON_ACTION_IRQ) != 0U;
	cfg->warmResetOnVminError =
		sensor->enabled && (sensor->vmin_actions & PMU_POWERCON_ACTION_WARM_RESET) != 0U;
	cfg->coldResetOnVminError =
		sensor->enabled && (sensor->vmin_actions & PMU_POWERCON_ACTION_COLD_RESET) != 0U;
	cfg->irqOnVmaxError =
		sensor->enabled && (sensor->vmax_actions & PMU_POWERCON_ACTION_IRQ) != 0U;
	cfg->warmResetOnVmaxError =
		sensor->enabled && (sensor->vmax_actions & PMU_POWERCON_ACTION_WARM_RESET) != 0U;
	cfg->coldResetOnVmaxError =
		sensor->enabled && (sensor->vmax_actions & PMU_POWERCON_ACTION_COLD_RESET) != 0U;
	PMU_ConfigLdoVdd1V8(parent->pmu, cfg);
}

/* Initialize VDDA sensor and limiter policy under the caller's SDK ownership.
 * Preserve boot fields outside DTS policy, including thresholds while Off.
 */
static void pmu_powercon_init_vdda(const struct device *dev, pmu_ldo_vdda1v8_config_t *cfg,
				   uint32_t lower, uint32_t upper)
{
	const struct pmu_powercon_regulator_config *config = dev->config;
	const struct pmu_powercon_controller_config *parent = config->parent->config;
	const struct pmu_powercon_sensor_config *sensor = PMU_POWERCON_SENSOR(config);

	/* Initialize policy even while Off; runtime changes only the gate. */
	cfg->limitDisable = config->ldo.disable_current_limit;
	cfg->sensorLowerThres = (pmu_sensor_lower_thres_1v8_t)FIELD_GET(
		PMU_PMU_SENSOR_CTRL1_REG_PMU_SENSOR_VDDA1V8_LOWER_THRES_MASK,
		parent->pmu->PMU_SENSOR_CTRL1_REG);
	cfg->sensorUpperThres = (pmu_sensor_upper_thres_1v8_t)FIELD_GET(
		PMU_PMU_SENSOR_CTRL1_REG_PMU_SENSOR_VDDA1V8_UPPER_THRES_MASK,
		parent->pmu->PMU_SENSOR_CTRL1_REG);
	if (sensor->enabled) {
		cfg->sensorLowerThres = (pmu_sensor_lower_thres_1v8_t)lower;
		cfg->sensorUpperThres = (pmu_sensor_upper_thres_1v8_t)upper;
	}
	cfg->irqOnVminError =
		sensor->enabled && (sensor->vmin_actions & PMU_POWERCON_ACTION_IRQ) != 0U;
	cfg->warmResetOnVminError =
		sensor->enabled && (sensor->vmin_actions & PMU_POWERCON_ACTION_WARM_RESET) != 0U;
	cfg->coldResetOnVminError =
		sensor->enabled && (sensor->vmin_actions & PMU_POWERCON_ACTION_COLD_RESET) != 0U;
	cfg->irqOnVmaxError =
		sensor->enabled && (sensor->vmax_actions & PMU_POWERCON_ACTION_IRQ) != 0U;
	cfg->warmResetOnVmaxError =
		sensor->enabled && (sensor->vmax_actions & PMU_POWERCON_ACTION_WARM_RESET) != 0U;
	cfg->coldResetOnVmaxError =
		sensor->enabled && (sensor->vmax_actions & PMU_POWERCON_ACTION_COLD_RESET) != 0U;
	PMU_ConfigLdoVdda1V8(parent->pmu, cfg);
}

/* Run and standby share the threshold offsets programmed at boot. */
static bool pmu_powercon_sensor_codes(power_regulator_t id,
				      const struct pmu_powercon_sensor_config *sensor,
				      uint32_t *lower, uint32_t *upper)
{
	const int32_t step_uv = 50000;
	const int32_t max_offset_uv = 3 * step_uv;
	bool high = (id == kPOWER_RegulatorLdo1V8 || id == kPOWER_RegulatorLdoVdda) ? true : false;
	int32_t lower_base = high ? 1650000 : 725000;
	int32_t upper_base = high ? 2050000 : 875000;

	if (!IN_RANGE(sensor->lower_uv, lower_base - max_offset_uv, lower_base) ||
	    !IN_RANGE(sensor->upper_uv, upper_base, upper_base + max_offset_uv)) {
		return false;
	}

	*lower = (lower_base - sensor->lower_uv) / step_uv;
	*upper = (sensor->upper_uv - upper_base) / step_uv;
	return (lower_base - sensor->lower_uv) % step_uv == 0 &&
	       (sensor->upper_uv - upper_base) % step_uv == 0;
}

/*
 * Call with SDK ownership held. The SDK waits for P-channel completion and required
 * CGU readiness without a timeout; only confirmed targets are published.
 * The SDK maintains matching PMU/POWERCON Active settings and preserves other rails.
 * Completion waiting confirms the hardware transfer; ownership separately prevents
 * another caller from interleaving its read/modify/write operation with this one.
 */
static int pmu_powercon_apply(const struct device *dev, const struct pmu_powercon_request *target)
{
	const struct pmu_powercon_regulator_config *config = dev->config;
	struct pmu_powercon_regulator_data *data = dev->data;
	const struct pmu_powercon_sensor_config *sensor = PMU_POWERCON_SENSOR(config);
	power_regulator_t id = config->desc->id;
	union pmu_powercon_sdk_config hw = {0};
	int ret;
	uint32_t lower = 0U;
	uint32_t upper = 0U;

	if (data->init != NULL && sensor != NULL && sensor->enabled &&
	    !pmu_powercon_sensor_codes(id, sensor, &lower, &upper)) {
		return -EINVAL;
	}
	/* Only init reads static boot policy before applying DTS overrides. Runtime
	 * targets already contain both voltage banks, mode and the sensor request.
	 */
	switch (id) {
	case kPOWER_RegulatorDcdc: {
		pmu_dcdc_config_t *cfg = &hw.dcdc;
		uint32_t uv = target->hp_uv;

		if (!target->enabled) {
			return -ENOTSUP;
		}
		cfg->mode = (pmu_dcdc_mode_t)target->mode;
		cfg->voutAdj = pmu_powercon_dcdc_code(uv);
		cfg->sensorEnable = sensor->enabled && target->enabled;
		if (data->init != NULL) {
			pmu_powercon_init_dcdc(dev, cfg, lower, upper);
		}
		break;
	}
	case kPOWER_RegulatorLdo0V8: {
		pmu_ldo_vdd0v8_config_t *cfg = &hw.ldo0v8;

		cfg->mode = (pmu_ldo_mode_t)(target->enabled ? target->mode : 0U);
		cfg->voltSel = (pmu_ldo_volt_sel_t)((target->hp_uv - 800000U) / 40000U);
		cfg->lpVoltSel = (pmu_ldo_volt_sel_t)((target->lp_uv - 800000U) / 40000U);
		cfg->sensorEnable = sensor->enabled && target->enabled;
		if (data->init != NULL) {
			pmu_powercon_init_ldo0v8(dev, cfg, lower, upper);
		}
		break;
	}
	case kPOWER_RegulatorLdo1V8: {
		pmu_ldo_vdd1v8_config_t *cfg = &hw.ldo1v8;

		cfg->mode = (pmu_ldo_mode_t)(target->enabled ? target->mode : 0U);
		cfg->voltSel = (pmu_ldo_volt_sel_t)((target->hp_uv - 1800000U) / 90000U);
		cfg->lpVoltSel = (pmu_ldo_volt_sel_t)((target->lp_uv - 1800000U) / 90000U);
		cfg->sensorEnable = sensor->enabled && target->enabled;
		if (data->init != NULL) {
			pmu_powercon_init_ldo1v8(dev, cfg, lower, upper);
		}
		break;
	}
	case kPOWER_RegulatorLdoVdda: {
		pmu_ldo_vdda1v8_config_t *cfg = &hw.vdda;

		cfg->mode = (pmu_ldo_vdda1v8_mode_t)(target->enabled ? target->mode : 0U);
		cfg->voltSel = (pmu_ldo_volt_sel_t)((target->hp_uv - 1800000U) / 90000U);
		cfg->sensorEnable = sensor->enabled && target->enabled;
		if (data->init != NULL) {
			pmu_powercon_init_vdda(dev, cfg, lower, upper);
		}
		break;
	}
	default:
		hw.cgu.voltSel = target->hp_uv / 1000U;
		hw.cgu.enabled = target->enabled;
		break;
	}
	ret = pmu_powercon_status(POWER_SetRunSingleRegulatorConfig(id, &hw));
	if (ret == 0) {
		data->selected = PMU_POWERCON_SAVE_TARGET(target);
	}
	pmu_powercon_capture(dev, pmu_powercon_irq_mask(dev));
	return ret;
}

/* Submit once, before common publishes an enable reference or starts its delay. */
static int pmu_powercon_commit_init(const struct device *dev)
{
	struct pmu_powercon_regulator_data *data = dev->data;
	struct pmu_powercon_init_context *init = data->init;
	int ret = pmu_powercon_validate(dev, &init->target);

	if (ret == 0) {
		ret = pmu_powercon_apply(dev, &init->target);
	}
	if (ret == 0) {
		init->applied = true;
	}
	return ret;
}

static unsigned int pmu_powercon_count_voltages(const struct device *dev)
{
	const struct pmu_powercon_regulator_config *config = dev->config;

	return linear_range_group_values_count(config->desc->ranges, config->desc->range_count);
}

static int pmu_powercon_list_voltage(const struct device *dev, unsigned int idx, int32_t *uv)
{
	const struct pmu_powercon_regulator_config *config = dev->config;

	return linear_range_group_get_value(config->desc->ranges, config->desc->range_count, idx,
					    uv);
}

/* An enabled sensor requires a target strictly between its trip thresholds. */
static bool pmu_powercon_sensor_voltage_allowed(const struct device *dev, int32_t uv)
{
	const struct pmu_powercon_regulator_config *config = dev->config;
	const struct pmu_powercon_sensor_config *sensor = PMU_POWERCON_SENSOR(config);

	if (sensor != NULL && sensor->enabled &&
	    (uv <= sensor->lower_uv || uv >= sensor->upper_uv)) {
		return false;
	}
	return true;
}

/* Common checks the board bounds and voltage table; the driver adds sensor policy. */
static bool pmu_powercon_voltage_valid(const struct device *dev, int32_t uv)
{
	return (regulator_is_supported_voltage(dev, uv, uv) &&
		pmu_powercon_sensor_voltage_allowed(dev, uv)) ? true : false;
}

/*
 * Merge static policy with the state used for the next update. On outputs use
 * both hardware voltage banks and their current mode. Off main LDOs use the
 * staged selection because Off has no active HP/LP mode to report. The enable
 * request always comes from SDK state, never from common.refcnt.
 */
static struct pmu_powercon_request pmu_powercon_build_target(const struct device *dev,
							 const struct pmu_powercon_state *state)
{
	const struct pmu_powercon_regulator_config *config = dev->config;
	struct pmu_powercon_regulator_data *data = dev->data;
	struct pmu_powercon_request target = pmu_powercon_policy(dev);

	target.hp_uv = data->selected.hp_uv;
	target.lp_uv = data->selected.lp_uv;
	target.mode = data->selected.mode;
	target.enabled = state->enabled;
	/*
	 * On main LDOs report both banks and their active mode from hardware.
	 * DCDC/CGU targets also come from hardware; only Off main LDOs use the cache.
	 */
	if (state->enabled || !pmu_powercon_is_ldo(config->desc->id)) {
		target.hp_uv = state->hp_uv;
		target.lp_uv = state->lp_uv;
		target.mode = state->mode;
	}
	return target;
}

enum pmu_powercon_update {
	PMU_POWERCON_UPDATE_VOLTAGE,
	PMU_POWERCON_UPDATE_MODE,
	PMU_POWERCON_UPDATE_ENABLE,
};

/*
 * Own the complete read/modify/apply transaction. Common initialization supplies
 * its target instead; mode and voltage stage, while enable/disable commit it.
 */
static int pmu_powercon_update(const struct device *dev, enum pmu_powercon_update update,
			       uint32_t value)
{
	const struct pmu_powercon_regulator_config *config = dev->config;
	struct pmu_powercon_regulator_data *data = dev->data;
	bool initializing = (data->init != NULL) ? true : false;
	struct pmu_powercon_state state;
	struct pmu_powercon_request target;
	bool changed;
	int ret = 0;

	/*
	 * Init already owns the SDK and supplies one stack-owned target to all common
	 * callbacks. Runtime requests must own the entire read/modify/apply sequence:
	 * releasing between read and apply would let another output invalidate it.
	 */
	if (initializing) {
		target = data->init->target;
	} else {
		ret = pmu_powercon_acquire();
		if (ret != 0) {
			return ret;
		}
		ret = pmu_powercon_read_state(config->desc->id, &state);
		if (ret != 0) {
			goto out;
		}
		target = pmu_powercon_build_target(dev, &state);
	}

	switch (update) {
	case PMU_POWERCON_UPDATE_VOLTAGE:
		/* Runtime writes preserve the fine trim. A nonzero trim offsets every
		 * DCDC setting from the 25 mV steps advertised by the driver.
		 */
		if (!initializing && config->desc->id == kPOWER_RegulatorDcdc &&
		    (state.hp_uv % DCDC_STEP_UV) != 0U) {
			ret = -EINVAL;
			goto out;
		}
		if (pmu_powercon_is_ldo(config->desc->id) &&
		    target.mode == NXP_PMU_POWERCON_LDO_MODE_LP) {
			changed = (target.lp_uv != value) ? true : false;
			target.lp_uv = value;
		} else {
			changed = (target.hp_uv != value) ? true : false;
			target.hp_uv = value;
		}
		if (!pmu_powercon_is_ldo(config->desc->id) ||
		    config->desc->id == kPOWER_RegulatorLdoVdda) {
			/* Single-trim outputs use the same voltage in both fields. */
			target.hp_uv = value;
			target.lp_uv = value;
		}
		break;
	case PMU_POWERCON_UPDATE_MODE:
		if (initializing) {
			if (pmu_powercon_is_ldo(config->desc->id) &&
			    value != NXP_PMU_POWERCON_LDO_MODE_HP) {
				ret = -EINVAL;
				goto out;
			}
		} else {
			int32_t uv = pmu_powercon_is_ldo(config->desc->id) &&
				     value == NXP_PMU_POWERCON_LDO_MODE_LP
					     ? target.lp_uv : target.hp_uv;

			if (!pmu_powercon_voltage_valid(dev, uv)) {
				ret = -EINVAL;
				goto out;
			}
		}
		changed = (target.mode != value) ? true : false;
		target.mode = value;
		break;
	case PMU_POWERCON_UPDATE_ENABLE: {
		bool enabled = (value != 0U) ? true : false;

		changed = (target.enabled != enabled) ? true : false;
		target.enabled = enabled;
		/* Always submit enable: the SDK completes startup even for an existing request. */
		if (!initializing && target.enabled) {
			changed = true;
		}
		break;
	}
	default:
		ret = -EINVAL;
		goto out;
	}

	/*
	 * Common sets mode before voltage, then decides whether to enable or disable.
	 * Staging avoids applying an incomplete target after each callback. The final
	 * enable/disable callback commits before common publishes its reference count
	 * and waits for startup. Init commits after common when no such callback ran.
	 */
	if (initializing) {
		data->init->target = target;
		if (update == PMU_POWERCON_UPDATE_ENABLE) {
			ret = pmu_powercon_commit_init(dev);
		}
	} else if (changed) {
		if (!state.enabled && !target.enabled && pmu_powercon_is_ldo(config->desc->id)) {
			/*
			 * Off has no active HP/LP bank selection to read back. Keep the
			 * consumer's selection in RAM until enable can apply both banks
			 * together. Successful hardware updates publish selected in apply.
			 */
			data->selected = PMU_POWERCON_SAVE_TARGET(&target);
		} else {
			ret = pmu_powercon_apply(dev, &target);
		}
	}

out:
	if (!initializing) {
		pmu_powercon_release();
	}
	return ret;
}

static int pmu_powercon_set_voltage(const struct device *dev, int32_t min_uv, int32_t max_uv)
{
	const struct pmu_powercon_regulator_config *config = dev->config;
	int32_t uv;

	/* Common checks window overlap; select the lowest permitted table entry. */
	min_uv = MAX(min_uv, config->common.min_uv);
	max_uv = MIN(max_uv, config->common.max_uv);
	for (unsigned int i = 0U; i < pmu_powercon_count_voltages(dev); i++) {
		int ret = pmu_powercon_list_voltage(dev, i, &uv);

		if (ret != 0) {
			return ret;
		}
		if (uv >= min_uv && uv <= max_uv && pmu_powercon_sensor_voltage_allowed(dev, uv)) {
			return pmu_powercon_update(dev, PMU_POWERCON_UPDATE_VOLTAGE, uv);
		}
	}
	return -EINVAL;
}

/* Read a coherent selected target; the caller owns no SDK lock on return. */
static int pmu_powercon_read_target(const struct device *dev, struct pmu_powercon_request *target)
{
	const struct pmu_powercon_regulator_config *config = dev->config;
	struct pmu_powercon_regulator_data *data = dev->data;
	struct pmu_powercon_state state;
	int ret;

	if (data->init != NULL) {
		*target = data->init->target;
		return 0;
	}
	ret = pmu_powercon_acquire();
	if (ret != 0) {
		return ret;
	}
	ret = pmu_powercon_read_state(config->desc->id, &state);
	if (ret == 0) {
		*target = pmu_powercon_build_target(dev, &state);
	}
	pmu_powercon_release();
	return ret;
}

static int pmu_powercon_get_voltage(const struct device *dev, int32_t *uv)
{
	const struct pmu_powercon_regulator_config *config = dev->config;
	struct pmu_powercon_request target;
	int ret = pmu_powercon_read_target(dev, &target);

	if (ret == 0) {
		*uv = pmu_powercon_is_ldo(config->desc->id) &&
			      target.mode == NXP_PMU_POWERCON_LDO_MODE_LP
			      ? target.lp_uv : target.hp_uv;
	}
	return ret;
}

static int pmu_powercon_enable(const struct device *dev)
{
	return pmu_powercon_update(dev, PMU_POWERCON_UPDATE_ENABLE, true);
}

static int pmu_powercon_disable(const struct device *dev)
{
	return pmu_powercon_update(dev, PMU_POWERCON_UPDATE_ENABLE, false);
}

static bool pmu_powercon_mode_supported(const struct pmu_powercon_desc *desc, regulator_mode_t mode)
{
	return (mode < 32U && (desc->modes & BIT(mode)) != 0U) ? true : false;
}

static int pmu_powercon_set_mode(const struct device *dev, regulator_mode_t mode)
{
	const struct pmu_powercon_regulator_config *config = dev->config;

	if (!pmu_powercon_mode_supported(config->desc, mode)) {
		return -ENOTSUP;
	}
	return pmu_powercon_update(dev, PMU_POWERCON_UPDATE_MODE, mode);
}

static int pmu_powercon_get_mode(const struct device *dev, regulator_mode_t *mode)
{
	const struct pmu_powercon_regulator_config *config = dev->config;
	struct pmu_powercon_request target;
	int ret;

	if (config->desc->modes == 0U) {
		return -ENOTSUP;
	}
	ret = pmu_powercon_read_target(dev, &target);
	if (ret == 0) {
		*mode = target.mode;
	}
	return ret;
}

/*
 * A main LDO exposes exactly one fixed limit unless DTS disables its limiter.
 * DCDC IPK follows mode internally; CGU LDOs have no current-limit API.
 */
static unsigned int pmu_powercon_count_current_limits(const struct device *dev)
{
	const struct pmu_powercon_regulator_config *config = dev->config;

	return pmu_powercon_is_ldo(config->desc->id) && !config->ldo.disable_current_limit ? 1U
											   : 0U;
}

static int pmu_powercon_list_current_limit(const struct device *dev, unsigned int idx, int32_t *ua)
{
	const struct pmu_powercon_regulator_config *config = dev->config;

	if (pmu_powercon_count_current_limits(dev) == 0U) {
		return -ENOTSUP;
	}
	if (idx != 0U) {
		return -EINVAL;
	}
	*ua = config->desc->current_ua;
	return 0;
}

static int pmu_powercon_get_current_limit(const struct device *dev, int32_t *ua)
{
	return pmu_powercon_list_current_limit(dev, 0U, ua);
}

static int pmu_powercon_set_current_limit(const struct device *dev, int32_t min_ua, int32_t max_ua)
{
	int32_t ua;
	int ret = pmu_powercon_get_current_limit(dev, &ua);

	/* There is no adjustable threshold: accept only a window containing the fixed limit. */
	return ret != 0 ? ret : min_ua <= ua && max_ua >= ua ? 0 : -EINVAL;
}

/*
 * Combine three fault sources: ISR history, retained PMU latches, and a valid
 * live sample. A disabled sensor/output can still have retained faults. Return
 * ownership or live-state errors so an incomplete sample is not reported as a
 * successful query. Neither failure nor success consumes software fault history
 * or acknowledges retained latches; callers must check the return value.
 */
static int pmu_powercon_get_error_flags(const struct device *dev, regulator_error_flags_t *flags)
{
	const struct pmu_powercon_regulator_config *config = dev->config;
	const struct pmu_powercon_controller_config *parent = config->parent->config;
	struct pmu_powercon_regulator_data *data = dev->data;
	struct pmu_powercon_state state;
	uint32_t mask = config->desc->vmin_irq_mask | config->desc->vmax_irq_mask;
	uint32_t live = 0U;
	int ret;

	if (mask == 0U) {
		return -ENOTSUP;
	}
	ret = pmu_powercon_acquire();
	if (ret == 0) {
		ret = pmu_powercon_read_state(config->desc->id, &state);
		if (ret == 0 && state.enabled) {
			uint32_t status = PMU_GetInterruptStatus(parent->pmu);

			if (state.sensor_enabled) {
				live = status & mask;
			}
			/* The DCDC warning is independent of its voltage-window sensor. */
			if (config->desc->id == kPOWER_RegulatorDcdc) {
				live |= status & PMU_POWERCON_DCDC_OCL_WARN_STS;
			}
		}
		pmu_powercon_release();
	}
	k_spinlock_key_t key = k_spin_lock(&data->fault_lock);

	uint32_t retained = PMU_GetInterruptStatusFlags(parent->pmu) & mask;

	*flags = data->fault_flags | pmu_powercon_errors(dev, retained | live);
	k_spin_unlock(&data->fault_lock, key);
	return ret;
}

static bool pmu_powercon_mode_allowed(const struct regulator_common_config *common,
				      regulator_mode_t mode)
{
	for (uint8_t i = 0U; i < common->allowed_modes_cnt; i++) {
		if (common->allowed_modes[i] == mode) {
			return true;
		}
	}

	return common->allowed_modes_cnt == 0U;
}

/* Validate hardware capabilities and vendor policy after common builds the initial target. */
static int pmu_powercon_validate(const struct device *dev,
				 const struct pmu_powercon_request *target)
{
	const struct pmu_powercon_regulator_config *config = dev->config;
	const struct regulator_common_config *common = &config->common;
	const struct pmu_powercon_sensor_config *sensor = PMU_POWERCON_SENSOR(config);
	bool ldo = pmu_powercon_is_ldo(config->desc->id);

	for (uint8_t i = 0U; i < common->allowed_modes_cnt; i++) {
		if (!pmu_powercon_mode_supported(config->desc, common->allowed_modes[i])) {
			return -EINVAL;
		}
	}
	/* A retained boot trim still needs a hardware-table and sensor-window check. */
	if (!pmu_powercon_voltage_valid(dev, target->hp_uv)) {
		return -EINVAL;
	}
	/* An HP-only board need not admit the unused LP bank into its voltage window. */
	if (ldo && pmu_powercon_mode_allowed(common, NXP_PMU_POWERCON_LDO_MODE_LP) &&
	    !pmu_powercon_voltage_valid(dev, target->lp_uv)) {
		return -EINVAL;
	}
	/* Thresholds and fault actions have no meaning without an enabled sensor. */
	if (sensor != NULL && !sensor->enabled && sensor->properties) {
		return -EINVAL;
	}
	return 0;
}

/*
 * Common stages the standard initial settings into one SDK target. Its enable
 * or disable callback submits that target before common handles delays and refs;
 * boot adoption and Off outputs submit the remaining target after common returns.
 * The input reference belongs to the device lifetime, including while its output
 * is Off. Preflight failures release it; submitted updates wait for confirmation.
 */
static int __unused pmu_powercon_init(const struct device *dev)
{
	const struct pmu_powercon_regulator_config *config = dev->config;
	const struct pmu_powercon_controller_config *parent = config->parent->config;
	struct pmu_powercon_regulator_data *data = dev->data;
	struct pmu_powercon_state state;
	struct pmu_powercon_init_context init = {0};
	struct pmu_powercon_request *target = &init.target;
	int ret;

	if (!device_is_ready(config->parent)) {
		return -ENODEV;
	}
	/* Initialize common.refcnt (and its optional mutex) through the common layer. */
	regulator_common_data_init(dev);
	/* Save retained history before any SDK apply can mask/restore IRQ routes. */
	if (PMU_POWERCON_SENSOR(config) != NULL) {
		K_SPINLOCK(&data->fault_lock) {
			uint32_t mask = config->desc->vmin_irq_mask | config->desc->vmax_irq_mask;

			data->fault_flags |= pmu_powercon_errors(
				dev, PMU_GetInterruptStatusFlags(parent->pmu) & mask);
		}
	}
	/*
	 * Acquire the input through common before taking SDK ownership: the input
	 * can itself be another PMU output and need its own SDK transaction. One
	 * lifetime reference keeps it supplied while this output is Off as well.
	 * If releasing a reference failed, an initialization retry reuses it.
	 */
	if (config->supply != NULL && !data->supply_acquired) {
		if (!device_is_ready(config->supply)) {
			return -ENODEV;
		}
		ret = regulator_enable(config->supply);
		if (ret != 0) {
			return ret;
		}
		data->supply_acquired = true;
	}
	ret = pmu_powercon_acquire();
	if (ret != 0) {
		goto release_supply;
	}
	ret = pmu_powercon_read_state(config->desc->id, &state);
	if (ret != 0) {
		goto release;
	}
	*target = pmu_powercon_policy(dev);
	target->hp_uv = state.hp_uv;
	target->mode = pmu_powercon_is_ldo(config->desc->id) ? NXP_PMU_POWERCON_LDO_MODE_HP
							 : state.mode;
	target->enabled = state.enabled;
	if (!pmu_powercon_is_ldo(config->desc->id) || config->desc->id == kPOWER_RegulatorLdoVdda) {
		target->lp_uv = target->hp_uv;
	}
	/*
	 * Publish this stack context only while common calls back synchronously.
	 * commit_init records completion in applied; it never ends the context's
	 * lifetime. All exits below clear data->init before this stack disappears.
	 */
	data->init = &init;
	if (config->common.initial_mode == REGULATOR_INITIAL_MODE_UNKNOWN &&
	    config->desc->modes != 0U) {
		/*
		 * Common skips mode setup when initial-mode is omitted. Route the
		 * already selected default through it so allowed-modes is checked:
		 * main LDOs default to HP and DCDC preserves the boot mode. This
		 * callback only stages the mode while data->init is set.
		 */
		ret = regulator_set_mode(dev, target->mode);
		if (ret != 0) {
			goto release;
		}
	}
	ret = regulator_common_init(dev, state.enabled);
	if (ret == 0 && !init.applied) {
		/* Boot adoption and outputs staying Off have no common enable/disable callback. */
		ret = pmu_powercon_commit_init(dev);
	}

release:
	/* Only init owns this pointer's lifetime; commit records completion separately. */
	data->init = NULL;
	pmu_powercon_release();
	if (ret != 0) {
		/* SDK writes wait for completion; returned errors precede submission. */
		goto release_supply;
	}
	if (pmu_powercon_irq_mask(dev) != 0U) {
		irq_enable(parent->irq);
	}
	return 0;

release_supply:
	if (data->supply_acquired) {
		int supply_ret = regulator_disable(config->supply);

		if (supply_ret == 0) {
			data->supply_acquired = false;
		} else {
			LOG_ERR("Init failed (%d), input %s release failed (%d)", ret,
				config->supply->name, supply_ret);
		}
	}
	return ret;
}

/* Active control only; system low-power profiles are not device PM callbacks. */
static DEVICE_API(regulator, pmu_powercon_api) = {
	.enable = pmu_powercon_enable,
	.disable = pmu_powercon_disable,
	.count_voltages = pmu_powercon_count_voltages,
	.list_voltage = pmu_powercon_list_voltage,
	.set_voltage = pmu_powercon_set_voltage,
	.get_voltage = pmu_powercon_get_voltage,
	.count_current_limits = pmu_powercon_count_current_limits,
	.list_current_limit = pmu_powercon_list_current_limit,
	.set_current_limit = pmu_powercon_set_current_limit,
	.get_current_limit = pmu_powercon_get_current_limit,
	.set_mode = pmu_powercon_set_mode,
	.get_mode = pmu_powercon_get_mode,
	.get_error_flags = pmu_powercon_get_error_flags,
};

/* Match the state and substate even when the board uses a different phandle. */
static const struct pmu_powercon_lp_profile *
pmu_powercon_find_lp_profile(const struct pmu_powercon_regulator_config *config,
			     enum pm_state state, uint8_t substate_id)
{
	for (size_t i = 0U; i < config->lp_profile_count; i++) {
		const struct pmu_powercon_lp_profile *lp_profile = &config->lp_profiles[i];

		if (lp_profile->target.state == state &&
		    lp_profile->target.substate_id == substate_id) {
			return lp_profile;
		}
	}

	return NULL;
}

int pmu_powercon_get_lp_profiles(const struct device *controller, enum pm_state state,
				 uint8_t substate_id, struct pmu_powercon_lp_profiles *lp_profiles)
{
	const struct pmu_powercon_controller_config *config;
	struct pmu_powercon_lp_profiles matches = {0};

	/* The on-chip controller owns all six outputs. Reject an output device here. */
	if (controller != DEVICE_DT_GET_ONE(DT_DRV_COMPAT) || lp_profiles == NULL ||
	    state <= PM_STATE_ACTIVE || state >= PM_STATE_COUNT) {
		return -EINVAL;
	}
	if (!device_is_ready(controller)) {
		return -ENODEV;
	}
	config = controller->config;

	/*
	 * Read only the immutable requests. A failed output initialization
	 * matters only if the selected state depends on that output.
	 */
	for (size_t i = 0U; i < config->output_count; i++) {
		const struct device *dev = config->outputs[i];
		const struct pmu_powercon_regulator_config *output = dev->config;
		const struct pmu_powercon_lp_profile *lp_profile;

		lp_profile = pmu_powercon_find_lp_profile(output, state, substate_id);
		if (lp_profile == NULL) {
			continue;
		}
		if (!device_is_ready(dev)) {
			return -ENODEV;
		}

		switch (output->desc->id) {
		case kPOWER_RegulatorDcdc:
			matches.dcdc = lp_profile;
			if (lp_profile->voltage_uv != 0) {
				matches.dcdc_core_level =
					pmu_powercon_dcdc_code(lp_profile->voltage_uv);
			}
			break;
		case kPOWER_RegulatorLdo0V8:
			matches.ldo0v8 = lp_profile;
			break;
		case kPOWER_RegulatorLdo1V8:
			matches.ldo1v8 = lp_profile;
			break;
		case kPOWER_RegulatorLdoVdda:
			matches.ldovdda = lp_profile;
			break;
		case kPOWER_RegulatorLdoa:
			matches.ldoa = lp_profile;
			break;
		case kPOWER_RegulatorLdoq:
			matches.ldoq = lp_profile;
			break;
		default:
			return -EINVAL;
		}
	}

	/* Replace all slots together, including NULLs for outputs without a request. */
	*lp_profiles = matches;
	return 0;
}

static void pmu_powercon_isr(const void *arg)
{
	const struct device *parent = arg;
	const struct pmu_powercon_controller_config *config = parent->config;

	/* The parent IRQ fans out only to enabled outputs and their configured IRQ actions. */
	for (size_t i = 0U; i < config->output_count; i++) {
		const struct device *dev = config->outputs[i];

		/* Static output data is valid even before the last output initializes. */
		pmu_powercon_capture(dev, pmu_powercon_irq_mask(dev));
	}
}
/* Translate DTS action strings to SDK masks; the sum/OR check rejects duplicates. */
#define PMU_POWERCON_ACTION_irq        PMU_POWERCON_ACTION_IRQ
#define PMU_POWERCON_ACTION_warm_reset PMU_POWERCON_ACTION_WARM_RESET
#define PMU_POWERCON_ACTION_cold_reset PMU_POWERCON_ACTION_COLD_RESET
#define PMU_POWERCON_ACTION(node, prop, idx) \
	| UTIL_CAT(PMU_POWERCON_ACTION_, DT_STRING_TOKEN_BY_IDX(node, prop, idx))
#define PMU_POWERCON_ACTION_SUM(node, prop, idx) \
	+ UTIL_CAT(PMU_POWERCON_ACTION_, DT_STRING_TOKEN_BY_IDX(node, prop, idx))
#define PMU_POWERCON_ACTIONS(node, prop) \
	COND_CODE_1(DT_NODE_HAS_PROP(node, prop), \
		    (0U DT_FOREACH_PROP_ELEM(node, prop, PMU_POWERCON_ACTION)), (0U))
#define PMU_POWERCON_UNIQUE_ACTIONS(node, prop) \
	BUILD_ASSERT((COND_CODE_1(DT_NODE_HAS_PROP(node, prop), \
		(0U DT_FOREACH_PROP_ELEM(node, prop, PMU_POWERCON_ACTION_SUM)), (0U))) == \
		(PMU_POWERCON_ACTIONS(node, prop)), "Duplicate sensor actions")

/* Presence masks preserve boot values for PWM fields omitted from DTS. */
#define PMU_POWERCON_PWM_MASK(node, prop, field) \
	COND_CODE_1(DT_NODE_HAS_PROP(node, prop), \
		    (PMU_PMU_BUCK_VDDCORE_CTRL_PWM_REG_BUCK_VDDCORE_##field##_MASK), (0U))
#define PMU_POWERCON_PWM_VALUE(node, prop, field) \
	PMU_PMU_BUCK_VDDCORE_CTRL_PWM_REG_BUCK_VDDCORE_##field(DT_PROP_OR(node, prop, 0))
#define PMU_POWERCON_PWM(node, op) \
	(PMU_POWERCON_PWM_##op(node, nxp_pwm_loopfilter_res_adj_code, LOOPFILTER_RES_ADJ) | \
	PMU_POWERCON_PWM_##op(node, nxp_pwm_loopfilter_cap_adj_code, LOOPFILTER_CAP_ADJ) | \
	PMU_POWERCON_PWM_##op(node, nxp_pwm_sawtooth_adj_code, SAWTOOTH_ADJ) | \
	PMU_POWERCON_PWM_##op(node, nxp_pwm_gm_adj_code, GM_ADJ) | \
	PMU_POWERCON_PWM_##op(node, nxp_pwm_gm_ovl_pullup_dis_code, GM_OVL_PULLUP_DIS) | \
	PMU_POWERCON_PWM_##op(node, nxp_pwm_gm_ini_cond_code, GM_INI_COND) | \
	PMU_POWERCON_PWM_##op(node, nxp_pwm_ipk_ovr_code, IPK_OVR) | \
	PMU_POWERCON_PWM_##op(node, nxp_pwm_pulseskip_code, PULSESKIP) | \
	PMU_POWERCON_PWM_##op(node, nxp_pwm_mask_peakp_code, MASK_PEAKP) | \
	PMU_POWERCON_PWM_##op(node, nxp_pwm_mask_sawtooth_code, MASK_SAWTOOTH) | \
	PMU_POWERCON_PWM_##op(node, nxp_pwm_set_pwm_code, SET_PWM) | \
	PMU_POWERCON_PWM_##op(node, nxp_pwm_mask_ocl_code, MASK_OCL) | \
	PMU_POWERCON_PWM_##op(node, nxp_pwm_mask_zcs_code, MASK_ZCS) | \
	PMU_POWERCON_PWM_##op(node, nxp_pwm_dis_pulseskiping_code, DIS_PULSESKIPING) | \
	PMU_POWERCON_PWM_##op(node, nxp_pwm_vout_steps_code, VOUT_STEPS))

/*
 * Each enabled state node contributes one immutable request to its output.
 * Keep omitted fields distinct from explicit OFF and DCDC PFM (mode zero).
 */
#define LP_SWITCH(node, prop)                                                                      \
	UTIL_CAT(PMU_POWERCON_LP_, DT_STRING_UPPER_TOKEN_OR(node, prop, UNSPECIFIED))

#define LP_PROFILE_INIT(node)                                                                      \
	{                                                                                          \
		.target = PM_STATE_CONSTRAINT_INIT(DT_PHANDLE(node, zephyr_power_state)),          \
		.output = LP_SWITCH(node, nxp_output_state),                                       \
		.sensor = LP_SWITCH(node, nxp_sensor_state),                                       \
		.mode = DT_PROP_OR(node, regulator_mode, PMU_POWERCON_LP_MODE_UNSPECIFIED),        \
		.voltage_uv = DT_PROP_OR(node, nxp_voltage_microvolt, 0),                          \
	},

#define PMU_POWERCON_LP_PROFILES(node) \
	.lp_profiles = (const struct pmu_powercon_lp_profile[]){ \
		DT_FOREACH_CHILD_STATUS_OKAY(node, LP_PROFILE_INIT) \
	}, \
	.lp_profile_count = DT_CHILD_NUM_STATUS_OKAY(node)

#define PMU_POWERCON_SENSOR_CONFIG(node) { \
	.lower_uv = DT_PROP_OR(node, nxp_sensor_lower_microvolt, 0), \
	.upper_uv = DT_PROP_OR(node, nxp_sensor_upper_microvolt, 0), \
	.vmin_actions = PMU_POWERCON_ACTIONS(node, nxp_vmin_actions), \
	.vmax_actions = PMU_POWERCON_ACTIONS(node, nxp_vmax_actions), \
	.enabled = DT_PROP(node, nxp_sensor_enable), \
	.properties = DT_NODE_HAS_PROP(node, nxp_sensor_lower_microvolt) || \
		DT_NODE_HAS_PROP(node, nxp_sensor_upper_microvolt) || \
		DT_NODE_HAS_PROP(node, nxp_vmin_actions) || \
		DT_NODE_HAS_PROP(node, nxp_vmax_actions), \
}

#define PMU_POWERCON_DCDC_CONFIG(node) \
	.dcdc = { \
		.sensor = PMU_POWERCON_SENSOR_CONFIG(node), \
		.pwm_mask = PMU_POWERCON_PWM(node, MASK), \
		.pwm_value = PMU_POWERCON_PWM(node, VALUE), \
		.ovl_uv = DT_PROP_OR(node, nxp_ovl_threshold_microvolt, 0), \
		.ovl_pulldown = DT_ENUM_IDX(node, nxp_ovl_pulldown), \
		.comparator_policy = DT_ENUM_IDX(node, nxp_comparator_policy), \
	}

#define PMU_POWERCON_LDO_CONFIG(node) \
	.ldo = { \
		.sensor = PMU_POWERCON_SENSOR_CONFIG(node), \
		.lp_init_uv = DT_PROP_OR(node, nxp_lp_init_microvolt, \
			COND_CODE_1(DT_SAME_NODE(node, DT_CHILD(DT_PARENT(node), ldo0v8)), \
				    (800000), (1800000))), \
		.disable_current_limit = DT_PROP(node, nxp_disable_current_limit), \
	}

#define PMU_POWERCON_CGU_CONFIG(node)

#define PMU_POWERCON_DCDC_PROPERTIES(node) \
	(PMU_POWERCON_PWM(node, MASK) != 0U || \
	 DT_NODE_HAS_PROP(node, nxp_ovl_threshold_microvolt) || \
	 DT_ENUM_IDX(node, nxp_ovl_pulldown) != 0 || \
	 DT_ENUM_IDX(node, nxp_comparator_policy) != 0)

#define PMU_POWERCON_ID_dcdc kPOWER_RegulatorDcdc
#define PMU_POWERCON_ID_ldo0v8 kPOWER_RegulatorLdo0V8
#define PMU_POWERCON_ID_ldo1v8 kPOWER_RegulatorLdo1V8
#define PMU_POWERCON_ID_ldovdda kPOWER_RegulatorLdoVdda
#define PMU_POWERCON_ID_ldoa0v8 kPOWER_RegulatorLdoa
#define PMU_POWERCON_ID_ldoq0v8 kPOWER_RegulatorLdoq

/*
 * Emit one output's const config in ROM, mutable data in RAM, and device object.
 * 'name' selects the descriptor and SDK identity; 'type' selects only the config
 * union initializer at preprocessing time. It does not add a runtime type field.
 * PMU_POWERCON_REGULATOR_DEFINE_COND() omits all three objects for a disabled output.
 * Power-state profile entries do not participate in device instantiation.
 */
#define PMU_POWERCON_REGULATOR_DEFINE(node, name, type, priority) \
	BUILD_ASSERT(!DT_PROP_OR(node, zephyr_deferred_init, 0), \
		"PMU regulators must initialize before the kernel"); \
	PMU_POWERCON_UNIQUE_ACTIONS(node, nxp_vmin_actions); \
	PMU_POWERCON_UNIQUE_ACTIONS(node, nxp_vmax_actions); \
	BUILD_ASSERT(PMU_POWERCON_ID_##name == kPOWER_RegulatorDcdc || \
		!PMU_POWERCON_DCDC_PROPERTIES(node), "DCDC properties require dcdc"); \
	BUILD_ASSERT((PMU_POWERCON_ID_##name >= kPOWER_RegulatorLdo0V8 && \
		PMU_POWERCON_ID_##name <= kPOWER_RegulatorLdoVdda) || \
		(!DT_PROP(node, nxp_disable_current_limit) && \
		 !DT_NODE_HAS_PROP(node, nxp_lp_init_microvolt)), \
		"LDO properties require a main LDO"); \
	BUILD_ASSERT(!DT_SAME_NODE(node, DT_CHILD(DT_PARENT(node), ldovdda)) || \
		!DT_NODE_HAS_PROP(node, nxp_lp_init_microvolt), "VDDA uses a shared trim"); \
	BUILD_ASSERT(PMU_POWERCON_ID_##name < kPOWER_RegulatorLdoa || \
		(!DT_PROP(node, nxp_sensor_enable) && !DT_PROP(node, regulator_allow_bypass) && \
		 !DT_NODE_HAS_PROP(node, nxp_sensor_lower_microvolt) && \
		 !DT_NODE_HAS_PROP(node, nxp_sensor_upper_microvolt) && \
		 !DT_NODE_HAS_PROP(node, nxp_vmin_actions) && \
		 !DT_NODE_HAS_PROP(node, nxp_vmax_actions)), \
		"CGU has no PMU sensor or bypass API"); \
	static const struct pmu_powercon_regulator_config \
		UTIL_CAT(pmu_powercon_config_, node) = { \
		.common = REGULATOR_DT_COMMON_CONFIG_INIT(node), \
		.parent = DEVICE_DT_GET(DT_PARENT(node)), \
		.supply = COND_CODE_1(DT_NODE_HAS_PROP(node, vin_supply), \
			(DEVICE_DT_GET(DT_PHANDLE(node, vin_supply))), (NULL)), \
		.desc = &name##_desc, \
		PMU_POWERCON_LP_PROFILES(node), \
		type##_CONFIG(node) \
	}; \
	static struct pmu_powercon_regulator_data UTIL_CAT(pmu_powercon_data_, node); \
	DEVICE_DT_DEFINE(node, pmu_powercon_init, NULL, &UTIL_CAT(pmu_powercon_data_, node), \
			 &UTIL_CAT(pmu_powercon_config_, node), PRE_KERNEL_1, priority, \
			 &pmu_powercon_api);

#define PMU_POWERCON_REGULATOR_DEFINE_COND(inst, name, type, priority) \
	COND_CODE_1(DT_NODE_HAS_STATUS_OKAY(DT_INST_CHILD(inst, name)), \
		(PMU_POWERCON_REGULATOR_DEFINE(DT_INST_CHILD(inst, name), name, type, \
					     priority)), ())

#define PMU_POWERCON_OUTPUT_PTR(inst, name, type, priority) \
	COND_CODE_1(DT_NODE_HAS_STATUS_OKAY(DT_INST_CHILD(inst, name)), \
		(DEVICE_DT_GET(DT_INST_CHILD(inst, name)),), ())

/*
 * Device initialization dependencies, all at PRE_KERNEL_1:
 *   fixed input supplies (default 75) -> parent (79) -> PMU outputs (80)
 *   -> CGU LDOA_0V8/LDOQ_0V8 (81), whose vin-supply is LDO_VDDA_1V8.
 * The controller initializes before its outputs. VDDA must be ready before
 * the CGU LDOs acquire a reference to it. Kconfig priorities express these
 * dependencies. They do not reorder the SoC's earlier boot/clock setup.
 */
#define PMU_POWERCON_OUTPUTS(fn, inst) \
	fn(inst, dcdc, PMU_POWERCON_DCDC, \
	   CONFIG_REGULATOR_NXP_PMU_POWERCON_REGULATOR_INIT_PRIORITY) \
	fn(inst, ldo0v8, PMU_POWERCON_LDO, \
	   CONFIG_REGULATOR_NXP_PMU_POWERCON_REGULATOR_INIT_PRIORITY) \
	fn(inst, ldo1v8, PMU_POWERCON_LDO, \
	   CONFIG_REGULATOR_NXP_PMU_POWERCON_REGULATOR_INIT_PRIORITY) \
	fn(inst, ldovdda, PMU_POWERCON_LDO, \
	   CONFIG_REGULATOR_NXP_PMU_POWERCON_REGULATOR_INIT_PRIORITY) \
	fn(inst, ldoa0v8, PMU_POWERCON_CGU, \
	   CONFIG_REGULATOR_NXP_PMU_POWERCON_CLOCK_LDO_INIT_PRIORITY) \
	fn(inst, ldoq0v8, PMU_POWERCON_CGU, \
	   CONFIG_REGULATOR_NXP_PMU_POWERCON_CLOCK_LDO_INIT_PRIORITY)

/*
 * IRQ dispatch and low-power lookups use the same list of enabled outputs.
 * The controller connects the IRQ. Outputs enable it after successful init.
 */
#define PMU_POWERCON_CONTROLLER_DEFINE(inst) \
	BUILD_ASSERT(!DT_INST_PROP_OR(inst, zephyr_deferred_init, 0), \
		"PMU controller must initialize before the kernel"); \
	static int pmu_powercon_parent_init_##inst(const struct device *dev) \
	{ \
		ARG_UNUSED(dev); \
		IRQ_CONNECT(DT_INST_IRQN(inst), DT_INST_IRQ(inst, priority), pmu_powercon_isr, \
			    DEVICE_DT_INST_GET(inst), 0); \
		return 0; \
	} \
	static const struct device *const pmu_powercon_outputs_##inst[] = { \
		PMU_POWERCON_OUTPUTS(PMU_POWERCON_OUTPUT_PTR, inst) \
	}; \
	BUILD_ASSERT(ARRAY_SIZE(pmu_powercon_outputs_##inst) == \
		DT_CHILD_NUM_STATUS_OKAY(DT_DRV_INST(inst)), "Unknown regulator output node"); \
	static const struct pmu_powercon_controller_config pmu_powercon_parent_config_##inst = { \
		.pmu = (PMU_Type *)DT_INST_REG_ADDR_BY_NAME(inst, pmu), \
		.outputs = pmu_powercon_outputs_##inst, \
		.output_count = ARRAY_SIZE(pmu_powercon_outputs_##inst), \
		.irq = DT_INST_IRQN(inst), \
	}; \
	DEVICE_DT_INST_DEFINE(inst, pmu_powercon_parent_init_##inst, NULL, NULL, \
			      &pmu_powercon_parent_config_##inst, PRE_KERNEL_1, \
			      CONFIG_REGULATOR_NXP_PMU_POWERCON_CONTROLLER_INIT_PRIORITY, NULL); \
	PMU_POWERCON_OUTPUTS(PMU_POWERCON_REGULATOR_DEFINE_COND, inst)

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) == 1, "One PMU/POWERCON controller");

DT_INST_FOREACH_STATUS_OKAY(PMU_POWERCON_CONTROLLER_DEFINE)
