/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/spi_emul.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define TMAG5170_NODE            DT_NODELABEL(tmag5170)
#define TMAG5170_READ            BIT(7)
#define TMAG5170_REG_TEMP_RESULT 0x0C
#define TMAG5170_FRAME_LEN       4
#define TMAG5170_CRC_SEED        0xF

static const struct device *const tmag5170 = DEVICE_DT_GET(TMAG5170_NODE);
static uint16_t temperature_reg;

static int tmag5170_emul_io(const struct emul *target, const struct spi_config *config,
			    const struct spi_buf_set *tx_bufs, const struct spi_buf_set *rx_bufs)
{
	const uint8_t *tx = tx_bufs->buffers[0].buf;
	uint8_t frame[TMAG5170_FRAME_LEN] = {0};

	ARG_UNUSED(target);
	ARG_UNUSED(config);

	if (rx_bufs == NULL || rx_bufs->buffers[0].buf == NULL) {
		return 0;
	}

	if (tx[0] == (TMAG5170_READ | TMAG5170_REG_TEMP_RESULT)) {
		sys_put_be16(temperature_reg, &frame[1]);
	}

	frame[3] = crc4_ti(TMAG5170_CRC_SEED, frame, sizeof(frame));
	memcpy(rx_bufs->buffers[0].buf, frame, sizeof(frame));

	return 0;
}

static int tmag5170_emul_init(const struct emul *target, const struct device *parent)
{
	ARG_UNUSED(target);
	ARG_UNUSED(parent);

	return 0;
}

static const struct spi_emul_api tmag5170_emul_api = {
	.io = tmag5170_emul_io,
};

EMUL_DT_DEFINE(TMAG5170_NODE, tmag5170_emul_init, NULL, NULL, &tmag5170_emul_api, NULL);

ZTEST(tmag5170, test_temperature)
{
	/* TMAG5170 datasheet: 17522 at 25 degrees Celsius, 60 counts per degree */
	static const struct {
		uint16_t reg;
		int64_t micro_c;
	} vectors[] = {
		{13622, -40000000}, {16022, 0},        {17462, 24000000},  {17521, 24983334},
		{17522, 25000000},  {17582, 26000000}, {23522, 125000000},
	};
	struct sensor_value val;

	zassert_true(device_is_ready(tmag5170));

	ARRAY_FOR_EACH_PTR(vectors, v) {
		temperature_reg = v->reg;

		zassert_ok(sensor_sample_fetch_chan(tmag5170, SENSOR_CHAN_AMBIENT_TEMP));
		zassert_ok(sensor_channel_get(tmag5170, SENSOR_CHAN_AMBIENT_TEMP, &val));
		zexpect_equal(sensor_value_to_micro(&val), v->micro_c, "%u: got %d.%06d", v->reg,
			      val.val1, val.val2);
	}
}

ZTEST_SUITE(tmag5170, NULL, NULL, NULL, NULL, NULL);
