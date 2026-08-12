/*
 * Copyright (c) 2026 Analog Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/sensor.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/dt-bindings/sensor/maxm86161.h>
#include <zephyr/init.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/i2c.h>
#include <string.h>
#include "maxm86161.h"

#define DT_DRV_COMPAT adi_maxm86161

LOG_MODULE_REGISTER(MAXM86161, CONFIG_SENSOR_LOG_LEVEL);

/* PPG_SR is 5 bits wide; codes above MAXM86161_DT_4096SPS_1PPS are reserved */
#define MAXM86161_SAMPLE_RATE_COUNT (MAXM86161_DT_4096SPS_1PPS + 1)

/* SMP_AVE codes, MAXM86161_DT_SMP_AVG_1 to MAXM86161_DT_SMP_AVG_128 */
#define MAXM86161_SAMPLE_AVG_COUNT (MAXM86161_DT_SMP_AVG_128 + 1)

/*
 * Quantities selected by the MAXM86161_DT_* field codes, in thousandths of the
 * unit that the attribute reads back in (see maxm86161_attr_desc.code_milli).
 */

/* PPG_SR sample rates in mHz */
static const uint32_t sample_rate_mhz[MAXM86161_SAMPLE_RATE_COUNT] = {
	[MAXM86161_DT_24p995SPS_1PPS] = 24995U,
	[MAXM86161_DT_50p027SPS_1PPS] = 50027U,
	[MAXM86161_DT_84p021SPS_1PPS] = 84021U,
	[MAXM86161_DT_99p902SPS_1PPS] = 99902U,
	[MAXM86161_DT_199p805SPS_1PPS] = 199805U,
	[MAXM86161_DT_399p610SPS_1PPS] = 399610U,
	[MAXM86161_DT_24p995SPS_2PPS] = 24995U,
	[MAXM86161_DT_50p027SPS_2PPS] = 50027U,
	[MAXM86161_DT_84p021SPS_2PPS] = 84021U,
	[MAXM86161_DT_99p902SPS_2PPS] = 99902U,
	[MAXM86161_DT_8SPS_1PPS] = 8000U,
	[MAXM86161_DT_16SPS_1PPS] = 16000U,
	[MAXM86161_DT_32SPS_1PPS] = 32000U,
	[MAXM86161_DT_64SPS_1PPS] = 64000U,
	[MAXM86161_DT_128SPS_1PPS] = 128000U,
	[MAXM86161_DT_256SPS_1PPS] = 256000U,
	[MAXM86161_DT_512SPS_1PPS] = 512000U,
	[MAXM86161_DT_1024SPS_1PPS] = 1024000U,
	[MAXM86161_DT_2048SPS_1PPS] = 2048000U,
	[MAXM86161_DT_4096SPS_1PPS] = 4096000U,
};

#define MAXM86161_MHZ_TO_HZ_SCALE	1000U

/* SMP_AVE averaged sample counts, in thousandths */
static const uint32_t sample_avg_milli[MAXM86161_SAMPLE_AVG_COUNT] = {
	[MAXM86161_DT_SMP_AVG_1] = 1000U,
	[MAXM86161_DT_SMP_AVG_2] = 2000U,
	[MAXM86161_DT_SMP_AVG_4] = 4000U,
	[MAXM86161_DT_SMP_AVG_8] = 8000U,
	[MAXM86161_DT_SMP_AVG_16] = 16000U,
	[MAXM86161_DT_SMP_AVG_32] = 32000U,
	[MAXM86161_DT_SMP_AVG_64] = 64000U,
	[MAXM86161_DT_SMP_AVG_128] = 128000U,
};

/* PPG1_ADC_RGE codes, MAXM86161_DT_4096NA to MAXM86161_DT_32768NA */
#define MAXM86161_ADC_RANGE_COUNT (MAXM86161_DT_32768NA + 1)

/* PPG1_ADC_RGE full-scale ranges in pA */
static const uint32_t adc_range_pa[MAXM86161_ADC_RANGE_COUNT] = {
	[MAXM86161_DT_4096NA] = 4096000U,
	[MAXM86161_DT_8192NA] = 8192000U,
	[MAXM86161_DT_16384NA] = 16384000U,
	[MAXM86161_DT_32768NA] = 32768000U,
};

/* PPG_TINT codes, MAXM86161_DT_14p8US to MAXM86161_DT_117p3US */
#define MAXM86161_INTEGRATION_TIME_COUNT (MAXM86161_DT_117p3US + 1)

/* PPG_TINT integration times in ns */
static const uint32_t integration_time_ns[MAXM86161_INTEGRATION_TIME_COUNT] = {
	[MAXM86161_DT_14p8US] = 14800U,
	[MAXM86161_DT_29p4US] = 29400U,
	[MAXM86161_DT_58p7US] = 58700U,
	[MAXM86161_DT_117p3US] = 117300U,
};

/* LED_SETLNG codes, MAXM86161_DT_LED_SETTLNG_4US to MAXM86161_DT_LED_SETTLNG_12US */
#define MAXM86161_LED_SETTLING_COUNT (MAXM86161_DT_LED_SETTLNG_12US + 1)

/* LED_SETLNG settling times in ns */
static const uint32_t led_settling_ns[MAXM86161_LED_SETTLING_COUNT] = {
	[MAXM86161_DT_LED_SETTLNG_4US] = 4000U,
	[MAXM86161_DT_LED_SETTLNG_6US] = 6000U,
	[MAXM86161_DT_LED_SETTLNG_8US] = 8000U,
	[MAXM86161_DT_LED_SETTLNG_12US] = 12000U,
};

/* BURST_RATE codes, MAXM86161_DT_BURST_8HZ to MAXM86161_DT_BURST_256HZ */
#define MAXM86161_BURST_RATE_COUNT (MAXM86161_DT_BURST_256HZ + 1)

/* BURST_RATE rates in mHz */
static const uint32_t burst_rate_mhz[MAXM86161_BURST_RATE_COUNT] = {
	[MAXM86161_DT_BURST_8HZ] = 8000U,
	[MAXM86161_DT_BURST_32HZ] = 32000U,
	[MAXM86161_DT_BURST_84HZ] = 84000U,
	[MAXM86161_DT_BURST_256HZ] = 256000U,
};

/* LEDn_RGE codes, MAXM86161_DT_LED_RANGE_31MA to MAXM86161_DT_LED_RANGE_124MA */
#define MAXM86161_LED_RANGE_COUNT (MAXM86161_DT_LED_RANGE_124MA + 1)

/* LEDn_RGE full-scale currents in uA */
static const uint32_t led_range_ua[MAXM86161_LED_RANGE_COUNT] = {
	[MAXM86161_DT_LED_RANGE_31MA] = 31000U,
	[MAXM86161_DT_LED_RANGE_62MA] = 62000U,
	[MAXM86161_DT_LED_RANGE_93MA] = 93000U,
	[MAXM86161_DT_LED_RANGE_124MA] = 124000U,
};

/*
 * Defines limits for valid sample burst counts given a burst rate and sample rate.
 * Described in page 50 of the MAXM86161 datasheet. -1 indicates that the burst rate is disabled.
 */
static const int8_t sample_burst_count[MAXM86161_SAMPLE_RATE_COUNT][MAXM86161_BURST_RATE_COUNT] = {
	[MAXM86161_DT_24p995SPS_1PPS]	= {1, -1, -1, -1},
	[MAXM86161_DT_50p027SPS_1PPS]	= {2, 0, -1, -1},
	[MAXM86161_DT_84p021SPS_1PPS]	= {3, 1, -1, -1},
	[MAXM86161_DT_99p902SPS_1PPS]	= {3, 1, -1, -1},
	[MAXM86161_DT_199p805SPS_1PPS]	= {4, 2, 0, -1},
	[MAXM86161_DT_399p610SPS_1PPS]	= {5, 3, 1, -1},
	[MAXM86161_DT_24p995SPS_2PPS]	= {1, -1, -1, -1},
	[MAXM86161_DT_50p027SPS_2PPS]	= {2, 0, -1, -1},
	[MAXM86161_DT_84p021SPS_2PPS]	= {3, 1, -1, -1},
	[MAXM86161_DT_99p902SPS_2PPS]	= {3, 1, -1, -1},
	[MAXM86161_DT_8SPS_1PPS]	= {-1, -1, -1, -1},
	[MAXM86161_DT_16SPS_1PPS]	= {0, -1, -1, -1},
	[MAXM86161_DT_32SPS_1PPS]	= {1, -1, -1, -1},
	[MAXM86161_DT_64SPS_1PPS]	= {2, 0, -1, -1},
	[MAXM86161_DT_128SPS_1PPS]	= {3, 1, 0, -1},
	[MAXM86161_DT_256SPS_1PPS]	= {4, 2, 1, -1},
	[MAXM86161_DT_512SPS_1PPS]	= {5, 3, 2, -1},
	[MAXM86161_DT_1024SPS_1PPS]	= {6, 4, 3, 0},
	[MAXM86161_DT_2048SPS_1PPS]	= {7, 5, 4, 1},
	[MAXM86161_DT_4096SPS_1PPS]	= {7, 6, 5, 2},
};

