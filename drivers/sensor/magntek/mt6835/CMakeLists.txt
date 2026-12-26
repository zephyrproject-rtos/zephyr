# Copyright (c) 2026 Enbo Fan
# SPDX-License-Identifier: Apache-2.0

zephyr_library()

zephyr_library_sources(mt6835.c)
zephyr_library_sources_ifdef(CONFIG_EMUL_MT6835 mt6835_emul.c)
zephyr_include_directories_ifdef(CONFIG_EMUL_MT6835 .)
