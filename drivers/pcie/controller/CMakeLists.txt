# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

zephyr_library()

# zephyr-keep-sorted-start
zephyr_library_sources_ifdef(CONFIG_PCIE_BRCMSTB pcie_brcmstb.c)
zephyr_library_sources_ifdef(CONFIG_PCIE_DW pcie_dw_common.c)
zephyr_library_sources_ifdef(CONFIG_PCIE_DW_ROCKCHIP pcie_dw_rockchip.c)
zephyr_library_sources_ifdef(CONFIG_PCIE_ECAM pcie_ecam.c)
# zephyr-keep-sorted-stop

if(CONFIG_PCIE_MSI AND CONFIG_GIC_V3_ITS)
  zephyr_library_sources(pcie_its_msi.c)
endif()
