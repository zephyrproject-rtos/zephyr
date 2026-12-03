/* ST Microelectronics LPS2XDF pressure and temperature sensor
 *
 * Copyright (c) 2023 STMicroelectronics
 * Copyright (c) 2023 PHYTEC Messtechnik GmbH
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SENSOR_LPS2XDF_LPS2XDF_H_
#define ZEPHYR_DRIVERS_SENSOR_LPS2XDF_LPS2XDF_H_

#include <stdint.h>
#include <stmemsc.h>

#if DT_HAS_COMPAT_STATUS_OKAY(st_ilps22qs)
#include "ilps22qs_reg.h"
#endif

#if DT_HAS_COMPAT_STATUS_OKAY(st_lps28dfw)
#include "lps28dfw_reg.h"
#endif

#if DT_HAS_COMPAT_STATUS_OKAY(st_lps22df)
#include "lps22df_reg.h"
#endif

#include <zephyr/drivers/spi.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/i3c.h>
#include <zephyr/drivers/sensor.h>

#ifdef CONFIG_SENSOR_ASYNC_API
#include "lps2xdf_rtio.h"
#endif

#define LPS2XDF_SWRESET_WAIT_TIME_US 50

#if (DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(st_lps22df, i3c) || \
	DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(st_ilps22qs, i3c) || \
	DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(st_lps28dfw, i3c))
	#define ON_I3C_BUS(cfg) (cfg->i3c.bus != NULL)
#else
	#define ON_I3C_BUS(cfg) (false)
#endif

typedef int32_t (*api_lps2xdf_mode_set_odr_raw)(const struct device *dev, uint8_t odr);
typedef int32_t (*api_lps2xdf_sample_fetch)(const struct device *dev, enum sensor_channel chan);
typedef int32_t (*api_lps2xdf_power_on)(const struct device *dev);
#ifdef CONFIG_LPS2XDF_TRIGGER
typedef int (*api_lps2xdf_config_interrupt)(const struct device *dev);
typedef void (*api_lps2xdf_handle_interrupt)(const struct device *dev);
typedef int (*api_lps2xdf_trigger_set)(const struct device *dev,
				       const struct sensor_trigger *trig,
				       sensor_trigger_handler_t handler);
#endif

#ifdef CONFIG_LPS2XDF_STREAM
enum lps2xdf_irq_route {
	LPS2XDF_IRQ_ROUTE_NONE,
	LPS2XDF_IRQ_ROUTE_FIFO_WATERMARK,
	LPS2XDF_IRQ_ROUTE_DRDY,
};
#endif

struct lps2xdf_chip_api {
	api_lps2xdf_mode_set_odr_raw mode_set_odr_raw;
	api_lps2xdf_sample_fetch sample_fetch;
	api_lps2xdf_power_on power_on;
#ifdef CONFIG_LPS2XDF_STREAM
	int (*pin_route_set)(const struct device *dev,
			     enum lps2xdf_irq_route route);
	int (*fifo_configure)(const struct device *dev,
			      uint8_t watermark, bool enable);
	int (*drdy_latched_set)(const struct device *dev);
#endif
#ifdef CONFIG_LPS2XDF_TRIGGER
	api_lps2xdf_config_interrupt config_interrupt;
	api_lps2xdf_handle_interrupt handle_interrupt;
	api_lps2xdf_trigger_set trigger_set;
#endif
};


enum sensor_variant {
	DEVICE_VARIANT_LPS22DF = 0,
	DEVICE_VARIANT_LPS28DFW = 1,
	DEVICE_VARIANT_ILPS22QS = 2,
};


struct lps2xdf_config {
#ifdef CONFIG_SENSOR_ASYNC_API
	struct rtio *rtio_ctx;
	struct rtio_iodev *iodev;
	rtio_bus_type bus_type;
#endif
#ifdef CONFIG_LPS2XDF_STREAM
	/* FIFO support implemented for this sensor instance and bus. */
	bool fifo_supported;
	uint8_t fifo_watermark;
#endif
	stmdev_ctx_t ctx;
	union {
#if (DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(st_lps22df, i2c) || \
	DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(st_ilps22qs, i2c) || \
	DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(st_lps28dfw, i2c))
		const struct i2c_dt_spec i2c;
#endif
#if (DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(st_lps22df, spi) ||\
	DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(st_ilps22qs, spi))
		const struct spi_dt_spec spi;
#endif
#if (DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(st_lps22df, i3c) || \
	DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(st_ilps22qs, i3c) || \
	DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(st_lps28dfw, i3c))
		struct i3c_device_desc **i3c;
#endif
	} stmemsc_cfg;
	uint8_t odr;
	uint8_t lpf;
	uint8_t avg;
	uint8_t drdy_pulsed;
	bool fs;
#ifdef CONFIG_LPS2XDF_TRIGGER
	struct gpio_dt_spec gpio_int;
	bool trig_enabled;
#endif

#if (DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(st_lps22df, i3c) || \
	DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(st_ilps22qs, i3c) || \
	DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(st_lps28dfw, i3c))
	struct {
		const struct device *bus;
		const struct i3c_device_id dev_id;
	} i3c;
#endif
	const struct lps2xdf_chip_api *chip_api;
};

struct lps2xdf_data {
#ifdef CONFIG_SENSOR_ASYNC_API
	struct lps2xdf_async async;
#endif
	int32_t sample_press;
	int16_t sample_temp;
	uint8_t odr;

#ifdef CONFIG_LPS2XDF_TRIGGER
	struct gpio_callback gpio_cb;

	const struct sensor_trigger *data_ready_trigger;
	sensor_trigger_handler_t handler_drdy;
	const struct device *dev;

#if defined(CONFIG_LPS2XDF_TRIGGER_OWN_THREAD)
	K_KERNEL_STACK_MEMBER(thread_stack, CONFIG_LPS2XDF_THREAD_STACK_SIZE);
	struct k_thread thread;
	struct k_sem intr_sem;
#elif defined(CONFIG_LPS2XDF_TRIGGER_GLOBAL_THREAD)
	struct k_work work;
#endif

#endif /* CONFIG_LPS2XDF_TRIGGER */

#if (DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(st_lps22df, i3c) || \
	DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(st_ilps22qs, i3c) || \
	DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(st_lps28dfw, i3c))
	struct i3c_device_desc *i3c_dev;
#endif
};

#ifdef CONFIG_LPS2XDF_TRIGGER
int lps2xdf_config_int(const struct device *dev);

int lps2xdf_trigger_set(const struct device *dev,
			const struct sensor_trigger *trig,
			sensor_trigger_handler_t handler);

int lps2xdf_init_interrupt(const struct device *dev, enum sensor_variant variant);
#endif

#endif /* ZEPHYR_DRIVERS_SENSOR_LPS2XDF_H_ */
