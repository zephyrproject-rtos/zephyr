# SPDX-FileCopyrightText: Copyright (c) 2026 Swarovski Optik AG & Co. KG
# SPDX-License-Identifier: Apache-2.0

zephyr_library()

zephyr_library_sources(ads7142.c)
zephyr_library_sources_ifdef(CONFIG_ADS7142_TRIGGER ads7142_trigger.c)
zephyr_library_sources_ifdef(CONFIG_EMUL_ADS7142 ads7142_emul.c)
zephyr_include_directories_ifdef(CONFIG_EMUL_ADS7142 .)