static int maxm86161_update_odr_cb(const struct device *dev, enum sensor_channel channel,
				   enum sensor_attribute attr, const struct sensor_value *val);

static int maxm86161_update_watermark_cb(const struct device *dev, enum sensor_channel channel,
					 enum sensor_attribute attr,
					 const struct sensor_value *val);

static int maxm86161_reset_regs(const struct device *dev);

static int maxm86161_reset_cb(const struct device *dev, enum sensor_channel channel,
			      enum sensor_attribute attr, const struct sensor_value *val);

static int maxm86161_prep_reset(const struct device *dev, enum sensor_channel channel,
				enum sensor_attribute attr, struct sensor_value *val);

static int maxm86161_update_led_state_cb(const struct device *dev,
					 enum sensor_channel channel,
					 enum sensor_attribute attr,
					 const struct sensor_value *val);

static int maxm86161_prep_watermark(const struct device *dev, enum sensor_channel channel,
				    enum sensor_attribute attr, struct sensor_value *val);

static int maxm86161_prep_burst_en(const struct device *dev, enum sensor_channel channel,
				     enum sensor_attribute attr, struct sensor_value *val);

static int maxm86161_prep_pd_bias(const struct device *dev, enum sensor_channel channel,
				  enum sensor_attribute attr, struct sensor_value *val);

static int maxm86161_prep_led_seq(const struct device *dev, enum sensor_channel channel,
				  enum sensor_attribute attr, struct sensor_value *val);

static int maxm86161_get_watermark(const struct device *dev, enum sensor_channel channel,
				   enum sensor_attribute attr, struct sensor_value *val);

/*
 * Attribute descriptor table, searched by maxm86161_attr_search(). Attribute
 * values are written as the raw register field, which for a field with
 * MAXM86161_DT_* codes is the code, unless the entry has a set_prep that
 * encodes them. An entry whose codes select a quantity has a decode table and
 * reads back that quantity, such as the sample rate in Hz for
 * SENSOR_ATTR_SAMPLING_FREQUENCY. Other entries read back the value written,
 * using the get_callback of an entry whose set_prep encodes it.
 */
static const struct maxm86161_attr_desc maxm86161_attr_table[] = {
	{.attr = (int)SENSOR_ATTR_MAXM86161_FIFO_WATERMARK, .reg = MAXM86161_REG_FIFO_CONFIG1,
	 .mask = MAXM86161_MSK_FIFO_A_FULL, .set_prep = maxm86161_prep_watermark,
	 .set_callback = maxm86161_update_watermark_cb, .get_callback = maxm86161_get_watermark},
	{.attr = (int)SENSOR_ATTR_MAXM86161_FIFO_FLUSH, .reg = MAXM86161_REG_FIFO_CONFIG2,
	 .mask = MAXM86161_MSK_FIFO_FLUSH, .flags = MAXM86161_ATTR_FLAG_WR_ONLY},
	{.attr = (int)SENSOR_ATTR_MAXM86161_FIFO_A_FULL_TYPE, .reg = MAXM86161_REG_FIFO_CONFIG2,
	 .mask = MAXM86161_MSK_FIFO_A_FULL_TYPE},
	{.attr = (int)SENSOR_ATTR_MAXM86161_FIFO_ROLLOVER, .reg = MAXM86161_REG_FIFO_CONFIG2,
	 .mask = MAXM86161_MSK_FIFO_ROLLOVER},
	{.attr = (int)SENSOR_ATTR_MAXM86161_LOW_POWER_MODE, .reg = MAXM86161_REG_SYSTEM_CONTROL,
	 .mask = MAXM86161_MSK_SYSTEM_CONTROL_LP_MODE},
	{.attr = (int)SENSOR_ATTR_MAXM86161_RESET, .reg = MAXM86161_REG_SYSTEM_CONTROL,
	 .mask = MAXM86161_MSK_SYSTEM_CONTROL_RESET, .set_prep = maxm86161_prep_reset,
	 .set_callback = maxm86161_reset_cb},
	{.attr = (int)SENSOR_ATTR_MAXM86161_TIME_STAMP_ENABLE,
	 .reg = MAXM86161_REG_PPG_SYNC_CONTROL,
	 .mask = MAXM86161_MSK_PPG_SYNC_CONTROL_TIME_STAMP_EN},
	{.attr = (int)SENSOR_ATTR_MAXM86161_DAC_CODE_CHANGE_TAG_ENABLE,
	 .reg = MAXM86161_REG_PPG_SYNC_CONTROL,
	 .mask = MAXM86161_MSK_PPG_SYNC_CONTROL_DAC_CODE_CHG_TAG},
	{.attr = (int)SENSOR_ATTR_MAXM86161_SW_FORCE_SYNC_ENABLE,
	 .reg = MAXM86161_REG_PPG_SYNC_CONTROL,
	 .mask = MAXM86161_MSK_PPG_SYNC_CONTROL_SW_FORCE_SYNC},
	{.attr = (int)SENSOR_ATTR_MAXM86161_ALC_DISABLE, .reg = MAXM86161_REG_PPG_CONFIG1,
	 .mask = MAXM86161_MSK_PPG_CONFIG1_ALC_DISABLE},
	{.attr = (int)SENSOR_ATTR_MAXM86161_ADD_OFFSET_ENABLE, .reg = MAXM86161_REG_PPG_CONFIG1,
	 .mask = MAXM86161_MSK_PPG_CONFIG1_ADD_OFFSET},
	{.attr = (int)SENSOR_ATTR_MAXM86161_ADC_RANGE, .reg = MAXM86161_REG_PPG_CONFIG1,
	 .mask = MAXM86161_MSK_PPG_CONFIG1_PPG1_ADC_RGE, MAXM86161_ATTR_DECODE(adc_range_pa)},
	{.attr = (int)SENSOR_ATTR_MAXM86161_LED_INTEGRATION_TIME, .reg = MAXM86161_REG_PPG_CONFIG1,
	 .mask = MAXM86161_MSK_PPG_CONFIG1_PPG_TINT, MAXM86161_ATTR_DECODE(integration_time_ns)},
	{.attr = SENSOR_ATTR_SAMPLING_FREQUENCY, .reg = MAXM86161_REG_PPG_CONFIG2,
	 .mask = MAXM86161_MSK_PPG_CONFIG2_PPG_SR, .set_callback = maxm86161_update_odr_cb,
	 MAXM86161_ATTR_DECODE(sample_rate_mhz)},
	{.attr = (int)SENSOR_ATTR_MAXM86161_SAMPLE_AVERAGING, .reg = MAXM86161_REG_PPG_CONFIG2,
	 .mask = MAXM86161_MSK_PPG_CONFIG2_SMP_AVE, .set_callback = maxm86161_update_odr_cb,
	 MAXM86161_ATTR_DECODE(sample_avg_milli)},
	{.attr = (int)SENSOR_ATTR_MAXM86161_LED_SETTLING_TIME, .reg = MAXM86161_REG_PPG_CONFIG3,
	 .mask = MAXM86161_MSK_PPG_CONFIG3_LED_SETLNG, MAXM86161_ATTR_DECODE(led_settling_ns)},
	{.attr = (int)SENSOR_ATTR_MAXM86161_DIGITAL_FILTER_SELECT, .reg = MAXM86161_REG_PPG_CONFIG3,
	 .mask = MAXM86161_MSK_PPG_CONFIG3_DIG_FILT_SEL},
	{.attr = (int)SENSOR_ATTR_MAXM86161_BURST_RATE, .reg = MAXM86161_REG_PPG_CONFIG3,
	 .mask = MAXM86161_MSK_PPG_CONFIG3_BURST_RATE, MAXM86161_ATTR_DECODE(burst_rate_mhz)},
	{.attr = (int)SENSOR_ATTR_MAXM86161_BURST_ENABLE, .reg = MAXM86161_REG_PPG_CONFIG3,
	 .mask = MAXM86161_MSK_PPG_CONFIG3_BURST_EN, .set_prep = maxm86161_prep_burst_en},
	{.attr = (int)SENSOR_ATTR_MAXM86161_PROX_INT_THRESHOLD,
	 .reg = MAXM86161_REG_PPG_PROX_INT_THRESH, .mask = MAXM86161_MSK_PPG_PROX_INT_THRESH},
	{.attr = (int)SENSOR_ATTR_MAXM86161_PHOTODIODE_BIAS, .reg = MAXM86161_REG_PPG_PD_BIAS,
	 .mask = MAXM86161_MSK_PPG_PD_BIAS, .set_prep = maxm86161_prep_pd_bias},
	{.attr = (int)SENSOR_ATTR_MAXM86161_LED_SEQUENCE_1, .reg = MAXM86161_REG_LED_SEQ_REG1,
	 .mask = MAXM86161_MSK_LED_SEQ_ODD, .set_prep = maxm86161_prep_led_seq,
	 .set_callback = maxm86161_update_led_state_cb},
	{.attr = (int)SENSOR_ATTR_MAXM86161_LED_SEQUENCE_2, .reg = MAXM86161_REG_LED_SEQ_REG1,
	 .mask = MAXM86161_MSK_LED_SEQ_EVEN, .set_prep = maxm86161_prep_led_seq,
	 .set_callback = maxm86161_update_led_state_cb},
	{.attr = (int)SENSOR_ATTR_MAXM86161_LED_SEQUENCE_3, .reg = MAXM86161_REG_LED_SEQ_REG2,
	 .mask = MAXM86161_MSK_LED_SEQ_ODD, .set_prep = maxm86161_prep_led_seq,
	 .set_callback = maxm86161_update_led_state_cb},
	{.attr = (int)SENSOR_ATTR_MAXM86161_LED_SEQUENCE_4, .reg = MAXM86161_REG_LED_SEQ_REG2,
	 .mask = MAXM86161_MSK_LED_SEQ_EVEN, .set_prep = maxm86161_prep_led_seq,
	 .set_callback = maxm86161_update_led_state_cb},
	{.attr = (int)SENSOR_ATTR_MAXM86161_LED_SEQUENCE_5, .reg = MAXM86161_REG_LED_SEQ_REG3,
	 .mask = MAXM86161_MSK_LED_SEQ_ODD, .set_prep = maxm86161_prep_led_seq,
	 .set_callback = maxm86161_update_led_state_cb},
	{.attr = (int)SENSOR_ATTR_MAXM86161_LED_SEQUENCE_6, .reg = MAXM86161_REG_LED_SEQ_REG3,
	 .mask = MAXM86161_MSK_LED_SEQ_EVEN, .set_prep = maxm86161_prep_led_seq,
	 .set_callback = maxm86161_update_led_state_cb},
	{.attr = (int)SENSOR_ATTR_MAXM86161_LED1_GREEN_CURRENT, .reg = MAXM86161_REG_LED1_PA,
	 .mask = MAXM86161_MSK_LED_PA},
	{.attr = (int)SENSOR_ATTR_MAXM86161_LED2_IR_CURRENT, .reg = MAXM86161_REG_LED2_PA,
	 .mask = MAXM86161_MSK_LED_PA},
	{.attr = (int)SENSOR_ATTR_MAXM86161_LED3_RED_CURRENT, .reg = MAXM86161_REG_LED3_PA,
	 .mask = MAXM86161_MSK_LED_PA},
	{.attr = (int)SENSOR_ATTR_MAXM86161_PILOT_ON_GREEN_LED_CURRENT,
	 .reg = MAXM86161_REG_LED_PILOT_PA, .mask = MAXM86161_MSK_LED_PA},
	{.attr = (int)SENSOR_ATTR_MAXM86161_LED1_GREEN_CURRENT_RANGE,
	 .reg = MAXM86161_REG_LED_RANGE_1, .mask = MAXM86161_MSK_LED_RANGE1_LED1_RGE,
	 MAXM86161_ATTR_DECODE(led_range_ua)},
	{.attr = (int)SENSOR_ATTR_MAXM86161_LED2_IR_CURRENT_RANGE, .reg = MAXM86161_REG_LED_RANGE_1,
	 .mask = MAXM86161_MSK_LED_RANGE1_LED2_RGE, MAXM86161_ATTR_DECODE(led_range_ua)},
	{.attr = (int)SENSOR_ATTR_MAXM86161_LED3_RED_CURRENT_RANGE,
	 .reg = MAXM86161_REG_LED_RANGE_1, .mask = MAXM86161_MSK_LED_RANGE1_LED3_RGE,
	 MAXM86161_ATTR_DECODE(led_range_ua)},
	{.attr = (int)SENSOR_ATTR_MAXM86161_DAC_CALIBRATION, .reg = MAXM86161_REG_DAC_CALIBRATION,
	 .mask = MAXM86161_MSK_DAC_START_CAL},
	{.attr = (int)SENSOR_ATTR_MAXM86161_STATUS1, .reg = MAXM86161_REG_INT_STATUS1,
	 .mask = MAXM86161_MSK_INT_STATUS1, .flags = MAXM86161_ATTR_FLAG_RD_ONLY},
	{.attr = (int)SENSOR_ATTR_MAXM86161_SHA_DONE, .reg = MAXM86161_REG_INT_STATUS2,
	 .mask = MAXM86161_MSK_INT_STATUS2_SHA_DONE, .flags = MAXM86161_ATTR_FLAG_RD_ONLY},
	{.attr = SENSOR_ATTR_CHIP_ID, .reg = MAXM86161_REG_PART_ID,
	 .mask = MAXM86161_MSK_PART_ID_PART_ID, .flags = MAXM86161_ATTR_FLAG_RD_ONLY},
	{.attr = (int)SENSOR_ATTR_MAXM86161_FIFO_OVERFLOW_COUNT,
	 .reg = MAXM86161_REG_FIFO_OVF_COUNTER, .mask = MAXM86161_MSK_FIFO_OVF_COUNTER,
	 .flags = MAXM86161_ATTR_FLAG_RD_ONLY},
	{.attr = (int)SENSOR_ATTR_MAXM86161_FIFO_DATA_COUNT, .reg = MAXM86161_REG_FIFO_DATA_COUNTER,
	 .mask = MAXM86161_MSK_FIFO_DATA_COUNT, .flags = MAXM86161_ATTR_FLAG_RD_ONLY},
};

