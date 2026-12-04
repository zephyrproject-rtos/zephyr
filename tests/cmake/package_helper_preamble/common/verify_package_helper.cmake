# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Nordic Semiconductor ASA
#
# Test-only helper (not part of Zephyr's build system).
# Included from each fixture's hand-written post_configure.cmake at the end of the
# app's CMakeLists.txt during Twister configure. Runs cmake -P package_helper.cmake
# and checks artifacts.
#
# Extra Kconfig .conf preamble (MODULES=kconfig): PH_TEST_CONFIG_SYMBOL
# Devicetree .overlay preamble (MODULES=dts): PH_TEST_DTS_PATTERN in zephyr.dts
#
# Optional:
#   PH_TEST_EXPECT_WARNING  Substring that must appear in cmake output (stderr+stdout)

if(NOT DEFINED PH_TEST_CONFIG_SYMBOL AND NOT DEFINED PH_TEST_DTS_PATTERN)
  message(FATAL_ERROR
    "Set PH_TEST_CONFIG_SYMBOL (Kconfig .conf) or PH_TEST_DTS_PATTERN (DTS .overlay)")
endif()

if(DEFINED PH_TEST_CONFIG_SYMBOL AND DEFINED PH_TEST_DTS_PATTERN)
  message(FATAL_ERROR "Set only one of PH_TEST_CONFIG_SYMBOL or PH_TEST_DTS_PATTERN")
endif()

if(CMAKE_VERSION VERSION_LESS 3.29.0)
  message(FATAL_ERROR
    "package_helper preamble tests require CMake 3.29 or newer (found ${CMAKE_VERSION})")
endif()

if(NOT DEFINED BOARD)
  message(FATAL_ERROR "BOARD must be set (Twister/native_sim configure)")
endif()

if(DEFINED PH_TEST_CONFIG_SYMBOL)
  set(ph_modules kconfig)
else()
  set(ph_modules dts)
endif()

set(ph_build "${CMAKE_BINARY_DIR}/package_helper_verify")

file(REMOVE_RECURSE "${ph_build}")

execute_process(
  COMMAND ${CMAKE_COMMAND}
    -DBOARD=${BOARD}
    -B ${ph_build}
    -S ${CMAKE_CURRENT_SOURCE_DIR}
    -DMODULES=${ph_modules}
    -P $ENV{ZEPHYR_BASE}/cmake/package_helper.cmake
  RESULT_VARIABLE ph_result
  ERROR_VARIABLE ph_stderr
  OUTPUT_VARIABLE ph_stdout
)
set(ph_output "${ph_stderr}${ph_stdout}")

if(NOT ph_result EQUAL 0)
  message(FATAL_ERROR
    "package_helper.cmake failed (${ph_result}):\n${ph_output}")
endif()

if(DEFINED PH_TEST_EXPECT_WARNING)
  if(NOT "${ph_output}" MATCHES "${PH_TEST_EXPECT_WARNING}")
    message(FATAL_ERROR
      "package_helper.cmake did not emit expected warning containing:\n"
      "${PH_TEST_EXPECT_WARNING}\n"
      "Output was:\n${ph_output}")
  endif()
endif()

if(DEFINED PH_TEST_CONFIG_SYMBOL)
  set(ph_dotconfig "${ph_build}/zephyr/.config")
  if(NOT EXISTS "${ph_dotconfig}")
    message(FATAL_ERROR "package_helper did not produce ${ph_dotconfig}")
  endif()
  file(READ "${ph_dotconfig}" ph_artifact)
  if(NOT "${ph_artifact}" MATCHES "(^|\n)${PH_TEST_CONFIG_SYMBOL}=y(\n|$)")
    message(FATAL_ERROR
      "${PH_TEST_CONFIG_SYMBOL}=y not found in ${ph_dotconfig} (Kconfig fragment not applied)")
  endif()
else()
  set(ph_dts "${ph_build}/zephyr/zephyr.dts")
  if(NOT EXISTS "${ph_dts}")
    message(FATAL_ERROR "package_helper did not produce ${ph_dts}")
  endif()
  file(READ "${ph_dts}" ph_artifact)
  if(NOT "${ph_artifact}" MATCHES "${PH_TEST_DTS_PATTERN}")
    message(FATAL_ERROR
      "DTS overlay not applied: pattern not found in ${ph_dts}:\n  ${PH_TEST_DTS_PATTERN}")
  endif()
endif()
