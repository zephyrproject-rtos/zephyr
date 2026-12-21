/*
 * Copyright 2023-2024 NXP
 *
 * Based on a commit to drivers/ethernet/eth_mcux.c which was:
 * Copyright (c) 2018 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nxp_enet_ptp_clock

#include <zephyr/drivers/ptp_clock.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/ethernet/eth_nxp_enet.h>
#include <zephyr/logging/log.h>

#include <fsl_enet.h>

#ifdef CONFIG_PTP_CLOCK_NXP_ENET_OUTPUT
#include <zephyr/precision_timing/precision_clock_output.h>
#endif

#include "ptp_clock_nxp_enet_rate_math.h"

LOG_MODULE_REGISTER(ptp_clock_nxp_enet);

/* Timer channel n drives the ENET_1588_EVENTn_OUT signal */
#define PTP_CLOCK_NXP_ENET_CHANNELS (kENET_PtpTimerChannel4 + 1)

/* The channel the driver keeps for ERRATA_2579 */
#define PTP_CLOCK_NXP_ENET_ERRATA_CHANNEL kENET_PtpTimerChannel3

struct ptp_clock_nxp_enet_config {
	const struct pinctrl_dev_config *pincfg;
	const struct device *module_dev;
	const struct device *port;
	const struct device *clock_dev;
	struct device *clock_subsys;
	void (*irq_config_func)(void);
};

#ifdef CONFIG_PTP_CLOCK_NXP_ENET_OUTPUT
/* Where a scheduled-output channel is; the ISR moves it on at a compare */
enum ptp_clock_nxp_enet_output_phase {
	PTP_CLOCK_NXP_ENET_OUTPUT_IDLE,
	/* Set on compare at zero, waiting for the first rising edge */
	PTP_CLOCK_NXP_ENET_OUTPUT_ARMED,
	/* In 1010b */
	PTP_CLOCK_NXP_ENET_OUTPUT_RUNNING,
	/* In 1010b, to be driven low at the compare that ends the pulse */
	PTP_CLOCK_NXP_ENET_OUTPUT_STOPPING,
	/* The channel did not take a mode: the output must be forced low */
	PTP_CLOCK_NXP_ENET_OUTPUT_FAULT,
};

struct ptp_clock_nxp_enet_output {
	/* Serializes the scheduled-output operations on the channel */
	struct k_mutex lock;
	/* Given by the ISR when it has moved the channel on */
	struct k_sem event;
	struct precision_clock_output_waveform_config config;
	uint32_t width;
	/* Shared with the ISR: changed with interrupts locked */
	enum ptp_clock_nxp_enet_output_phase phase;
	int result;
	bool configured;
};
#endif

struct ptp_clock_nxp_enet_data {
	ENET_Type *base;
	enet_handle_t *enet_handle;
	struct k_mutex ptp_mutex;
	/* The timer is only started when its clock rate is usable */
	bool ptp_running;
#ifdef CONFIG_PTP_CLOCK_NXP_ENET_OUTPUT
	struct ptp_clock_nxp_enet_output output[PTP_CLOCK_NXP_ENET_CHANNELS];
	/* Filled in when the timer starts, as the limits follow its tick */
	struct precision_clock_output_channel_caps output_caps[PTP_CLOCK_NXP_ENET_CHANNELS];
#endif
};

/* ATINC.INC holds the tick in whole nanoseconds, in 7 bits */
static bool ptp_clock_nxp_enet_rate_usable(uint32_t rate)
{
	uint32_t inc;

	if (rate == 0U) {
		return false;
	}

	inc = NSEC_PER_SEC / rate;

	return (inc >= 1U) && (inc <= (ENET_ATINC_INC_MASK >> ENET_ATINC_INC_SHIFT));
}

static int ptp_clock_nxp_enet_set(const struct device *dev,
				struct net_ptp_time *tm)
{
	struct ptp_clock_nxp_enet_data *data = dev->data;
	enet_ptp_time_t enet_time;

	if (!data->ptp_running) {
		return -ENODEV;
	}

	enet_time.second = tm->second;
	enet_time.nanosecond = tm->nanosecond;

	ENET_Ptp1588SetTimer(data->base, data->enet_handle, &enet_time);

	return 0;
}

static int ptp_clock_nxp_enet_get(const struct device *dev,
				struct net_ptp_time *tm)
{
	struct ptp_clock_nxp_enet_data *data = dev->data;
	enet_ptp_time_t enet_time;

	if (!data->ptp_running) {
		tm->second = 0;
		tm->nanosecond = 0;
		return -ENODEV;
	}

	ENET_Ptp1588GetTimer(data->base, data->enet_handle, &enet_time);

	tm->second = enet_time.second;
	tm->nanosecond = enet_time.nanosecond;

	return 0;
}

