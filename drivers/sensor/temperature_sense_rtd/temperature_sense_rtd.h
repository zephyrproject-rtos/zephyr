/*
 * Copyright (c) 2026 Testo SE & Co. KGaA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SENSOR_TEMPERATURE_SENSE_RTD_H_
#define ZEPHYR_DRIVERS_SENSOR_TEMPERATURE_SENSE_RTD_H_

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/adc/temperature_sense_rtd.h>
#include <zephyr/drivers/sensor.h>

#define DT_DRV_COMPAT temperature_sense_rtd

/* Floating point code is only built if an instance uses Callendar-Van Dusen */
#define RTD_INST_USES_CVD(inst)                                                                    \
	DT_INST_ENUM_HAS_VALUE(inst, zephyr_conversion, callendar_van_dusen) ||
#define RTD_ANY_INST_USES_CVD (DT_INST_FOREACH_STATUS_OKAY(RTD_INST_USES_CVD) 0)

struct rtd_config {
	struct temperature_sense_rtd_dt_spec rtd;
};

struct rtd_data {
	/* Last sample of sensor_sample_fetch() */
	int32_t raw;
};

/**
 * Encoded sample produced by the read and decode API. It carries the
 * resistance instead of the raw ADC code, because the conversion to a
 * resistance needs the ADC device (reference voltage), which the decoder has
 * no access to. The devicetree values for the temperature conversion are
 * included, so the decoder needs no device either.
 */
struct rtd_encoded_data {
	uint64_t timestamp;
	int64_t milli_ohms;
	uint32_t r_naught_ohms;
	uint32_t alpha_ppm_per_celsius;
	/* 0 or negative errno of the resistance calculation */
	int16_t status;
	/* enum temperature_sense_rtd_conversion */
	uint8_t conversion;
};

int rtd_read_raw(const struct device *dev, int32_t *raw);

int rtd_temperature(enum temperature_sense_rtd_conversion conversion, uint32_t r_naught_ohms,
		    uint32_t alpha_ppm_per_celsius, int64_t milli_ohms, int64_t *micro_celsius);

#ifdef CONFIG_SENSOR_ASYNC_API
void rtd_submit(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe);
int rtd_get_decoder(const struct device *dev, const struct sensor_decoder_api **decoder);
#endif

#endif /* ZEPHYR_DRIVERS_SENSOR_TEMPERATURE_SENSE_RTD_H_ */
