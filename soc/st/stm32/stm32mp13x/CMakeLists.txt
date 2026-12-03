# Copyright (c) 2025 STMicroelectronics
#
# SPDX-License-Identifier: Apache-2.0

zephyr_include_directories(${ZEPHYR_BASE}/drivers)
zephyr_sources(
  soc.c
  )

zephyr_include_directories(.)

if(CONFIG_BUILD_WITH_TFA)
  # TF-A BL2 loads Zephyr from the FIP and runs it as BL32 in secure state.
  math(EXPR load_address "${CONFIG_FLASH_BASE_ADDRESS} + ${CONFIG_FLASH_LOAD_OFFSET}"
       OUTPUT_FORMAT HEXADECIMAL
  )
  dt_chosen(flash_path PROPERTY "zephyr,flash")
  dt_chosen(sram_path PROPERTY "zephyr,sram")
  dt_reg_addr(flash_base PATH ${flash_path})
  dt_reg_size(flash_size PATH ${flash_path})
  dt_reg_addr(sram_base PATH ${sram_path})
  dt_reg_size(sram_size PATH ${sram_path})
  math(EXPR bl32_max_size "${CONFIG_FLASH_SIZE} * 1024" OUTPUT_FORMAT HEXADECIMAL)

  set(fw_config_in ${PROJECT_BINARY_DIR}/tfa_fw_config.dts.in)
  set(fw_config_dts ${PROJECT_BINARY_DIR}/tfa_fw_config.dts)
  set(fw_config ${PROJECT_BINARY_DIR}/tfa_fw_config.dtb)
  set(fip ${PROJECT_BINARY_DIR}/fip.bin)
  configure_file(${CMAKE_CURRENT_SOURCE_DIR}/tfa_fw_config.dts.in ${fw_config_in} @ONLY)

  # The template takes the TZC-400 attribute macros from the TF-A headers.
  zephyr_dt_preprocess(
    CPP ${CMAKE_C_COMPILER}
    SOURCE_FILES ${fw_config_in}
    OUT_FILE ${fw_config_dts}
    INCLUDE_DIRECTORIES ${ZEPHYR_TRUSTED_FIRMWARE_A_MODULE_DIR}/include
  )

  if(CONFIG_TFA_MAKE_BUILD_TYPE_DEBUG)
    set(tfa_build_type debug)
  else()
    set(tfa_build_type release)
  endif()
  set(fiptool ${CMAKE_BINARY_DIR}/tfa/${TFA_PLAT}/${tfa_build_type}/tools/fiptool/fiptool)

  add_custom_command(
    OUTPUT ${fip}
    COMMAND ${DTC} -I dts -O dtb -o ${fw_config} ${fw_config_dts}
    COMMAND ${fiptool} create --fw-config ${fw_config}
            --tos-fw ${PROJECT_BINARY_DIR}/${CONFIG_KERNEL_BIN_NAME}.bin ${fip}
    DEPENDS ${fw_config_dts} ${PROJECT_BINARY_DIR}/${CONFIG_KERNEL_BIN_NAME}.bin
    BYPRODUCTS ${fw_config}
  )
  add_custom_target(tfa_fip ALL DEPENDS ${fip})
  add_dependencies(tfa_fip tfa)
endif()

set(SOC_LINKER_SCRIPT ${ZEPHYR_BASE}/include/zephyr/arch/arm/cortex_a_r/scripts/linker.ld CACHE INTERNAL "")