static int ptp_clock_nxp_enet_adjust(const struct device *dev,
					int increment)
{
	struct ptp_clock_nxp_enet_data *data = dev->data;
	int ret = 0;
	int key;

	if (!data->ptp_running) {
		return -ENODEV;
	}

	if ((increment <= (int32_t)(-NSEC_PER_SEC)) ||
			(increment >= (int32_t)NSEC_PER_SEC)) {
		ret = -EINVAL;
	} else {
		key = irq_lock();
		if (data->base->ATPER != NSEC_PER_SEC) {
			ret = -EBUSY;
		} else {
			/* Seconds counter is handled by software. Change the
			 * period of one software second to adjust the clock.
			 */
			data->base->ATPER = NSEC_PER_SEC - increment;
			ret = 0;
		}
		irq_unlock(key);
	}

	return ret;

}

/*
 * Largest error of the average tick that the correction search accepts, relative to the tick.
 * Over a 125 ms PTP sync interval 100 ppb is at most 12.5 ns of phase, which the servo takes
 * out at the next sync. In exchange the INC_CORR - INC step stays small: on a whole-ns tick it
 * is 1 or 2 ns in most cases, instead of tens of ns for the best possible rate.
 */
#define PTP_CLOCK_NXP_ENET_RATE_TOLERANCE 1.0e-7

/*
 * ENET_Ptp1588StartTimer() sets ATINC.INC to the tick truncated to whole nanoseconds. Find the
 * ATINC.INC_CORR and ATCOR values that make the average tick the one of the clock rate times
 * the ratio, which also absorbs the fractional part of the tick.
 */
static int ptp_clock_nxp_enet_correction(uint32_t clock_rate, double ratio, int *inc_corr,
					 uint32_t *cor)
{
	int hw_inc = NSEC_PER_SEC / clock_rate;
	double tick_ns = (double)NSEC_PER_SEC / (double)clock_rate;
	/*
	 * The fractional part of the tick plus the change asked for. Computing it as the
	 * average tick minus INC would subtract two close values and lose the very small
	 * changes that a servo asks for once it is locked.
	 */
	double frac_ns =
		(double)(NSEC_PER_SEC % clock_rate) / (double)clock_rate + tick_ns * (ratio - 1.0);

	return ptp_clock_nxp_enet_find_correction(
		hw_inc, frac_ns, tick_ns * PTP_CLOCK_NXP_ENET_RATE_TOLERANCE,
		ENET_ATINC_INC_CORR_MASK >> ENET_ATINC_INC_CORR_SHIFT,
		ENET_ATCOR_COR_MASK >> ENET_ATCOR_COR_SHIFT, inc_corr, cor);
}

static int ptp_clock_nxp_enet_adjust_rate(const struct device *dev,
					int64_t scaled_ppm)
{
	const struct ptp_clock_nxp_enet_config *config = dev->config;
	struct ptp_clock_nxp_enet_data *data = dev->data;
	uint32_t enet_ref_pll_rate;
	uint32_t cor;
	uint32_t inc;
	unsigned int key;
	double ratio;
	int inc_corr;
	int ret;

	if (!data->ptp_running) {
		return -ENODEV;
	}

	/* Do not let a servo that went out of control reach the timer. */
	if ((scaled_ppm > CONFIG_PTP_CLOCK_NXP_ENET_MAX_RATIO_PPM * PTP_CLOCK_SCALED_PPM_ONE) ||
	    (scaled_ppm < -CONFIG_PTP_CLOCK_NXP_ENET_MAX_RATIO_PPM * PTP_CLOCK_SCALED_PPM_ONE)) {
		return -EINVAL;
	}

	/*
	 * The rate is read on every call rather than kept from the timer start, so that a timer
	 * clock that is tuned while it runs (for example an audio PLL that follows a media
	 * clock) is taken into account: the correction is computed for the tick the timer gets
	 * now. INC does not change while the timer runs, so a rate that cannot be read, is not
	 * usable or no longer gives the INC programmed at start is refused.
	 */
	ret = clock_control_get_rate(config->clock_dev, config->clock_subsys, &enet_ref_pll_rate);
	if (ret != 0) {
		LOG_ERR_RATELIMIT("Cannot read the 1588 timer clock rate (%d)", ret);
		return -EIO;
	}

	inc = (data->base->ATINC & ENET_ATINC_INC_MASK) >> ENET_ATINC_INC_SHIFT;
	if (!ptp_clock_nxp_enet_rate_usable(enet_ref_pll_rate) ||
	    (NSEC_PER_SEC / enet_ref_pll_rate != inc)) {
		LOG_ERR_RATELIMIT("1588 timer clock %u Hz unusable with INC %u, rate not adjusted",
				  enet_ref_pll_rate, inc);
		return -EIO;
	}

	ratio = 1.0 + (double)scaled_ppm / (1000000.0 * PTP_CLOCK_SCALED_PPM_ONE);

	/* There is no early return for a ratio of 1.0, the fractional tick still needs a value */
	if (ptp_clock_nxp_enet_correction(enet_ref_pll_rate, ratio, &inc_corr, &cor) != 0) {
		return -EINVAL;
	}

	k_mutex_lock(&data->ptp_mutex, K_FOREVER);

	/*
	 * INC_CORR and COR are written one after the other. Keep an interrupt from running the
	 * timer on the new INC_CORR with the old period for longer than the two writes take.
	 */
	key = irq_lock();
	ENET_Ptp1588AdjustTimer(data->base, inc_corr, cor);
	irq_unlock(key);

	k_mutex_unlock(&data->ptp_mutex);

	return 0;
}

