# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
#
# SPDX-License-Identifier: Apache-2.0

zephyr_library_sources(
  bflb_wifi_net.c
  bflb_wifi_ap.c
  bflb_wifi_mgmt.c
  bflb_wifi_scan.c
  bflb_wifi_wpa_supp.c
)

zephyr_library_link_libraries_ifdef(CONFIG_MBEDTLS_BUILTIN mbedtls)
