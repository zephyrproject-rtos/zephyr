# Copyright (c) 2020 Linumiz
# Copyright (c) 2022 Cypress Semiconductor Corporation.
# SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
# SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

if(CONFIG_HAS_XMCLIB
  OR CONFIG_SOC_FAMILY_PSOC6_LEGACY
  OR CONFIG_SOC_FAMILY_INFINEON_CAT1
  OR CONFIG_SOC_FAMILY_INFINEON_EDGE
  OR CONFIG_SOC_FAMILY_INFINEON_CONNECT
  OR CONFIG_SOC_FAMILY_INFINEON_PSOC4)

  zephyr_library_named(modules_hal_infineon)
  zephyr_library_compile_options($<TARGET_PROPERTY:compiler,warning_no_array_bounds>)

  zephyr_include_directories(.)
endif()

## Add PDL sources for XMC devices
if(CONFIG_HAS_XMCLIB)
  add_subdirectory(${ZEPHYR_HAL_INFINEON_MODULE_DIR}/XMCLib XMCLib)
endif()

if(CONFIG_SOC_FAMILY_INFINEON_CAT1
  OR CONFIG_SOC_FAMILY_PSOC6_LEGACY
  OR CONFIG_SOC_FAMILY_INFINEON_EDGE)

  ## Add core-lib sources for CAT1 devices
  add_subdirectory(core-lib)

  if(NOT CONFIG_SOC_FAMILY_INFINEON_EDGE AND NOT CONFIG_SOC_DIE_PSC3M6 AND NOT CONFIG_SOC_DIE_PSC3M8)
    ## Add mtb-pdl-cat1 sources for CAT1 devices
    add_subdirectory(mtb-pdl-cat1)
  endif()

  if(NOT CONFIG_SOC_DIE_PSC3M6 AND NOT CONFIG_SOC_DIE_PSC3M8)
    ## Add mtb-templates-cat1 sources for CAT1 devices
    add_subdirectory(mtb-template-cat1)
  endif()
endif()

if(CONFIG_USE_INFINEON_LEGACY_HAL
  AND NOT CONFIG_SOC_FAMILY_PSOC6_LEGACY)
  add_subdirectory(mtb-hal-cat1)
endif()

if(CONFIG_SOC_FAMILY_INFINEON_CAT1
  AND NOT CONFIG_SOC_FAMILY_PSOC6_LEGACY
  AND NOT CONFIG_SOC_FAMILY_INFINEON_EDGE
  AND NOT CONFIG_SOC_DIE_PSC3M6
  AND NOT CONFIG_SOC_DIE_PSC3M8)

  ## Add catcm0p sleep images for CM0 Devices
  if(CONFIG_SOC_PSOC6_CM0P_IMAGE_SLEEP)
    add_subdirectory(cat1cm0p)
  endif()

  ## Add abstraction-rtos sources
  add_subdirectory(abstraction-rtos)

  add_subdirectory(serial-flash)
endif()

if(CONFIG_SOC_FAMILY_INFINEON_EDGE)
  if(CONFIG_CPU_CORTEX_M33 AND CONFIG_TRUSTED_EXECUTION_SECURE)
    # Use secure device in cy_device_headers
    zephyr_library_compile_definitions(COMPONENT_SECURE_DEVICE)
    add_subdirectory(se-rt-services-utils)
  endif()

  if(CONFIG_CPU_CORTEX_M33 AND CONFIG_TRUSTED_EXECUTION_NONSECURE)
    # Use non secure device in cy_device_headers
    zephyr_library_compile_definitions(COMPONENT_NON_SECURE_DEVICE)
  endif()

  zephyr_library_compile_definitions_ifdef(CONFIG_CPU_CORTEX_M33 COMPONENT_CM33)
  zephyr_library_compile_definitions_ifdef(CONFIG_CPU_CORTEX_M33 CORE_NAME_CM33_0)
  zephyr_library_compile_definitions_ifdef(CONFIG_CPU_CORTEX_M55 COMPONENT_CM55)
  zephyr_library_compile_definitions_ifdef(CONFIG_CPU_CORTEX_M55 CORE_NAME_CM55_0)

  add_subdirectory(mtb-template-pse8xxgp)
  add_subdirectory(mtb-srf)
  add_subdirectory(serial-memory)
  add_subdirectory(zephyr-ifx-cycfg)
  add_subdirectory(mtb-dsl-pse8xxgp)

  if(CONFIG_PSOC_EDGE_M55_SRF_SUPPORT)
    add_subdirectory(abstraction-rtos)
    add_subdirectory(mtb-ipc)
    zephyr_compile_definitions(COMPONENT_MW_MTB_IPC)
    zephyr_compile_definitions(COMPONENT_MW_MTB_SRF)
    zephyr_compile_definitions(COMPONENT_NON_SECURE_DEVICE)
  endif()

endif()

if(CONFIG_SOC_FAMILY_INFINEON_CONNECT)
  # PDL sources here do not pull in infineon_kconfig.h, so repeat what it
  # sets for drivers/ - both need the same macros to see a consistent header.
  zephyr_library_compile_definitions_ifdef(CONFIG_CPU_CORTEX_M33 COMPONENT_CM33)
  zephyr_library_compile_definitions_ifdef(CONFIG_CPU_CORTEX_M33 CORE_NAME_CM33_0)
  if(CONFIG_CPU_CORTEX_M33 AND CONFIG_TRUSTED_EXECUTION_SECURE)
    # Use secure device in cy_device_headers
    zephyr_library_compile_definitions(COMPONENT_SECURE_DEVICE)
  endif()

  add_subdirectory(core-lib)
  add_subdirectory(zephyr-ifx-cycfg)
  add_subdirectory(mtb-dsl-psb3xxx)
  add_subdirectory(mtb-template-psb3xxx)
