/*
 * Copyright (c) 2018, Cue Health Inc
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nordic_nrf_pwm

#include <nrfx_pwm.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/pm/device.h>
#include <zephyr/drivers/pinctrl.h>
#include <soc.h>
#include <hal/nrf_gpio.h>
#include <stdbool.h>
#include <zephyr/linker/devicetree_regions.h>
#include <zephyr/cache.h>
#include <zephyr/mem_mgmt/mem_attr.h>
#include <zephyr/drivers/pwm/pwm_utils.h>

#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(pwm_nrfx, CONFIG_PWM_LOG_LEVEL);

#define PWM_NRFX_CH_POLARITY_MASK BIT(15)
#define PWM_NRFX_CH_COMPARE_MASK  BIT_MASK(15)
#define PWM_NRFX_CH_VALUE(compare_value, inverted) \
	(compare_value | (inverted ? 0 : PWM_NRFX_CH_POLARITY_MASK))

struct pwm_nrfx_config {
	nrfx_pwm_config_t initial_config;
	nrf_pwm_sequence_t seq;
	const struct pinctrl_dev_config *pcfg;
	uint32_t clock_freq;
#ifdef CONFIG_DCACHE
	uint32_t mem_attr;
#endif
};

struct pwm_nrfx_data {
	nrfx_pwm_t pwm;
	struct k_spinlock lock;
#ifdef CONFIG_PWM_EVENT
	sys_slist_t event_callbacks;
	/* Event flags passed to the active PWM playback. */
	uint32_t event_flags;
	/* Period last requested for each channel, after up-down mode compensation.
	 * It is needed to store it to be able to detect mismatch between the actual period
	 * used by the PWM peripheral instance and the period that has been set by the user
	 * with `pwm_set`. They can be different for channels with duty cycles 0% and 100%
	 * as long as there is no PERIOD event callback registered for these channels.
	 */
	uint32_t ch_period_cycles[NRF_PWM_CHANNEL_COUNT];
#endif
	uint32_t period_cycles;
	/* Bit mask indicating channels that need the PWM generation. */
	uint8_t  pwm_needed;
	uint8_t  prescaler;
#ifdef CONFIG_PWM_EVENT
	/* Channel mask specifying the channels whose duty cycle have been set. The driver invokes
	 * period callbacks only if the channel for which the callback has been registered has
	 * a defined period.
	 */
	uint8_t active_ch_mask;
#endif
	bool     stop_requested;
	bool     restart_pending;
};

#if NRF_ERRATA_STATIC_CHECK(52, 109)
/* Forward-declare pwm_nrfx_<inst>_data structs to be able to access nrfx_pwm_t needed for the
 * workaround.
 */
#define _PWM_DATA_STRUCT_NAME_GET(inst) pwm_nrfx_##inst##_data
#define _PWM_DATA_STRUCT_DECLARE(inst) static struct pwm_nrfx_data _PWM_DATA_STRUCT_NAME_GET(inst);
DT_INST_FOREACH_STATUS_OKAY(_PWM_DATA_STRUCT_DECLARE);

/* Create an array of pointers to all active PWM instances to loop over them in an EGU interrupt
 * handler.
 */
#define _PWM_DATA_STRUCT_PWM_PTR_COMMA_GET(inst) &_PWM_DATA_STRUCT_NAME_GET(inst).pwm,
static nrfx_pwm_t *pwm_instances[] = {
	DT_INST_FOREACH_STATUS_OKAY(_PWM_DATA_STRUCT_PWM_PTR_COMMA_GET)
};

/* Define an interrupt handler for the EGU instance used by the workaround which calls
 * nrfx_pwm_nrf52_anomaly_109_handler for all active PWM instances.
 */
void anomaly_109_egu_handler(void)
{
	for (int i = 0; i < ARRAY_SIZE(pwm_instances); i++) {
		nrfx_pwm_nrf52_anomaly_109_handler(pwm_instances[i]);
	}
}

