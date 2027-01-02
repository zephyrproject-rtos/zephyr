/*
 * Scheduled waveform output for the DesignWare Ethernet QoS timestamp unit
 *
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/drivers/ptp_clock.h>
#include <zephyr/logging/log.h>

#include "eth_dwmac_flexpps.h"
#include "eth_dwmac_ptp_regs.h"

LOG_MODULE_REGISTER(dwmac_flexpps, CONFIG_ETHERNET_LOG_LEVEL);

#define DWMAC_FLEXPPS_MIN_LEAD_TIME_NS           NSEC_PER_MSEC
#define DWMAC_FLEXPPS_BUSY_TIMEOUT_US            1000U
#define DWMAC_FLEXPPS_SINGLE_PULSE               1U
#define DWMAC_FLEXPPS_START_PULSE_TRAIN          2U
#define DWMAC_FLEXPPS_CANCEL_START               3U
#define DWMAC_FLEXPPS_STOP_PULSE_TRAIN_IMMEDIATE 5U
#define DWMAC_FLEXPPS_TARGET_MODE_OUTPUT_ONLY    3U
#define DWMAC_FLEXPPS_REARM_GUARD_NS             NSEC_PER_MSEC
#define DWMAC_FLEXPPS_REARM_PERIOD_NS            NSEC_PER_SEC
#define DWMAC_FLEXPPS_REARM_MAX_WIDTH_NS         (NSEC_PER_SEC / 2U)

struct dwmac_flexpps_pulse {
	struct net_ptp_time target;
	uint32_t interval;
	uint32_t width;
	bool rearm;
#ifdef CONFIG_ETH_DWMAC_FLEXPPS_REARM
	uint64_t now_ns;
	uint64_t monotonic_ns;
#endif
};

static int dwmac_flexpps_wait_ready(const struct dwmac_flexpps *data)
{
	for (uint32_t elapsed = 0; elapsed < DWMAC_FLEXPPS_BUSY_TIMEOUT_US; elapsed++) {
		uint32_t control = sys_read32(data->base + DWMAC_PTP_MACPPSCR);
		/* In fixed mode the command field is a frequency selector. */
		bool command_busy = (control & DWMAC_PTP_PPSCR_PPSEN0) != 0U &&
				    (control & DWMAC_PTP_PPSCR_PPSCTRL) != 0U;

		if (!(sys_read32(data->base + DWMAC_PTP_MACPPSTTNR) &
		      DWMAC_PTP_PPSTTNR_TRGTBUSY0) &&
		    !command_busy) {
			return 0;
		}
		k_busy_wait(1U);
	}

	return -EBUSY;
}

static void dwmac_flexpps_command(const struct dwmac_flexpps *data, uint32_t command)
{
	uint32_t control = sys_read32(data->base + DWMAC_PTP_MACPPSCR);

	control &= ~(DWMAC_PTP_PPSCR_PPSCTRL | DWMAC_PTP_PPSCR_TRGTMODSEL0);
	if (data->has_mcgren) {
		control &= ~DWMAC_PTP_PPSCR_MCGREN0;
	}
	control |= DWMAC_PTP_PPSCR_PPSEN0 | FIELD_PREP(DWMAC_PTP_PPSCR_PPSCTRL, command) |
		   FIELD_PREP(DWMAC_PTP_PPSCR_TRGTMODSEL0, DWMAC_FLEXPPS_TARGET_MODE_OUTPUT_ONLY);
	sys_write32(control, data->base + DWMAC_PTP_MACPPSCR);
}

static int dwmac_flexpps_disable(const struct dwmac_flexpps *data)
{
	int ret = dwmac_flexpps_wait_ready(data);

	if (ret < 0) {
		return ret;
	}

	/* Cancel an armed start before stopping a train which already began. */
	dwmac_flexpps_command(data, DWMAC_FLEXPPS_CANCEL_START);
	ret = dwmac_flexpps_wait_ready(data);
	if (ret < 0) {
		return ret;
	}
	dwmac_flexpps_command(data, DWMAC_FLEXPPS_STOP_PULSE_TRAIN_IMMEDIATE);

	return dwmac_flexpps_wait_ready(data);
}