#ifdef CONFIG_PTP_CLOCK_NXP_ENET_OUTPUT
/*
 * Scheduled output. A timer channel in TMODE 1010b sets its event output when the timer wraps
 * at ATPER and clears it when the timer reaches the compare value. The action on the wrap needs
 * ATCR[PINPER], ATCR[PEREN] and ATCR[EN], which ENET_Ptp1588StartTimer() sets. With ATPER at
 * one second the channel puts out a one-second waveform whose rising edge is the second
 * boundary and whose width is the compare value. The edges follow steps and rate changes of the
 * clock without the channel being rearmed.
 *
 * Measured on an i.MX RT1176: enabling a channel drives its output to the opposite of the
 * compare action (high for 1010b, low for set on compare), and disabling it holds the level.
 * So start() makes the first edge with set on compare at zero, which starts low, and the ISR
 * moves the channel to 1010b at that edge, when the high level it starts at is already on the
 * pin. To stop, the ISR drives the output low at the compare that ends a pulse, by enabling set
 * on compare. TF is set only at a compare, not at the wrap of 1010b.
 */

/* Time kept free for programming a channel before the wrap that gives its first edge */
#define PTP_CLOCK_NXP_ENET_OUTPUT_LEAD_NS (1 * NSEC_PER_MSEC)

/* Shortest low time of a period */
#define PTP_CLOCK_NXP_ENET_OUTPUT_LOW_MIN_NS (10 * NSEC_PER_MSEC)

/* Shortest first pulse, in which the ISR moves the channel to 1010b */
#define PTP_CLOCK_NXP_ENET_OUTPUT_HIGH_MIN_NS (10 * NSEC_PER_MSEC)

#define PTP_CLOCK_NXP_ENET_OUTPUT_DEFAULT_WIDTH_NS (NSEC_PER_SEC / 2)

/* A capture or a change of TMODE takes a few 1588 clock cycles to show; bound the wait for it */
#define PTP_CLOCK_NXP_ENET_SYNC_POLLS 1000

/*
 * Longest wait for a channel's next compare, in uptime: one period, which adjust() can stretch
 * to just under two seconds and the slowest rate lengthens further, and a margin for the
 * wakeup. A clock step during the wait can delay the compare by up to another period; the
 * wait then ends without it, and the output is forced low.
 */
#define PTP_CLOCK_NXP_ENET_OUTPUT_EVENT_WAIT_MS                                                    \
	((2LL * MSEC_PER_SEC * 1000000LL) /                                                        \
		 (1000000LL - CONFIG_PTP_CLOCK_NXP_ENET_MAX_RATIO_PPM) +                           \
	 100)

#define PTP_CLOCK_NXP_ENET_OUTPUT_TMODE ENET_TCSR_TMODE(kENET_PtpChannelClearCompareSetOverflow)

/*
 * Read the timer as ENET_Ptp1588GetTimer() does, with a bound on the wait for the capture, so
 * that a timer clock that stopped cannot hold the CPU with interrupts locked.
 */
static bool ptp_clock_nxp_enet_output_now(struct ptp_clock_nxp_enet_data *data,
					  precision_time_t *now)
{
#if defined(FSL_FEATURE_ENET_TIMESTAMP_CAPTURE_BIT_INVALID) &&                                     \
	FSL_FEATURE_ENET_TIMESTAMP_CAPTURE_BIT_INVALID
	/* The SDK waits a fixed delay for the capture here */
	enet_ptp_time_t enet_time;

	ENET_Ptp1588GetTimer(data->base, data->enet_handle, &enet_time);
	*now = (precision_time_t)enet_time.second * NSEC_PER_SEC + enet_time.nanosecond;

	return true;
#else
	ENET_Type *base = data->base;
	unsigned int key = irq_lock();
	uint64_t second = data->enet_handle->msTimerSecond;
	uint32_t ns;

	base->ATCR |= ENET_ATCR_CAPTURE_MASK;
	for (int i = 0; (base->ATCR & ENET_ATCR_CAPTURE_MASK) != 0U; i++) {
		if (i == PTP_CLOCK_NXP_ENET_SYNC_POLLS) {
			irq_unlock(key);
			return false;
		}
	}

	ns = base->ATVR;

	/* A wrap that the ISR has not counted yet */
	if (((base->EIR & (uint32_t)kENET_TsTimerInterrupt) != 0U) && (ns < NSEC_PER_SEC / 2U)) {
		second++;
	}

	irq_unlock(key);

	*now = (precision_time_t)second * NSEC_PER_SEC + ns;

	return true;
#endif
}

