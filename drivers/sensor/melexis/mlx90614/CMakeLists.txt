# Copyright (c) 2026 Florian Schuele
# SPDX-License-Identifier: Apache-2.0

zephyr_library()

zephyr_library_sources(mlx90614.c)
zephyr_library_sources_ifdef(CONFIG_SENSOR_ASYNC_API mlx90614_async.c)
zephyr_library_sources_ifdef(CONFIG_EMUL mlx90614_emul.c)
