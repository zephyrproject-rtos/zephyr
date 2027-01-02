# Copyright (c) 2026 Amlogic, Inc. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

zephyr_include_directories(.)
zephyr_sources_ifdef(CONFIG_AMLOGIC_PADCTRL_COMMON
  padctrl.c
  padctrl_pin.c
)
