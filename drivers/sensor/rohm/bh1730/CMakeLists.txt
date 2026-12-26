# SPDX-License-Identifier: Apache-2.0

zephyr_library()

zephyr_library_sources(bh1730.c)
zephyr_library_sources_ifdef(CONFIG_SENSOR_EMUL_BH1730 bh1730_emul.c)
zephyr_include_directories_ifdef(CONFIG_SENSOR_EMUL_BH1730 .)