#ifdef CONFIG_ETH_DWMAC_FLEXPPS_REARM
static uint64_t dwmac_flexpps_monotonic_ns(void)
{
	return k_ticks_to_ns_floor64(k_uptime_ticks());
}
#endif

/* Exclude PHC updates from the final checks through the command write, not the busy waits. */
static int dwmac_flexpps_program_locked(struct dwmac_flexpps *data,
					struct dwmac_flexpps_pulse *pulse)
{
	struct net_ptp_time now;
	net_time_t now_ns;

	dwmac_ptp_read_digital_locked(data->base, &now);
	now_ns = net_ptp_time_to_ns(&now);
#ifdef CONFIG_ETH_DWMAC_FLEXPPS_REARM
	pulse->now_ns = now_ns;
	pulse->monotonic_ns = dwmac_flexpps_monotonic_ns();
	if (pulse->rearm &&
	    !dwmac_flexpps_rearm_ready(&data->output_rearm_timing, now_ns, pulse->monotonic_ns)) {
		return -EAGAIN;
	}
#endif
	/* Both seconds fields are bounded by the 32-bit hardware registers. */
	if (net_ptp_time_to_ns(&pulse->target) - now_ns < DWMAC_FLEXPPS_MIN_LEAD_TIME_NS) {
		return -ETIME;
	}

	/* RM0481 requires target nanoseconds first and the control command last. */
	sys_write32(pulse->target.nanosecond, data->base + DWMAC_PTP_MACPPSTTNR);
	sys_write32(pulse->target.second, data->base + DWMAC_PTP_MACPPSTTSR);
	if (!pulse->rearm) {
		sys_write32(pulse->interval, data->base + DWMAC_PTP_MACPPSIR);
	}
	sys_write32(pulse->width, data->base + DWMAC_PTP_MACPPSWR);
	dwmac_flexpps_command(data, IS_ENABLED(CONFIG_ETH_DWMAC_FLEXPPS_REARM)
					    ? DWMAC_FLEXPPS_SINGLE_PULSE
					    : DWMAC_FLEXPPS_START_PULSE_TRAIN);
	return 0;
}

/* A zero return means the command was issued. Only then can completion be uncertain. */
static int dwmac_flexpps_program(struct dwmac_flexpps *data, struct dwmac_flexpps_pulse *pulse)
{
	int ret = dwmac_flexpps_wait_ready(data);

	if (ret < 0) {
		return ret;
	}

	if (data->phc_lock != NULL) {
		K_SPINLOCK(data->phc_lock) {
			ret = dwmac_flexpps_program_locked(data, pulse);
		}
	} else {
		unsigned int key = irq_lock();

		ret = dwmac_flexpps_program_locked(data, pulse);
		irq_unlock(key);
	}

	return ret;
}

#ifdef CONFIG_ETH_DWMAC_FLEXPPS_REARM
static int dwmac_flexpps_wait_quiescent(struct dwmac_flexpps *data)
{
	struct dwmac_flexpps_rearm_timing *timing = &data->output_rearm_timing;
	int ret;

	/* Cancel cannot terminate an already high single pulse. After synchronous work
	 * cancellation, restart the full worst-case falling-edge guard from disable.
	 * Use uptime alone so a PHC step cannot make stop return early.
	 */
	ret = dwmac_flexpps_rearm_guard_start(timing, dwmac_flexpps_monotonic_ns(),
					      data->output_min_rate_pct, k_ticks_to_ns_ceil64(1));
	if (ret < 0) {
		return ret;
	}
	while (dwmac_flexpps_monotonic_ns() < timing->safe_after_monotonic_ns) {
		k_sleep(K_MSEC(1));
	}

	return 0;
}