static void ptp_clock_nxp_enet_output_init_caps(struct ptp_clock_nxp_enet_data *data)
{
	for (int ch = 0; ch < PTP_CLOCK_NXP_ENET_CHANNELS; ch++) {
		struct precision_clock_output_channel_caps *caps = &data->output_caps[ch];

		caps->flags = (ch == PTP_CLOCK_NXP_ENET_ERRATA_CHANNEL)
				      ? 0U
				      : (PRECISION_CLOCK_OUTPUT_CAP_WAVEFORM |
					 PRECISION_CLOCK_OUTPUT_CAP_PROGRAMMABLE_WIDTH |
					 PRECISION_CLOCK_OUTPUT_CAP_HARDWARE_ACTIVE);
		/*
		 * A compare fires on the first tick at or after its value (measured on an
		 * i.MX RT1176, with and without rate correction), so any nanosecond value works.
		 */
		caps->resolution_ns = 1;
		caps->min_lead_time_ns = PTP_CLOCK_NXP_ENET_OUTPUT_LEAD_NS;
		caps->min_period_ns = NSEC_PER_SEC;
		caps->max_period_ns = NSEC_PER_SEC;
		caps->min_pulse_width_ns = PTP_CLOCK_NXP_ENET_OUTPUT_HIGH_MIN_NS;
		caps->max_pulse_width_ns = NSEC_PER_SEC - PTP_CLOCK_NXP_ENET_OUTPUT_LOW_MIN_NS;
	}
}

/* Disable a channel, waiting for the 1588 clock domain to show it as the RM asks, and clear TF */
static bool ptp_clock_nxp_enet_output_disable(ENET_Type *base, uint32_t channel)
{
	base->CHANNEL[channel].TCSR = 0U;

	for (int i = 0; (base->CHANNEL[channel].TCSR & ENET_TCSR_TMODE_MASK) != 0U; i++) {
		if (i == PTP_CLOCK_NXP_ENET_SYNC_POLLS) {
			return false;
		}
	}

	ENET_Ptp1588ClearChannelStatus(base, (enet_ptp_timer_channel_t)channel);

	return true;
}

/* Enable a disabled channel with a TCSR value and wait for the 1588 clock domain to show it */
static bool ptp_clock_nxp_enet_output_enable(ENET_Type *base, uint32_t channel, uint32_t tcsr)
{
	base->CHANNEL[channel].TCSR = tcsr;

	for (int i = 0;
	     (base->CHANNEL[channel].TCSR & ENET_TCSR_TMODE_MASK) != (tcsr & ENET_TCSR_TMODE_MASK);
	     i++) {
		if (i == PTP_CLOCK_NXP_ENET_SYNC_POLLS) {
			return false;
		}
	}

	return true;
}

/*
 * Drive a channel's output low and leave the channel disabled, whatever the output was. Enabling
 * set on compare drives the output low, and the disabled channel then holds it. The compare
 * value must be far from the timer, so that it cannot fire in between. Call with interrupts
 * locked.
 */
static bool ptp_clock_nxp_enet_output_force_low_at(ENET_Type *base, uint32_t channel,
						   uint32_t compare)
{
	if (!ptp_clock_nxp_enet_output_disable(base, channel)) {
		return false;
	}

	ENET_Ptp1588SetChannelCmpValue(base, channel, compare);

	return ptp_clock_nxp_enet_output_enable(base, channel,
						ENET_TCSR_TMODE(kENET_PtpChannelSetCompare)) &&
	       ptp_clock_nxp_enet_output_disable(base, channel);
}

/* As above, half a second from the timer. Call with interrupts locked. */
static bool ptp_clock_nxp_enet_output_force_low(struct ptp_clock_nxp_enet_data *data,
						uint32_t channel)
{
	precision_time_t now;

	if (!ptp_clock_nxp_enet_output_now(data, &now)) {
		return false;
	}

	return ptp_clock_nxp_enet_output_force_low_at(
		data->base, channel, (uint32_t)((now + NSEC_PER_SEC / 2) % NSEC_PER_SEC));
}

