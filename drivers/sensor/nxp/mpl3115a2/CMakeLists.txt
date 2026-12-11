# Copyright (c) 2026 Testo SE & Co. KGaA
# SPDX-License-Identifier: Apache-2.0

zephyr_library()

zephyr_library_sources(mpl3115a2.c)
zephyr_library_sources_ifdef(CONFIG_SENSOR_ASYNC_API mpl3115a2_rtio.c)
zephyr_library_sources_ifdef(CONFIG_EMUL mpl3115a2_emul.c)
