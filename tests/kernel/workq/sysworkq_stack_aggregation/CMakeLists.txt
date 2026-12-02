# Copyright (c) 2026 Priyanshu Singh <singhpriyanshu9838@gmail.com>
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)

set_property(DIRECTORY "${CMAKE_SOURCE_DIR}" PROPERTY test_captured_min_warning FALSE)

function(_test_capture_min_warning)
  if(ARGC GREATER 1 AND "${ARGV0}" STREQUAL "WARNING")
    set(_msg_parts "${ARGV}")
    list(REMOVE_AT _msg_parts 0)
    string(JOIN " " _msg_joined ${_msg_parts})
    if("${_msg_joined}" MATCHES "is less.*requested minimum")
      set_property(DIRECTORY "${CMAKE_SOURCE_DIR}" PROPERTY test_captured_min_warning TRUE)
    endif()
  endif()
endfunction()

macro(message)
  _test_capture_min_warning(${ARGN})
  _message(${ARGN})
endmacro()

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sysworkq_stack_aggregation)

get_property(test_captured_min_warning DIRECTORY "${CMAKE_SOURCE_DIR}" PROPERTY
  test_captured_min_warning
)
if(DEFINED EXPECT_MIN_WARNING)
  if(EXPECT_MIN_WARNING AND NOT test_captured_min_warning)
    message(FATAL_ERROR "Expected subsystem minimum warning, but none was emitted")
  elseif(NOT EXPECT_MIN_WARNING AND test_captured_min_warning)
    message(FATAL_ERROR "Did not expect subsystem minimum warning, but one was emitted")
  endif()
endif()

yaml_get(bi_stack_size NAME build_info KEY cmake kernel system-workqueue-stack-size)
if(NOT "${bi_stack_size}" STREQUAL "${CONFIG_TEST_EXPECTED_STACK_SIZE}")
  message(FATAL_ERROR
    "build_info stack size '${bi_stack_size}' != '${CONFIG_TEST_EXPECTED_STACK_SIZE}'"
  )
endif()

target_sources(app PRIVATE src/main.c)