static int dwmac_flexpps_rearm_schedule(struct dwmac_flexpps *data,
					const struct dwmac_flexpps_pulse *pulse)
{
	uint64_t delay_ns;
	int ret;

	ret = dwmac_flexpps_rearm_delay(&data->output_rearm_timing, pulse->now_ns,
					pulse->monotonic_ns, data->output_max_rate_pct,
					DWMAC_FLEXPPS_REARM_PERIOD_NS, &delay_ns);
	if (ret < 0) {
		return ret;
	}

	return k_work_reschedule_for_queue(&data->output_rearm_queue, &data->output_rearm_work,
					   K_NSEC(delay_ns));
}

/* Called with output_lock held; releases it. Only a successful stop releases ownership. */
static void dwmac_flexpps_rearm_fault(struct dwmac_flexpps *data, int error)
{
	data->output_state = DWMAC_FLEXPPS_FAULTED;
	data->output_fault_error = error;
	k_mutex_unlock(&data->output_lock);

	(void)dwmac_flexpps_disable(data);
	LOG_ERR("Scheduled output faulted: PPS rearm failed (%d)", error);
}

static void dwmac_flexpps_rearm(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct dwmac_flexpps *data = CONTAINER_OF(dwork, struct dwmac_flexpps, output_rearm_work);
	struct dwmac_flexpps_rearm_timing *timing = &data->output_rearm_timing;
	struct dwmac_flexpps_rearm_timing next;
	struct dwmac_flexpps_pulse pulse = {.rearm = true};
	struct net_ptp_time now;
	int ret;

	k_mutex_lock(&data->output_lock, K_FOREVER);
	if (data->output_state != DWMAC_FLEXPPS_RUNNING) {
		goto unlock;
	}

	ret = ptp_clock_get(data->dev, &now);
	if (ret < 0) {
		goto fault;
	}

	/* Approach the target in PHC time. Anchor the monotonic guard only once the
	 * rising edge can have occurred, independent of the first edge's lead time.
	 */
	pulse.now_ns = net_ptp_time_to_ns(&now);
	pulse.monotonic_ns = dwmac_flexpps_monotonic_ns();
	ret = dwmac_flexpps_rearm_observe(timing, pulse.now_ns, pulse.monotonic_ns,
					  data->output_min_rate_pct, k_ticks_to_ns_ceil64(1));
	if (ret < 0) {
		goto fault;
	}
	if (!dwmac_flexpps_rearm_ready(timing, pulse.now_ns, pulse.monotonic_ns)) {
		goto reschedule;
	}

	/* Stay on the original phase, not the worker's wake-up time. */
	ret = dwmac_flexpps_rearm_timing_init(&next,
					      timing->target_ns + DWMAC_FLEXPPS_REARM_PERIOD_NS,
					      timing->safe_after_ns - timing->target_ns);
	if (ret < 0) {
		goto fault;
	}
	pulse.target = ns_to_net_ptp_time(next.target_ns);
	pulse.width = data->output_width;
	ret = dwmac_flexpps_program(data, &pulse);
	if (ret == -EAGAIN) {
		goto reschedule;
	}
	if (ret < 0) {
		goto fault;
	}
	*timing = next;
	ret = dwmac_flexpps_wait_ready(data);
	if (ret < 0) {
		goto fault;
	}

reschedule:
	ret = dwmac_flexpps_rearm_schedule(data, &pulse);
	if (ret < 0) {
		goto fault;
	}
unlock:
	k_mutex_unlock(&data->output_lock);
	return;

fault:
	dwmac_flexpps_rearm_fault(data, ret);
}
#endif /* CONFIG_ETH_DWMAC_FLEXPPS_REARM */

