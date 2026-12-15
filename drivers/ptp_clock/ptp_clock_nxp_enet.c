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

struct ptp_clock_nxp_enet_data {
	ENET_Type *base;
	enet_handle_t *enet_handle;
	struct k_mutex ptp_mutex;
	/* The timer is only started when its clock rate is usable */
	bool ptp_running;
#ifdef CONFIG_PTP_CLOCK_NXP_ENET_OUTPUT
	/* Serializes the scheduled-output operations */
	struct k_mutex output_lock;
	/* Filled in when the timer starts, as the limits follow its tick */
	struct precision_clock_output_channel_caps output_caps[PTP_CLOCK_NXP_ENET_CHANNELS];
	struct precision_clock_output_waveform_config output_config[PTP_CLOCK_NXP_ENET_CHANNELS];
	bool output_configured[PTP_CLOCK_NXP_ENET_CHANNELS];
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
 * So start() makes the first edge with set on compare at zero, which starts low, and moves to
 * 1010b during that first pulse, when the high level it starts at is already on the pin.
 */

/* Time kept free for programming a channel before the wrap that gives its first edge */
#define PTP_CLOCK_NXP_ENET_OUTPUT_LEAD_NS (1 * NSEC_PER_MSEC)

/* High time of a period that stop() keeps clear of, to disable a channel while it is low */
#define PTP_CLOCK_NXP_ENET_OUTPUT_LOW_MIN_NS (10 * NSEC_PER_MSEC)

/* Shortest first pulse in which start() can move the channel to 1010b */
#define PTP_CLOCK_NXP_ENET_OUTPUT_HIGH_MIN_NS (10 * NSEC_PER_MSEC)

#define PTP_CLOCK_NXP_ENET_OUTPUT_DEFAULT_WIDTH_NS (NSEC_PER_SEC / 2)

/* A change of TMODE takes a few 1588 clock cycles to show; bound the wait for it */
#define PTP_CLOCK_NXP_ENET_TMODE_POLLS 1000

#define PTP_CLOCK_NXP_ENET_OUTPUT_STOP_TRIES 5

#define PTP_CLOCK_NXP_ENET_OUTPUT_TMODE ENET_TCSR_TMODE(kENET_PtpChannelClearCompareSetOverflow)

static precision_time_t ptp_clock_nxp_enet_now_ns(struct ptp_clock_nxp_enet_data *data)
{
	enet_ptp_time_t enet_time;

	ENET_Ptp1588GetTimer(data->base, data->enet_handle, &enet_time);

	return (precision_time_t)enet_time.second * NSEC_PER_SEC + enet_time.nanosecond;
}

static void ptp_clock_nxp_enet_output_init_caps(struct ptp_clock_nxp_enet_data *data)
{
	precision_time_t inc = (data->base->ATINC & ENET_ATINC_INC_MASK) >> ENET_ATINC_INC_SHIFT;

	for (int ch = 0; ch < PTP_CLOCK_NXP_ENET_CHANNELS; ch++) {
		struct precision_clock_output_channel_caps *caps = &data->output_caps[ch];

		caps->flags = (ch == PTP_CLOCK_NXP_ENET_ERRATA_CHANNEL)
				      ? 0U
				      : (PRECISION_CLOCK_OUTPUT_CAP_WAVEFORM |
					 PRECISION_CLOCK_OUTPUT_CAP_PROGRAMMABLE_WIDTH |
					 PRECISION_CLOCK_OUTPUT_CAP_HARDWARE_ACTIVE);
		caps->resolution_ns = inc;
		caps->min_lead_time_ns = PTP_CLOCK_NXP_ENET_OUTPUT_LEAD_NS;
		caps->min_period_ns = NSEC_PER_SEC;
		caps->max_period_ns = NSEC_PER_SEC;
		caps->min_pulse_width_ns = PTP_CLOCK_NXP_ENET_OUTPUT_HIGH_MIN_NS;
		caps->max_pulse_width_ns = NSEC_PER_SEC - PTP_CLOCK_NXP_ENET_OUTPUT_LOW_MIN_NS;
	}
}

/* Disable a channel and wait for the 1588 clock domain to show it, as the RM asks */
static bool ptp_clock_nxp_enet_output_disable(ENET_Type *base, uint32_t channel)
{
	base->CHANNEL[channel].TCSR = 0U;

	for (int i = 0; (base->CHANNEL[channel].TCSR & ENET_TCSR_TMODE_MASK) != 0U; i++) {
		if (i == PTP_CLOCK_NXP_ENET_TMODE_POLLS) {
			return false;
		}
	}

	return true;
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

static int ptp_clock_nxp_enet_output_start(const struct device *dev, uint32_t channel,
					   const struct precision_clock_output_config *config)
{
	struct ptp_clock_nxp_enet_data *data = dev->data;
	const struct precision_clock_output_waveform_config *waveform;
	precision_time_t resolution;
	precision_time_t width;
	precision_time_t now;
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
	resolution = data->output_caps[channel].resolution_ns;

	/* The rising edge is the wrap, so the waveform can only start on a second */
	if ((waveform->period_ns != NSEC_PER_SEC) || (waveform->first_rising_time < 0) ||
	    ((waveform->first_rising_time % NSEC_PER_SEC) != 0)) {
		return -ERANGE;
	}

	switch (waveform->width_policy) {
	case PRECISION_CLOCK_OUTPUT_WIDTH_PROVIDER_DEFAULT:
		width = (PTP_CLOCK_NXP_ENET_OUTPUT_DEFAULT_WIDTH_NS / resolution) * resolution;
		break;
	case PRECISION_CLOCK_OUTPUT_WIDTH_EXACT:
		width = waveform->pulse_width_ns;
		if ((width < data->output_caps[channel].min_pulse_width_ns) ||
		    (width > data->output_caps[channel].max_pulse_width_ns) ||
		    ((width % resolution) != 0)) {
			return -ERANGE;
		}
		break;
	default:
		return -EINVAL;
	}

	k_mutex_lock(&data->output_lock, K_FOREVER);

	if (data->output_configured[channel]) {
		ret = -EBUSY;
		goto out;
	}

	/* Arm the first edge in the second before it, so that the next wrap is the first edge */
	while (true) {
		key = irq_lock();

		now = ptp_clock_nxp_enet_now_ns(data);
		if (waveform->first_rising_time - now < PTP_CLOCK_NXP_ENET_OUTPUT_LEAD_NS) {
			irq_unlock(key);
			ret = -ETIME;
			goto out;
		}

		if (waveform->first_rising_time - now <= NSEC_PER_SEC) {
			break;
		}

		irq_unlock(key);

		k_sleep(K_NSEC(waveform->first_rising_time - now - NSEC_PER_SEC +
			       PTP_CLOCK_NXP_ENET_OUTPUT_LEAD_NS));
	}

	if (!ptp_clock_nxp_enet_output_disable(data->base, channel)) {
		irq_unlock(key);
		ret = -EIO;
		goto out;
	}

	/* Starts low and sets the output when the timer passes zero, at the wrap */
	ENET_Ptp1588SetChannelCmpValue(data->base, channel, 0U);
	data->base->CHANNEL[channel].TCSR = ENET_TCSR_TMODE(kENET_PtpChannelSetCompare);

	irq_unlock(key);

	/* From here the channel owns the pin: keep it, whatever happens below */
	data->output_config[channel] = *waveform;
	data->output_configured[channel] = true;

	/* Move to 1010b during the first pulse, while the output is high */
	while (true) {
		k_sleep(K_NSEC(MAX(waveform->first_rising_time - now, 0) +
			       PTP_CLOCK_NXP_ENET_OUTPUT_LEAD_NS));

		key = irq_lock();

		now = ptp_clock_nxp_enet_now_ns(data);
		if (now >= waveform->first_rising_time) {
			break;
		}

		irq_unlock(key);
	}

	if ((now - waveform->first_rising_time > width - PTP_CLOCK_NXP_ENET_OUTPUT_LEAD_NS) ||
	    !ptp_clock_nxp_enet_output_disable(data->base, channel)) {
		/*
		 * Too late to keep the first pulse's width, or the channel did not stop. Run the
		 * waveform anyway, from a first pulse that is too long, and leave the caller to
		 * stop it.
		 */
		(void)ptp_clock_nxp_enet_output_disable(data->base, channel);
		ENET_Ptp1588SetChannelCmpValue(data->base, channel, (uint32_t)width);
		data->base->CHANNEL[channel].TCSR = PTP_CLOCK_NXP_ENET_OUTPUT_TMODE;
		irq_unlock(key);
		ret = -EINPROGRESS;
		goto out;
	}

	ENET_Ptp1588SetChannelCmpValue(data->base, channel, (uint32_t)width);
	data->base->CHANNEL[channel].TCSR = PTP_CLOCK_NXP_ENET_OUTPUT_TMODE;

	irq_unlock(key);

	ret = 0;

out:
	k_mutex_unlock(&data->output_lock);

	return ret;
}

static int ptp_clock_nxp_enet_output_stop(const struct device *dev, uint32_t channel)
{
	struct ptp_clock_nxp_enet_data *data = dev->data;
	uint32_t width;
	uint32_t wake;
	uint32_t ns;
	unsigned int key;
	bool disabled = false;
	int ret = 0;

	if (channel >= PTP_CLOCK_NXP_ENET_CHANNELS) {
		return -ENOTSUP;
	}

	k_mutex_lock(&data->output_lock, K_FOREVER);

	if (!data->output_configured[channel]) {
		goto out;
	}

	width = data->base->CHANNEL[channel].TCCR;

	/*
	 * Disable the channel while its output is low, so that the output does not stay high
	 * until the channel next runs.
	 */
	for (int i = 0; !disabled && (i < PTP_CLOCK_NXP_ENET_OUTPUT_STOP_TRIES); i++) {
		key = irq_lock();

		ns = (uint32_t)(ptp_clock_nxp_enet_now_ns(data) % NSEC_PER_SEC);
		if ((ns >= width + PTP_CLOCK_NXP_ENET_OUTPUT_LEAD_NS) &&
		    (ns <= NSEC_PER_SEC - PTP_CLOCK_NXP_ENET_OUTPUT_LEAD_NS)) {
			disabled = ptp_clock_nxp_enet_output_disable(data->base, channel);
			irq_unlock(key);
			if (!disabled) {
				ret = -EIO;
				goto out;
			}
			break;
		}

		irq_unlock(key);

		/* Sleep to just after the falling edge, of this period or the next */
		wake = width + 2 * PTP_CLOCK_NXP_ENET_OUTPUT_LEAD_NS;
		if (ns >= width + PTP_CLOCK_NXP_ENET_OUTPUT_LEAD_NS) {
			wake += NSEC_PER_SEC;
		}

		k_sleep(K_NSEC(wake - ns));
	}

	if (!disabled) {
		/* The clock kept moving under the wait: stop anyway, the output may stay high */
		LOG_WRN("Output channel %u disabled without waiting for its low time", channel);
		if (!ptp_clock_nxp_enet_output_disable(data->base, channel)) {
			ret = -EIO;
			goto out;
		}
	}

	data->output_configured[channel] = false;

out:
	k_mutex_unlock(&data->output_lock);

	return ret;
}

static int ptp_clock_nxp_enet_output_get_status(const struct device *dev, uint32_t channel,
						struct precision_clock_output_status *status)
{
	struct ptp_clock_nxp_enet_data *data = dev->data;

	if (status == NULL) {
		return -EINVAL;
	}

	if (channel >= PTP_CLOCK_NXP_ENET_CHANNELS) {
		return -ENOTSUP;
	}

	k_mutex_lock(&data->output_lock, K_FOREVER);

	*status = (struct precision_clock_output_status){0};

	if (data->output_configured[channel]) {
		status->configured = true;
		status->config.kind = PRECISION_CLOCK_OUTPUT_KIND_WAVEFORM;
		status->config.waveform = data->output_config[channel];
	}

	/* The driver's own channel runs in another mode, which says nothing about an output */
	if (channel != PTP_CLOCK_NXP_ENET_ERRATA_CHANNEL) {
		status->hardware_active_valid = true;
		status->hardware_active = (data->base->CHANNEL[channel].TCSR &
					   ENET_TCSR_TMODE_MASK) == PTP_CLOCK_NXP_ENET_OUTPUT_TMODE;
	}

	k_mutex_unlock(&data->output_lock);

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
	k_mutex_init(&data->output_lock);
#endif

	config->irq_config_func();

	return 0;
}

static void ptp_clock_nxp_enet_isr(const struct device *dev)
{
	struct ptp_clock_nxp_enet_data *data = dev->data;
	enet_ptp_timer_channel_t channel;

	unsigned int irq_lock_key = irq_lock();

	/* clear channel */
	for (channel = kENET_PtpTimerChannel1; channel <= kENET_PtpTimerChannel4; channel++) {
		if (ENET_Ptp1588GetChannelStatus(data->base, channel)) {
			ENET_Ptp1588ClearChannelStatus(data->base, channel);
		}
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