static inline const struct i2c_dt_spec *get_i2c_spec(const struct device *dev)
{
	const struct maxm86161_config *dcfg = dev->config;

	return &dcfg->i2c;
}

static inline uint16_t maxm86161_odr_hz(uint8_t ppg_sr, uint8_t smp_avg)
{
	return DIV_ROUND_CLOSEST(sample_rate_mhz[ppg_sr], MAXM86161_MHZ_TO_HZ_SCALE) /
	       (sample_avg_milli[smp_avg] / MAXM86161_MHZ_TO_HZ_SCALE);
}

static int maxm86161_update_odr_cb(const struct device *dev, enum sensor_channel channel,
				   enum sensor_attribute attr, const struct sensor_value *val)
{
	struct maxm86161_data *data = dev->data;
	uint8_t reg_val;
	uint8_t ppg_sr, smp_avg;
	int ret;

	ARG_UNUSED(channel);
	ARG_UNUSED(attr);
	ARG_UNUSED(val);

	ret = i2c_reg_read_byte_dt(get_i2c_spec(dev), MAXM86161_REG_PPG_CONFIG2, &reg_val);
	if (ret) {
		return ret;
	}

	ppg_sr = FIELD_GET(MAXM86161_MSK_PPG_CONFIG2_PPG_SR, reg_val);
	smp_avg = FIELD_GET(MAXM86161_MSK_PPG_CONFIG2_SMP_AVE, reg_val);

	if (ppg_sr >= MAXM86161_SAMPLE_RATE_COUNT) {
		LOG_ERR("Reserved PPG_SR code %u", ppg_sr);
		return -EIO;
	}

	data->odr = maxm86161_odr_hz(ppg_sr, smp_avg);

	return 0;
}

/*
 * RESET self-clears when the reset sequence completes. A read error is retried,
 * since the device may not respond while it resets.
 */
static int maxm86161_wait_reset_done(const struct device *dev)
{
	uint8_t reg_val;
	int ret = 0;

	for (uint8_t i = 0; i < MAXM86161_RESET_POLL_COUNT; i++) {
		k_msleep(MAXM86161_RESET_POLL_INTERVAL_MS);

		ret = i2c_reg_read_byte_dt(get_i2c_spec(dev), MAXM86161_REG_SYSTEM_CONTROL,
					   &reg_val);
		if (ret == 0 && (reg_val & MAXM86161_MSK_SYSTEM_CONTROL_RESET) == 0U) {
			return 0;
		}
	}

	if (ret == 0) {
		ret = -ETIMEDOUT;
	}

	LOG_ERR("Reset did not complete: %d", ret);

	return ret;
}

static inline int maxm86161_reset_cb(const struct device *dev, enum sensor_channel channel,
			      enum sensor_attribute attr, const struct sensor_value *val)
{
	int ret;

	ARG_UNUSED(channel);
	ARG_UNUSED(attr);
	ARG_UNUSED(val);

	ret = maxm86161_wait_reset_done(dev);
	if (ret != 0) {
		return ret;
	}

	ret = maxm86161_reset_regs(dev);
	if (ret != 0) {
		return ret;
	}

#ifdef CONFIG_SENSOR_MAXM86161_TRIGGER
		return maxm86161_restore_interrupts(dev);
#endif /* CONFIG_SENSOR_MAXM86161_TRIGGER */

	return 0;
}

