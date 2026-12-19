# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(counter_initializers)

target_sources(app PRIVATE
  main.c
)

if(CONFIG_CPP)
  set_source_files_properties(main.c PROPERTIES LANGUAGE CXX)
endif()
