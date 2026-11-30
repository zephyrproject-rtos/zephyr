# SPDX-License-Identifier: Apache-2.0
#
# Copyright (c) 2021, Nordic Semiconductor ASA

# The Zephyr package helper script provides a generic script mode interface
# to the Zephyr CMake package and module structure.
#
# The purpose of this script is to provide a single entry for running any Zephyr
# build tool that is executed during CMake configure time without creating a
# complete build system.
#
# It does so by loading the Zephyr CMake modules specified with the 'MODULES'
# argument.
#
# The Zephyr CMake modules which provides dedicated module functions for initialization,
# such as `<module>_init`, allows for fine-grained control of the module itself.
# Instead of the module running `<module>_init`, then it is possible to control
# module functions to run, and the order. The module and its functions to
# run are separated by a colon, `:`, like this: `-DMODULES=<module>:<funcA>:<funcC>...`.
#
# This script executes the given module identical to Zephyr CMake configure time
# from the start of the CMakeLists.txt and until the module(s) given with 
# `-DMODULES=<modules>` processed by `find_package(Zephyr)`.
#
# The application source directory must be specified using
# '-S <path-to-sample>'
#
# The build directory will default to current working directory but can be
# controlled with: '-B <path-to-build>'
#
# For example, if you were invoking CMake for 'hello_world' sample as:
#   $ cmake -DBOARD=<board> -B build -S samples/hello_world
#
# you can invoke only dts module (and dependencies) as:
#   $ cmake -DBOARD=<board> -B build -S samples/hello_world \
#           -DMODULES=dts -P <ZEPHYR_BASE>/cmake/package_helper.cmake
#
# or invoke only `dts_configuration_files()` from the dts module (and dependencies) as:
#   $ cmake -DBOARD=<board> -B build -S samples/hello_world \
#           -DMODULES=dts:dts_configuration_files -P <ZEPHYR_BASE>/cmake/package_helper.cmake
#
# It is also possible to pass additional build settings.
# If you invoke CMake for 'hello_world' as:
#
#   $ cmake -DBOARD=<board> -B build -S samples/hello_world -DEXTRA_CONF_FILE=foo.conf
#
# you just add the same argument to the helper like:
#   $ cmake -DBOARD=<board> -B build -S samples/hello_world -DEXTRA_CONF_FILE=foo.conf \
#           -DMODULES=dts -P <ZEPHYR_BASE>/cmake/package_helper.cmake
#
# The script can print Zephyr global variables using the `PRINT_VAR` setting.
# For example to print the Zephyr CMake variable: "NORMALIZED_BOARD_QUALIFIERS"
# use: `-DPRINT_VAR=NORMALIZED_BOARD_QUALIFIERS`, as:
#
#   $ cmake -DBOARD=<board> -B build -S samples/hello_world \
#           -DMODULES=boards -DPRINT_VAR=NORMALIZED_BOARD_QUALIFIERS \
#           -P <ZEPHYR_BASE>/cmake/package_helper.cmake
#
# Values are printed like:
#    -- <VAR_NAME>: <value>
# Example:
#    -- NORMALIZED_BOARD_TARGET: plank_soc1
#
# Note: Processing of the CMakeLists.txt file until `find_package(Zephyr)`
#       requires CMake version 3.29 or newer.

cmake_minimum_required(VERSION 3.28.0)

# Function for watching print variables.
# Watching the variables allows package_helper to monitor and print variables
# which are scoped in modules, such as `SNIPPET_NAMES`, for later printing.
function(ph_update_watch variable access value list_file stack)
  if(${access} STREQUAL MODIFIED_ACCESS)
    set_property(GLOBAL PROPERTY PH_${variable} ${value})
  endif()
endfunction()

# Load Zephyr CMake modules passed via MODULES and print any PRINT_VAR values.
# Used from the find_package(Zephyr) replay hook and when application replay is skipped.
function(ph_load_zephyr_modules)
  find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE} COMPONENTS zephyr_default:${MODULES})
  foreach(var ${PRINT_VAR})
    get_property(val GLOBAL PROPERTY PH_${var})
    message(STATUS "${var}: ${val}")
  endforeach()
endfunction()

