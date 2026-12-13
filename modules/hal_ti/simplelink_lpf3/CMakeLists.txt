# Copyright (c) 2024 Texas Instruments Incorporated
#
# SPDX-License-Identifier: Apache-2.0

# All targets in this file are for Cortex-M0P

set(lpf3_dir "${ZEPHYR_CURRENT_MODULE_DIR}/simplelink_lpf3")
set(lpf3_source_dir "${lpf3_dir}/source")
set(lpf3_drivers_dir "${lpf3_source_dir}/ti/drivers")
set(lpf3_device_dir "${lpf3_source_dir}/ti/devices/cc23x0r5")
set(lpf3_board_dir "${lpf3_source_dir}/ti/boards/cc23x0r5")

zephyr_library_named(hal_ti_simplelink_lpf3)

zephyr_library_compile_definitions_ifdef(CONFIG_SOC_CC2340R5 DeviceFamily_CC23X0R5)

zephyr_include_directories(
  "${lpf3_device_dir}"
  "${lpf3_source_dir}"
)

# Driverlib
zephyr_library_sources(
  "${lpf3_device_dir}/driverlib/aes_gcc.s"
  "${lpf3_device_dir}/driverlib/udma.c"
  "${lpf3_device_dir}/driverlib/gpio.c"
  "${lpf3_device_dir}/driverlib/interrupt.c"
  "${lpf3_device_dir}/driverlib/lrfd.c"
  "${lpf3_device_dir}/driverlib/setup.c"
  "${lpf3_device_dir}/driverlib/uart.c"
  "${lpf3_device_dir}/driverlib/spi.c"
  "${lpf3_device_dir}/driverlib/adc.c"
  "${lpf3_device_dir}/driverlib/cpu.c"
  "${lpf3_device_dir}/driverlib/i2c.c"
)

zephyr_library_sources(
  # Default Simplelink configurations
  "${lpf3_drivers_dir}/config_defaults.c"

  # Utils
  "${lpf3_drivers_dir}/utils/List.c"
  "${lpf3_drivers_dir}/utils/Random.c"

  # Drivers
  "${lpf3_drivers_dir}/AESCCM.c"
  "${lpf3_drivers_dir}/AESCMAC.c"
  "${lpf3_drivers_dir}/AESCTR.c"
  "${lpf3_drivers_dir}/AESCTRDRBG.c"
  "${lpf3_drivers_dir}/AESECB.c"
  "${lpf3_drivers_dir}/ECDH.c"
  "${lpf3_drivers_dir}/RNG.c"
  "${lpf3_drivers_dir}/aesccm/AESCCMLPF3.c"
  "${lpf3_drivers_dir}/aescmac/AESCMACLPF3.c"
  "${lpf3_drivers_dir}/aesctr/AESCTRLPF3.c"
  "${lpf3_drivers_dir}/aesctrdrbg/AESCTRDRBGXX.c"
  "${lpf3_drivers_dir}/aesecb/AESECBLPF3.c"
  "${lpf3_drivers_dir}/cryptoutils/aes/AESCommonLPF3.c"
  "${lpf3_drivers_dir}/cryptoutils/cryptokey/CryptoKeyPlaintext.c"
  "${lpf3_drivers_dir}/cryptoutils/sharedresources/CryptoResourceLPF3.c"
  "${lpf3_drivers_dir}/cryptoutils/utils/CryptoUtils.c"
  "${lpf3_drivers_dir}/dma/UDMALPF3.c"
  "${lpf3_drivers_dir}/rng/RNGLPF3RF.c"

  "${lpf3_drivers_dir}/Temperature.c"
  "${lpf3_drivers_dir}/power/PowerCC23X0.c"
  "${lpf3_drivers_dir}/temperature/TemperatureLPF3.c"
  "${lpf3_drivers_dir}/batterymonitor/BatMonSupportLPF3.c"
  "${lpf3_drivers_dir}/batterymonitor/BatteryMonitorLPF3.c"
)

# DPL
zephyr_library_sources(
  dpl/MutexP_zephyr.c
  dpl/SemaphoreP_zephyr.c
  dpl/ClockP_zephyr.c
  dpl/HwiP_zephyr.c
  dpl/SwiP_zephyr.c
  dpl/TaskP_zephyr.c
  dpl/MessageQueueP_zephyr.c
)
zephyr_library_sources_ifdef(CONFIG_EVENTS dpl/EventP_zephyr.c)

