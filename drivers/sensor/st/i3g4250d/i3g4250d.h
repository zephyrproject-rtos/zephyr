/* ST Microelectronics I3G4250D gyro driver
 *
 * Copyright (c) 2021 Jonathan Hahn
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Datasheet:
 * https://www.st.com/resource/en/datasheet/i3g4250d.pdf
 */

#ifndef ZEPHYR_DRIVERS_SENSOR_I3G4250D_I3G4250D_H_
#define ZEPHYR_DRIVERS_SENSOR_I3G4250D_I3G4250D_H_

#include <stdint.h>
#include <zephyr/types.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/sys/util.h>
#include <stmemsc.h>
#include "i3g4250d_reg.h"

#define DT_DRV_COMPAT_I3G4250D st_i3g4250d

#define I3G4250D_ANY_INST_ON_BUS_STATUS_OKAY(bus)         \
(DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(DT_DRV_COMPAT_I3G4250D, bus))

#if I3G4250D_ANY_INST_ON_BUS_STATUS_OKAY(i2c)
#include <zephyr/drivers/i2c.h>
#endif /* I3G4250D_ANY_INST_ON_BUS_STATUS_OKAY(i2c) */

struct i3g4250d_device_config {
	stmdev_ctx_t ctx;
	union {
#if I3G4250D_ANY_INST_ON_BUS_STATUS_OKAY(i2c)
		const struct i2c_dt_spec i2c;
#endif
#if I3G4250D_ANY_INST_ON_BUS_STATUS_OKAY(spi)
		const struct spi_dt_spec spi;
#endif
	} stmemsc_cfg;
#ifdef CONFIG_SENSOR_I3G4250D_TRIGGER
	bool trig_enabled;
	const struct gpio_dt_spec gpio_drdy;
#endif /* CONFIG_SENSOR_I3G4250D_TRIGGER */
};

/* sensor data */
struct i3g4250d_data {
	int16_t angular_rate[3];
#ifdef CONFIG_SENSOR_I3G4250D_TRIGGER
	const struct device *dev;
	struct gpio_callback gpio_cb;
	sensor_trigger_handler_t drdy_handler;
	const struct sensor_trigger *drdy_trig;
#if defined(CONFIG_SENSOR_I3G4250D_TRIGGER_OWN_THREAD)
	K_KERNEL_STACK_MEMBER(thread_stack, CONFIG_SENSOR_I3G4250D_THREAD_STACK_SIZE);
	struct k_thread thread;
	struct k_sem gpio_sem;
#elif defined(CONFIG_SENSOR_I3G4250D_TRIGGER_GLOBAL_THREAD)
	struct k_work work;
#endif /* CONFIG_SENSOR_I3G4250D_TRIGGER_OWN_THREAD */
#endif /* CONFIG_SENSOR_I3G4250D_TRIGGER */
};

#ifdef CONFIG_SENSOR_I3G4250D_TRIGGER
int i3g4250d_trigger_set(const struct device *dev, const struct sensor_trigger *trig,
			 sensor_trigger_handler_t handler);

int i3g4250d_init_interrupt(const struct device *dev);
#endif /* CONFIG_SENSOR_I3G4250D_TRIGGER */

#endif /* ZEPHYR_DRIVERS_SENSOR_I3G4250D_I3G4250D_H_ */