bool dwmac_flexpps_prepare(const struct device *dev, const struct dwmac_flexpps_config *cfg)
{
	struct dwmac_flexpps *data = dev->data;
	uint32_t resolution_ns = cfg->resolution_ns;
	uint32_t tick_hz;

	if (FIELD_GET(MAC_HW_FEATURE2_PPSOUTNUM, cfg->feature2) == 0U || resolution_ns == 0U ||
	    resolution_ns > UINT8_MAX || NSEC_PER_SEC % resolution_ns != 0U) {
		return false;
	}
	tick_hz = NSEC_PER_SEC / resolution_ns;
	if (tick_hz > cfg->reference_hz) {
		/* A saturated nominal addend cannot guarantee the advertised PHC rate. */
		return false;
	}

#ifdef CONFIG_ETH_DWMAC_FLEXPPS_REARM
	uint32_t hw_max_pct = DIV_ROUND_UP((uint64_t)cfg->reference_hz * 100U, tick_hz);
	const struct dwmac_flexpps_rearm_limits limits = {
		.period_ns = DWMAC_FLEXPPS_REARM_PERIOD_NS,
		.min_lead_time_ns = DWMAC_FLEXPPS_MIN_LEAD_TIME_NS,
		.falling_edge_guard_ns = DWMAC_FLEXPPS_REARM_GUARD_NS,
		/* Two rounded relative timeouts, the guard tick and command completion. */
		.scheduling_margin_ns = 5U * k_ticks_to_ns_ceil64(1) +
					DWMAC_FLEXPPS_BUSY_TIMEOUT_US * NSEC_PER_USEC,
		.hardware_max_width_ns = DWMAC_FLEXPPS_REARM_MAX_WIDTH_NS,
		.resolution_ns = resolution_ns,
		.min_rate_pct = cfg->min_rate_pct,
		.max_rate_pct = MIN(MIN(cfg->max_rate_pct, 200U), hw_max_pct),
	};
	uint64_t max_width_ns;

	if (dwmac_flexpps_max_pulse_width(&limits, &max_width_ns) < 0) {
		return false;
	}
	data->output_min_rate_pct = limits.min_rate_pct;
	data->output_max_rate_pct = limits.max_rate_pct;
#endif
	data->base = cfg->base;
	data->phc_lock = cfg->phc_lock;
	data->has_mcgren = cfg->has_mcgren;
	data->output_caps = (struct precision_clock_output_channel_caps){
		.flags = PRECISION_CLOCK_OUTPUT_CAP_WAVEFORM |
			 PRECISION_CLOCK_OUTPUT_CAP_PROGRAMMABLE_WIDTH,
		.resolution_ns = resolution_ns,
		.min_lead_time_ns = DWMAC_FLEXPPS_MIN_LEAD_TIME_NS,
		.min_pulse_width_ns = resolution_ns,
#ifdef CONFIG_ETH_DWMAC_FLEXPPS_REARM
		.min_period_ns = DWMAC_FLEXPPS_REARM_PERIOD_NS,
		.max_period_ns = DWMAC_FLEXPPS_REARM_PERIOD_NS,
		.max_pulse_width_ns = max_width_ns,
#else
		.min_period_ns = 2U * resolution_ns,
		.max_period_ns = (precision_time_t)UINT32_MAX * resolution_ns,
		.max_pulse_width_ns = (precision_time_t)(UINT32_MAX - 1U) * resolution_ns,
#endif
	};
	return true;
}

void dwmac_flexpps_init(const struct device *dev)
{
	struct dwmac_flexpps *data = dev->data;

	if (dwmac_flexpps_disable(data) < 0) {
		LOG_WRN("Disabling scheduled output: PPS channel did not become idle");
		return;
	}

	k_mutex_init(&data->output_lifecycle_lock);
	k_mutex_init(&data->output_lock);
#ifdef CONFIG_ETH_DWMAC_FLEXPPS_REARM
	static const struct k_work_queue_config queue_config = {
		.name = "dwmac_flexpps",
		.no_yield = true,
	};

	data->dev = dev;
	k_work_init_delayable(&data->output_rearm_work, dwmac_flexpps_rearm);
	k_work_queue_init(&data->output_rearm_queue);
	k_work_queue_start(&data->output_rearm_queue, data->output_rearm_stack,
			   K_KERNEL_STACK_SIZEOF(data->output_rearm_stack),
			   CONFIG_ETH_DWMAC_FLEXPPS_REARM_PRIORITY, &queue_config);
#endif
	/* Publish channel zero only after the hardware and all limits are usable. */
	data->output_channel_count = 1U;
}

