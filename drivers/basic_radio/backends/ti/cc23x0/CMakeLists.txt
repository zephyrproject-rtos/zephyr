# Copyright (c) 2026 Texas Instruments Incorporated
# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_sources(basic_radio_cc23x0.c)

# Certified PHY catalog of the SoC, one file per device. To add a device,
# add basic_radio_cc23x0_phy_catalog_<soc>.c and its SoC to
# BASIC_RADIO_CC23X0_PHY_CATALOG in Kconfig.
zephyr_library_sources_ifdef(
  CONFIG_BASIC_RADIO_CC23X0_PHY_CATALOG
  basic_radio_cc23x0_phy_catalog_${CONFIG_SOC}.c
)

zephyr_library_include_directories(.)
