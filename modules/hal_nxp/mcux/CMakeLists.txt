# Copyright 2025 NXP
#
# SPDX-License-Identifier: Apache-2.0

set(MCUX_SDK_PROJECT_NAME ${ZEPHYR_CURRENT_LIBRARY})

if(CONFIG_SOC_LPC11U66
    OR CONFIG_SOC_LPC11U68
    OR CONFIG_SOC_LPC54114
    OR CONFIG_SOC_MIMX8ML8_A53
    OR CONFIG_SOC_MIMX8ML8_ADSP
    OR CONFIG_SOC_MIMX8MM6_A53
    OR CONFIG_SOC_MIMX8MN6_A53
    OR CONFIG_SOC_MIMX8QM6
    OR CONFIG_SOC_MIMX8QX6
    OR CONFIG_SOC_MIMX8UD7_ADSP
    OR CONFIG_SOC_MIMX9352_A55
    OR CONFIG_SOC_MIMX9596_A55
    OR CONFIG_SOC_MK64F12
    OR CONFIG_SOC_MK66F18
    OR CONFIG_SOC_MK80F25615
    OR CONFIG_SOC_MK82F25615
    OR CONFIG_SOC_MKE14F16
    OR CONFIG_SOC_MKE16F16
    OR CONFIG_SOC_MKE18F16
    OR CONFIG_SOC_MKL25Z4
    OR CONFIG_SOC_MKV56F24
    OR CONFIG_SOC_MKV58F24
    OR CONFIG_SOC_MKW22D5
    OR CONFIG_SOC_MKW24D5
    OR CONFIG_SOC_MKW40Z4
    OR CONFIG_SOC_MKW41Z4
    OR CONFIG_SOC_MIMX9131
    OR CONFIG_SOC_MIMX9111
    )

    set (CONFIG_SOC_SDKNG_UNSUPPORTED ON)

endif()

# Translate the SoC name and part number into the mcux device and cpu
# name respectively.
# When this code completes, the following variables will be defined:
# MCUX_DEVICE: SOC name, suffixed by core name when using a dual core part.
#              Example: MIMXRT595S_cm33, or LPC55S36
# MCUX_CPU: "CPU"+ SOC part number, followed by core name when using a dual core part.
#              Example: CPU_MIMXRT595SFAWC_cm33, or  CPU_LPC55S36JBD100
# MCU_DEVICE_PATH: SOC name without core suffix. Must match the name of the
#              folder in MCUX HAL. IE MIMXRT595S, or LPC55S36

string(TOUPPER ${CONFIG_SOC} MCUX_DEVICE_PATH)
string(TOUPPER ${CONFIG_SOC} MCUX_DEVICE)
set(MCUX_CPU CPU_${CONFIG_SOC_PART_NUMBER})

if(DEFINED CONFIG_MCUX_CORE_SUFFIX)
  string(APPEND MCUX_DEVICE ${CONFIG_MCUX_CORE_SUFFIX})
  string(APPEND MCUX_CPU ${CONFIG_MCUX_CORE_SUFFIX})
endif()

if(DEFINED CONFIG_SOC_SDKNG_UNSUPPORTED)
  # Include Entry cmake component
  add_subdirectory(mcux-sdk)

else() # CONFIG_SOC_SDKNG_UNSUPPORTED

 add_subdirectory(mcux-sdk-ng)

endif() # CONFIG_SOC_SDKNG_UNSUPPORTED

enable_language(C ASM)

if(CONFIG_CPU_CORTEX_A)
  zephyr_compile_definitions(FSL_SDK_DRIVER_QUICK_ACCESS_DISABLE)
