# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

zephyr_library()

zephyr_library_sources(tle493d_w2b6.c)
zephyr_library_sources_ifdef(CONFIG_SENSOR_ASYNC_API
  tle493d_w2b6_async.c
  tle493d_w2b6_decoder.c
)