static int dwmac_flexpps_get_caps(const struct device *dev,
				  struct precision_clock_output_caps *caps)
{
	const struct dwmac_flexpps *data = dev->data;

	if (caps == NULL) {
		return -EINVAL;
	}
	if (data->output_channel_count == 0U) {
		return -ENOTSUP;
	}

	*caps = (struct precision_clock_output_caps){
		.channel_count = data->output_channel_count,
		.channels = &data->output_caps,
	};
	return 0;
}

static int dwmac_flexpps_encode(const struct precision_clock_output_channel_caps *caps,
				const struct precision_clock_output_waveform_config *config,
				struct dwmac_flexpps_pulse *pulse)
{
	uint32_t resolution_ns = caps->resolution_ns;
	precision_time_t width;

	if (config->period_ns <= 0) {
		return -EINVAL;
	}
	if (config->first_rising_time < 0 || config->period_ns < caps->min_period_ns ||
	    config->period_ns > caps->max_period_ns || config->period_ns % resolution_ns != 0) {
		return -ERANGE;
	}
	pulse->target = ns_to_net_ptp_time(config->first_rising_time);
	if (pulse->target.second > UINT32_MAX || pulse->target.nanosecond % resolution_ns != 0U) {
		return -ERANGE;
	}

	switch (config->width_policy) {
	case PRECISION_CLOCK_OUTPUT_WIDTH_EXACT:
		width = config->pulse_width_ns;
		if (width <= 0 || width >= config->period_ns) {
			return -EINVAL;
		}
		if (width % resolution_ns != 0 || width > caps->max_pulse_width_ns) {
			return -ERANGE;
		}
		break;
	case PRECISION_CLOCK_OUTPUT_WIDTH_PROVIDER_DEFAULT:
		/* Round 50% down to a whole tick and respect the falling-edge guard. */
		width = config->period_ns / 2;
		width -= width % resolution_ns;
		width = CLAMP(width, caps->min_pulse_width_ns, caps->max_pulse_width_ns);
		break;
	default:
		return -EINVAL;
	}

	/* The advertised limits ensure both tick counts fit the registers. */
	pulse->interval = config->period_ns / resolution_ns - 1U;
	pulse->width = width / resolution_ns - 1U;
	return 0;
}

static int dwmac_flexpps_start(const struct device *dev, uint32_t channel,
			       const struct precision_clock_output_config *config)
{
	struct dwmac_flexpps *data = dev->data;
	struct dwmac_flexpps_pulse pulse = {0};
#ifdef CONFIG_ETH_DWMAC_FLEXPPS_REARM
	struct dwmac_flexpps_rearm_timing timing;
#endif
	int ret;

	if (config == NULL || config->kind != PRECISION_CLOCK_OUTPUT_KIND_WAVEFORM) {
		return -EINVAL;
	}
	if (channel >= data->output_channel_count) {
		return -ENOTSUP;
	}
	ret = dwmac_flexpps_encode(&data->output_caps, &config->waveform, &pulse);
	if (ret < 0) {
		return ret;
	}
#ifdef CONFIG_ETH_DWMAC_FLEXPPS_REARM
	ret = dwmac_flexpps_rearm_timing_init(&timing, config->waveform.first_rising_time,
					      (pulse.width + 1U) * data->output_caps.resolution_ns +
						      DWMAC_FLEXPPS_REARM_GUARD_NS);
	if (ret < 0) {
		return ret;
	}
#endif
	k_mutex_lock(&data->output_lifecycle_lock, K_FOREVER);
	k_mutex_lock(&data->output_lock, K_FOREVER);
	if (data->output_state != DWMAC_FLEXPPS_IDLE) {
		k_mutex_unlock(&data->output_lock);
		ret = -EBUSY;
		goto unlock_lifecycle;
	}
	k_mutex_unlock(&data->output_lock);

	ret = dwmac_flexpps_program(data, &pulse);
	if (ret < 0) {
		goto unlock_lifecycle;
	}
	ret = dwmac_flexpps_wait_ready(data);

	k_mutex_lock(&data->output_lock, K_FOREVER);
	data->output_config = config->waveform;
#ifdef CONFIG_ETH_DWMAC_FLEXPPS_REARM
	data->output_width = pulse.width;
	data->output_rearm_timing = timing;
#endif
	if (ret < 0) {
		/* The issued command may still arm the output after the timeout. */
		data->output_state = DWMAC_FLEXPPS_FAULTED;
		data->output_fault_error = ret;
		ret = -EINPROGRESS;
	} else {
		data->output_state = DWMAC_FLEXPPS_RUNNING;
#ifdef CONFIG_ETH_DWMAC_FLEXPPS_REARM
		int rearm_ret = dwmac_flexpps_rearm_schedule(data, &pulse);

		if (rearm_ret < 0) {
			dwmac_flexpps_rearm_fault(data, rearm_ret);
			ret = -EINPROGRESS;
			goto unlock_lifecycle;
		}
#endif
	}
	k_mutex_unlock(&data->output_lock);

unlock_lifecycle:
	k_mutex_unlock(&data->output_lifecycle_lock);
	return ret;
}

