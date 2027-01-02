# SPDX-License-Identifier: Apache-2.0
# Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.

cmake_minimum_required(VERSION 3.28.0)

# QEMU's ELF loader places each segment at its LMA, so raising every LMA by
# this offset after linking makes the image run away from its link address and
# exercises the self-relocation code. Use 0 to run the image in place.
# The offset must be a multiple of 16, the stack pointer alignment: the startup
# code halts on any other value.
set(SAMPLE_LOAD_OFFSET 0x1000 CACHE STRING "Offset added to the LMA of every segment of zephyr.elf")

math(EXPR sample_offset_rem "${SAMPLE_LOAD_OFFSET} % 16")
if(NOT sample_offset_rem EQUAL 0)
  message(FATAL_ERROR "SAMPLE_LOAD_OFFSET=${SAMPLE_LOAD_OFFSET} must be a multiple of 16")
endif()

# Zephyr reads this property while find_package(Zephyr) processes its own
# build, so it has to be set before. The generator expressions are evaluated
# later, once the toolchain and the final executable are known. The objcopy
# is the toolchain's CMAKE_OBJCOPY, set below once the toolchain is known.
set_property(GLOBAL APPEND PROPERTY extra_post_build_commands
  COMMAND $<TARGET_PROPERTY:app,SAMPLE_OBJCOPY>
          --change-section-lma "*+${SAMPLE_LOAD_OFFSET}" $<TARGET_FILE:zephyr_final>
)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(hello_world_relocatable_elf)

# The toolchain's objcopy must support --change-section-lma.
set_property(TARGET app PROPERTY SAMPLE_OBJCOPY ${CMAKE_OBJCOPY})

target_sources(app PRIVATE src/main.c)
target_compile_definitions(app PRIVATE SAMPLE_LOAD_OFFSET=${SAMPLE_LOAD_OFFSET})
