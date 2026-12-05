# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(zbus_cpp)

target_sources(app PRIVATE
  src/definitions.cpp
  src/main.cpp
)

if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
  set_property(SOURCE src/definitions.cpp APPEND PROPERTY COMPILE_OPTIONS -Werror=section)
endif()