/* A compare on an output channel. Called from the ISR. */
static void ptp_clock_nxp_enet_output_isr(struct ptp_clock_nxp_enet_data *data, uint32_t channel)
{
	struct ptp_clock_nxp_enet_output *out = &data->output[channel];
	ENET_Type *base = data->base;
	precision_time_t now;
	bool late;
	bool ok;

	/* Clear TF through its copy in TGSR, as a write to TCSR could disturb the channel */
	base->TGSR = BIT(channel);

	switch (out->phase) {
	case PTP_CLOCK_NXP_ENET_OUTPUT_ARMED:
		/*
		 * The first rising edge: move to 1010b while the output is high. An edge on
		 * another second, after a clock step, or too late for the move still runs the
		 * waveform, from a first pulse that is misplaced or too long.
		 */
		late = !ptp_clock_nxp_enet_output_now(data, &now) ||
		       (now < out->config.first_rising_time) ||
		       (now - out->config.first_rising_time >
			out->width - PTP_CLOCK_NXP_ENET_OUTPUT_LEAD_NS);

		ok = ptp_clock_nxp_enet_output_disable(base, channel);
		if (ok) {
			ENET_Ptp1588SetChannelCmpValue(base, channel, out->width);
			ok = ptp_clock_nxp_enet_output_enable(base, channel,
							      PTP_CLOCK_NXP_ENET_OUTPUT_TMODE |
								      ENET_TCSR_TIE_MASK);
		}

		out->phase =
			ok ? PTP_CLOCK_NXP_ENET_OUTPUT_RUNNING : PTP_CLOCK_NXP_ENET_OUTPUT_FAULT;
		out->result = (ok && !late) ? 0 : -EINPROGRESS;
		k_sem_give(&out->event);
		break;
	case PTP_CLOCK_NXP_ENET_OUTPUT_STOPPING:
		/* The compare just ended a pulse, so half a second on is far from the timer */
		ok = ptp_clock_nxp_enet_output_force_low_at(
			base, channel, (out->width + NSEC_PER_SEC / 2U) % NSEC_PER_SEC);

		out->phase = ok ? PTP_CLOCK_NXP_ENET_OUTPUT_IDLE : PTP_CLOCK_NXP_ENET_OUTPUT_FAULT;
		k_sem_give(&out->event);
		break;
	default:
		break;
	}
}

static int ptp_clock_nxp_enet_output_get_caps(const struct device *dev,
					      struct precision_clock_output_caps *caps)
{
	struct ptp_clock_nxp_enet_data *data = dev->data;

	if (caps == NULL) {
		return -EINVAL;
	}

	if (!data->ptp_running) {
		return -ENODEV;
	}

	caps->channel_count = PTP_CLOCK_NXP_ENET_CHANNELS;
	caps->channels = data->output_caps;

	return 0;
}

/*
 * Wait until the first rising edge is within a second, so that the next wrap is that edge. The
 * clock is read again after each sleep: one that advanced less than uptime allows at the slowest
 * rate was stepped back, and the start time computed from it no longer holds. Returns with
 * interrupts locked on success.
 */
static int ptp_clock_nxp_enet_output_wait_arm(struct ptp_clock_nxp_enet_data *data,
					      precision_time_t first_rising_time, unsigned int *key)
{
	precision_time_t prev_now = 0;
	int64_t prev_up = 0;
	precision_time_t now;
	int64_t up;

	for (bool first = true;; first = false) {
		*key = irq_lock();

		if (!ptp_clock_nxp_enet_output_now(data, &now)) {
			irq_unlock(*key);
			return -EIO;
		}

		up = k_ticks_to_ns_floor64(k_uptime_ticks());

		if (!first) {
			int64_t elapsed = up - prev_up;
			int64_t min_advance =
				elapsed -
				elapsed / 1000000LL * CONFIG_PTP_CLOCK_NXP_ENET_MAX_RATIO_PPM -
				(int64_t)k_ticks_to_ns_ceil64(2) - NSEC_PER_MSEC;

			if (now - prev_now < min_advance) {
				irq_unlock(*key);
				return -ETIME;
			}
		}

		if (first_rising_time - now < PTP_CLOCK_NXP_ENET_OUTPUT_LEAD_NS) {
			irq_unlock(*key);
			return -ETIME;
		}

		if (first_rising_time - now <= NSEC_PER_SEC) {
			return 0;
		}

		irq_unlock(*key);

		prev_now = now;
		prev_up = up;
		k_sleep(K_NSEC(first_rising_time - now - NSEC_PER_SEC +
			       PTP_CLOCK_NXP_ENET_OUTPUT_LEAD_NS));
	}
}