endif()

if(CONFIG_SOC_FAMILY_INFINEON_CAT1C)
  zephyr_library_compile_definitions_ifdef(CONFIG_SOC_XMC7200_CORE_NAME_M7_0 CORE_NAME_CM7_0)
  zephyr_library_compile_definitions_ifdef(CONFIG_SOC_XMC7200_CORE_NAME_M7_1 CORE_NAME_CM7_1)
  zephyr_library_compile_definitions_ifdef(CONFIG_SOC_SERIES_CYT4XX_M7_0 CORE_NAME_CM7_0)
  zephyr_library_compile_definitions_ifdef(CONFIG_SOC_SERIES_CYT4XX_M7_1 CORE_NAME_CM7_1)
endif()

if(CONFIG_SOC_SERIES_PSC3)
  # PDL sources here do not pull in infineon_kconfig.h, so repeat what it
  # sets for drivers/ - both need the same macros to see a consistent header.
  zephyr_library_compile_definitions(COMPONENT_CAT1B)
  zephyr_library_compile_definitions(COMPONENT_CM33)
  zephyr_library_compile_definitions(CORE_NAME_CM33_0)
  zephyr_library_compile_definitions_ifdef(CONFIG_TRUSTED_EXECUTION_SECURE COMPONENT_SECURE_DEVICE)

  zephyr_library_compile_definitions(FLASH_BOOT)
  zephyr_library_compile_definitions(CY_PDL_FLASH_BOOT)
  zephyr_library_compile_definitions(NORMAL_PROVISIONED_LCS)

  if(CONFIG_SOC_DIE_PSC3M6 OR CONFIG_SOC_DIE_PSC3M8)
    dt_nodelabel(ifx_flash_node NODELABEL "flash0")
    dt_nodelabel(ifx_sram_node NODELABEL "sram0")
    dt_reg_size(ifx_flash_size PATH ${ifx_flash_node})
    dt_reg_size(ifx_sram_size PATH ${ifx_sram_node})
    zephyr_library_compile_definitions(USER_FLASH_S_SIZE=${ifx_flash_size})
    zephyr_library_compile_definitions(USER_SRAM_S_SIZE=${ifx_sram_size})
  else()
    zephyr_library_compile_definitions(CY_USING_HAL)
    zephyr_library_compile_definitions(USER_FLASH_S_SIZE=0x10000)
    zephyr_library_compile_definitions(USER_SRAM_S_SIZE=0x4000)
  endif()

  add_subdirectory(zephyr-ifx-cycfg)
endif()

if(CONFIG_SOC_DIE_PSC3M6)
  add_subdirectory(mtb-dsl-psc3m6)
  add_subdirectory(mtb-template-psc3m6)
endif()

if(CONFIG_SOC_DIE_PSC3M8)
  add_subdirectory(mtb-dsl-psc3m8)
  add_subdirectory(mtb-template-psc3m8)
endif()

## Add Wi-Fi assets for AIROC devices
if(CONFIG_WIFI_AIROC_WHD)
  add_subdirectory(whd-expansion)

  if(NOT CONFIG_SOC_FAMILY_INFINEON_CAT1
  AND NOT CONFIG_SOC_FAMILY_PSOC6_LEGACY
  AND NOT CONFIG_SOC_FAMILY_INFINEON_EDGE)
  add_subdirectory(core-lib)
  endif()

  ## Add abstraction-rtos sources
  add_subdirectory_ifndef(CONFIG_SOC_FAMILY_INFINEON_CAT1 abstraction-rtos)
endif()

## Add BT assets for AIROC devices
if(CONFIG_BT_AIROC)
  add_subdirectory(btstack-integration)

  # On CYW20829/CYW89829 B0 silicon the BLE controller boot leaves CLK_HF0 on
  # the 48 MHz BLE ECO path. The btstack-integration HCI layer restores CLK_HF0
  # to the 96 MHz FLL path on CY_BT_IPC_BOOT_FULLY_UP, but only when
  # COMPONENT_CYW20829B0 / COMPONENT_CYW89829B0 is defined. Scope the macro to
  # this HAL library (not a global define) so the restore is compiled in.
  zephyr_library_compile_definitions_ifdef(CONFIG_SOC_CYW20829_B0 COMPONENT_CYW20829B0)
  zephyr_library_compile_definitions_ifdef(CONFIG_SOC_CYW89829_B0 COMPONENT_CYW89829B0)
endif()

if(CONFIG_BT_PSOC6_BLESS)
  add_subdirectory(bless)
endif()

if(CONFIG_SOC_FAMILY_INFINEON_PSOC4)
  ## Add core-lib sources for PSCO4 devices
  add_subdirectory(core-lib)

  ## Add mtb-pdl-cat2 sources for PSCO4 devices
  add_subdirectory(mtb-pdl-cat2)

  ## Add mtb-template-cat2 sources for PSCO4 devices
  add_subdirectory(mtb-template-cat2)

  ## Add abstraction-rtos sources
  add_subdirectory(abstraction-rtos)
endif()
