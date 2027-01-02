# Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

# Set emulator options before Zephyr creates the run target.
if(NOT DEFINED CPUID_TEST_MIDR)
  set(cpuid_fvp_config "${CMAKE_CURRENT_BINARY_DIR}/cpuid-fvp.cfg")
  list(APPEND ARMFVP_EXTRA_FLAGS -f "${cpuid_fvp_config}")
elseif(CPUID_TEST_MODEL STREQUAL "a64fx")
  list(APPEND QEMU_EXTRA_FLAGS -cpu a64fx)
else()
  list(APPEND QEMU_EXTRA_FLAGS -global "cortex-a53-arm-cpu.midr=${CPUID_TEST_MIDR}")
endif()

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(arm64_cpuid)

if(DEFINED cpuid_fvp_config)
  set(CPUID_TEST_VENDOR "Arm Limited")
  if(CONFIG_CPU_AARCH64_CORTEX_R)
    set(CPUID_TEST_MIDR 0x417fd152)
    set(CPUID_TEST_CORE "Cortex-R82")
  elseif(NOT DEFINED CPUID_TEST_MODEL)
    set(CPUID_TEST_MIDR 0x41ffd050)
    set(CPUID_TEST_CORE "Cortex-A55")
  elseif(CPUID_TEST_MODEL STREQUAL "a320")
    set(CPUID_TEST_MIDR 0x417fd8f2)
    set(CPUID_TEST_CORE "Cortex-A320")
  elseif(CPUID_TEST_MODEL STREQUAL "unknown_part")
    set(CPUID_TEST_MIDR 0x417ffff2)
  else()
    message(FATAL_ERROR "Unknown CPUID test model: ${CPUID_TEST_MODEL}")
  endif()

  if(NOT CONFIG_CPU_AARCH64_CORTEX_R)
    # AEMvA takes MIDR.Variant from revision_number.
    math(EXPR variant "(${CPUID_TEST_MIDR} >> 20) & 0xf")
    set(cpuid_revision "cluster0.revision_number=${variant}\n")
  endif()
  file(GENERATE OUTPUT "${cpuid_fvp_config}"
       CONTENT "cluster0.MIDR=${CPUID_TEST_MIDR}\n${cpuid_revision}")
endif()

target_compile_definitions(app PRIVATE CPUID_TEST_MIDR=${CPUID_TEST_MIDR}U)
foreach(name IN ITEMS CPUID_TEST_CORE CPUID_TEST_VENDOR)
  if(DEFINED ${name})
    target_compile_definitions(app PRIVATE "${name}=\"${${name}}\"")
  else()
    target_compile_definitions(app PRIVATE "${name}=NULL")
  endif()
endforeach()

target_sources(app PRIVATE src/main.c)
if(CONFIG_SMP)
  target_sources(app PRIVATE src/smp.c)
elseif(CONFIG_MP_MAX_NUM_CPUS GREATER 1)
  target_sources(app PRIVATE src/mp.c)
endif()
