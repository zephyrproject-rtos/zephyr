# Copyright (c) 2023 Trackunit Corporation
# SPDX-License-Identifier: Apache-2.0

zephyr_library()

zephyr_library_sources(bmi323.c)
zephyr_library_sources_ifdef(CONFIG_BMI323_BUS_SPI bmi323_spi.c)
zephyr_library_sources_ifdef(CONFIG_BMI323_BUS_I2C bmi323_i2c.c)
zephyr_library_sources_ifdef(CONFIG_SENSOR_BMI323_BUS_I3C bmi323_i3c.c)
zephyr_library_sources_ifdef(CONFIG_SENSOR_ASYNC_API bmi323_decoder.c bmi323_async.c)
zephyr_library_sources_ifdef(CONFIG_EMUL_BMI323 bmi323_emul.c)
zephyr_include_directories_ifdef(CONFIG_EMUL_BMI323 .)
