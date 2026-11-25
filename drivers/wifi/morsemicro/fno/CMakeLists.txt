# Copyright 2025-2026 Morse Micro
# SPDX-License-Identifier: Apache-2.0

zephyr_library()

zephyr_library_sources(
  morse_net_context.c
  morse_net_offload.c
  morse_scan.c
  morse_wifi_mgmt.c
  morsemicro.c
  shims/mmfno_osal.c
)

zephyr_library_sources_ifdef(CONFIG_WIFI_MORSEMICRO_FNO_DATALINK_UART datalink_bus/uart.c)

zephyr_library_include_directories(.)
zephyr_library_compile_definitions(_POSIX_C_SOURCE=200809L)
