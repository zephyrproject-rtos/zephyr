/*
 * Copyright (c) 2026 A-Eberle <Daniel.Kampert@a-eberle.de>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Waveform buffer of the ADE9000, see waveform.h.
 *
 * The buffer fills continuously with PCF samples at 8 kSPS. Each half holds
 * ADE9000_WFB_HALF_SAMPLES sample sets (16 ms), the PAGE_FULL interrupt after
 * the last page of a half wakes the thread, which reads that half with one
 * burst while the IC fills the other one.
 */

#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/ade9000.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include <math.h>
#include <stdio.h>

#include "waveform.h"

LOG_MODULE_REGISTER(waveform, LOG_LEVEL_INF);

/** Halves per output: 64 halves of 128 sample sets at 8 kSPS are 1.024 s */
#define WF_HALVES_PER_OUTPUT 64

/** Timeout for the PAGE_FULL interrupt, a half takes 16 ms */
#define WF_TIMEOUT K_MSEC(1000)

/** Names of the slots of a burst in the order of enum ade9000_wfb_channel */
static const char *const wf_names[ADE9000_WFB_CHANNEL_COUNT] = {
	[ADE9000_WFB_CHANNEL_IA] = "IA", [ADE9000_WFB_CHANNEL_VA] = "VA",
	[ADE9000_WFB_CHANNEL_IB] = "IB", [ADE9000_WFB_CHANNEL_VB] = "VB",
	[ADE9000_WFB_CHANNEL_IC] = "IC", [ADE9000_WFB_CHANNEL_VC] = "VC",
};

/** Given for every full half of the waveform buffer */
static K_SEM_DEFINE(wf_half_sem, 0, K_SEM_MAX_LIMIT);

/** IRQ0 of the ADE9000 */
static const struct sensor_trigger wf_trigger = {
	.type = (enum sensor_trigger_type)SENSOR_TRIG_ADE9000_IRQ0,
	.chan = SENSOR_CHAN_ALL,
};

/** One half of the buffer, ADE9000_WFB_CHANNEL_COUNT words per sample set */
static int32_t wf_burst[ADE9000_WFB_HALF_WORDS];

/** Sum of the squared samples of each slot since the last output */
static double wf_sum_sq[ADE9000_WFB_CHANNEL_COUNT];

static K_THREAD_STACK_DEFINE(wf_stack, CONFIG_SAMPLE_WAVEFORM_STACK_SIZE);
static struct k_thread wf_thread;

/**
 * @brief       Set a register attribute of the ADE9000.
 * @param dev   ADE9000 device
 * @param attr  Attribute on SENSOR_CHAN_ALL
 * @param value Register value
 * @return      0 on success, negative errno of the sensor API otherwise
 */
static int wf_attr_set(const struct device *dev, enum sensor_attribute_ade9000 attr, uint32_t value)
{
	struct sensor_value val = {
		.val1 = (int32_t)value,
		.val2 = 0,
	};

	return sensor_attr_set(dev, SENSOR_CHAN_ALL, (enum sensor_attribute)attr, &val);
}

/**
 * @brief       Read a register attribute of the ADE9000.
 * @param dev   ADE9000 device
 * @param attr  Attribute on SENSOR_CHAN_ALL
 * @param value Takes the register value
 * @return      0 on success, negative errno of the sensor API otherwise
 */
static int wf_attr_get(const struct device *dev, enum sensor_attribute_ade9000 attr,
		       uint32_t *value)
{
	struct sensor_value val;
	int ret;

	ret = sensor_attr_get(dev, SENSOR_CHAN_ALL, (enum sensor_attribute)attr, &val);
	if (ret) {
		return ret;
	}

	*value = (uint32_t)val.val1;

	return 0;
}

/**
 * @brief       IRQ0 handler, runs after the driver has read and cleared STATUS0.
 * @param dev   ADE9000 device
 * @param trig  Unused
 */
static void wf_irq0_handler(const struct device *dev, const struct sensor_trigger *trig)
{
	uint32_t status0;

	ARG_UNUSED(trig);

	if (wf_attr_get(dev, SENSOR_ATTR_ADE9000_STATUS0, &status0) != 0) {
		return;
	}

	if ((status0 & ADE9000_STATUS0_PAGE_FULL) != 0U) {
		k_sem_give(&wf_half_sem);
	}
}

/**
 * @brief       Find the half that is full from the last filled page.
 * @param dev   ADE9000 device
 * @param half  Takes 0 for the first half, 1 for the second one
 * @return      0 on success, negative errno of the sensor API otherwise
 */
static int wf_full_half(const struct device *dev, int *half)
{
	uint32_t trg_stat;
	uint32_t page;
	int ret;

	ret = wf_attr_get(dev, SENSOR_ATTR_ADE9000_WFB_TRG_STAT, &trg_stat);
	if (ret) {
		return ret;
	}

	/* The IC may already fill the next pages while the interrupt is serviced */
	page = FIELD_GET(ADE9000_WFB_TRG_STAT_WFB_LAST_PAGE, trg_stat);
	*half = 1;
	if ((page >= (ADE9000_WFB_HALF_PAGES - 1U)) && (page < (ADE9000_WFB_PAGE_COUNT - 1U))) {
		*half = 0;
	}

	return 0;
}

