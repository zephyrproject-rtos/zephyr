# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2024 Gergo Vari <work@gergovari.com>


zephyr_library()

zephyr_library_sources(ds3231.c)
zephyr_library_sources_ifdef(CONFIG_SENSOR_DS3231_EMUL ds3231_emul.c)
zephyr_include_directories_ifdef(CONFIG_SENSOR_DS3231_EMUL .)