static void maxm86161_update_fifo_data_map(const struct device *dev, uint8_t seq_idx,
					   uint8_t exposure_type)
{
	struct maxm86161_data *ddata = dev->data;
	uint8_t prev = ddata->led_state.map[seq_idx];

	/* Undo the previous contribution of this sequence slot, if any. */
	if (prev != MAXM86161_EXPOSURE_NONE) {
		ddata->led_state.chan_pos[prev] = MAXM86161_LED_STATE_POS_NONE;
		ddata->led_state.num_active_channels--;
	}

	ddata->led_state.map[seq_idx] = exposure_type;

	if (exposure_type == MAXM86161_EXPOSURE_NONE) {
		return;
	}

	ddata->led_state.chan_pos[exposure_type] = (int8_t)seq_idx;
	ddata->led_state.num_active_channels++;
}

/*
 * Build the FIFO data map from the statically configured LED sequence. All
 * channel positions start as "none" so that channels whose exposure is not part
 * of the sequence are reported as uninitialized by the fetch/get guards.
 */
static void maxm86161_init_led_state(const struct device *dev)
{
	const struct maxm86161_config *dcfg = dev->config;
	struct maxm86161_data *ddata = dev->data;

	memset(ddata->led_state.map, MAXM86161_EXPOSURE_NONE, sizeof(ddata->led_state.map));
	for (size_t i = 0; i < ARRAY_SIZE(ddata->led_state.chan_pos); i++) {
		ddata->led_state.chan_pos[i] = MAXM86161_LED_STATE_POS_NONE;
	}
	ddata->led_state.num_active_channels = 0;

	for (uint8_t slot = 0; slot < MAXM86161_LED_SEQ_COUNT; slot++) {
		maxm86161_update_fifo_data_map(dev, slot, dcfg->led_cfg.led_seq[slot]);
	}
}

static int maxm86161_update_led_state_cb(const struct device *dev, enum sensor_channel channel,
					 enum sensor_attribute attr, const struct sensor_value *val)
{
	ARG_UNUSED(channel);

	maxm86161_update_fifo_data_map(dev, (int)attr - SENSOR_ATTR_MAXM86161_LED_SEQUENCE_1,
				       (uint8_t)val->val1);

	return 0;
}

static const struct maxm86161_attr_desc *maxm86161_attr_search(enum sensor_attribute attr)
{
	for (size_t i = 0; i < ARRAY_SIZE(maxm86161_attr_table); i++) {
		if (maxm86161_attr_table[i].attr == attr) {
			return &maxm86161_attr_table[i];
		}
	}

	return NULL;
}

static inline uint8_t maxm86161_watermark_to_afull(uint8_t watermark)
{
	if (watermark == 0) {
		return 0;
	}

	return CLAMP(MAXM86161_FIFO_DEPTH - watermark, 1, MAXM86161_FIFO_WMARK_MAX);
}

/* Inverse of maxm86161_watermark_to_afull() for watermarks 0 to MAXM86161_FIFO_WMARK_MAX. */
static inline uint8_t maxm86161_afull_to_watermark(uint8_t afull)
{
	if (afull == 0) {
		return 0;
	}

	return MAXM86161_FIFO_DEPTH - afull;
}

/* Reject a reset while streaming: it clears the watermark interrupt the stream waits on. */
static int maxm86161_prep_reset(const struct device *dev, enum sensor_channel channel,
				enum sensor_attribute attr, struct sensor_value *val)
{
	ARG_UNUSED(channel);
	ARG_UNUSED(attr);
	ARG_UNUSED(val);

	/* reject any val input that is not 1 (true) */
	if (val->val1 != 1) {
		return -EINVAL;
	}

#ifdef CONFIG_SENSOR_MAXM86161_STREAM
	struct maxm86161_data *data = dev->data;

	if (atomic_test_bit(&data->stream_mode, 0)) {
		LOG_WRN("Reset rejected: a stream is active");
		return -EBUSY;
	}
#else
	ARG_UNUSED(dev);
#endif /* CONFIG_SENSOR_MAXM86161_STREAM */

	return 0;
}

static int maxm86161_prep_watermark(const struct device *dev, enum sensor_channel channel,
				    enum sensor_attribute attr, struct sensor_value *val)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(channel);
	ARG_UNUSED(attr);

	if (val->val1 < 0 || val->val1 > MAXM86161_FIFO_WMARK_MAX) {
		LOG_ERR("Invalid FIFO watermark %d", val->val1);
		return -EINVAL;
	}

	val->val1 = maxm86161_watermark_to_afull(val->val1);

	return 0;
}

static int maxm86161_get_watermark(const struct device *dev, enum sensor_channel channel,
				   enum sensor_attribute attr, struct sensor_value *val)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(channel);
	ARG_UNUSED(attr);

	val->val1 = maxm86161_afull_to_watermark(val->val1);

	return 0;
}

/* val is the watermark in samples, validated by maxm86161_prep_watermark() */
static int maxm86161_update_watermark_cb(const struct device *dev, enum sensor_channel channel,
					 enum sensor_attribute attr,
					 const struct sensor_value *val)
{
	struct maxm86161_data *data = dev->data;

	ARG_UNUSED(channel);
	ARG_UNUSED(attr);

	data->watermark_samples = (uint8_t)val->val1;

	return 0;
}

static inline int8_t maxm86161_check_valid_burst_ave(uint8_t sample_rate_code,
						     uint8_t burst_rate_code)
{
	if (sample_rate_code >= MAXM86161_SAMPLE_RATE_COUNT ||
	    burst_rate_code >= MAXM86161_BURST_RATE_COUNT) {
		return -1;
	}

	return sample_burst_count[sample_rate_code][burst_rate_code];
}

static int maxm86161_prep_burst_en(const struct device *dev, enum sensor_channel channel,
				     enum sensor_attribute attr, struct sensor_value *val)
{
	uint8_t sample_rate_code, burst_rate_code;
	int ret;

	ARG_UNUSED(channel);
	ARG_UNUSED(attr);
	ARG_UNUSED(val);

	ret = i2c_reg_read_byte_dt(get_i2c_spec(dev), MAXM86161_REG_PPG_CONFIG2, &sample_rate_code);
	if (ret) {
		return ret;
	}

	sample_rate_code = FIELD_GET(MAXM86161_MSK_PPG_CONFIG2_PPG_SR, sample_rate_code);

	ret = i2c_reg_read_byte_dt(get_i2c_spec(dev), MAXM86161_REG_PPG_CONFIG3, &burst_rate_code);
	if (ret) {
		return ret;
	}

	burst_rate_code = FIELD_GET(MAXM86161_MSK_PPG_CONFIG3_BURST_RATE, burst_rate_code);

	if (val->val1 != 0 &&
	    maxm86161_check_valid_burst_ave(sample_rate_code, burst_rate_code) < 0) {
		LOG_ERR("Cannot enable burst rate with current sample and burst rate.");
		return -EINVAL;
	}

	return 0;
}

static int maxm86161_prep_pd_bias(const struct device *dev, enum sensor_channel channel,
				  enum sensor_attribute attr, struct sensor_value *val)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(channel);
	ARG_UNUSED(attr);

	switch (val->val1) {
	case MAXM86161_DT_PD_BIAS_0PF_TO_65PF:
	case MAXM86161_DT_PD_BIAS_65PF_TO_130PF:
	case MAXM86161_DT_PD_BIAS_130PF_TO_260PF:
	case MAXM86161_DT_PD_BIAS_260PF_TO_520PF:
		return 0;
	default:
		LOG_ERR("Invalid photodiode bias code %d", val->val1);
		return -EINVAL;
	}
}

static int maxm86161_prep_led_seq(const struct device *dev, enum sensor_channel channel,
				  enum sensor_attribute attr, struct sensor_value *val)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(channel);
	ARG_UNUSED(attr);

	switch (val->val1) {
	case MAXM86161_EXPOSURE_NONE:
	case MAXM86161_EXPOSURE_LED1_GREEN:
	case MAXM86161_EXPOSURE_LED2_IR:
	case MAXM86161_EXPOSURE_LED3_RED:
	case MAXM86161_EXPOSURE_PILOT_ON_GREEN:
	case MAXM86161_EXPOSURE_AMBIENT_LIGHT:
		return 0;
	default:
		LOG_ERR("Invalid LED sequence exposure code %d", val->val1);
		return -EINVAL;
	}
}

static int maxm86161_attr_set(const struct device *dev, enum sensor_channel channel,
			      enum sensor_attribute attr, const struct sensor_value *val)
{
	const struct maxm86161_attr_desc *attr_desc = maxm86161_attr_search(attr);
	struct sensor_value sensor_val;
	size_t max_value;
	uint8_t reg_val;
	int ret;

	if (val == NULL) {
		return -EINVAL;
	}

	sensor_val = *val;

	if ((int)channel != SENSOR_CHAN_MAXM86161_PPG) {
		LOG_ERR("Channel can only be PPG");
		return -ENOTSUP;
	}

	if (!attr_desc) {
		LOG_ERR("Attribute could not be found");
		return -ENOTSUP;
	}

