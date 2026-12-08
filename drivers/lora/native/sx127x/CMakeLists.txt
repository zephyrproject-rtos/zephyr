# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

zephyr_library()

zephyr_library_include_directories(../common)

zephyr_library_sources(sx127x.c)
zephyr_library_sources_ifdef(CONFIG_LORA_GFSK sx127x_gfsk.c)
