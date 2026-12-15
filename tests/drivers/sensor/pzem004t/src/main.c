/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <zephyr/drivers/sensor/pzem004t.h>
#include <zephyr/drivers/serial/uart_emul.h>
#include <zephyr/drivers/uart_emul.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/ztest.h>

static const struct device *const uart = DEVICE_DT_GET(DT_NODELABEL(meter_uart));
static const struct device *const meter = DEVICE_DT_GET(DT_NODELABEL(meter));

/* The UART emulator expects a device for each child, including the Modbus node. */
DEVICE_DT_DEFINE(DT_NODELABEL(meter_bus), NULL, NULL, NULL, NULL, POST_KERNEL,
		 CONFIG_KERNEL_INIT_PRIORITY_DEVICE, NULL);

static void reply(struct k_work *work)
{
	/* PZEM-004T transmits the low register first for 32-bit measurements. */
	static const uint16_t regs[] = {
		2305,      /* 230.5 V */
		0x11ed, 1, /* 70.125 A */
		0x57d4, 2, /* 15355.6 W */
		0xe240, 1, /* 123456 Wh */
		499,       /* 49.9 Hz */
		95,        /* Power factor 0.95 */
		0,         /* No alarm */
	};
	uint8_t frame[3 + sizeof(regs) + 2] = {0xf8, 0x04, sizeof(regs)};

	for (size_t i = 0; i < ARRAY_SIZE(regs); i++) {
		sys_put_be16(regs[i], &frame[3 + 2 * i]);
	}
	sys_put_le16(crc16_ansi(frame, sizeof(frame) - 2), &frame[sizeof(frame) - 2]);
	zassert_equal(uart_emul_put_rx_data(uart, frame, sizeof(frame)), sizeof(frame));
}

static K_WORK_DELAYABLE_DEFINE(response, reply);

static void request(const struct device *dev, size_t size, const struct emul *target)
{
	/* Read ten input registers from address zero, including the RTU CRC. */
	static const uint8_t expected[] = {0xf8, 0x04, 0, 0, 0, 10, 0x64, 0x64};
	uint8_t buf[sizeof(expected)];

	if (size == sizeof(buf) && uart_emul_get_tx_data(dev, buf, sizeof(buf)) == sizeof(buf) &&
	    memcmp(buf, expected, sizeof(buf)) == 0) {
		/* Allow the half-duplex client to switch back to receive mode. */
		zassert_equal(k_work_schedule(&response, K_MSEC(5)), 1);
	}
}

static const struct uart_emul_device_api meter_api = {
	.tx_data_ready = request,
};

static int meter_emul_init(const struct emul *target, const struct device *parent)
{
	return 0;
}

EMUL_DT_DEFINE(DT_NODELABEL(meter_bus), meter_emul_init, NULL, NULL, &meter_api, NULL);

static void check_channel(enum sensor_channel chan, int32_t whole, int32_t fraction)
{
	struct sensor_value val = {.val1 = -1, .val2 = -1};

	zassert_ok(sensor_channel_get(meter, chan, &val));
	zexpect_equal(val.val1, whole, "channel %d: val1 %d, expected %d", chan, val.val1, whole);
	zexpect_equal(val.val2, fraction, "channel %d: val2 %d, expected %d", chan, val.val2,
		      fraction);
}

ZTEST(pzem004t, test_measurements)
{
	zassert_true(device_is_ready(uart));
	zassert_true(device_is_ready(meter));
	zassert_ok(sensor_sample_fetch(meter));

	check_channel(SENSOR_CHAN_VOLTAGE, 230, 500000);
	check_channel(SENSOR_CHAN_CURRENT, 70, 125000);
	check_channel(SENSOR_CHAN_POWER, 15355, 600000);
	check_channel(SENSOR_CHAN_FREQUENCY, 49, 900000);
	check_channel((enum sensor_channel)SENSOR_CHAN_PZEM004T_POWER_FACTOR, 0, 950000);
	check_channel((enum sensor_channel)SENSOR_CHAN_PZEM004T_ENERGY, 123456, 0);
	check_channel((enum sensor_channel)SENSOR_CHAN_PZEM004T_ALARM_STATUS, 0, 0);
}

ZTEST_SUITE(pzem004t, NULL, NULL, NULL, NULL, NULL);