static int ptp_clock_nxp_enet_output_start(const struct device *dev, uint32_t channel,
					   const struct precision_clock_output_config *config)
{
	struct ptp_clock_nxp_enet_data *data = dev->data;
	const struct precision_clock_output_waveform_config *waveform;
	struct ptp_clock_nxp_enet_output *out;
	precision_time_t width;
	unsigned int key;
	int ret;

	if (config == NULL) {
		return -EINVAL;
	}

	if (!data->ptp_running) {
		return -ENODEV;
	}

	if (channel >= PTP_CLOCK_NXP_ENET_CHANNELS) {
		return -ENOTSUP;
	}

	if (channel == PTP_CLOCK_NXP_ENET_ERRATA_CHANNEL) {
		return -EBUSY;
	}

	if (config->kind != PRECISION_CLOCK_OUTPUT_KIND_WAVEFORM) {
		return -EINVAL;
	}

	waveform = &config->waveform;
	out = &data->output[channel];

	/* The rising edge is the wrap, so the waveform can only start on a second */
	if ((waveform->period_ns != NSEC_PER_SEC) || (waveform->first_rising_time < 0) ||
	    ((waveform->first_rising_time % NSEC_PER_SEC) != 0)) {
		return -ERANGE;
	}

	switch (waveform->width_policy) {
	case PRECISION_CLOCK_OUTPUT_WIDTH_PROVIDER_DEFAULT:
		width = PTP_CLOCK_NXP_ENET_OUTPUT_DEFAULT_WIDTH_NS;
		break;
	case PRECISION_CLOCK_OUTPUT_WIDTH_EXACT:
		width = waveform->pulse_width_ns;
		if ((width < data->output_caps[channel].min_pulse_width_ns) ||
		    (width > data->output_caps[channel].max_pulse_width_ns)) {
			return -ERANGE;
		}
		break;
	default:
		return -EINVAL;
	}

	k_mutex_lock(&out->lock, K_FOREVER);

	if (out->configured) {
		ret = -EBUSY;
		goto out;
	}

	ret = ptp_clock_nxp_enet_output_wait_arm(data, waveform->first_rising_time, &key);
	if (ret != 0) {
		goto out;
	}

	/* Starts low and sets the output when the timer passes zero, at the wrap */
	if (!ptp_clock_nxp_enet_output_disable(data->base, channel)) {
		irq_unlock(key);
		ret = -EIO;
		goto out;
	}

	out->config = *waveform;
	out->width = (uint32_t)width;
	k_sem_reset(&out->event);

	ENET_Ptp1588SetChannelCmpValue(data->base, channel, 0U);
	out->phase = ptp_clock_nxp_enet_output_enable(data->base, channel,
						      ENET_TCSR_TMODE(kENET_PtpChannelSetCompare) |
							      ENET_TCSR_TIE_MASK)
			     ? PTP_CLOCK_NXP_ENET_OUTPUT_ARMED
			     : PTP_CLOCK_NXP_ENET_OUTPUT_FAULT;

	irq_unlock(key);

	/* From here the channel owns the pin: keep it, whatever happens below */
	out->configured = true;

	if ((out->phase == PTP_CLOCK_NXP_ENET_OUTPUT_ARMED) &&
	    (k_sem_take(&out->event, K_MSEC(PTP_CLOCK_NXP_ENET_OUTPUT_EVENT_WAIT_MS)) == 0)) {
		ret = out->result;
		goto out;
	}

	key = irq_lock();

	if (out->phase == PTP_CLOCK_NXP_ENET_OUTPUT_RUNNING) {
		/* The edge came as the wait ended */
		ret = out->result;
	} else if ((out->phase != PTP_CLOCK_NXP_ENET_OUTPUT_IDLE) &&
		   ptp_clock_nxp_enet_output_force_low(data, channel)) {
		/* No edge, or no channel to make it: release the channel, now low */
		out->phase = PTP_CLOCK_NXP_ENET_OUTPUT_IDLE;
		out->configured = false;
		ret = -EIO;
	} else {
		ret = -EINPROGRESS;
	}

	irq_unlock(key);

out:
	k_mutex_unlock(&out->lock);

	return ret;
}

static int ptp_clock_nxp_enet_output_stop(const struct device *dev, uint32_t channel)
{
	struct ptp_clock_nxp_enet_data *data = dev->data;
	struct ptp_clock_nxp_enet_output *out;
	unsigned int key;
	int ret = 0;

	if (channel >= PTP_CLOCK_NXP_ENET_CHANNELS) {
		return -ENOTSUP;
	}

	out = &data->output[channel];

	k_mutex_lock(&out->lock, K_FOREVER);

	if (!out->configured) {
		goto out;
	}

	key = irq_lock();

	if (out->phase == PTP_CLOCK_NXP_ENET_OUTPUT_RUNNING) {
		/* The ISR drives the output low at the compare that ends the pulse */
		k_sem_reset(&out->event);
		out->phase = PTP_CLOCK_NXP_ENET_OUTPUT_STOPPING;
		irq_unlock(key);

		(void)k_sem_take(&out->event, K_MSEC(PTP_CLOCK_NXP_ENET_OUTPUT_EVENT_WAIT_MS));

		key = irq_lock();
	}

	/* Without that compare, drive the output low whatever it is */
	if ((out->phase != PTP_CLOCK_NXP_ENET_OUTPUT_IDLE) &&
	    ptp_clock_nxp_enet_output_force_low(data, channel)) {
		out->phase = PTP_CLOCK_NXP_ENET_OUTPUT_IDLE;
	}

	irq_unlock(key);

	if (out->phase == PTP_CLOCK_NXP_ENET_OUTPUT_IDLE) {
		out->configured = false;
	} else {
		ret = -EIO;
	}

out:
	k_mutex_unlock(&out->lock);

	return ret;
}

