# SPDX-License-Identifier: Apache-2.0

board_set_flasher_ifnset(esp32)
board_set_debugger_ifnset(openocd)

board_runner_args(openocd  --no-halt --no-targets --no-load --target-handle _TARGETNAME_0)

# Set hardware watchpoint limit based on SOC capabilities
if(CONFIG_SOC_SERIES_ESP32C3)
  set(ESP_HW_WATCHPOINT_LIMIT 8)
elseif(CONFIG_SOC_SERIES_ESP32C6 OR CONFIG_SOC_SERIES_ESP32H2 OR CONFIG_SOC_SERIES_ESP32P4)
  set(ESP_HW_WATCHPOINT_LIMIT 4)
elseif(CONFIG_SOC_SERIES_ESP32C5)
  set(ESP_HW_WATCHPOINT_LIMIT 3)
else()
  # ESP32, ESP32-S2, ESP32-S3, ESP32-C2 all have 2 watchpoints
  set(ESP_HW_WATCHPOINT_LIMIT 2)
endif()
board_runner_args(openocd  --gdb-init "set remote hardware-watchpoint-limit ${ESP_HW_WATCHPOINT_LIMIT}")

include(${ZEPHYR_BASE}/soc/espressif/common/image_offset.cmake)
espressif_image_offset(esp_app_offset)

board_runner_args(openocd  --gdb-init "maintenance flush register-cache")
board_runner_args(openocd  --gdb-init "mon reset halt")
board_runner_args(openocd  --gdb-init "thb main")

# Set the application offset in the gdb-attach handler of the target, so that OpenOCD maps the
# flash regions for any GDB, including one connected to "west debugserver". An OpenOCD without
# the esp command is left alone. APP CPU and LP core images do not run on the debugged CPU.
if(NOT CONFIG_SOC_FAMILY_ESPRESSIF_APPCPU_TARGET AND NOT CONFIG_SOC_FAMILY_ESPRESSIF_LPCORE_TARGET)
  set(esp_gdb_attach
      "[$_TARGETNAME_0 cget -event gdb-attach]\\nesp appimage_offset ${esp_app_offset}")
  board_runner_args(openocd "--cmd-pre-init=if {[info exists _TARGETNAME_0] && \
[llength [info commands esp]]} {$_TARGETNAME_0 configure -event gdb-attach \"${esp_gdb_attach}\"}")
endif()

board_runner_args(openocd  --file-type=bin)
board_runner_args(openocd  "--flash-address=${esp_app_offset}")
board_runner_args(openocd  --cmd-load "program_esp")
board_runner_args(openocd  --cmd-verify "esp verify_bank_hash 0")

# Use Espressif's OpenOCD from the openocd-esp32 Python package, which
# 'west packages pip --install' installs. It replaces the OpenOCD found by FindHostTools,
# unless the user set OPENOCD or OPENOCD_DEFAULT_PATH (CMake cache, sysbuild or
# environment), so that the OpenOCD binary and its scripts always come as a pair.
set(esp_openocd_cached "$CACHE{OPENOCD}")
find_program(esp_openocd_autodetected openocd NO_CACHE)
zephyr_get(esp_openocd_selected VAR OPENOCD)
zephyr_get(esp_openocd_scripts_selected VAR OPENOCD_DEFAULT_PATH)
# The Zephyr SDK sets OPENOCD_DEFAULT_PATH to the scripts in its host tools: any other value
# is the user's, whether set as a CMake variable, in the cache, by sysbuild or in the environment.
set(esp_openocd_sdk_scripts FALSE)
if(HOST_TOOLS_HOME AND OPENOCD_DEFAULT_PATH)
  cmake_path(IS_PREFIX HOST_TOOLS_HOME "${OPENOCD_DEFAULT_PATH}" NORMALIZE esp_openocd_sdk_scripts)
endif()

