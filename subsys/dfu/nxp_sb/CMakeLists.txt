#
# Copyright (c) 2026 NXP
#
# SPDX-License-Identifier: Apache-2.0
#

zephyr_library_named(nxp_sb)

zephyr_library_sources(nxp_sb_core.c)
zephyr_library_sources(nxp_sb_fmt_sb31.c)

zephyr_library_sources_ifdef(CONFIG_NXP_SB_BOOT_MCXW7X nxp_sb_boot_mcxw7x.c)

zephyr_library_sources_ifdef(CONFIG_NXP_SB_SHELL nxp_sb_shell.c)
