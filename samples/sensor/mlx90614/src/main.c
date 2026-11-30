/*
 * Copyright (c) 2026 Florian Schuele
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/mlx90614.h>
#include <zephyr/kernel.h>
#include <zephyr/rtio/rtio.h>
#include <zephyr/sys/printk.h>

#define MLX90614_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(melexis_mlx90614)

static const struct device *const dev = DEVICE_DT_GET(MLX90614_NODE);

/* SENSOR_CHAN_ALL includes the second object zone on dual zone parts */
SENSOR_DT_READ_IODEV(mlx90614_iodev, MLX90614_NODE, {SENSOR_CHAN_ALL, 0});

RTIO_DEFINE(mlx90614_ctx, 1, 1);

/* Print one temperature from the buffer, skip channels the part does not have */
static void print_temperature(const struct sensor_decoder_api *decoder, const uint8_t *buf,
			      uint16_t chan_type, const char *label)
{
	struct sensor_q31_data data;
	uint32_t fit = 0;
	double temperature;

	if (decoder->decode(buf, (struct sensor_chan_spec){chan_type, 0}, &fit, 1, &data) != 1) {
		return;
	}

	/* q31 value scaled by 2^shift; PRIq() would truncate instead of round */
	temperature = (double)data.readings[0].temperature / (double)BIT64(31 - data.shift);

	printk("%s: %.2f C", label, temperature);
}

int main(void)
{
	const struct sensor_decoder_api *decoder;
	uint8_t buf[32] __aligned(8);
	int ret;

	if (!device_is_ready(dev)) {
		printk("%s is not ready\n", dev->name);
		return 0;
	}

	ret = sensor_get_decoder(dev, &decoder);
	if (ret < 0) {
		printk("Getting the decoder failed: %d\n", ret);
		return 0;
	}

	while (true) {
		ret = sensor_read(&mlx90614_iodev, &mlx90614_ctx, buf, sizeof(buf));
		if (ret < 0) {
			printk("Read failed: %d\n", ret);
		} else {
			print_temperature(decoder, buf, SENSOR_CHAN_DIE_TEMP, "die");
			print_temperature(decoder, buf, SENSOR_CHAN_AMBIENT_TEMP, ", object");
			print_temperature(decoder, buf, SENSOR_CHAN_MLX90614_OBJECT_TEMP_2,
					  ", object 2");
			printk("\n");
		}

		/*
		 * Constant bus traffic couples noise into the sensor, so keep
		 * the bus quiet for longer than the sensor's settling time
		 * (up to 1.33 s for narrow field of view parts).
		 */
		k_sleep(K_SECONDS(2));
	}

	return 0;
}