	if (attr_desc->flags & MAXM86161_ATTR_FLAG_RD_ONLY) {
		LOG_ERR("Cannot write a read-only attribute");
		return -ENOTSUP;
	}

	max_value = FIELD_GET(attr_desc->mask, attr_desc->mask);

	/* use prep function if available to encode/validate input */
	if (attr_desc->set_prep != NULL) {
		ret = attr_desc->set_prep(dev, channel, attr, &sensor_val);
		if (ret) {
			return ret;
		}
	}

	if (sensor_val.val1 < 0 || sensor_val.val1 > max_value ||
	    (attr_desc->code_milli != NULL && sensor_val.val1 >= attr_desc->code_count)) {
		LOG_ERR("Invalid val %d out of range", sensor_val.val1);
		return -EINVAL;
	}

	reg_val = (uint8_t)sensor_val.val1;

	/* write as a whole register or as an update */
	if (max_value == UINT8_MAX) {
		ret = i2c_reg_write_byte_dt(get_i2c_spec(dev), attr_desc->reg, reg_val);
		if (ret) {
			LOG_ERR("Error in writing to register %d: %d", attr_desc->reg, ret);
			return ret;
		}
	} else {
		ret = i2c_reg_update_byte_dt(get_i2c_spec(dev), attr_desc->reg, attr_desc->mask,
					     FIELD_PREP(attr_desc->mask, reg_val));
		if (ret) {
			LOG_ERR("Error in updating register %d: %d", attr_desc->reg, ret);
			return ret;
		}
	}

	/* Post-process the successful write (e.g. refresh cached ODR) */
	if (attr_desc->set_callback) {
		ret = attr_desc->set_callback(dev, channel, attr, val);
		if (ret) {
			LOG_ERR("Post-set callback failed for register %d: %d",
				attr_desc->reg, ret);
			return ret;
		}
	}

	return 0;
}

static int maxm86161_attr_get(const struct device *dev, enum sensor_channel channel,
			      enum sensor_attribute attr, struct sensor_value *val)
{
	const struct maxm86161_attr_desc *attr_desc = maxm86161_attr_search(attr);
	size_t max_value;
	uint8_t reg_val;
	int ret;

	if ((int)channel != SENSOR_CHAN_MAXM86161_PPG) {
		LOG_ERR("Channel can only be PPG");
		return -ENOTSUP;
	}

	if (!attr_desc) {
		LOG_ERR("Attribute could not be found");
		return -ENOTSUP;
	}

	if (attr_desc->flags & MAXM86161_ATTR_FLAG_WR_ONLY) {
		LOG_ERR("Cannot read a write-only attribute");
		return -ENOTSUP;
	}

	max_value = FIELD_GET(attr_desc->mask, attr_desc->mask);

	ret = i2c_reg_read_byte_dt(get_i2c_spec(dev), attr_desc->reg, &reg_val);
	if (ret) {
		LOG_ERR("Error in reading register %d: %d", attr_desc->reg, ret);
		return ret;
	}

	/* if attribute is a bitmasked value in a register, get only that value */
	if (max_value != UINT8_MAX) {
		reg_val = FIELD_GET(attr_desc->mask, reg_val);
	}

	/* Decode a code into the quantity it selects */
	if (attr_desc->code_milli != NULL) {
		if (reg_val >= attr_desc->code_count) {
			LOG_ERR("Reserved code %u in register %d", reg_val, attr_desc->reg);
			return -EIO;
		}

		return sensor_value_from_milli(val, attr_desc->code_milli[reg_val]);
	}

	val->val1 = reg_val;
	val->val2 = 0;

	/* Decode the raw field into the attribute's units */
	if (attr_desc->get_callback != NULL) {
		return attr_desc->get_callback(dev, channel, attr, val);
	}

	return 0;
}

static int maxm86161_start_die_temp_meas(const struct device *dev)
{
	return i2c_reg_write_byte_dt(get_i2c_spec(dev), MAXM86161_REG_DIE_TEMP_CONFIG, true);
}

/* Run one die temperature conversion and wait for its result. */
static int maxm86161_measure_die_temp(const struct device *dev)
{
	int ret;

	ret = maxm86161_start_die_temp_meas(dev);
	if (ret < 0) {
		return ret;
	}

	k_msleep(MAXM86161_TEMP_CONV_TIME_MS);

	return 0;
}

static int maxm86161_fetch_die_temp(const struct device *dev)
{
	struct maxm86161_data *ddata = dev->data;
	int ret = 0;
	uint8_t temp_raw[2] = {0};
	int32_t temp_micro;

	ret = maxm86161_measure_die_temp(dev);
	if (ret) {
		LOG_ERR("Could not get die temp: %d", ret);
		return ret;
	}

	ret = i2c_burst_read_dt(get_i2c_spec(dev), MAXM86161_REG_DIE_TEMP_INTEGER, temp_raw,
				sizeof(temp_raw));
	if (ret < 0) {
		return ret;
	}

	/* TEMP_INT is two's complement; TEMP_FRAC adds a positive fraction to it */
	temp_micro = (int32_t)(int8_t)temp_raw[0] * 1000000 +
		     (int32_t)FIELD_GET(MAXM86161_MSK_DIE_TEMP_FRACTION_TEMP_FRAC, temp_raw[1]) *
			     MAXM86161_TEMP_FRAC_SCALE;

	return sensor_value_from_micro(&ddata->temp_val, temp_micro);
}

/* Store one FIFO entry in the sequence slot named by its tag. */
static void maxm86161_store_fifo_entry(struct maxm86161_data *ddata, uint32_t entry)
{
	uint32_t fifo_data = FIELD_GET(MAXM86161_FIFO_DATA_MASK, entry);
	uint8_t tag = FIELD_GET(MAXM86161_FIFO_TAG_MASK, entry);

	/*
	 * Timestamps carry no exposure data, and an exposure whose tag was
	 * replaced by the DAC code change tag cannot be attributed to a slot.
	 */
	if (tag == MAXM86161_FIFO_TAG_TIMESTAMP || tag == MAXM86161_FIFO_TAG_SUB_DAC) {
		return;
	}

	if (tag >= MAXM86161_FIFO_TAG_LEDC1 && tag <= MAXM86161_FIFO_TAG_LEDC6) {
		ddata->led_state.raw[tag - MAXM86161_FIFO_TAG_LEDC1] = fifo_data;
	} else if (tag >= MAXM86161_FIFO_TAG_LEDC1_PF && tag <= MAXM86161_FIFO_TAG_LEDC3_PF) {
		ddata->led_state.raw[tag - MAXM86161_FIFO_TAG_LEDC1_PF] = fifo_data;
	} else if (ddata->prox_attr.enabled && tag == MAXM86161_FIFO_TAG_PROX) {
		ddata->led_state.prox_raw = fifo_data;
	} else {
		LOG_WRN("Unexpected FIFO tag 0x%02x", tag);
	}
}

/*
 * Drain the FIFO so that each sequence slot holds its newest sample. Reading
 * only FIFO_DATA_COUNTER entries avoids popping an empty FIFO.
 */
static int maxm86161_fetch_fifo(const struct device *dev)
{
	struct maxm86161_data *ddata = dev->data;
	uint8_t buf[MAXM86161_MAX_NUM_CHANNELS * MAXM86161_FIFO_SAMPLE_SIZE];
	uint8_t count;
	int ret;

	ret = i2c_reg_read_byte_dt(get_i2c_spec(dev), MAXM86161_REG_FIFO_DATA_COUNTER, &count);
	if (ret) {
		return ret;
	}

	if (count == 0) {
		return -ENODATA;
	}

	while (count > 0) {
		uint8_t chunk = MIN(count, MAXM86161_MAX_NUM_CHANNELS);

		ret = i2c_burst_read_dt(get_i2c_spec(dev), MAXM86161_REG_FIFO_DATA_REGISTER, buf,
					chunk * MAXM86161_FIFO_SAMPLE_SIZE);
		if (ret) {
			return ret;
		}

		for (uint8_t i = 0; i < chunk; i++) {
			uint32_t entry = sys_get_be24(&buf[i * MAXM86161_FIFO_SAMPLE_SIZE]);

			maxm86161_store_fifo_entry(ddata, entry);
		}

		count -= chunk;
	}

	return 0;
}

