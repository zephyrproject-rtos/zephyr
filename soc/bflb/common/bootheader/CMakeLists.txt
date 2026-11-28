# Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
#
# SPDX-License-Identifier: Apache-2.0
# In this file we pretend Zephyr is just a fantasy so things are configured but nothing is built,
# so a flashable sysbuild domain and a valid devicetree are produced.

cmake_minimum_required(VERSION 3.28.0)
# To not build, this selects all modules up to only kconfig
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE} COMPONENTS zephyr_default:kconfig)
project(bootheader NONE)

# Silence CMake's unused-variable warning.
set(unused_tmp_var ${CMAKE_VERBOSE_MAKEFILE})

# Check the bootheader image is configured correctly
dt_chosen(bootheader_partition PROPERTY "zephyr,code-partition")
if(NOT DEFINED bootheader_partition)
  message(FATAL_ERROR "bootheader: no zephyr,code-partition chosen")
endif()
dt_chosen(bootheader_controller PROPERTY "zephyr,flash-controller")
if(NOT DEFINED bootheader_controller)
  message(FATAL_ERROR "bootheader: no zephyr,flash-controller chosen")
endif()
dt_chosen(bootheader_flash PROPERTY "zephyr,flash")
if(NOT DEFINED bootheader_flash)
  message(FATAL_ERROR "bootheader: no zephyr,flash chosen")
endif()
dt_reg_addr(bootheader_partition_offset PATH "${bootheader_partition}")
dt_reg_addr(bootheader_controller_offset PATH "${bootheader_controller}")
dt_reg_size(bootheader_partition_size PATH "${bootheader_partition}")
dt_prop(bootheader_flash_erase_size PATH "${bootheader_flash}"
        PROPERTY "erase-block-size"
)
math(EXPR bootheader_partition_size "${bootheader_partition_size} + 0")
math(EXPR bootheader_flash_erase_size "${bootheader_flash_erase_size} + 0")

if(NOT bootheader_partition_offset STREQUAL bootheader_controller_offset)
  message(FATAL_ERROR "bootheader: ${bootheader_partition} is not at offset 0, it must be.")
endif()

if(NOT bootheader_partition_size GREATER_EQUAL bootheader_flash_erase_size)
  message(FATAL_ERROR
          "bootheader: ${bootheader_partition} size must be equal or greater than the erase size.")
endif()

if(NOT bootheader_partition_size GREATER_EQUAL 512)
  message(FATAL_ERROR
          "bootheader: ${bootheader_partition} size must be equal or greater than 512.")
endif()

zephyr_get(FIRST_BUILD_DIR SYSBUILD LOCAL)
if(NOT FIRST_BUILD_DIR)
  message(FATAL_ERROR "bootheader must be built through sysbuild")
endif()

load_cache(${FIRST_BUILD_DIR} READ_WITH_PREFIX FIRST_
           BYPRODUCT_KERNEL_ELF_NAME
           BYPRODUCT_KERNEL_BIN_NAME
)

set(additional_args)

if(CONFIG_BOOTHEADER_USE_SCHEMA)
  if(NOT EXISTS ${CONFIG_BOOTHEADER_SCHEMA_FILE})
    message(FATAL_ERROR "Bootheader schema ${CONFIG_BOOTHEADER_SCHEMA_FILE} not found")
  endif()
  list(APPEND additional_args "--dts-schema" "${CONFIG_BOOTHEADER_SCHEMA_FILE}")
endif()

if(CONFIG_BOOTHEADER_NO_HASH)
  list(APPEND additional_args "--no-hash")
endif()

set(BOOTHEADER_GEN_EXECUTABLE "bflb_bootheader_gen")

set(PROJECT_BINARY_DIR ${APPLICATION_BINARY_DIR}/zephyr)

set(bootheader_bin ${PROJECT_BINARY_DIR}/bootheader.bin)
set(bootheader_json ${PROJECT_BINARY_DIR}/bootheader.json)
add_custom_command(
  OUTPUT  ${bootheader_bin}
  COMMAND ${BOOTHEADER_GEN_EXECUTABLE}
          "--build-dir" "${FIRST_BUILD_DIR}"
          "-o" "${bootheader_bin}"
          "-e" "${bootheader_json}"
          $<$<BOOL:${CMAKE_VERBOSE_MAKEFILE}>:--verbose>
          ${additional_args}
  # Regenerate when first image is different for image hash
  DEPENDS ${FIRST_BYPRODUCT_KERNEL_ELF_NAME} ${FIRST_BYPRODUCT_KERNEL_BIN_NAME}
  COMMENT "Generating bootheader from ${FIRST_BUILD_DIR}"
)

add_custom_target(bootheader ALL DEPENDS ${bootheader_bin})

# The configuration for flashing the bootheader should effectively be the same as the first image's
set(first_runners_yaml ${FIRST_BUILD_DIR}/zephyr/runners.yaml)
if(NOT EXISTS ${first_runners_yaml})
  message(FATAL_ERROR "${first_runners_yaml} not found")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${first_runners_yaml})

# Replace binary with this one
yaml_load(FILE ${first_runners_yaml} NAME bootheader_runners)
yaml_get(board_dir NAME bootheader_runners KEY config board_dir)
# We only need bin_file and board_dir, additionally prevents an attempt at west debug in that domain
yaml_remove(NAME bootheader_runners KEY config)
yaml_set(NAME bootheader_runners KEY config board_dir VALUE ${board_dir})
yaml_set(NAME bootheader_runners KEY config bin_file VALUE ${bootheader_bin})
yaml_save(NAME bootheader_runners FILE ${PROJECT_BINARY_DIR}/runners.yaml)
