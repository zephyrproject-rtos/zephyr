/*
 * SPDX-FileCopyrightText: Copyright 2026 RASNA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT bosch_bma400
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/spi_emul.h>
#include <zephyr/ztest.h>

static const struct gpio_dt_spec irq = GPIO_DT_SPEC_INST_GET(0, int1_gpios);
static unsigned int flushes;

static int transfer(const struct emul *e, const struct spi_config *cfg,
		    const struct spi_buf_set *tx, const struct spi_buf_set *rx)
{
	const uint8_t *cmd = tx->buffers[0].buf;

	if (cmd[0] == 0x80 && tx->buffers[0].len == 3) {
		((uint8_t *)rx->buffers[0].buf)[2] = 0x90;
		return 0;
	}
	if (tx->buffers[0].len == 2) {
		if (cmd[0] == 0x7e && cmd[1] == 0xb0) {
			flushes++;
			return gpio_emul_input_set_dt(&irq, 0);
		}
		return 0;
	}
	if (!rx || rx->count != 2 || tx->buffers[0].len != 1) {
		return -EIO;
	}
	uint8_t *out = rx->buffers[1].buf;
	size_t len = rx->buffers[1].len;

	memset(out, 0, len);
	out[0] = 0xa5;
	if (cmd[0] == 0x8e && len == 2) {
		out[1] = 0x40;
	} else if (cmd[0] == 0x92 && len == 3) {
		out[1] = 7;
	} else if (cmd[0] == 0x94 && len == 8) {
		out[1] = 0x8e;
		return gpio_emul_input_set_dt(&irq, 0);
	} else {
		return -EIO;
	}
	return 0;
}

static int init(const struct emul *e, const struct device *dev)
{
	return 0;
}

static const struct spi_emul_api api = {.io = transfer};
EMUL_DT_INST_DEFINE(0, init, NULL, NULL, &api, NULL);
SENSOR_DT_STREAM_IODEV(stream, DT_DRV_INST(0),
		       {SENSOR_TRIG_FIFO_WATERMARK, SENSOR_STREAM_DATA_INCLUDE});
RTIO_DEFINE_WITH_MEMPOOL(ctx, 8, 8, 8, 64, sizeof(void *));

static void capture(int expected)
{
	struct rtio_cqe *cqe = NULL;
	uint8_t *buf = NULL;
	uint32_t len = 0;

	zassert_ok(gpio_emul_input_set_dt(&irq, 1));
	for (int i = 0; i < 100 && !cqe; i++) {
		k_msleep(1);
		cqe = rtio_cqe_consume(&ctx);
	}
	zassert_not_null(cqe, "No new watermark edge");
	zassert_equal(cqe->result, expected);
	if (!expected) {
		zassert_ok(rtio_cqe_get_mempool_buffer(&ctx, cqe, &buf, &len));
		rtio_release_buffer(&ctx, buf, len);
	}
	rtio_cqe_release(&ctx, cqe);
}

ZTEST(fifo, test_restart)
{
	rtio_sqe_handle_t handle;

	zassert_true(device_is_ready(DEVICE_DT_GET(DT_DRV_INST(0))));
	zassert_ok(sensor_stream(&stream, &ctx, NULL, &handle));
	capture(0);
	capture(0);
	zassert_equal(flushes, 1, "Do not flush between captures");
	zassert_ok(rtio_sqe_cancel(&ctx, handle));
	capture(-ECANCELED);
	zassert_equal(gpio_pin_get_dt(&irq), 1);
	zassert_ok(sensor_stream(&stream, &ctx, NULL, &handle));
	capture(0);
	zassert_equal(flushes, 2, "Restart left the previous FIFO active");
	zassert_ok(rtio_sqe_cancel(&ctx, handle));
	capture(-ECANCELED);
}

ZTEST_SUITE(fifo, NULL, NULL, NULL, NULL, NULL);
