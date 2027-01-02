/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT maxim_max31865

#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/spi_emul.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>

static int emul_init(const struct emul *target, const struct device *parent)
{
	return 0;
}

static int emul_io(const struct emul *target, const struct spi_config *config,
		   const struct spi_buf_set *tx, const struct spi_buf_set *rx)
{
	const uint16_t *code = target->data;

	if (rx == NULL) {
		return 0;
	}

	if (rx->count != 2U || rx->buffers[1].len != 2U) {
		return -EIO;
	}

	/* The low bit of the resistance register is reserved for faults. */
	sys_put_be16(*code << 1, rx->buffers[1].buf);
	return 0;
}

static const struct spi_emul_api spi_api = {
	.io = emul_io,
};

#define DEFINE_EMUL(inst)                                                                          \
	static uint16_t code_##inst;                                                               \
	EMUL_DT_INST_DEFINE(inst, emul_init, &code_##inst, NULL, &spi_api, NULL)

DT_INST_FOREACH_STATUS_OKAY(DEFINE_EMUL)

static void check_temperature(const struct emul *target, uint16_t code, double expected)
{
	struct sensor_value value;

	zassert_true(device_is_ready(target->dev));
	*(uint16_t *)target->data = code;
	zassert_ok(sensor_sample_fetch(target->dev));
	zassert_ok(sensor_channel_get(target->dev, SENSOR_CHAN_AMBIENT_TEMP, &value));
	zassert_within(sensor_value_to_double(&value), expected, 0.01);
}

ZTEST(max31865, test_ntc)
{
	const struct emul *ntc = EMUL_DT_GET(DT_NODELABEL(ntc));

	/* 15-bit codes for approximately 1000, 500 and 4000 ohms. */
	check_temperature(ntc, 3277U, 25.0);
	check_temperature(ntc, 1638U, 45.59);
	check_temperature(ntc, 13107U, -9.10);
}

ZTEST(max31865, test_ntc_reference_temperature)
{
	const struct emul *ntc = EMUL_DT_GET(DT_NODELABEL(ntc_custom));

	/* 100 and 150 kilohms with a 200 kilohm reference resistor. */
	check_temperature(ntc, 16384U, 50.0);
	check_temperature(ntc, 24576U, 39.62);
}

ZTEST(max31865, test_ntc_zero_resistance)
{
	const struct emul *ntc = EMUL_DT_GET(DT_NODELABEL(ntc));

	*(uint16_t *)ntc->data = 0U;
	zassert_equal(sensor_sample_fetch(ntc->dev), -ERANGE);
}

ZTEST(max31865, test_explicit_rtd)
{
	check_temperature(EMUL_DT_GET(DT_NODELABEL(pt100)), 8192U, 0.0);
}

ZTEST(max31865, test_default_rtd)
{
	check_temperature(EMUL_DT_GET(DT_NODELABEL(rtd)), 8192U, 0.0);
}

ZTEST_SUITE(max31865, NULL, NULL, NULL, NULL, NULL);