/**
 * @brief      Add one half to the sums of squares, print the rms values of
 *             the samples after WF_HALVES_PER_OUTPUT halves.
 * @param dev  ADE9000 device
 */
static void wf_accumulate(const struct device *dev)
{
	static uint32_t halves;
	float v_scale;
	float i_scale;

	for (size_t i = 0; i < ADE9000_WFB_HALF_SAMPLES; i++) {
		for (size_t slot = 0; slot < ADE9000_WFB_CHANNEL_COUNT; slot++) {
			double s = (double)wf_burst[(i * ADE9000_WFB_CHANNEL_COUNT) + slot];

			wf_sum_sq[slot] += s * s;
		}
	}

	halves++;
	if (halves < WF_HALVES_PER_OUTPUT) {
		return;
	}

	/* V and A per code, the same scale as SENSOR_CHAN_ADE9000_V_PCF and I_PCF */
	if ((ade9000_wave_scale(dev, (enum sensor_channel)SENSOR_CHAN_ADE9000_V_PCF, &v_scale) ==
	     0) &&
	    (ade9000_wave_scale(dev, (enum sensor_channel)SENSOR_CHAN_ADE9000_I_PCF, &i_scale) ==
	     0)) {
		double n = (double)halves * ADE9000_WFB_HALF_SAMPLES;

		printf("WFB rms ");
		for (size_t slot = 0; slot < ADE9000_WFB_CHANNEL_COUNT; slot++) {
			double scale = i_scale;
			const char *unit = "A";

			/* Odd slots hold the voltages */
			if ((slot % 2U) != 0U) {
				scale = v_scale;
				unit = "V";
			}

			printf(" %s %.3f %s", wf_names[slot], sqrt(wf_sum_sq[slot] / n) * scale,
			       unit);
		}
		printf("\n");
	}

	halves = 0;
	for (size_t slot = 0; slot < ADE9000_WFB_CHANNEL_COUNT; slot++) {
		wf_sum_sq[slot] = 0.0;
	}
}

/**
 * @brief     Waveform thread: reads every full half of the buffer.
 * @param p1  ADE9000 device
 * @param p2  Unused
 * @param p3  Unused
 */
static void wf_thread_fn(void *p1, void *p2, void *p3)
{
	const struct device *dev = p1;
	int last_half = -1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		uint16_t index;
		int half;
		int ret;

		if (k_sem_take(&wf_half_sem, WF_TIMEOUT) != 0) {
			LOG_WRN("No PAGE_FULL interrupt, check IRQ0");
			last_half = -1;

			continue;
		}

		ret = wf_full_half(dev, &half);
		if (ret) {
			LOG_ERR("WFB_TRG_STAT: %d", ret);
			last_half = -1;

			continue;
		}

		/* Another pending half or the same half twice: the IC overwrote samples */
		if ((k_sem_count_get(&wf_half_sem) > 0U) || (half == last_half)) {
			LOG_WRN("Waveform buffer overrun");
			k_sem_reset(&wf_half_sem);
			last_half = -1;

			continue;
		}

		index = ADE9000_WFB_BURST_OFFSET;
		if (half == 1) {
			index += ADE9000_WFB_HALF_INDEX;
		}

		ret = ade9000_waveform_read(dev, index, wf_burst, ADE9000_WFB_HALF_WORDS);
		if (ret) {
			LOG_ERR("Waveform read: %d", ret);
			last_half = -1;

			continue;
		}

		last_half = half;
		wf_accumulate(dev);
	}
}

int waveform_start(const struct device *dev)
{
	uint32_t mask0;
	int ret;

	/* WF_CAP_EN off first, the capture starts on its rising edge */
	ret = wf_attr_set(dev, SENSOR_ATTR_ADE9000_WFB_CFG, ADE9000_WFB_CFG_PCF_ALL_CONTINUOUS);
	if (ret) {
		return ret;
	}

	ret = wf_attr_set(dev, SENSOR_ATTR_ADE9000_WFB_TRG_CFG, 0);
	if (ret) {
		return ret;
	}

	ret = wf_attr_set(dev, SENSOR_ATTR_ADE9000_WFB_PG_IRQEN, ADE9000_WFB_HALF_PG_IRQEN);
	if (ret) {
		return ret;
	}

	ret = sensor_trigger_set(dev, &wf_trigger, wf_irq0_handler);
	if (ret) {
		return ret;
	}

	ret = wf_attr_get(dev, SENSOR_ATTR_ADE9000_MASK0, &mask0);
	if (ret) {
		return ret;
	}

	ret = wf_attr_set(dev, SENSOR_ATTR_ADE9000_MASK0, mask0 | ADE9000_STATUS0_PAGE_FULL);
	if (ret) {
		return ret;
	}

	k_thread_create(&wf_thread, wf_stack, K_THREAD_STACK_SIZEOF(wf_stack), wf_thread_fn,
			(void *)dev, NULL, NULL, CONFIG_SAMPLE_WAVEFORM_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&wf_thread, "waveform");

	return wf_attr_set(dev, SENSOR_ATTR_ADE9000_WFB_CFG,
			   ADE9000_WFB_CFG_PCF_ALL_CONTINUOUS | ADE9000_WFB_CFG_WF_CAP_EN);
}
