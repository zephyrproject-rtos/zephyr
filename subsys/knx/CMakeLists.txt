# Copyright (c) 2026 Fabien Proriol
# SPDX-License-Identifier: Apache-2.0

zephyr_include_directories_ifdef(CONFIG_KNX_STACK .)

zephyr_sources_ifdef(CONFIG_KNX_STACK
  knx_pkt.c
  )