static int ptp_clock_nxp_enet_output_get_status(const struct device *dev, uint32_t channel,
						struct precision_clock_output_status *status)
{
	struct ptp_clock_nxp_enet_data *data = dev->data;
	struct ptp_clock_nxp_enet_output *out;

	if (status == NULL) {
		return -EINVAL;
	}

	if (channel >= PTP_CLOCK_NXP_ENET_CHANNELS) {
		return -ENOTSUP;
	}

	out = &data->output[channel];

	k_mutex_lock(&out->lock, K_FOREVER);

	*status = (struct precision_clock_output_status){0};

	if (out->configured) {
		status->configured = true;
		status->config.kind = PRECISION_CLOCK_OUTPUT_KIND_WAVEFORM;
		status->config.waveform = out->config;
	}

	/* The driver's own channel runs in another mode, which says nothing about an output */
	if (channel != PTP_CLOCK_NXP_ENET_ERRATA_CHANNEL) {
		status->hardware_active_valid = true;
		status->hardware_active = (data->base->CHANNEL[channel].TCSR &
					   ENET_TCSR_TMODE_MASK) == PTP_CLOCK_NXP_ENET_OUTPUT_TMODE;
	}

	k_mutex_unlock(&out->lock);

	return 0;
}

static const struct precision_clock_output_provider ptp_clock_nxp_enet_output = {
	.get_caps = ptp_clock_nxp_enet_output_get_caps,
	.start = ptp_clock_nxp_enet_output_start,
	.stop = ptp_clock_nxp_enet_output_stop,
	.get_status = ptp_clock_nxp_enet_output_get_status,
};
#endif /* CONFIG_PTP_CLOCK_NXP_ENET_OUTPUT */

void nxp_enet_ptp_clock_callback(const struct device *dev,
			enum nxp_enet_callback_reason event,
			void *cb_data)
{
	const struct ptp_clock_nxp_enet_config *config = dev->config;
	struct ptp_clock_nxp_enet_data *data = dev->data;
	struct nxp_enet_ptp_data *ptp_data;

	__ASSERT(cb_data != NULL, "ptp data is NULL");

	ptp_data = (struct nxp_enet_ptp_data *)cb_data;

	if (event == NXP_ENET_MODULE_RESET) {
		enet_ptp_config_t ptp_config;
		uint32_t enet_ref_pll_rate;
		uint32_t cor = 0U;
		int inc_corr = 0;
		uint8_t ptp_multicast[6] = { 0x01, 0x1B, 0x19, 0x00, 0x00, 0x00 };
		uint8_t ptp_peer_multicast[6] = { 0x01, 0x80, 0xC2, 0x00, 0x00, 0x0E };

		ENET_AddMulticastGroup(data->base, ptp_multicast);
		ENET_AddMulticastGroup(data->base, ptp_peer_multicast);

		/* only for ERRATA_2579 */
		ptp_config.channel = PTP_CLOCK_NXP_ENET_ERRATA_CHANNEL;

		/* Share the mutex with mac driver */
		ptp_data->ptp_mutex = &data->ptp_mutex;
		/* Get enet handle from mac driver */
		data->enet_handle = ptp_data->enet;

		if (clock_control_get_rate(config->clock_dev, config->clock_subsys,
					   &enet_ref_pll_rate) < 0) {
			LOG_ERR("Cannot read the 1588 timer clock rate, timer not started");
			return;
		}
		ptp_config.ptp1588ClockSrc_Hz = enet_ref_pll_rate;

		/* The fractional part of the tick must also be within reach of the correction */
		if (!ptp_clock_nxp_enet_rate_usable(enet_ref_pll_rate) ||
		    (ptp_clock_nxp_enet_correction(enet_ref_pll_rate, 1.0, &inc_corr, &cor) != 0)) {
			LOG_ERR("1588 timer clock of %u Hz is not usable, timer not started",
				enet_ref_pll_rate);
			return;
		}

		ENET_Ptp1588SetChannelMode(data->base, PTP_CLOCK_NXP_ENET_ERRATA_CHANNEL,
				kENET_PtpChannelPulseHighonCompare, true);
		ENET_Ptp1588StartTimer(data->base, ptp_config.ptp1588ClockSrc_Hz);

		/* Make up for the fractional part of the tick that the start above cut off */
		ENET_Ptp1588AdjustTimer(data->base, inc_corr, cor);

#ifdef CONFIG_PTP_CLOCK_NXP_ENET_OUTPUT
		ptp_clock_nxp_enet_output_init_caps(data);
#endif

		data->ptp_running = true;
		ptp_data->ptp_running = true;
		ENET_EnableInterrupts(data->base, ENET_TS_INTERRUPT);
	}
}

