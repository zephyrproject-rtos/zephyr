/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
 * SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/adc/infineon_hppass_sar.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

#include <infineon_hppass.h>

#define USER_NODE DT_PATH(zephyr_user)
#define ADC_NODE  DT_IO_CHANNELS_CTLR(USER_NODE)
#define FIFO_NODE DT_CHILD(ADC_NODE, fifo)

#define WM_TRIGGER   DT_PROP(USER_NODE, wm_trigger)
#define POLL_TRIGGER DT_PROP(USER_NODE, poll_trigger)

#define BUF_WM     0
#define BUF_POLL   1
#define BUF_FIR    2
#define WM_LEVEL   DT_PROP_BY_IDX(FIFO_NODE, fifo_levels, BUF_WM)
/* fifo-levels splits these evenly between 1, 2 or 4 buffers. */
#define FIFO_WORDS 32
#define BUF_WORDS  (FIFO_WORDS / DT_PROP_LEN(FIFO_NODE, fifo_levels))
#define POLL_COUNT 3

#define FIR_IDX_0   0
#define FIR_TAPS    16
#define RELOAD_PASS 3

/* A trigger that lands before the group finishes is dropped as a collision. */
#define PULSE_GAP_US 20

static const struct adc_dt_spec pot = ADC_DT_SPEC_GET_BY_IDX(USER_NODE, 0);
static const struct adc_dt_spec wm_chan = ADC_DT_SPEC_GET_BY_IDX(USER_NODE, 1);
static const struct adc_dt_spec poll_chan = ADC_DT_SPEC_GET_BY_IDX(USER_NODE, 2);

/* Only HPPASS v1 numbers the filters as ADC channels; the M6 overlay lists no channel 30. */
#define FIR0_AS_CHANNEL (DT_PROP_LEN(USER_NODE, io_channels) > 3)

#if FIR0_AS_CHANNEL
static const struct adc_dt_spec fir_chan = ADC_DT_SPEC_GET_BY_IDX(USER_NODE, 3);
#endif

static const int16_t fir_avg4[] = {0x2000, 0x2000, 0x2000, 0x2000};

static const struct device *const mfd = DEVICE_DT_GET(DT_PARENT(ADC_NODE));

static K_SEM_DEFINE(wm_sem, 0, 1);
static int16_t wm_data[BUF_WORDS];
static uint8_t wm_ids[BUF_WORDS];
static int wm_words;

/* Runs in the FIFO interrupt; words left past the watermark are dropped on return. */
static void fifo_callback(const struct device *dev, uint32_t fifo_status, void *user_data)
{
	ARG_UNUSED(user_data);

	if ((fifo_status & ADC_IFX_HPPASS_SAR_FIFO_STATUS(BUF_WM)) == 0U) {
		return;
	}

	wm_words = adc_ifx_hppass_sar_fifo_read_chan_id(dev, BUF_WM, wm_data, wm_ids,
							ARRAY_SIZE(wm_data));
	k_sem_give(&wm_sem);
}

static void pulse(uint8_t trigger, int count)
{
	for (int i = 0; i < count; i++) {
		ifx_hppass_ac_set_fw_trigger_pulse(mfd, BIT(trigger));
		k_busy_wait(PULSE_GAP_US);
	}
}

static void print_words(const int16_t *data, const uint8_t *ids, int count)
{
	for (int i = 0; i < count; i++) {
		printk(" %d", data[i]);
		if (ids[i] != ids[0]) {
			printk("(ch %u)", ids[i]);
		}
	}
	printk("\n");
}

static void poll_buffer(const struct device *adc, uint8_t buf, const char *label)
{
	int16_t data[BUF_WORDS];
	uint8_t ids[BUF_WORDS];
	uint8_t used;
	int ret;

	ret = adc_ifx_hppass_sar_fifo_get_size(adc, buf, &used);
	if (ret == 0 && used > 0U) {
		ret = adc_ifx_hppass_sar_fifo_read_chan_id(adc, buf, data, ids, used);
	}
	if (ret > 0) {
		printk("FIFO[%u] %s: %d words, channel %u:", buf, label, ret, ids[0]);
		print_words(data, ids, ret);
	} else {
		printk("FIFO[%u] %s: no data (%d)\n", buf, label, ret);
	}
}

