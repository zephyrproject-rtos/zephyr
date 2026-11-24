# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

if(NOT CONFIG_XIP OR NOT CONFIG_BUILD_OUTPUT_BIN)
  return()
endif()

if(CMAKE_HOST_WIN32)
  set(qconn_suffix ".exe")
elseif(CMAKE_HOST_APPLE)
  set(qconn_suffix "-macos")
elseif(CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux")
  set(qconn_suffix "-ubuntu")
endif()

if(DEFINED qconn_suffix)
  find_program(QCR373_QCONN_SECURE
    NAMES "QConn_Secure${qconn_suffix}"
    HINTS "${ZEPHYR_BASE}/tools/QConn_Secure/v1.3.9" "${WEST_TOPDIR}/tools/QConn_Secure/v1.3.9"
    DOC "Path to the QConn Secure executable"
  )
endif()

if(NOT QCR373_QCONN_SECURE)
  message(STATUS "QConn Secure not found. Only the raw QCR373 application binary will be built.")
  return()
endif()

# QConn Secure uses the fixed direct-XIP entry for this image.
if(CONFIG_FLASH_USES_MAPPED_PARTITION)
  dt_chosen(qcr373_xip_node PROPERTY "zephyr,code-partition")
  dt_reg_addr(qcr373_xip_base PATH "${qcr373_xip_node}")
else()
  dt_chosen(qcr373_xip_node PROPERTY "zephyr,flash")
  dt_reg_addr(qcr373_xip_base PATH "${qcr373_xip_node}")
  if(CONFIG_HAS_FLASH_LOAD_OFFSET)
    math(EXPR qcr373_xip_base "${qcr373_xip_base} + ${CONFIG_FLASH_LOAD_OFFSET}")
  endif()
endif()
if(NOT qcr373_xip_base EQUAL 0xb0000000 OR NOT CONFIG_ROM_START_OFFSET EQUAL 0)
  message(FATAL_ERROR "QCR373 direct XIP requires an entry at 0xB0000000")
endif()

set(qcr373_app_bin "${PROJECT_BINARY_DIR}/${KERNEL_BIN_NAME}")
set(qcr373_flash_bin "${PROJECT_BINARY_DIR}/${KERNEL_NAME}.flash.bin")
set(qcr373_pack_dir "${PROJECT_BINARY_DIR}/qconn_secure")
set(qcr373_pack_bin "${qcr373_pack_dir}/${KERNEL_BIN_NAME}")

# QConn Secure adds the BootROM header in place and writes auxiliary files beside the input.
add_custom_command(
  OUTPUT "${qcr373_flash_bin}"
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${qcr373_pack_dir}"
  COMMAND "${CMAKE_COMMAND}" -E copy "${qcr373_app_bin}" "${qcr373_pack_bin}"
  COMMAND "${CMAKE_COMMAND}" -E chdir "${qcr373_pack_dir}" "${QCR373_QCONN_SECURE}"
    --chipname=qcr373 "--imgfile=${qcr373_pack_bin}"
  COMMAND "${CMAKE_COMMAND}" -E rename "${qcr373_pack_bin}" "${qcr373_flash_bin}"
  DEPENDS "${qcr373_app_bin}" "${QCR373_QCONN_SECURE}"
  VERBATIM
)
add_custom_target(qcr373_flash_image ALL DEPENDS "${qcr373_flash_bin}")

set_property(TARGET runners_yaml_props_target PROPERTY bin_file "${qcr373_flash_bin}")
board_runner_args(qconn_flash --chipname=qcr373)
if(DEFINED qconn_suffix)
  find_program(QCR373_QCONN_FLASH
    NAMES "QConn_Flash_Cmd${qconn_suffix}"
    HINTS "${QCR373_QCONN_FLASH_DIR}"
          "${ZEPHYR_BASE}/tools/QConn_Flash/v2.0.7_qcr373"
          "${WEST_TOPDIR}/tools/QConn_Flash/v2.0.7_qcr373"
    DOC "Path to the QConn Flash executable"
  )
endif()
if(QCR373_QCONN_FLASH)
  board_runner_args(qconn_flash "--qconn-flash=${QCR373_QCONN_FLASH}")
endif()
board_set_flasher_ifnset(qconn_flash)
board_finalize_runner_args(qconn_flash)