zephyr_linker_sources(RAM_SECTIONS dma.ld)

# Radio Control Layer (RCL) driver
if(CONFIG_SOC_FAMILY_TI_SIMPLELINK_RCL_DRIVER)
  zephyr_include_directories("${lpf3_board_dir}")

  zephyr_library_sources(
    "${lpf3_drivers_dir}/rcl/LRF.c"
    "${lpf3_drivers_dir}/rcl/LRFCC23X0.c"
    "${lpf3_drivers_dir}/rcl/RCL_Buffer.c"
    "${lpf3_drivers_dir}/rcl/RCL_Debug.c"
    "${lpf3_drivers_dir}/rcl/RCL_Profiling.c"
    "${lpf3_drivers_dir}/rcl/RCL_Scheduler.c"
    "${lpf3_drivers_dir}/rcl/RCL_Tracer.c"
    "${lpf3_drivers_dir}/rcl/RCL.c"
    "${lpf3_drivers_dir}/rcl/handlers/adc_noise.c"
    "${lpf3_drivers_dir}/rcl/handlers/ble_cs.c"
    "${lpf3_drivers_dir}/rcl/handlers/ble5.c"
    "${lpf3_drivers_dir}/rcl/handlers/generic.c"
    "${lpf3_drivers_dir}/rcl/hal/cc23x0/hal_cc23x0.c"
    "${lpf3_drivers_dir}/rcl/wrappers/RCL_AdcNoise.c"

    # RF patches
    "${lpf3_device_dir}/rf_patches/lrf_mce_binary_ble5_cc23x0r5.c"
    "${lpf3_device_dir}/rf_patches/lrf_mce_binary_ble_cs_cc23x0r5.c"
    "${lpf3_device_dir}/rf_patches/lrf_mce_binary_common_cc23x0r5.c"
    "${lpf3_device_dir}/rf_patches/lrf_mce_binary_genfsk_cc23x0r5.c"
    "${lpf3_device_dir}/rf_patches/lrf_mce_binary_ieee_cc23x0r5.c"
    "${lpf3_device_dir}/rf_patches/lrf_pbe_binary_ble5_cc23x0r5.c"
    "${lpf3_device_dir}/rf_patches/lrf_pbe_binary_ble_cs_cc23x0r5.c"
    "${lpf3_device_dir}/rf_patches/lrf_pbe_binary_common_cc23x0r5.c"
    "${lpf3_device_dir}/rf_patches/lrf_pbe_binary_generic_cc23x0r5.c"
    "${lpf3_device_dir}/rf_patches/lrf_pbe_binary_ieee_cc23x0r5.c"
    "${lpf3_device_dir}/rf_patches/lrf_rfe_binary_ble5_cc23x0r5.c"
    "${lpf3_device_dir}/rf_patches/lrf_rfe_binary_ble5_nopll_cc23x0r5.c"
    "${lpf3_device_dir}/rf_patches/lrf_rfe_binary_ble_cs_cc23x0r5.c"
    "${lpf3_device_dir}/rf_patches/lrf_rfe_binary_ble_cs_nopll_cc23x0r5.c"
    "${lpf3_device_dir}/rf_patches/lrf_rfe_binary_coherent_pll_cc23x0r5.c"
    "${lpf3_device_dir}/rf_patches/lrf_rfe_binary_coherent_pll_nopll_cc23x0r5.c"
    "${lpf3_device_dir}/rf_patches/lrf_rfe_binary_common_cc23x0r5.c"
    "${lpf3_device_dir}/rf_patches/lrf_rfe_binary_common_nopll_cc23x0r5.c"
    "${lpf3_device_dir}/rf_patches/lrf_rfe_binary_genfsk_cc23x0r5.c"
    "${lpf3_device_dir}/rf_patches/lrf_rfe_binary_genfsk_nopll_cc23x0r5.c"
    "${lpf3_device_dir}/rf_patches/lrf_rfe_binary_ieee_cc23x0r5.c"
    "${lpf3_device_dir}/rf_patches/lrf_rfe_binary_ieee_nopll_cc23x0r5.c"

    # RF settings
    "${lpf3_board_dir}/rcl_settings_adc_noise.c"
  )

  zephyr_library_sources_ifdef(CONFIG_SOC_FAMILY_TI_SIMPLELINK_RCL_DRIVER_RF_SETTING_PREGEN
    "${lpf3_board_dir}/rcl_settings_ble.c"
  )
endif()
