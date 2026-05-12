# Copyright 2026 NXP
# SPDX-License-Identifier: Apache-2.0

zephyr_library()

zephyr_library_include_directories_ifdef(CONFIG_WUC_NXP_S32_WKPU
  ${ZEPHYR_BASE}/drivers/interrupt_controller)

# zephyr-keep-sorted-start
zephyr_library_sources_ifdef(CONFIG_WUC_MCUX_LLWU wuc_nxp_llwu.c)
zephyr_library_sources_ifdef(CONFIG_WUC_MCUX_SLEEPCON wuc_nxp_sleepcon.c)
zephyr_library_sources_ifdef(CONFIG_WUC_MCUX_WUU wuc_nxp_wuu.c)
zephyr_library_sources_ifdef(CONFIG_WUC_NXP_RW_PMU wuc_nxp_rw_pmu.c)
zephyr_library_sources_ifdef(CONFIG_WUC_NXP_S32_WKPU wuc_nxp_s32_wkpu.c)
zephyr_library_sources_ifdef(CONFIG_WUC_RENESAS_RA_LPM wuc_renesas_ra_lpm.c)
zephyr_library_sources_ifdef(CONFIG_WUC_SILABS_SIWX91X wuc_silabs_siwx91x.c)
# zephyr-keep-sorted-stop
