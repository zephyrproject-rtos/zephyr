# Copyright (c) 2026 Testo SE & Co. KGaA
# SPDX-License-Identifier: Apache-2.0

zephyr_library()

zephyr_library_sources(temperature_sense_rtd.c)

zephyr_library_sources_ifdef(CONFIG_SENSOR_ASYNC_API temperature_sense_rtd_async.c)