#define ANOMALY_109_EGU_IRQ_CONNECT(idx) _EGU_IRQ_CONNECT(idx)
#define _EGU_IRQ_CONNECT(idx)				       \
	IRQ_CONNECT(DT_IRQN(DT_NODELABEL(egu##idx)),	       \
		    DT_IRQ(DT_NODELABEL(egu##idx), priority),  \
		    anomaly_109_egu_handler, 0, 0)
#else
#define ANOMALY_109_EGU_IRQ_CONNECT(idx)
#endif

/* Ensure the pwm_needed bit mask can accommodate all available channels. */
#if (NRF_PWM_CHANNEL_COUNT > 8)
#error "Current implementation supports maximum 8 channels."
#endif

static uint16_t *seq_values_ptr_get(const struct device *dev)
{
	const struct pwm_nrfx_config *config = dev->config;

	return (uint16_t *)config->seq.values.p_raw;
}

#ifdef CONFIG_PWM_EVENT
/* Bit mask of channels that have a registered callback for any of the events specified in the mask.
 * Must be called with the lock held (or from a context that cannot be preempted by a list change).
 */
static uint8_t pwm_event_ch_mask_get(struct pwm_nrfx_data *data, pwm_events_t events)
{
	struct pwm_event_callback *cb;
	uint8_t ch_mask = 0;

	SYS_SLIST_FOR_EACH_CONTAINER(&data->event_callbacks, cb, node) {
		if ((cb->event_mask & events) != 0U) {
			ch_mask |= BIT(cb->channel);
		}
	}

	return ch_mask;
}
#endif /* CONFIG_PWM_EVENT */

static inline uint8_t pwm_driven_ch_mask_get(struct pwm_nrfx_data *data)
{
#ifdef CONFIG_PWM_EVENT
	return data->pwm_needed |
	       (pwm_event_ch_mask_get(data, PWM_EVENT_TYPE_PERIOD) & data->active_ch_mask);
#else
	return data->pwm_needed;
#endif
}

/* Start the playback of the sequence. Must be called with the lock held. */
static void pwm_playback_start(const struct device *dev)
{
	const struct pwm_nrfx_config *config = dev->config;
	struct pwm_nrfx_data *data = dev->data;

	if (data->stop_requested) {
		/* After a stop is requested, the PWM peripheral stops
		 * pulse generation at the end of the current period,
		 * and till that moment, it ignores any start requests,
		 * so ensure here that it is stopped.
		 */
		if (!nrfx_pwm_stopped_check(&data->pwm)) {
			/* The peripheral is reported as stopped only after the STOPPED
			 * event is handled, which might never happen if this is called
			 * with interrupts masked or from the PWM interrupt. Leave
			 * the start to the event handler.
			 */
			data->restart_pending = true;
			return;
		}

		data->stop_requested = false;
	}

	data->restart_pending = false;

#ifdef CONFIG_PWM_EVENT
	uint32_t event_flags = data->event_flags;
#else
	uint32_t event_flags = NRFX_PWM_FLAG_NO_EVT_FINISHED;
#endif

	/* It is sufficient to play the sequence once without looping.
	 * The PWM generation will continue with the loaded values
	 * until another playback is requested (new values will be
	 * loaded then) or the PWM peripheral is stopped.
	 */
	nrfx_pwm_simple_playback(&data->pwm, &config->seq, 1, event_flags);
}

static void pwm_handler(nrfx_pwm_event_type_t event, void *p_context)
{
	const struct device *dev = p_context;
	struct pwm_nrfx_data *data = dev->data;

	switch (event) {
	case NRFX_PWM_EVENT_STOPPED: {
		K_SPINLOCK(&data->lock) {
			if (data->restart_pending) {
				data->restart_pending = false;
				data->stop_requested = false;

				if (pwm_driven_ch_mask_get(data) != 0U) {
					pwm_playback_start(dev);
				}
			}
		}
		break;
	}
#ifdef CONFIG_PWM_EVENT
	case NRFX_PWM_EVENT_END_PERIOD: {
		struct pwm_event_callback *cb, *tmp;

		/* The lock is not taken here as the callbacks may call into the driver.
		 * Callbacks can remove themselves, hence the _SAFE iteration.
		 *
		 * NOTE: Callbacks can remove themselves but they cannot remove other callbacks.
		 */
		SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&data->event_callbacks, cb, tmp, node) {
			if (((cb->event_mask & PWM_EVENT_TYPE_PERIOD) != 0U) &&
			    ((data->active_ch_mask & BIT(cb->channel)) != 0U)) {
				cb->handler(dev, cb, cb->channel, PWM_EVENT_TYPE_PERIOD);
			}
		}
		break;
	}
#endif /* CONFIG_PWM_EVENT */
	default:
		break;
	}
}

static bool pwm_period_check_and_set(const struct device *dev,
				     uint32_t channel, uint32_t period_cycles)
{
	const struct pwm_nrfx_config *config = dev->config;
	struct pwm_nrfx_data *data = dev->data;
	uint8_t prescaler;
	uint32_t countertop;

	/* If the currently configured period matches the requested one,
	 * nothing more needs to be done.
	 */
	if (period_cycles == data->period_cycles) {
		return true;
	}

	/* If any other channel is driven by the PWM peripheral, the period
	 * that is currently set cannot be changed, as this would influence
	 * the output for that channel, unless previous period was set to 0
	 * for 100% duty cycle.
	 */
	if (((pwm_driven_ch_mask_get(data) & ~BIT(channel)) != 0U) &&
	    (data->period_cycles != 0UL)) {
		LOG_ERR("Incompatible period.");
		return false;
	}

	/* Try to find a prescaler that will allow setting the requested period
	 * after prescaling as the countertop value for the PWM peripheral.
	 */
	prescaler = 0;
	countertop = period_cycles;
	do {
		if (countertop <= PWM_COUNTERTOP_COUNTERTOP_Msk) {
			data->period_cycles = period_cycles;
			data->prescaler     = prescaler;

			nrf_pwm_configure(data->pwm.p_reg,
					  data->prescaler,
					  config->initial_config.count_mode,
					  (uint16_t)countertop);
			return true;
		}

		countertop >>= 1;
		++prescaler;
	} while (prescaler <= PWM_PRESCALER_PRESCALER_Msk);

	LOG_ERR("Prescaler for period_cycles %u not found.", period_cycles);
	return false;
}

static bool channel_psel_get(uint32_t channel, uint32_t *psel, struct pwm_nrfx_data *data)
{
	*psel = nrf_pwm_pin_get(data->pwm.p_reg, (uint8_t)channel);

	return (((*psel & PWM_PSEL_OUT_CONNECT_Msk) >> PWM_PSEL_OUT_CONNECT_Pos)
		== PWM_PSEL_OUT_CONNECT_Connected);
}

static void stop_pwm(const struct device *dev)
{
	struct pwm_nrfx_data *data = dev->data;

	/* Don't wait here for the peripheral to actually stop. Instead,
	* ensure it is stopped before starting the next playback.
	*/
	nrfx_pwm_stop(&data->pwm, false);
}

#ifdef CONFIG_PWM_EVENT
static uint32_t pwm_event_flags_get(const struct device *dev)
{
	struct pwm_nrfx_data *data = dev->data;

	uint32_t event_flags = NRFX_PWM_FLAG_NO_EVT_FINISHED;

	if ((pwm_event_ch_mask_get(data, PWM_EVENT_TYPE_PERIOD) & data->active_ch_mask) != 0) {
		event_flags |= NRFX_PWM_FLAG_SIGNAL_END_PERIOD;
	}
	return event_flags;
}
#endif /* CONFIG_PWM_EVENT */

static int pwm_nrfx_set_cycles_locked(const struct device *dev, uint32_t channel,
				      uint32_t period_cycles, uint32_t pulse_cycles,
				      pwm_flags_t flags)
{
	/* We assume here that period_cycles will always be 16MHz
	 * peripheral clock. Since pwm_nrfx_get_cycles_per_sec() function might
	 * be removed, see ISSUE #6958.
	 * TODO: Remove this comment when issue has been resolved.
	 */
	const struct pwm_nrfx_config *config = dev->config;
	struct pwm_nrfx_data *data = dev->data;
	uint16_t compare_value;
	bool inverted = (flags & PWM_POLARITY_INVERTED);
	bool needs_pwm = false;

	/* If this PWM is in center-aligned mode, pulse and period lengths
	 * are effectively doubled by the up-down count, so halve them here
	 * to compensate.
	 */
	if (config->initial_config.count_mode == NRF_PWM_MODE_UP_AND_DOWN) {
		period_cycles /= 2;
		pulse_cycles /= 2;
	}

	if ((pulse_cycles == 0U) || (pulse_cycles >= period_cycles)) {
#ifdef CONFIG_PWM_EVENT
		/* If the channel has a PERIOD event callback, the period must be set also in
		 * case of 0% and 100% duty cycles.
		 */
		bool has_period_cb = (pwm_event_ch_mask_get(data, PWM_EVENT_TYPE_PERIOD) &
				      BIT(channel)) != 0U;

		if (has_period_cb) {
			if ((period_cycles == 0U) ||
			    !pwm_period_check_and_set(dev, channel, period_cycles)) {
				return -EINVAL;
			}
		}
#endif /* CONFIG_PWM_EVENT */
		if (pulse_cycles == 0U) {
			/* Constantly inactive (duty 0%). */
			compare_value = 0;
		} else {
			/* Constantly active (duty 100%). */
			/* This value is always greater than or equal to COUNTERTOP. */
			compare_value = PWM_NRFX_CH_COMPARE_MASK;
			needs_pwm = IS_ENABLED(NRF_PWM_HAS_IDLEOUT) &&
				    IS_ENABLED(CONFIG_PWM_NRFX_NO_GLITCH_DUTY_100);
		}
	} else {
		/* PWM generation needed. Check if the requested period matches
		 * the one that is currently set, or the PWM peripheral can be
		 * reconfigured accordingly.
		 */
		if (!pwm_period_check_and_set(dev, channel, period_cycles)) {
			return -EINVAL;
		}

		compare_value = (uint16_t)(pulse_cycles >> data->prescaler);
		needs_pwm = true;
	}

	seq_values_ptr_get(dev)[channel] = PWM_NRFX_CH_VALUE(compare_value, inverted);

#ifdef CONFIG_DCACHE
	if (config->mem_attr & DT_MEM_CACHEABLE) {
		uint16_t *seq_values = seq_values_ptr_get(dev);

		sys_cache_data_flush_range(seq_values, config->seq.length * sizeof(seq_values[0]));
	}
#endif

	LOG_DBG("channel %u, pulse %u, period %u, prescaler: %u.",
		channel, pulse_cycles, period_cycles, data->prescaler);

	/* If this channel does not need to be driven by the PWM peripheral
	 * because its state is to be constant (duty 0% or 100%), set properly
	 * the GPIO configuration for its output pin. This will provide
	 * the correct output state for this channel when the PWM peripheral
	 * is stopped.
	 */
	if (!needs_pwm) {
		uint32_t psel;

		if (channel_psel_get(channel, &psel, data)) {
			uint32_t out_level = (pulse_cycles == 0) ? 0 : 1;

			if (inverted) {
				out_level ^= 1;
			}

			nrf_gpio_pin_write(psel, out_level);
		}

		data->pwm_needed &= ~BIT(channel);
	} else {
		data->pwm_needed |= BIT(channel);
	}

#ifdef CONFIG_PWM_EVENT
	/* Note that the duty cycle for this channel has been set and thus callbacks
	 * subscribing to it can be called.
	 */
	data->active_ch_mask |= BIT(channel);
	data->ch_period_cycles[channel] = period_cycles;
	data->event_flags = pwm_event_flags_get(dev);
#endif

	/* If the PWM generation is not needed for any channel (all are set
	 * to constant inactive or active state), stop the PWM peripheral.
	 * Otherwise, request a playback of the defined sequence so that
	 * the PWM peripheral loads `seq_values` into its internal compare
	 * registers and drives its outputs accordingly.
	 */
	if (pwm_driven_ch_mask_get(data) == 0U) {
		stop_pwm(dev);

		data->stop_requested = true;
		data->restart_pending = false;
	} else {
		pwm_playback_start(dev);
	}

	return 0;
}

static int pwm_nrfx_set_cycles(const struct device *dev, uint32_t channel,
			       uint32_t period_cycles, uint32_t pulse_cycles,
			       pwm_flags_t flags)
{
	struct pwm_nrfx_data *data = dev->data;
	int ret;

	if (channel >= NRF_PWM_CHANNEL_COUNT) {
		LOG_ERR("Invalid channel: %u.", channel);
		return -EINVAL;
	}

	K_SPINLOCK(&data->lock) {
		ret = pwm_nrfx_set_cycles_locked(dev, channel, period_cycles,
						 pulse_cycles, flags);
	}

	return ret;
}

static int pwm_nrfx_get_cycles_per_sec(const struct device *dev, uint32_t channel,
				       uint64_t *cycles)
{
	const struct pwm_nrfx_config *config = dev->config;

	*cycles = config->clock_freq;

	return 0;
}

#ifdef CONFIG_PWM_EVENT
/* Apply a change of the callback list. Must be called with the lock held. */
static void pwm_nrfx_events_update(const struct device *dev)
{
	struct pwm_nrfx_data *data = dev->data;
	uint32_t flags = pwm_event_flags_get(dev);

	if (flags != data->event_flags) {
		data->event_flags = flags;
		/* Stop PWM when it is no longer needed, otherwise update the playback with new
		 * flags.
		 */
		if (!nrfx_pwm_stopped_check(&data->pwm) &&
		    (data->pwm_needed == 0U) &&
		    (flags == NRFX_PWM_FLAG_NO_EVT_FINISHED)) {
			stop_pwm(dev);

			data->stop_requested = true;
			data->restart_pending = false;
		} else {
			pwm_playback_start(dev);
		}
	}
}

static int pwm_nrfx_manage_event_callback(const struct device *dev,
					  struct pwm_event_callback *callback,
					  bool set)
{
	struct pwm_nrfx_data *data = dev->data;
	int ret;

	if (set) {
		if (callback->channel >= NRF_PWM_CHANNEL_COUNT) {
			return -EINVAL;
		}

		if (callback->event_mask == 0U) {
			return -EINVAL;
		}

		/* Only the period event is supported. */
		if ((callback->event_mask & ~PWM_EVENT_TYPE_PERIOD) != 0U) {
			return -ENOTSUP;
		}
	}

	K_SPINLOCK(&data->lock) {
		uint32_t channel = callback->channel;

		/* If the duty cycle of the channel has already been set, the period
		 * requested for it must be applied before the callback is registered.
		 */
		ret = 0;
		if (set && ((callback->event_mask & PWM_EVENT_TYPE_PERIOD) != 0U) &&
		    ((data->active_ch_mask & BIT(channel)) != 0U) &&
		    ((data->ch_period_cycles[channel] == 0U) ||
		     !pwm_period_check_and_set(dev, channel,
					       data->ch_period_cycles[channel]))) {
			ret = -EINVAL;
		}

		if (ret == 0) {
			ret = pwm_manage_event_callback(&data->event_callbacks, callback, set);
		}

		/* If none of the channels have been set or the device is suspended do not
		 * check if the playback should be started.
		 */
		if ((data->active_ch_mask != 0U) && (ret == 0)) {
			pwm_nrfx_events_update(dev);
		}
	}

	return ret;
}
#endif /* CONFIG_PWM_EVENT */

static DEVICE_API(pwm, pwm_nrfx_drv_api_funcs) = {
	.set_cycles = pwm_nrfx_set_cycles,
	.get_cycles_per_sec = pwm_nrfx_get_cycles_per_sec,
#ifdef CONFIG_PWM_EVENT
	.manage_event_callback = pwm_nrfx_manage_event_callback,
#endif
};

static int pwm_resume(const struct device *dev)
{
	const struct pwm_nrfx_config *config = dev->config;
	struct pwm_nrfx_data *data = dev->data;

	uint8_t initially_inverted = 0;

	(void)pinctrl_apply_state(config->pcfg, PINCTRL_STATE_DEFAULT);

	for (size_t i = 0; i < NRF_PWM_CHANNEL_COUNT; i++) {
		uint32_t psel;

		if (channel_psel_get(i, &psel, data)) {
			/* Mark channels as inverted according to what initial
			 * state of their outputs has been set by pinctrl (high
			 * idle state means that the channel is inverted).
			 */
			initially_inverted |= nrf_gpio_pin_out_read(psel) ?
					      BIT(i) : 0;
		}
	}

	for (size_t i = 0; i < NRF_PWM_CHANNEL_COUNT; i++) {
		bool inverted = initially_inverted & BIT(i);

		seq_values_ptr_get(dev)[i] = PWM_NRFX_CH_VALUE(0, inverted);

#if NRF_PWM_HAS_IDLEOUT
		nrfy_pwm_channel_idle_set(data->pwm.p_reg, i, inverted);
#endif
	}

#ifdef CONFIG_PWM_EVENT
	data->event_flags = pwm_event_flags_get(dev);
#endif

	return 0;
}

static int pwm_suspend(const struct device *dev)
{
	const struct pwm_nrfx_config *config = dev->config;
	struct pwm_nrfx_data *data = dev->data;

	/* Explicitly clear driver state that might be invalid after subsequent resume.
	 * This is done first so that the STOPPED event handler does not restart
	 * the playback.
	 */
	K_SPINLOCK(&data->lock) {
		data->period_cycles = 0;
		data->pwm_needed = 0;
		data->prescaler = 0;
		data->stop_requested = false;
		data->restart_pending = false;
#ifdef CONFIG_PWM_EVENT
		data->active_ch_mask = 0;
		data->event_flags = 0;
#endif

		stop_pwm(dev);
	}

	/* The stopped state is updated by the STOPPED event handler, so wait with
	 * interrupts unlocked.
	 */
	while (!nrfx_pwm_stopped_check(&data->pwm)) {
	}

	(void)pinctrl_apply_state(config->pcfg, PINCTRL_STATE_SLEEP);

	return 0;
}

static int pwm_nrfx_pm_action(const struct device *dev,
			      enum pm_device_action action)
{
	if (action == PM_DEVICE_ACTION_RESUME) {
		return pwm_resume(dev);
	} else if (IS_ENABLED(CONFIG_PM_DEVICE) && (action == PM_DEVICE_ACTION_SUSPEND)) {
		return pwm_suspend(dev);
	} else {
		return -ENOTSUP;
	}

	return 0;
}

static int pwm_nrfx_init(const struct device *dev)
{
	const struct pwm_nrfx_config *config = dev->config;
	struct pwm_nrfx_data *data = dev->data;

	int err;

	ANOMALY_109_EGU_IRQ_CONNECT(NRFX_PWM_NRF52_ANOMALY_109_EGU_INSTANCE);

	if (IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME)) {
		(void)pinctrl_apply_state(config->pcfg, PINCTRL_STATE_SLEEP);
	}

#ifdef CONFIG_PWM_EVENT
	sys_slist_init(&data->event_callbacks);
	data->event_flags = pwm_event_flags_get(dev);
#endif

	err = nrfx_pwm_init(&data->pwm, &config->initial_config, pwm_handler, (void *)dev);
	if (err < 0) {
		LOG_ERR("Failed to initialize device: %s", dev->name);
		return err;
	}

	return pm_device_driver_init(dev, pwm_nrfx_pm_action);
}

#define PWM_MEM_REGION(inst)     DT_PHANDLE(DT_DRV_INST(inst), memory_regions)

#define PWM_MEMORY_SECTION(inst)					      \
	COND_CODE_1(DT_NODE_HAS_PROP(DT_DRV_INST(inst), memory_regions),		      \
		(__attribute__((__section__(LINKER_DT_NODE_REGION_NAME(	      \
			PWM_MEM_REGION(inst)))))),			      \
		())

#define PWM_GET_MEM_ATTR(inst)						      \
	COND_CODE_1(DT_NODE_HAS_PROP(DT_DRV_INST(inst), memory_regions),		      \
		(DT_PROP_OR(PWM_MEM_REGION(inst), zephyr_memory_attr, 0)), (0))

#define PWM_NRFX_DEFINE(inst)							     \
	NRF_DT_CHECK_NODE_HAS_PINCTRL_SLEEP(DT_DRV_INST(inst));			     \
	NRF_DT_CHECK_NODE_HAS_REQUIRED_MEMORY_REGIONS(DT_DRV_INST(inst));	     \
	static struct pwm_nrfx_data pwm_nrfx_##inst##_data = {			     \
		.pwm = NRFX_PWM_INSTANCE(DT_INST_REG_ADDR(inst)),		     \
	};									     \
	static uint16_t pwm_##inst##_seq_values[NRF_PWM_CHANNEL_COUNT]		     \
			PWM_MEMORY_SECTION(inst);				     \
	PINCTRL_DT_INST_DEFINE(inst);						     \
	static const struct pwm_nrfx_config pwm_nrfx_##inst##_config = {	     \
		.initial_config = {						     \
			.skip_gpio_cfg = true,					     \
			.skip_psel_cfg = true,					     \
			.base_clock = NRF_PWM_CLK_1MHz,				     \
			.count_mode = (DT_INST_PROP(inst, center_aligned)	     \
				       ? NRF_PWM_MODE_UP_AND_DOWN		     \
				       : NRF_PWM_MODE_UP),			     \
			.top_value = 1000,					     \
			.load_mode = NRF_PWM_LOAD_INDIVIDUAL,			     \
			.step_mode = NRF_PWM_STEP_TRIGGERED,			     \
		},								     \
		.seq.values.p_raw = pwm_##inst##_seq_values,			     \
		.seq.length = NRF_PWM_CHANNEL_COUNT,				     \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),			     \
		.clock_freq = COND_CODE_1(DT_INST_CLOCKS_HAS_IDX(inst, 0),	     \
			(DT_PROP(DT_INST_CLOCKS_CTLR(inst), clock_frequency)),	     \
			(16ul * 1000ul * 1000ul)),				     \
		IF_ENABLED(CONFIG_DCACHE,					     \
			(.mem_attr = PWM_GET_MEM_ATTR(inst),))			     \
	};									     \
	static int pwm_nrfx_init##inst(const struct device *dev)		     \
	{									     \
		IRQ_CONNECT(DT_INST_IRQN(inst), DT_INST_IRQ(inst, priority),	     \
			    nrfx_pwm_irq_handler, &pwm_nrfx_##inst##_data.pwm, 0);   \
		return pwm_nrfx_init(dev);					     \
	};									     \
	PM_DEVICE_DT_INST_DEFINE(inst, pwm_nrfx_pm_action);			     \
	DEVICE_DT_INST_DEINIT_DEFINE(inst,					     \
				     pwm_nrfx_init##inst, NULL,			     \
				     PM_DEVICE_DT_INST_GET(inst),		     \
				     &pwm_nrfx_##inst##_data,			     \
				     &pwm_nrfx_##inst##_config,			     \
				     POST_KERNEL, CONFIG_PWM_INIT_PRIORITY,	     \
				     &pwm_nrfx_drv_api_funcs)

DT_INST_FOREACH_STATUS_OKAY(PWM_NRFX_DEFINE)