static int dwmac_flexpps_stop(const struct device *dev, uint32_t channel)
{
	struct dwmac_flexpps *data = dev->data;
	int ret;

	if (channel >= data->output_channel_count) {
		return -ENOTSUP;
	}
	k_mutex_lock(&data->output_lifecycle_lock, K_FOREVER);
	k_mutex_lock(&data->output_lock, K_FOREVER);
	if (data->output_state == DWMAC_FLEXPPS_IDLE) {
		k_mutex_unlock(&data->output_lock);
		k_mutex_unlock(&data->output_lifecycle_lock);
		return 0;
	}
	data->output_state = DWMAC_FLEXPPS_STOPPING;
	k_mutex_unlock(&data->output_lock);

#ifdef CONFIG_ETH_DWMAC_FLEXPPS_REARM
	/* The worker takes output_lock. Never hold it over cancellation or quiescence. */
	(void)k_work_cancel_delayable_sync(&data->output_rearm_work, &data->output_rearm_sync);
#endif
	ret = dwmac_flexpps_disable(data);
#ifdef CONFIG_ETH_DWMAC_FLEXPPS_REARM
	if (ret == 0) {
		ret = dwmac_flexpps_wait_quiescent(data);
	}
#endif
	k_mutex_lock(&data->output_lock, K_FOREVER);
	if (ret == 0) {
		data->output_state = DWMAC_FLEXPPS_IDLE;
		data->output_fault_error = 0;
	} else {
		data->output_state = DWMAC_FLEXPPS_FAULTED;
		if (data->output_fault_error == 0) {
			data->output_fault_error = ret;
		}
	}
	k_mutex_unlock(&data->output_lock);
	k_mutex_unlock(&data->output_lifecycle_lock);
	return ret;
}

static int dwmac_flexpps_get_status(const struct device *dev, uint32_t channel,
				    struct precision_clock_output_status *status)
{
	struct dwmac_flexpps *data = dev->data;
	int ret;

	if (status == NULL) {
		return -EINVAL;
	}
	if (channel >= data->output_channel_count) {
		return -ENOTSUP;
	}

	k_mutex_lock(&data->output_lock, K_FOREVER);
	*status = (struct precision_clock_output_status){
		.configured = data->output_state != DWMAC_FLEXPPS_IDLE,
		.hardware_active_valid = false,
	};
	if (status->configured) {
		status->config.kind = PRECISION_CLOCK_OUTPUT_KIND_WAVEFORM;
		status->config.waveform = data->output_config;
	}
	ret = data->output_fault_error;
	k_mutex_unlock(&data->output_lock);
	return ret;
}

const struct precision_clock_output_provider dwmac_flexpps_provider = {
	.get_caps = dwmac_flexpps_get_caps,
	.start = dwmac_flexpps_start,
	.stop = dwmac_flexpps_stop,
	.get_status = dwmac_flexpps_get_status,
};
