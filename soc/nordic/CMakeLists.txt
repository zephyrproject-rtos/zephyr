# SPDX-License-Identifier: Apache-2.0

zephyr_library()

if(CONFIG_ARM)
  set(SOC_LINKER_SCRIPT ${ZEPHYR_BASE}/include/zephyr/arch/arm/cortex_m/scripts/linker.ld CACHE INTERNAL "SoC Linker script")
endif()

zephyr_library_sources(
  validate_base_addresses.c
  validate_binding_headers.c
  validate_enabled_instances.c
  validate_sram_app.c
  )

# Include dt-bindings headers into the build. This lets us validate all required
# DT values against the MDK, without having to conditionally include different
# headers for different SoCs.
set(dt_binding_includes ${DTS_INCLUDE_FILES})
list(FILTER dt_binding_includes INCLUDE REGEX "/dt-bindings/.*\.h$")

set(include_flag $<TARGET_PROPERTY:compiler,include_file>$<SEMICOLON>)

set_source_files_properties(
  validate_binding_headers.c
  DIRECTORY ${CMAKE_CURRENT_LIST_DIR}
  PROPERTIES COMPILE_OPTIONS "${include_flag}$<JOIN:${dt_binding_includes},;${include_flag}>"
)

if(CONFIG_SOC_HAS_TIMING_FUNCTIONS AND NOT CONFIG_BOARD_HAS_TIMING_FUNCTIONS)
  if(CONFIG_TIMING_FUNCTIONS)
    # Use nRF-specific timing calculations only if DWT is not present
    if(NOT CONFIG_CORTEX_M_DWT)
      zephyr_library_sources(timing.c)
    endif()
  endif()
endif()

if(CONFIG_BUILD_WITH_TFM)
  set_property(TARGET zephyr_property_target
    APPEND PROPERTY TFM_CMAKE_OPTIONS -DHAL_NORDIC_PATH=${ZEPHYR_HAL_NORDIC_MODULE_DIR}
  )

  if(CONFIG_SOC_NRF7120_TFM_MRAMC_SERVICE)
    set(nrf_mramc_service ON)
  else()
    set(nrf_mramc_service OFF)
  endif()

  if(CONFIG_SOC_SERIES_NRF71_TFM_RAM_CTRL_SERVICE)
    set(nrf_ram_ctrl_service ON)
  else()
    set(nrf_ram_ctrl_service OFF)
  endif()

  set_property(TARGET zephyr_property_target
    APPEND PROPERTY TFM_CMAKE_OPTIONS -DNRF_NS_STORAGE=${CONFIG_TFM_NRF_NS_STORAGE}
    APPEND PROPERTY TFM_CMAKE_OPTIONS -DSOC_NRF7120_TFM_MRAMC_SERVICE=${nrf_mramc_service}
    APPEND PROPERTY TFM_CMAKE_OPTIONS -DNRF_RAM_CTRL_SERVICE=${nrf_ram_ctrl_service}
  )
endif()

if(CONFIG_SOC_NRF_VPR_CODE_C_ARRAY)
  # Convert zephyr.bin to a C array, e.g. to be compiled into another image by sysbuild.
  # Rewritten only if the content changes, so consumers are not rebuilt needlessly.
  set(nrf_vpr_code_c_array ${PROJECT_BINARY_DIR}/include/generated/bin/image.c)

  # Address of the first byte of zephyr.bin, which is where the core starts executing.
  math(EXPR nrf_bin_start_addr "${CONFIG_SRAM_BASE_ADDRESS} + ${CONFIG_SRAM_OFFSET} + 0"
         OUTPUT_FORMAT HEXADECIMAL)

  set(nrf_vpr_code_c_array_args)
  if(CONFIG_SOC_NRF_VPR_CODE_C_ARRAY_COMPRESS)
    list(APPEND nrf_vpr_code_c_array_args --compress)
  endif()

  set_property(GLOBAL APPEND PROPERTY extra_post_build_commands
    COMMAND ${PYTHON_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/common/vpr/bin2c.py
            --file ${KERNEL_BIN_NAME}
            --address ${nrf_bin_start_addr}
            ${nrf_vpr_code_c_array_args}
            --output ${nrf_vpr_code_c_array}
  )
  set_property(GLOBAL APPEND PROPERTY extra_post_build_byproducts ${nrf_vpr_code_c_array})
endif()

add_subdirectory(${CONFIG_SOC_SERIES})

add_subdirectory(common)
