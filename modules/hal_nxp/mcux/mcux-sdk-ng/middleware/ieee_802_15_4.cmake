# Copyright 2025-2026 NXP
#
# SPDX-License-Identifier: Apache-2.0

set(IEEE_802_15_4_DIR ${MCUX_SDK_NG_DIR}/middleware/mcux-sdk-middleware-ieee_802.15.4/ieee_802_15_4)
set(IEEE_802_15_4_SMAC_DIR ${MCUX_SDK_NG_DIR}/middleware/mcux-sdk-middleware-ieee_802.15.4/smac)

if((CONFIG_NET_L2_OPENTHREAD OR CONFIG_NXP_NBU) AND (CONFIG_IEEE802154 OR CONFIG_NXP_IEEE802154_MAC))
  zephyr_include_directories(
    ${IEEE_802_15_4_DIR}/phy/interface
    ${IEEE_802_15_4_DIR}/mac/interface
    ${IEEE_802_15_4_DIR}/mac/platform/RW610N/include
  )

  if(CONFIG_IEEE802154)
    if(CONFIG_SOC_SERIES_MCXW7XX)
      zephyr_library_sources(
        ${IEEE_802_15_4_DIR}/phy/source/PhyTime.c
        ${IEEE_802_15_4_DIR}/phy/source/SerialDevice/Phy.c
        ${IEEE_802_15_4_DIR}/phy/source/SerialDevice/ASP.c
      )
      zephyr_compile_definitions(USE_NBU=1)
    endif()
  endif()

  if(CONFIG_NXP_IEEE802154_MAC)
    if(CONFIG_SOC_SERIES_MCXW7XX)
      zephyr_library_sources(
        ${IEEE_802_15_4_DIR}/mac/source/App/mac_intf_rpmsg.c
        ${IEEE_802_15_4_DIR}/phy/source/SerialDevice/Phy.c
        ${IEEE_802_15_4_DIR}/phy/source/PhyTime.c
        ${IEEE_802_15_4_DIR}/phy/source/SerialDevice/ASP.c
      )
      zephyr_compile_definitions(USE_NBU=1)
    elseif(${MCUX_DEVICE} MATCHES "RW61")
      zephyr_library_sources(
        ${IEEE_802_15_4_DIR}/mac/source/App/mac_intf.c
      )
      zephyr_compile_definitions(USE_NBU=1)
    endif()
  endif()
endif()

if(CONFIG_NXP_IEEE802154_SMAC)
  zephyr_include_directories(
    ${IEEE_802_15_4_SMAC_DIR}/common
    ${IEEE_802_15_4_SMAC_DIR}/interface
    ${IEEE_802_15_4_SMAC_DIR}/source
  )

  zephyr_library_sources(
    ${IEEE_802_15_4_SMAC_DIR}/source/SMAC.c
  )
endif()