static int ptp_clock_nxp_enet_init(const struct device *port)
{
	const struct ptp_clock_nxp_enet_config *config = port->config;
	struct ptp_clock_nxp_enet_data *data = port->data;
	int ret;

	data->base = (ENET_Type *)DEVICE_MMIO_GET(config->module_dev);

	ret = pinctrl_apply_state(config->pincfg, PINCTRL_STATE_DEFAULT);
	if (ret) {
		return ret;
	}

	k_mutex_init(&data->ptp_mutex);
#ifdef CONFIG_PTP_CLOCK_NXP_ENET_OUTPUT
	for (int ch = 0; ch < PTP_CLOCK_NXP_ENET_CHANNELS; ch++) {
		k_mutex_init(&data->output[ch].lock);
		k_sem_init(&data->output[ch].event, 0, 1);
	}
#endif

	config->irq_config_func();

	return 0;
}

static void ptp_clock_nxp_enet_isr(const struct device *dev)
{
	struct ptp_clock_nxp_enet_data *data = dev->data;
	enet_ptp_timer_channel_t channel;

	unsigned int irq_lock_key = irq_lock();

	for (channel = kENET_PtpTimerChannel1; channel <= kENET_PtpTimerChannel4; channel++) {
		if (((data->base->CHANNEL[channel].TCSR & ENET_TCSR_TIE_MASK) == 0U) ||
		    !ENET_Ptp1588GetChannelStatus(data->base, channel)) {
			continue;
		}

#ifdef CONFIG_PTP_CLOCK_NXP_ENET_OUTPUT
		if (channel != PTP_CLOCK_NXP_ENET_ERRATA_CHANNEL) {
			ptp_clock_nxp_enet_output_isr(data, channel);
			continue;
		}
#endif

		ENET_Ptp1588ClearChannelStatus(data->base, channel);
	}

	ENET_TimeStampIRQHandler(data->base, data->enet_handle);

	irq_unlock(irq_lock_key);
}

static DEVICE_API(ptp_clock, ptp_clock_nxp_enet_api) = {
	.set = ptp_clock_nxp_enet_set,
	.get = ptp_clock_nxp_enet_get,
	.adjust = ptp_clock_nxp_enet_adjust,
	.adjust_rate = ptp_clock_nxp_enet_adjust_rate,
#ifdef CONFIG_PTP_CLOCK_NXP_ENET_OUTPUT
	.output = &ptp_clock_nxp_enet_output,
#endif
};

#define PTP_CLOCK_NXP_ENET_INIT(n)						\
	static void nxp_enet_ptp_clock_##n##_irq_config_func(void)		\
	{									\
		IRQ_CONNECT(DT_INST_IRQ_BY_IDX(n, 0, irq),			\
				DT_INST_IRQ_BY_IDX(n, 0, priority),		\
				ptp_clock_nxp_enet_isr,				\
				DEVICE_DT_INST_GET(n),				\
				0);						\
		irq_enable(DT_INST_IRQ_BY_IDX(n, 0, irq));			\
	}									\
										\
	PINCTRL_DT_INST_DEFINE(n);						\
										\
	static const struct ptp_clock_nxp_enet_config				\
		ptp_clock_nxp_enet_##n##_config = {				\
			.module_dev = DEVICE_DT_GET(DT_INST_PARENT(n)),		\
			.pincfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),		\
			.port = DEVICE_DT_INST_GET(n),				\
			.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),	\
			.clock_subsys = (void *)				\
					DT_INST_CLOCKS_CELL_BY_IDX(n, 0, name),	\
			.irq_config_func =					\
				nxp_enet_ptp_clock_##n##_irq_config_func,	\
		};								\
										\
	static struct ptp_clock_nxp_enet_data ptp_clock_nxp_enet_##n##_data;	\
										\
	DEVICE_DT_INST_DEFINE(n, &ptp_clock_nxp_enet_init, NULL,		\
				&ptp_clock_nxp_enet_##n##_data,			\
				&ptp_clock_nxp_enet_##n##_config,		\
				POST_KERNEL, CONFIG_PTP_CLOCK_INIT_PRIORITY,	\
				&ptp_clock_nxp_enet_api);

DT_INST_FOREACH_STATUS_OKAY(PTP_CLOCK_NXP_ENET_INIT)
