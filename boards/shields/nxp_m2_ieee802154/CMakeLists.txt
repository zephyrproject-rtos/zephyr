# Copyright 2026 NXP
# SPDX-License-Identifier: Apache-2.0

if(CONFIG_SHIELD_NXP_M2_IEEE802154_RCP_START)
  zephyr_library()
  zephyr_library_sources(shield.c)
endif()