# Replay hook for find_package() in application CMakeLists.txt; loads Zephyr then
# exits script mode so project()/target_* lines in the file are not executed.
function(ph_find_package package_name)
  if(NOT "${package_name}" STREQUAL "Zephyr")
    message(FATAL_ERROR
      "package_helper requires `find_package(Zephyr ...)` as the first "
      "find_package() call, aborting"
    )
  endif()
  ph_load_zephyr_modules()
  cmake_language(EXIT 0)
endfunction()

# Replay hook for add_subdirectory() in application CMakeLists.txt preamble.
function(add_subdirectory)
  message(WARNING
    "add_subdirectory() before find_package(Zephyr) is not supported; ignoring.")
endfunction()

# Find last `-B` and `-S` instances.
foreach(i RANGE ${CMAKE_ARGC})
  if(CMAKE_ARGV${i} MATCHES "^-B(.*)")
    set(argB ${CMAKE_MATCH_1})
    set(argB_index ${i})
  elseif(CMAKE_ARGV${i} MATCHES "^-S(.*)")
    set(argS_index ${i})
    set(argS ${CMAKE_MATCH_1})
  endif()
endforeach()

if(DEFINED argB_index)
  if(DEFINED argB)
    set(CMAKE_BINARY_DIR ${argB})
  else()
    # value of -B follows in next index
    math(EXPR argB_value_index "${argB_index} + 1")
    set(CMAKE_BINARY_DIR ${CMAKE_ARGV${argB_value_index}})
  endif()
endif()

if(DEFINED argS_index)
  if(DEFINED argS)
    set(APPLICATION_SOURCE_DIR ${argS})
  else()
    # value of -S follows in next index
    math(EXPR argS_value_index "${argS_index} + 1")
    set(APPLICATION_SOURCE_DIR ${CMAKE_ARGV${argS_value_index}})
  endif()
endif()

if(NOT DEFINED APPLICATION_SOURCE_DIR)
  message(FATAL_ERROR
    "Source directory not defined, please use '-S <path-to-source>' to the "
    "application for which this tool shall run.\n"
    "For example: -S ${ZEPHYR_BASE}/samples/hello_world"
  )
endif()
if(DEFINED APPLICATION_SOURCE_DIR)
  cmake_path(ABSOLUTE_PATH APPLICATION_SOURCE_DIR NORMALIZE)
endif()

cmake_path(ABSOLUTE_PATH CMAKE_BINARY_DIR NORMALIZE)
set(CMAKE_CURRENT_BINARY_DIR ${CMAKE_BINARY_DIR})

if(NOT DEFINED MODULES)
  message(FATAL_ERROR
    "No MODULES defined, please invoke package helper with minimum one module"
    " to execute in script mode."
  )
endif()

foreach(var ${PRINT_VAR})
  variable_watch(${var} ph_update_watch)
endforeach()

string(REPLACE ";" "," MODULES "${MODULES}")

set(ph_app_cmakelists "${APPLICATION_SOURCE_DIR}/CMakeLists.txt")

if(NOT EXISTS "${ph_app_cmakelists}")
  message(WARNING "Running package_helper with no application CMakeLists.txt")
  ph_load_zephyr_modules()
elseif(CMAKE_VERSION VERSION_LESS 3.29.0)
  message(WARNING
    "CMake 3.29 or newer is required to process ${ph_app_cmakelists} in package_helper. "
    "The current version is ${CMAKE_VERSION}; skipping application CMakeLists.txt."
    )
  ph_load_zephyr_modules()
else()
  file(READ "${ph_app_cmakelists}" ph_preamble_code)

  # Replace `find_package` (case-insensitive) with `ph_find_package` in the preamble code.
  string(REGEX REPLACE
    "[Ff][Ii][Nn][Dd]_[Pp][Aa][Cc][Kk][Aa][Gg][Ee][ \t\r\n]*\\("
    "ph_find_package("
    ph_preamble_code "${ph_preamble_code}"
    )

  set(CMAKE_CURRENT_LIST_DIR "${APPLICATION_SOURCE_DIR}")
  set(CMAKE_CURRENT_SOURCE_DIR "${APPLICATION_SOURCE_DIR}")

  cmake_language(EVAL CODE "${ph_preamble_code}")

  message(FATAL_ERROR
    "Project (CMakeLists.txt) is not a Zephyr project "
    "(no `find_package(Zephyr ...)` call)"
    )
endif()