static int maxm86161_sample_fetch(const struct device *dev, enum sensor_channel channel)
{
	struct maxm86161_data *ddata = dev->data;
	int8_t pos = 0;

	switch (channel) {
	case SENSOR_CHAN_ALL: {
		int ret;

		ret = maxm86161_fetch_die_temp(dev);
		if (ret) {
			return ret;
		}

		return maxm86161_fetch_fifo(dev);
	}
	case SENSOR_CHAN_DIE_TEMP:
		return maxm86161_fetch_die_temp(dev);
	case SENSOR_CHAN_GREEN:
		pos = ddata->led_state.chan_pos[MAXM86161_EXPOSURE_LED1_GREEN];
		break;
	case SENSOR_CHAN_IR:
		pos = ddata->led_state.chan_pos[MAXM86161_EXPOSURE_LED2_IR];
		break;
	case SENSOR_CHAN_RED:
		pos = ddata->led_state.chan_pos[MAXM86161_EXPOSURE_LED3_RED];
		break;
	case SENSOR_CHAN_AMBIENT_LIGHT:
		pos = ddata->led_state.chan_pos[MAXM86161_EXPOSURE_AMBIENT_LIGHT];
		break;
	case SENSOR_CHAN_PROX:
		/* Proximity samples are only produced while proximity mode is enabled */
		if (!ddata->prox_attr.enabled) {
			LOG_ERR("Proximity mode is not enabled");
			return -ENODATA;
		}
		return maxm86161_fetch_fifo(dev);
	default:
		LOG_ERR("Channel is not supported to be fetched");
		return -ENOTSUP;
	}

	if (pos < 0) {
		LOG_ERR("Channel %d is not set to be measured", channel);
		return -ENODATA;
	}

	return maxm86161_fetch_fifo(dev);
}

static int maxm86161_channel_get(const struct device *dev, enum sensor_channel channel,
				 struct sensor_value *val)
{
	struct maxm86161_data *ddata = dev->data;
	int8_t pos = 0;

	switch (channel) {
	case SENSOR_CHAN_DIE_TEMP:
		*val = ddata->temp_val;
		return 0;
	case SENSOR_CHAN_GREEN:
		pos = ddata->led_state.chan_pos[MAXM86161_EXPOSURE_LED1_GREEN];
		break;
	case SENSOR_CHAN_IR:
		pos = ddata->led_state.chan_pos[MAXM86161_EXPOSURE_LED2_IR];
		break;
	case SENSOR_CHAN_RED:
		pos = ddata->led_state.chan_pos[MAXM86161_EXPOSURE_LED3_RED];
		break;
	case SENSOR_CHAN_AMBIENT_LIGHT:
		pos = ddata->led_state.chan_pos[MAXM86161_EXPOSURE_AMBIENT_LIGHT];
		break;
	case SENSOR_CHAN_PROX:
		if (!ddata->prox_attr.enabled) {
			LOG_ERR("Proximity mode is not enabled");
			return -ENODATA;
		}
		val->val1 = (int32_t)ddata->led_state.prox_raw;
		val->val2 = 0;
		return 0;
	default:
		LOG_ERR("Channel is not supported to be retrieved");
		return -ENOTSUP;
	}

	if (pos < 0) {
		LOG_ERR("Channel %d is not set to be measured", channel);
		return -ENODATA;
	}

	val->val1 = (int32_t)ddata->led_state.raw[pos];
	val->val2 = 0;

	return 0;
}

static inline int maxm86161_init_odr(const struct device *dev, uint16_t *odr)
{
	const struct maxm86161_config *config = dev->config;
	uint8_t samples_per_sec = config->ppg_cfg.ppg_cfg2.ppg_sr;
	uint8_t averaging = config->ppg_cfg.ppg_cfg2.smp_avg;

	*odr = maxm86161_odr_hz(samples_per_sec, averaging);

	return 0;
}

static int maxm86161_config_fifo(const struct device *dev)
{
	const struct maxm86161_config *dcfg = dev->config;
	struct maxm86161_data *ddata = dev->data;
	uint8_t watermark = maxm86161_watermark_to_afull(dcfg->fifo_cfg.watermark);
	uint8_t reg_val;
	int ret;

	reg_val = FIELD_PREP(MAXM86161_MSK_FIFO_A_FULL, watermark);

	ret = i2c_reg_write_byte_dt(get_i2c_spec(dev), MAXM86161_REG_FIFO_CONFIG1, reg_val);
	if (ret) {
		LOG_ERR("Error configuring FIFO Watermark register: %d", ret);
		return ret;
	}

	ddata->watermark_samples = dcfg->fifo_cfg.watermark;

	reg_val = FIELD_PREP(MAXM86161_MSK_FIFO_A_FULL_TYPE, dcfg->fifo_cfg.a_full_type) |
		  FIELD_PREP(MAXM86161_MSK_FIFO_ROLLOVER, dcfg->fifo_cfg.rollover);

	ret = i2c_reg_write_byte_dt(get_i2c_spec(dev), MAXM86161_REG_FIFO_CONFIG2, reg_val);
	if (ret) {
		LOG_ERR("Error configuring FIFO Config2 register: %d", ret);
		return ret;
	}

	return 0;
}

static int maxm86161_config_ppg_sync(const struct device *dev)
{
	const struct maxm86161_config *dcfg = dev->config;
	uint8_t reg_val;
	int ret;

	reg_val = FIELD_PREP(MAXM86161_MSK_PPG_SYNC_CONTROL_GPIO_CTRL,
			     dcfg->ppg_cfg.sync_ctrl.gpio_ctrl) |
		  FIELD_PREP(MAXM86161_MSK_PPG_SYNC_CONTROL_DAC_CODE_CHG_TAG,
			     dcfg->ppg_cfg.sync_ctrl.dac_code_chg_tag) |
		  FIELD_PREP(MAXM86161_MSK_PPG_SYNC_CONTROL_TIME_STAMP_EN,
			     dcfg->ppg_cfg.sync_ctrl.time_stamp_en);

	ret = i2c_reg_write_byte_dt(get_i2c_spec(dev), MAXM86161_REG_PPG_SYNC_CONTROL, reg_val);
	if (ret) {
		LOG_ERR("Error configuring PPG Sync Control register: %d", ret);
		return ret;
	}

	return 0;
}

static int maxm86161_config_ppg(const struct device *dev)
{
	const struct maxm86161_config *dcfg = dev->config;
	uint8_t reg_val;
	int ret;

	reg_val = FIELD_PREP(MAXM86161_MSK_PPG_CONFIG1_PPG_TINT, dcfg->ppg_cfg.ppg_cfg1.ppg_tint) |
		  FIELD_PREP(MAXM86161_MSK_PPG_CONFIG1_PPG1_ADC_RGE,
			     dcfg->ppg_cfg.ppg_cfg1.ppg1_adc_rge) |
		  FIELD_PREP(MAXM86161_MSK_PPG_CONFIG1_ADD_OFFSET,
			     dcfg->ppg_cfg.ppg_cfg1.add_offset) |
		  FIELD_PREP(MAXM86161_MSK_PPG_CONFIG1_ALC_DISABLE,
			     dcfg->ppg_cfg.ppg_cfg1.alc_disable);

	ret = i2c_reg_write_byte_dt(get_i2c_spec(dev), MAXM86161_REG_PPG_CONFIG1, reg_val);
	if (ret) {
		LOG_ERR("Error configuring PPG Config1 register: %d", ret);
		return ret;
	}

	reg_val = FIELD_PREP(MAXM86161_MSK_PPG_CONFIG2_SMP_AVE, dcfg->ppg_cfg.ppg_cfg2.smp_avg) |
		  FIELD_PREP(MAXM86161_MSK_PPG_CONFIG2_PPG_SR, dcfg->ppg_cfg.ppg_cfg2.ppg_sr);

	ret = i2c_reg_write_byte_dt(get_i2c_spec(dev), MAXM86161_REG_PPG_CONFIG2, reg_val);
	if (ret) {
		LOG_ERR("Error configuring PPG Config2 register: %d", ret);
		return ret;
	}

	reg_val = FIELD_PREP(MAXM86161_MSK_PPG_CONFIG3_BURST_EN, dcfg->ppg_cfg.ppg_cfg3.burst_en) |
		  FIELD_PREP(MAXM86161_MSK_PPG_CONFIG3_BURST_RATE,
			     dcfg->ppg_cfg.ppg_cfg3.burst_rate) |
		  FIELD_PREP(MAXM86161_MSK_PPG_CONFIG3_DIG_FILT_SEL,
			     dcfg->ppg_cfg.ppg_cfg3.dig_filt_sel) |
		  FIELD_PREP(MAXM86161_MSK_PPG_CONFIG3_LED_SETLNG,
			     dcfg->ppg_cfg.ppg_cfg3.led_setlng);

	ret = i2c_reg_write_byte_dt(get_i2c_spec(dev), MAXM86161_REG_PPG_CONFIG3, reg_val);
	if (ret) {
		LOG_ERR("Error configuring PPG Config3 register: %d", ret);
		return ret;
	}

	reg_val = FIELD_PREP(MAXM86161_MSK_PPG_PROX_INT_THRESH, dcfg->ppg_cfg.prox_int_thresh);

	ret = i2c_reg_write_byte_dt(get_i2c_spec(dev), MAXM86161_REG_PPG_PROX_INT_THRESH, reg_val);
	if (ret) {
		LOG_ERR("Error configuring PPG Proximity Threshold register: %d", ret);
		return ret;
	}

	reg_val = FIELD_PREP(MAXM86161_MSK_PPG_PD_BIAS, dcfg->ppg_cfg.pd_bias);

	ret = i2c_reg_write_byte_dt(get_i2c_spec(dev), MAXM86161_REG_PPG_PD_BIAS, reg_val);
	if (ret) {
		LOG_ERR("Error configuring PPG PD Bias register: %d", ret);
		return ret;
	}

	return 0;
}

