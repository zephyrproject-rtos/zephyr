# SPDX-FileCopyrightText: Copyright (c) 2026 RAKwireless Technology Limited
# SPDX-License-Identifier: Apache-2.0

zephyr_library()

zephyr_include_directories(${ZEPHYR_BASE}/subsys/sdi12)

zephyr_library_sources(sdi12_core.c)

zephyr_library_sources_ifdef(CONFIG_SDI12_RECORDER sdi12_recorder.c)
zephyr_library_sources_ifdef(CONFIG_SDI12_SENSOR sdi12_sensor.c)
