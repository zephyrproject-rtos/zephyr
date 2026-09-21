# SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
# SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
#
# SPDX-License-Identifier: Apache-2.0

set(pdl_dir ${ZEPHYR_HAL_INFINEON_MODULE_DIR}/mtb-dsl-psb3xxx/pdl)

set(pdl_drv_src_dir ${pdl_dir}/drivers/source)
set(pdl_dev_connect_dir ${pdl_dir}/devices)

# Generate PDL specific SOC defines
zephyr_library_compile_definitions($<UPPER_CASE:${CONFIG_SOC}>)

# SRF needs the mtb-srf middleware, which is not built for this target;
# without CY_SRF_DISABLE, TrustZone PDL headers enable SRF integration.
zephyr_library_compile_definitions(CY_SRF_DISABLE)

# Add device headers
zephyr_include_directories(
  ${pdl_dir}/drivers/include
  ${pdl_dev_connect_dir}/include
  ${pdl_dev_connect_dir}/include/ip
)
zephyr_library_sources(${pdl_dev_connect_dir}/source/cy_device.c)

zephyr_library_sources(${pdl_drv_src_dir}/TOOLCHAIN_GCC_ARM/cy_syslib_ext.S)

if(CONFIG_USE_INFINEON_UART OR CONFIG_USE_INFINEON_I2C OR CONFIG_USE_INFINEON_SPI)
  zephyr_library_sources(${pdl_drv_src_dir}/cy_scb_common.c)
endif()

zephyr_library_sources_ifdef(CONFIG_USE_INFINEON_I2C ${pdl_drv_src_dir}/cy_scb_i2c.c)
zephyr_library_sources_ifdef(CONFIG_USE_INFINEON_PWM ${pdl_drv_src_dir}/cy_tcpwm_pwm.c)
zephyr_library_sources_ifdef(CONFIG_USE_INFINEON_SPI ${pdl_drv_src_dir}/cy_scb_spi.c)
zephyr_library_sources_ifdef(CONFIG_USE_INFINEON_TIMER ${pdl_drv_src_dir}/cy_tcpwm_counter.c)
zephyr_library_sources_ifdef(CONFIG_USE_INFINEON_UART ${pdl_drv_src_dir}/cy_scb_uart.c)

# Common part
zephyr_library_sources(
  ${pdl_drv_src_dir}/cy_gpio.c
  ${pdl_drv_src_dir}/cy_sysclk_v2.c
  ${pdl_drv_src_dir}/cy_sysclk_srip.c
  ${pdl_drv_src_dir}/cy_wdt.c
  ${pdl_drv_src_dir}/cy_syspm_pdcm.c
  ${pdl_drv_src_dir}/cy_syslib.c
  ${pdl_drv_src_dir}/cy_syspm_v5.c
  ${pdl_drv_src_dir}/cy_syspm_srip.c
  ${pdl_drv_src_dir}/cy_syspm_ppu.c
  ${pdl_drv_src_dir}/ppu_v1.c
)
