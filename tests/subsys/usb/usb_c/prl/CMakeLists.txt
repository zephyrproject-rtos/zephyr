# Copyright (c) 2026 Meta Platforms, Inc.
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(usbc_prl)

# The Protocol Layer on its own, against a fake TCPC and stubs for the rest of
# the stack, which would need a TCPC in the devicetree.
set(USBC_DIR ${ZEPHYR_BASE}/subsys/usb/usb_c)
target_sources(app PRIVATE
  src/main.c
  ${USBC_DIR}/usbc_prl.c
  ${USBC_DIR}/usbc_timer.c
)
target_include_directories(app PRIVATE ${USBC_DIR})

# The race tests run another caller inside these calls, at points where the
# Protocol Layer could be preempted. memcpy() is kept a real call in
# usbc_prl.c so that the wrapper sees it.
if(NOT LINKER MATCHES "^(ld|lld)$")
  message(FATAL_ERROR "The race tests require GNU ld or LLD for --wrap")
endif()
target_link_options(app PUBLIC "LINKER:--wrap=memcpy" "LINKER:--wrap=usbc_timer_stop")
set_source_files_properties(${USBC_DIR}/usbc_prl.c PROPERTIES COMPILE_OPTIONS -fno-builtin-memcpy)
