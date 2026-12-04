# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_sources(ams_as5048.c)
zephyr_library_sources_ifdef(CONFIG_SENSOR_AMS_AS5048_EMUL ams_as5048_emul.c)
zephyr_include_directories_ifdef(CONFIG_SENSOR_AMS_AS5048_EMUL .)