else()
  if(CONFIG_MCUX_DATA_QUICK_ACCESS_SRAM)
    zephyr_linker_sources(RWDATA
      ${ZEPHYR_CURRENT_MODULE_DIR}/mcux/quick_access_data.ld
      )
  elseif(CONFIG_MCUX_DATA_QUICK_ACCESS_DTCM)
    zephyr_linker_sources(DTCM_SECTION
      ${ZEPHYR_CURRENT_MODULE_DIR}/mcux/quick_access_data.ld
      )
  endif()

  if(CONFIG_MCUX_CODE_QUICK_ACCESS_RAMFUNC)
    zephyr_linker_sources(RAMFUNC_SECTION
      ${ZEPHYR_CURRENT_MODULE_DIR}/mcux/quick_access_code.ld
      )
  elseif(CONFIG_MCUX_CODE_QUICK_ACCESS_ITCM)
    zephyr_linker_sources(ITCM_SECTION
      ${ZEPHYR_CURRENT_MODULE_DIR}/mcux/quick_access_code.ld
      )
  endif()
endif()

if(CONFIG_MCUX_NONCACHEABLE_NOCACHE)
  zephyr_linker_sources(NOCACHE_SECTION
    ${ZEPHYR_CURRENT_MODULE_DIR}/mcux/nocache.ld
    )
endif()

if(NOT CONFIG_ASSERT OR CONFIG_FORCE_NO_ASSERT)
  zephyr_compile_definitions(NDEBUG) # squelch fsl_flexcan.c warning
endif()

zephyr_compile_definitions_ifdef(
  CONFIG_ETH_NXP_ENET_ENHANCED_BD
  ENET_ENHANCEDBUFFERDESCRIPTOR_MODE
  )

zephyr_compile_definitions_ifdef(
  CONFIG_CLOCK_CONTROL_ARM_SCMI
  FSL_SDK_DISABLE_DRIVER_CLOCK_CONTROL=1
  )

zephyr_compile_definitions_ifdef(
  CONFIG_I2C_NXP_II2C
  I2C_RETRY_TIMES=40000
  )

# note: if FSL_IRQSTEER_ENABLE_MASTER_INT is not
# defined then it will automatically be defined
# and set to 1 via fsl_irqsteer.h
zephyr_library_compile_definitions_ifdef(CONFIG_NXP_IRQSTEER
  FSL_IRQSTEER_ENABLE_MASTER_INT=0
  )

zephyr_library_compile_definitions_ifdef(CONFIG_DAI_NXP_SAI
  MCUX_SDK_SAI_ALLOW_NULL_FIFO_WATERMARK=1
  )

zephyr_library_compile_definitions_ifdef(CONFIG_DAI_NXP_SAI
  MCUX_SDK_SAI_DISABLE_IMPLICIT_CHAN_CONFIG=1
  )

zephyr_library_compile_definitions_ifdef(CONFIG_NOCACHE_MEMORY
  __STARTUP_INITIALIZE_NONCACHEDATA
  )

zephyr_library_compile_definitions_ifdef(CONFIG_SOC_MCXA_EARLY_SRAM_ECC_INIT
  BYPASS_ECC_RAM_INIT
  )

if(CONFIG_HAS_MCUX_CACHE OR CONFIG_HAS_MCUX_XCACHE)
  zephyr_library_compile_definitions(FSL_SDK_ENABLE_DRIVER_CACHE_CONTROL)
endif()

# CMSIS SystemInit() disables the hardware watchdog by default
# (DISABLE_WDOG defaults to 1). Leave it running so the Zephyr watchdog
# driver can manage it when a SoC opts in and the boot-time disable policy
# asks to preserve it (see CONFIG_MCUX_SYSINIT_KEEP_WATCHDOG).
zephyr_library_compile_definitions_ifdef(CONFIG_MCUX_SYSINIT_KEEP_WATCHDOG
  DISABLE_WDOG=0
  )

# MCUX_SDK and MCUX_SDK_NG share wireless/framework_5.3.3, wifi_nxp
add_subdirectory_ifdef(CONFIG_IEEE802154_KW41Z
  ${ZEPHYR_CURRENT_MODULE_DIR}/mcux/middleware/wireless/framework_5.3.3
  ${CMAKE_CURRENT_BINARY_DIR}/middleware/wireless/framework
  )

add_subdirectory(${ZEPHYR_CURRENT_MODULE_DIR}/mcux/middleware
  ${CMAKE_CURRENT_BINARY_DIR}/middleware
  )
