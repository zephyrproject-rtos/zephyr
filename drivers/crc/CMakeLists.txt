# Copyright (c) 2025 Renesas Electronics Corporation
# Copyright 2025 NXP
# SPDX-License-Identifier: Apache-2.0

zephyr_syscall_header(${ZEPHYR_BASE}/include/zephyr/drivers/crc.h)

zephyr_library()

# zephyr-keep-sorted-start
zephyr_library_sources_ifdef(CONFIG_CRC_AMBIQ crc_ambiq.c)
zephyr_library_sources_ifdef(CONFIG_CRC_DRIVER_ALIF crc_alif.c)
zephyr_library_sources_ifdef(CONFIG_CRC_DRIVER_MAX32 crc_max32.c)
zephyr_library_sources_ifdef(CONFIG_CRC_DRIVER_NXP crc_nxp.c)
zephyr_library_sources_ifdef(CONFIG_CRC_DRIVER_NXP_LPC crc_nxp_lpc.c)
zephyr_library_sources_ifdef(CONFIG_CRC_DRIVER_RENESAS_RA crc_renesas_ra.c)
zephyr_library_sources_ifdef(CONFIG_CRC_DRIVER_SF32LB crc_sf32lb.c)
zephyr_library_sources_ifdef(CONFIG_CRC_DRIVER_SILABS_GPCRC crc_silabs_gpcrc.c)
zephyr_library_sources_ifdef(CONFIG_CRC_STM32 crc_stm32.c)
zephyr_library_sources_ifdef(CONFIG_CRC_TI_MSPM0 crc_ti_mspm0.c)
zephyr_library_sources_ifdef(CONFIG_CRC_TI_MSPM0_CRCP crc_ti_mspm0.c)
# zephyr-keep-sorted-stop