static int maxm86161_config_picket_fence(const struct device *dev)
{
	const struct maxm86161_config *dcfg = dev->config;
	uint8_t reg_val;
	int ret;

	reg_val = FIELD_PREP(MAXM86161_MSK_PPG_PICKET_FENCE_THRESH_SIGMA,
			     dcfg->pf_cfg.thresh_sigma) |
		  FIELD_PREP(MAXM86161_MSK_PPG_PICKET_FENCE_IIR_INIT_VAL,
			     dcfg->pf_cfg.iir_init_val) |
		  FIELD_PREP(MAXM86161_MSK_PPG_PICKET_FENCE_IIR_TC, dcfg->pf_cfg.iir_tc) |
		  FIELD_PREP(MAXM86161_MSK_PPG_PICKET_FENCE_PF_ORDER, dcfg->pf_cfg.order) |
		  FIELD_PREP(MAXM86161_MSK_PPG_PICKET_FENCE_PF_ENABLE, dcfg->pf_cfg.enable);

	ret = i2c_reg_write_byte_dt(get_i2c_spec(dev), MAXM86161_REG_PPG_PICKET_FENCE, reg_val);
	if (ret) {
		LOG_ERR("Error configuring Picket Fence register: %d", ret);
		return ret;
	}

	return 0;
}

static int maxm86161_config_sys(const struct device *dev)
{
	const struct maxm86161_config *dcfg = dev->config;
	int ret;

	ret = i2c_reg_update_byte_dt(
		get_i2c_spec(dev), MAXM86161_REG_SYSTEM_CONTROL,
		MAXM86161_MSK_SYSTEM_CONTROL_LP_MODE,
		FIELD_PREP(MAXM86161_MSK_SYSTEM_CONTROL_LP_MODE, dcfg->sys_cfg.low_power_mode));
	if (ret) {
		LOG_ERR("Error configuring System Control low power mode: %d", ret);
		return ret;
	}

	ret = i2c_reg_update_byte_dt(
		get_i2c_spec(dev), MAXM86161_REG_SYSTEM_CONTROL,
		MAXM86161_MSK_SYSTEM_CONTROL_SINGLE_PPG,
		FIELD_PREP(MAXM86161_MSK_SYSTEM_CONTROL_SINGLE_PPG, dcfg->sys_cfg.single_ppg));
	if (ret) {
		LOG_ERR("Error configuring System Control single PPG mode: %d", ret);
		return ret;
	}

	return 0;
}

static int maxm86161_config_led(const struct device *dev)
{
	const struct maxm86161_config *dcfg = dev->config;
	uint8_t reg_val;
	int ret;

	reg_val = FIELD_PREP(MAXM86161_MSK_LED_SEQ_ODD, dcfg->led_cfg.led_seq[0]) |
		  FIELD_PREP(MAXM86161_MSK_LED_SEQ_EVEN, dcfg->led_cfg.led_seq[1]);

	ret = i2c_reg_write_byte_dt(get_i2c_spec(dev), MAXM86161_REG_LED_SEQ_REG1, reg_val);
	if (ret) {
		LOG_ERR("Error configuring LED Sequence register 1: %d", ret);
		return ret;
	}

	reg_val = FIELD_PREP(MAXM86161_MSK_LED_SEQ_ODD, dcfg->led_cfg.led_seq[2]) |
		  FIELD_PREP(MAXM86161_MSK_LED_SEQ_EVEN, dcfg->led_cfg.led_seq[3]);

	ret = i2c_reg_write_byte_dt(get_i2c_spec(dev), MAXM86161_REG_LED_SEQ_REG2, reg_val);
	if (ret) {
		LOG_ERR("Error configuring LED Sequence register 2: %d", ret);
		return ret;
	}

	reg_val = FIELD_PREP(MAXM86161_MSK_LED_SEQ_ODD, dcfg->led_cfg.led_seq[4]) |
		  FIELD_PREP(MAXM86161_MSK_LED_SEQ_EVEN, dcfg->led_cfg.led_seq[5]);

	ret = i2c_reg_write_byte_dt(get_i2c_spec(dev), MAXM86161_REG_LED_SEQ_REG3, reg_val);
	if (ret) {
		LOG_ERR("Error configuring LED Sequence register 3: %d", ret);
		return ret;
	}

	reg_val = FIELD_PREP(MAXM86161_MSK_LED_PA, dcfg->led_cfg.led_pa_cfg.led1_pa);

	ret = i2c_reg_write_byte_dt(get_i2c_spec(dev), MAXM86161_REG_LED1_PA, reg_val);
	if (ret) {
		LOG_ERR("Error configuring LED1 pulse amplitude: %d", ret);
		return ret;
	}

	reg_val = FIELD_PREP(MAXM86161_MSK_LED_PA, dcfg->led_cfg.led_pa_cfg.led2_pa);

	ret = i2c_reg_write_byte_dt(get_i2c_spec(dev), MAXM86161_REG_LED2_PA, reg_val);
	if (ret) {
		LOG_ERR("Error configuring LED2 pulse amplitude: %d", ret);
		return ret;
	}

	reg_val = FIELD_PREP(MAXM86161_MSK_LED_PA, dcfg->led_cfg.led_pa_cfg.led3_pa);

	ret = i2c_reg_write_byte_dt(get_i2c_spec(dev), MAXM86161_REG_LED3_PA, reg_val);
	if (ret) {
		LOG_ERR("Error configuring LED3 pulse amplitude: %d", ret);
		return ret;
	}

	reg_val = FIELD_PREP(MAXM86161_MSK_LED_PA, dcfg->led_cfg.led_pa_cfg.led_pilot_pa);

	ret = i2c_reg_write_byte_dt(get_i2c_spec(dev), MAXM86161_REG_LED_PILOT_PA, reg_val);
	if (ret) {
		LOG_ERR("Error configuring LED pilot pulse amplitude: %d", ret);
		return ret;
	}

	reg_val = FIELD_PREP(MAXM86161_MSK_LED_RANGE1_LED1_RGE,
			     dcfg->led_cfg.led_rge_cfg.led1_rge) |
		  FIELD_PREP(MAXM86161_MSK_LED_RANGE1_LED2_RGE,
			     dcfg->led_cfg.led_rge_cfg.led2_rge) |
		  FIELD_PREP(MAXM86161_MSK_LED_RANGE1_LED3_RGE,
			     dcfg->led_cfg.led_rge_cfg.led3_rge);

	ret = i2c_reg_write_byte_dt(get_i2c_spec(dev), MAXM86161_REG_LED_RANGE_1, reg_val);
	if (ret) {
		LOG_ERR("Error configuring LED Range register: %d", ret);
		return ret;
	}

	return 0;
}

static inline int maxm86161_shutdown(const struct device *dev, bool enable)
{
	return i2c_reg_update_byte_dt(get_i2c_spec(dev), MAXM86161_REG_SYSTEM_CONTROL,
				     MAXM86161_MSK_SYSTEM_CONTROL_SHDN,
				     FIELD_PREP(MAXM86161_MSK_SYSTEM_CONTROL_SHDN, enable));
}

static int maxm86161_reset_regs(const struct device *dev)
{
	struct maxm86161_data *data = dev->data;
	int ret;

	/* Initialize output datarate for streaming timestamps */
	maxm86161_init_odr(dev, &data->odr);

	/* Build the FIFO data map from the configured LED sequence */
	maxm86161_init_led_state(dev);

	/* Disable device */
	ret = maxm86161_shutdown(dev, true);
	if (ret) {
		LOG_ERR("Error shutting down device: %d", ret);
		return ret;
	}

	ret = maxm86161_config_fifo(dev);
	if (ret) {
		return ret;
	}

	ret = maxm86161_config_ppg_sync(dev);
	if (ret) {
		return ret;
	}

	ret = maxm86161_config_ppg(dev);
	if (ret) {
		return ret;
	}

	ret = maxm86161_config_picket_fence(dev);
	if (ret) {
		return ret;
	}

	ret = maxm86161_config_sys(dev);
	if (ret) {
		return ret;
	}

	ret = maxm86161_config_led(dev);
	if (ret) {
		return ret;
	}

	/* Re-enable device */
	ret = maxm86161_shutdown(dev, false);
	if (ret) {
		LOG_ERR("Error shutting down device: %d", ret);
		return ret;
	}

	return 0;
}

static int maxm86161_probe(const struct device *dev)
{
	int ret;

	ret = maxm86161_reset_regs(dev);
	if (ret) {
		LOG_ERR("Error initializing registers");
		return ret;
	}

#ifdef CONFIG_SENSOR_MAXM86161_TRIGGER
	ret = maxm86161_init_interrupt(dev);
	if (ret) {
		LOG_ERR("Failed to initialize interrupt: %d", ret);
		return ret;
	}
#endif /* CONFIG_SENSOR_MAXM86161_TRIGGER */

	return 0;
}