set(esp_openocd_use_package TRUE)
if((esp_openocd_cached AND NOT esp_openocd_cached STREQUAL esp_openocd_autodetected) OR
   NOT "${esp_openocd_selected}" STREQUAL "${esp_openocd_cached}")
  set(esp_openocd_use_package FALSE)
elseif(DEFINED ENV{OPENOCD})
  # Let zephyr_get() fall through to the OPENOCD environment variable.
  unset(OPENOCD CACHE)
  set(esp_openocd_use_package FALSE)
endif()
if(DEFINED CACHE{OPENOCD_DEFAULT_PATH} OR
   NOT "${esp_openocd_scripts_selected}" STREQUAL "${OPENOCD_DEFAULT_PATH}" OR
   (OPENOCD_DEFAULT_PATH AND NOT esp_openocd_sdk_scripts))
  set(esp_openocd_use_package FALSE)
endif()

# zephyr_get() prefers a value from another scope, such as sysbuild, over the cache and the
# variables set here: such a value is the user's. Probe for one with a placeholder, after
# dropping the cached search result, which FindHostTools repeats on the next CMake run.
if(esp_openocd_use_package)
  unset(OPENOCD CACHE)
  set(esp_openocd_default_path "${OPENOCD_DEFAULT_PATH}")
  set(OPENOCD ESP_OPENOCD_PROBE)
  set(OPENOCD_DEFAULT_PATH ESP_OPENOCD_PROBE)
  zephyr_get(esp_openocd_selected VAR OPENOCD)
  zephyr_get(esp_openocd_scripts_selected VAR OPENOCD_DEFAULT_PATH)
  set(OPENOCD "${esp_openocd_cached}")
  set(OPENOCD_DEFAULT_PATH "${esp_openocd_default_path}")
  if(NOT esp_openocd_selected STREQUAL "ESP_OPENOCD_PROBE" OR
     NOT esp_openocd_scripts_selected STREQUAL "ESP_OPENOCD_PROBE")
    set(esp_openocd_use_package FALSE)
  endif()
endif()

if(esp_openocd_use_package)
  set(esp_openocd_bin "")
  execute_process(
    COMMAND ${PYTHON_EXECUTABLE} -c
      "import openocd_esp32 as o; print(o.get_openocd_path()); print(o.get_scripts_path())"
    OUTPUT_VARIABLE esp_openocd_paths
    RESULT_VARIABLE esp_openocd_result
    ERROR_QUIET
    OUTPUT_STRIP_TRAILING_WHITESPACE
  )
  if(esp_openocd_result EQUAL 0)
    string(REGEX REPLACE "\r?\n" ";" esp_openocd_paths "${esp_openocd_paths}")
    list(GET esp_openocd_paths 0 esp_openocd_bin)
    list(GET esp_openocd_paths 1 esp_openocd_scripts)
    file(TO_CMAKE_PATH "${esp_openocd_bin}" esp_openocd_bin)
    file(TO_CMAKE_PATH "${esp_openocd_scripts}" esp_openocd_scripts)
  endif()
  if(esp_openocd_bin AND EXISTS "${esp_openocd_bin}")
    set(OPENOCD "${esp_openocd_bin}")
    set(OPENOCD_DEFAULT_PATH "${esp_openocd_scripts}")
    message(STATUS "Found openocd-esp32: ${esp_openocd_bin}")
  else()
    message(STATUS "openocd-esp32 not found, run 'west packages pip --install' to use it")
  endif()
endif()
if(NOT esp_openocd_use_package AND esp_openocd_sdk_scripts)
  # Do not pass the Zephyr SDK scripts to a user-selected OpenOCD: they would shadow its own.
  set(OPENOCD_DEFAULT_PATH "")
endif()

set(ESP_IDF_PATH ${ZEPHYR_HAL_ESPRESSIF_MODULE_DIR})
assert(ESP_IDF_PATH "ESP_IDF_PATH is not set")

board_runner_args(esp32 "--esp-idf-path=${ESP_IDF_PATH}")