/* -EAGAIN until the filter has a result, and again right after a reload. */
static void read_fir(const struct device *adc)
{
	int16_t value;
	int ret;

#if FIR0_AS_CHANNEL
	struct adc_sequence sequence = {
		.buffer = &value,
		.buffer_size = sizeof(value),
	};

	ARG_UNUSED(adc);
	(void)adc_sequence_init_dt(&fir_chan, &sequence);
	ret = adc_read_dt(&fir_chan, &sequence);
#else
	ret = adc_ifx_hppass_sar_fir_read(adc, FIR_IDX_0, &value);
#endif
	if (ret == 0) {
		printk("FIR0: %d\n", value);
	} else {
		printk("FIR0: no result (%d)\n", ret);
	}
}

static void reload_fir(const struct device *adc)
{
	int16_t coef[FIR_TAPS];
	int ret;

	ret = adc_ifx_hppass_sar_fir_set_coefficients(adc, FIR_IDX_0, fir_avg4,
						      ARRAY_SIZE(fir_avg4));
	if (ret < 0) {
		printk("FIR0 reload failed (%d)\n", ret);
		return;
	}

	ret = adc_ifx_hppass_sar_fir_get_coefficients(adc, FIR_IDX_0, coef, FIR_TAPS);
	if (ret == 0) {
		printk("FIR0 reloaded, taps 0x%04x 0x%04x 0x%04x 0x%04x 0x%04x\n",
		       (uint16_t)coef[0], (uint16_t)coef[1], (uint16_t)coef[2], (uint16_t)coef[3],
		       (uint16_t)coef[4]);
	}
}

int main(void)
{
	const struct device *adc = pot.dev;
	uint16_t sample;
	struct adc_sequence sequence = {
		.buffer = &sample,
		.buffer_size = sizeof(sample),
	};
	int ret;

	if (!adc_is_ready_dt(&pot) || !device_is_ready(mfd)) {
		printk("ADC not ready\n");
		return 0;
	}

	if (adc_channel_setup_dt(&pot) < 0 || adc_channel_setup_dt(&wm_chan) < 0 ||
	    adc_channel_setup_dt(&poll_chan) < 0) {
		printk("Channel setup failed\n");
		return 0;
	}

#if FIR0_AS_CHANNEL
	if (adc_channel_setup_dt(&fir_chan) < 0) {
		printk("FIR0 channel setup failed\n");
		return 0;
	}
#endif

	ret = adc_ifx_hppass_sar_fifo_set_callback(adc, fifo_callback, NULL);
	if (ret < 0) {
		printk("FIFO callback setup failed (%d)\n", ret);
		return 0;
	}

	for (uint32_t pass = 0;; pass++) {
		printk("Pass %u\n", pass);

		pulse(WM_TRIGGER, WM_LEVEL);
		if (k_sem_take(&wm_sem, K_MSEC(100)) != 0) {
			printk("FIFO[0] watermark did not fire\n");
		} else if (wm_words <= 0) {
			printk("FIFO[0] read failed (%d)\n", wm_words);
		} else {
			printk("FIFO[0] watermark: %d words, channel %u:", wm_words, wm_ids[0]);
			print_words(wm_data, wm_ids, wm_words);
		}

		pulse(POLL_TRIGGER, POLL_COUNT);
		poll_buffer(adc, BUF_POLL, "polled");

		/* FIR1 runs off group 1's channel, so it filled while the watermark did. */
		poll_buffer(adc, BUF_FIR, "FIR1");

		(void)adc_sequence_init_dt(&pot, &sequence);
		ret = adc_read_dt(&pot, &sequence);
		if (ret == 0) {
			int32_t mv = sample;

			if (adc_raw_to_millivolts_dt(&pot, &mv) < 0) {
				printk("adc_read channel %u: %u\n", pot.channel_id, sample);
			} else {
				printk("adc_read channel %u: %u = %d mV\n", pot.channel_id, sample,
				       mv);
			}
		} else {
			printk("adc_read failed (%d)\n", ret);
		}

		read_fir(adc);

		if (pass == RELOAD_PASS) {
			reload_fir(adc);
		}

		k_msleep(1000);
	}

	return 0;
}