static int maxm86161_init(const struct device *dev)
{
	const struct maxm86161_config *dcfg = dev->config;
	uint8_t reg_val;
	int ret;

	if (!i2c_is_ready_dt(&dcfg->i2c)) {
		LOG_ERR_DEVICE_NOT_READY(dev);
		return -ENODEV;
	}

	ret = i2c_reg_read_byte_dt(get_i2c_spec(dev), MAXM86161_REG_PART_ID, &reg_val);
	if (ret) {
		LOG_ERR("Error reading part ID: %d", ret);
		return ret;
	}

	if (reg_val != MAXM86161_PART_ID_VAL) {
		LOG_ERR("Unexpected part ID: 0x%02X (expected 0x%02X)", reg_val,
			MAXM86161_PART_ID_VAL);
		return -ENODEV;
	}

	LOG_INF("MAXM86161 Part ID: 0x%02X", reg_val);

	ret = maxm86161_probe(dev);
	if (ret) {
		return ret;
	}

	return 0;
}

static DEVICE_API(sensor, maxm86161_driver_api) = {
	.attr_set = maxm86161_attr_set,
	.attr_get = maxm86161_attr_get,
	.sample_fetch = maxm86161_sample_fetch,
	.channel_get = maxm86161_channel_get,
#ifdef CONFIG_SENSOR_MAXM86161_TRIGGER
	.trigger_set = maxm86161_trigger_set,
#endif /* CONFIG_SENSOR_MAXM86161_TRIGGER */
#ifdef CONFIG_SENSOR_MAXM86161_STREAM
	.submit = maxm86161_submit,
	.get_decoder = maxm86161_get_decoder,
#endif
};

#define MAXM86161_RTIO_DEFINE(inst)                                              \
	I2C_DT_IODEV_DEFINE(maxm86161_iodev_##inst, DT_DRV_INST(inst));          \
	RTIO_DEFINE(maxm86161_rtio_ctx_##inst, CONFIG_SENSOR_MAXM86161_STREAM_SQE_SIZE, \
		    CONFIG_SENSOR_MAXM86161_STREAM_CQE_SIZE);

#define MAXM86161_FIFO_DEFINE(inst)					\
	{								\
	    .watermark = DT_INST_PROP(inst, fifo_watermark),		\
	    .a_full_type = DT_INST_PROP(inst, fifo_almost_full_type),	\
	    .rollover = DT_INST_PROP(inst, fifo_rollover_mode),		\
	}

#define MAXM86161_PPG_SYNC_DEFINE(inst)							\
	{										\
	    .gpio_ctrl = DT_INST_PROP(inst, ppg_sync_gpio_function),			\
	    .dac_code_chg_tag = DT_INST_PROP(inst, ppg_dac_code_change_tag_enable),	\
	    .time_stamp_en = DT_INST_PROP(inst, ppg_timestamp_enable),			\
	}

#define MAXM86161_PPG_CFG1_DEFINE(inst)							\
	{										\
	    .ppg_tint = DT_INST_PROP(inst, ppg_time_integration),			\
	    .ppg1_adc_rge = DT_INST_PROP(inst, ppg_adc_range),				\
	    .add_offset = DT_INST_PROP(inst, ppg_add_offset_enable),			\
	    .alc_disable = DT_INST_PROP(inst, ppg_ambient_light_cancellation_disable),	\
	}

#define MAXM86161_PPG_CFG2_DEFINE(inst)				\
	{							\
	    .smp_avg = DT_INST_PROP(inst, ppg_sample_averaging),\
	    .ppg_sr = DT_INST_PROP(inst, ppg_sample_rate),	\
	}

#define MAXM86161_PPG_CFG3_DEFINE(inst)					\
	{								\
	    .burst_en = DT_INST_PROP(inst, burst_rate_enable),		\
	    .burst_rate = DT_INST_PROP(inst, burst_rate),		\
	    .dig_filt_sel = DT_INST_PROP(inst, digital_filter_select),	\
	    .led_setlng = DT_INST_PROP(inst, led_settling_time),	\
	}

#define MAXM86161_PPG_DEFINE(inst)							\
	{										\
	    .sync_ctrl = MAXM86161_PPG_SYNC_DEFINE(inst),				\
	    .ppg_cfg1 = MAXM86161_PPG_CFG1_DEFINE(inst),				\
	    .ppg_cfg2 = MAXM86161_PPG_CFG2_DEFINE(inst),				\
	    .ppg_cfg3 = MAXM86161_PPG_CFG3_DEFINE(inst),				\
	    .prox_int_thresh = DT_INST_PROP(inst, proximity_interrupt_threshold),	\
	    .pd_bias = DT_INST_PROP(inst, photodiode_bias_cap),				\
	}

#define MAXM86161_PICKET_FENCE_DEFINE(inst)				\
	{								\
	    .thresh_sigma = DT_INST_PROP(inst, pf_threshold_sigma),	\
	    .iir_init_val = DT_INST_PROP(inst, pf_iir_init_value),	\
	    .iir_tc = DT_INST_PROP(inst, pf_iir_time_constant),		\
	    .order = DT_INST_PROP(inst, pf_order),			\
	    .enable = DT_INST_PROP(inst, pf_enable),			\
	}

#define MAXM86161_SYS_DEFINE(inst)					\
	{								\
	    .low_power_mode = DT_INST_PROP(inst, low_power_mode_enable),\
	    .single_ppg = true,						\
	}

#define MAXM86161_LED_SEQ_SLOT(idx, inst) \
	DT_INST_PROP(inst, UTIL_CAT(led_sequence_slot, UTIL_INC(idx)))

#define MAXM86161_LED_SEQ_DEFINE(inst)						\
	{									\
	    LISTIFY(MAXM86161_LED_SEQ_COUNT, MAXM86161_LED_SEQ_SLOT, (,), inst)	\
	}

#define MAXM86161_LED_RGE_DEFINE(inst)				\
	{							\
		.led1_rge = DT_INST_PROP(inst, led1_range),	\
		.led2_rge = DT_INST_PROP(inst, led2_range),	\
		.led3_rge = DT_INST_PROP(inst, led3_range),	\
	}

#define MAXM86161_LED_PA_DEFINE(inst)						\
	{									\
		.led1_pa = DT_INST_PROP(inst, led1_pulse_amplitude),		\
		.led2_pa = DT_INST_PROP(inst, led2_pulse_amplitude),		\
		.led3_pa = DT_INST_PROP(inst, led3_pulse_amplitude),		\
		.led_pilot_pa = DT_INST_PROP(inst, led_pilot_pulse_amplitude),	\
	}

#define MAXM86161_LED_DEFINE(inst)				\
	{							\
		.led_pa_cfg = MAXM86161_LED_PA_DEFINE(inst),	\
		.led_seq = MAXM86161_LED_SEQ_DEFINE(inst),	\
		.led_rge_cfg = MAXM86161_LED_RGE_DEFINE(inst),	\
	}

#define MAXM86161_DEFINE(inst)									\
	IF_ENABLED(CONFIG_SENSOR_MAXM86161_STREAM,						\
		   (MAXM86161_RTIO_DEFINE(inst)));						\
	static struct maxm86161_data maxm86161_data_##inst = {					\
	    IF_ENABLED(CONFIG_SENSOR_MAXM86161_STREAM, (					\
							.rtio_ctx = &maxm86161_rtio_ctx_##inst,	\
							.iodev = &maxm86161_iodev_##inst,))	\
		.led_state = {									\
		.chan_pos = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1},				\
	    }};											\
	static const struct maxm86161_config							\
	    maxm86161_config_##inst = {								\
		.i2c = I2C_DT_SPEC_INST_GET(inst),						\
		.fifo_cfg = MAXM86161_FIFO_DEFINE(inst),					\
		.ppg_cfg = MAXM86161_PPG_DEFINE(inst),						\
		.pf_cfg = MAXM86161_PICKET_FENCE_DEFINE(inst),					\
		.led_cfg = MAXM86161_LED_DEFINE(inst),						\
		.sys_cfg = MAXM86161_SYS_DEFINE(inst),						\
												\
		IF_ENABLED(CONFIG_SENSOR_MAXM86161_TRIGGER, (					\
		.interrupt_gpio = GPIO_DT_SPEC_INST_GET_OR(inst, interrupt_gpios, {0})))};	\
												\
	SENSOR_DEVICE_DT_INST_DEFINE(inst, &maxm86161_init, NULL,				\
				     &maxm86161_data_##inst,					\
				     &maxm86161_config_##inst, POST_KERNEL,			\
				     CONFIG_SENSOR_INIT_PRIORITY, &maxm86161_driver_api);

DT_INST_FOREACH_STATUS_OKAY(MAXM86161_DEFINE)
