# SPDX-License-Identifier: Apache-2.0

set(flag_for_ram_report ram)
set(flag_for_rom_report rom)
set(flag_for_footprint all)
set(report_depth 99)

if(DEFINED ZEPHYR_WORKSPACE)
  set(workspace_arg "--workspace=${ZEPHYR_WORKSPACE}")
elseif(DEFINED WEST_TOPDIR)
  set(workspace_arg "--workspace=${WEST_TOPDIR}")
endif()

foreach(report ram rom)
  add_custom_target(
    ${report}_report
    ${PYTHON_EXECUTABLE}
    ${ZEPHYR_BASE}/scripts/footprint/size_report.py
    -k ${ZEPHYR_BINARY_DIR}/${KERNEL_ELF_NAME}
    -z ${ZEPHYR_BASE}
    -o ${CMAKE_BINARY_DIR}
    ${workspace_arg}
    -d ${report_depth}
    --json ${report}.json
    ${flag_for_${report}_report}
    DEPENDS ${logical_target_for_zephyr_elf}
            $<TARGET_PROPERTY:zephyr_property_target,${report}_report_DEPENDENCIES>
    USES_TERMINAL
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    )
  add_custom_target(
    ${report}_plot
    ${PYTHON_EXECUTABLE}
    ${ZEPHYR_BASE}/scripts/footprint/plot.py
    ${report}.json
    DEPENDS ${report}_report
    USES_TERMINAL
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    )
endforeach()

add_custom_target(
  footprint
  DEPENDS ram_report rom_report
  )

if(CONFIG_USERSPACE AND CONFIG_STACK_USAGE)
  add_custom_target(
    syscall_stack_report
    ${PYTHON_EXECUTABLE} ${ZEPHYR_BASE}/scripts/footprint/syscall_stack_report.py
    --build-dir ${CMAKE_BINARY_DIR}
    --elf ${ZEPHYR_BINARY_DIR}/${KERNEL_ELF_NAME}
    --objdump ${CMAKE_OBJDUMP}
    --json-out ${CMAKE_BINARY_DIR}/syscall_stack.json
    DEPENDS ${logical_target_for_zephyr_elf}
    USES_TERMINAL
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    )
endif()

if(CONFIG_BUILD_WITH_TFM)
  foreach(report ram rom)
    add_custom_target(
      tfm_${report}_report
      ${PYTHON_EXECUTABLE}
      ${ZEPHYR_BASE}/scripts/footprint/size_report.py
      -k $<TARGET_PROPERTY:tfm,TFM_S_ELF_FILE>
      -z ${ZEPHYR_BASE}
      -o ${CMAKE_BINARY_DIR}
      ${workspace_arg}
      -d ${report_depth}
      --json tfm_${report}.json
      ${flag_for_${report}_report}
      DEPENDS tfm
      USES_TERMINAL
      WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
      )
    add_custom_target(
      tfm_${report}_plot
      ${PYTHON_EXECUTABLE}
      ${ZEPHYR_BASE}/scripts/footprint/plot.py
      tfm_${report}.json
      DEPENDS tfm_${report}_report
      USES_TERMINAL
      WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
      )
  endforeach()

  add_custom_target(
    tfm_footprint
    DEPENDS tfm_ram_report tfm_rom_report
    )
endif()

if(CONFIG_TFM_BL2)
  foreach(report ram rom)
    add_custom_target(
      bl2_${report}_report
      ${PYTHON_EXECUTABLE}
      ${ZEPHYR_BASE}/scripts/footprint/size_report.py
      -k $<TARGET_PROPERTY:tfm,BL2_ELF_FILE>
      -z ${ZEPHYR_BASE}
      -o ${CMAKE_BINARY_DIR}
      ${workspace_arg}
      -d ${report_depth}
      --json bl2_${report}.json
      ${flag_for_${report}_report}
      DEPENDS tfm
      USES_TERMINAL
      WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
      )
    add_custom_target(
      bl2_${report}_plot
      ${PYTHON_EXECUTABLE}
      ${ZEPHYR_BASE}/scripts/footprint/plot.py
      bl2_${report}.json
      DEPENDS bl2_${report}_report
      USES_TERMINAL
      WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
      )
  endforeach()

  add_custom_target(
    bl2_footprint
    DEPENDS bl2_ram_report bl2_rom_report
    )
endif()

find_program(PUNCOVER puncover)

if(NOT ${PUNCOVER} STREQUAL PUNCOVER-NOTFOUND)
  zephyr_get(EXTRA_PUNCOVER_ARGS)
  zephyr_get(PUNCOVER_PORT)
  zephyr_get(PUNCOVER_HOST)
  set(PUNCOVER_ARGS ${EXTRA_PUNCOVER_ARGS})
  if(DEFINED PUNCOVER_PORT)
    list(APPEND PUNCOVER_ARGS "--port=${PUNCOVER_PORT}")
  endif()
  if(DEFINED PUNCOVER_HOST)
    list(APPEND PUNCOVER_ARGS "--host=${PUNCOVER_HOST}")
  endif()
  add_custom_target(
    puncover
    ${PUNCOVER}
    --elf_file       ${ZEPHYR_BINARY_DIR}/${KERNEL_ELF_NAME}
    --gcc-tools-base ${CROSS_COMPILE}
    --src_root       ${ZEPHYR_BASE}
    --build_dir      ${CMAKE_BINARY_DIR}
    ${PUNCOVER_ARGS}
    DEPENDS ${logical_target_for_zephyr_elf}
            $<TARGET_PROPERTY:zephyr_property_target,${report}_DEPENDENCIES>
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
    USES_TERMINAL
    )
endif()

find_program(PAHOLE pahole)

if(NOT ${PAHOLE} STREQUAL PAHOLE-NOTFOUND)
  add_custom_target(
    pahole
    ${PAHOLE}
    --anon_include
    --nested_anon_include
    --show_decl_info
    $<$<BOOL:${CMAKE_VERBOSE_MAKEFILE}>:--verbose>
    ${ZEPHYR_BINARY_DIR}/${KERNEL_ELF_NAME}
    DEPENDS ${logical_target_for_zephyr_elf}
            $<TARGET_PROPERTY:zephyr_property_target,${report}_DEPENDENCIES>
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
    USES_TERMINAL
    )
endif()

if(CONFIG_GEN_ISR_TABLES AND NOT CONFIG_ISR_TABLES_LOCAL_DECLARATION)
  # Decoded view of the intlist (level/line decomposition, table slot and
  # aggregator window map). .intList is discarded from the final image, so
  # this reads the same pre-link ELF that isr_tables.c is generated from.
  add_custom_target(
    isr_intlist
    ${PYTHON_EXECUTABLE}
    ${ZEPHYR_BASE}/scripts/build/dump_isr_intlist.py
    --kernel $<TARGET_FILE:${ZEPHYR_LINK_STAGE_EXECUTABLE}>
    --intlist-section .intList
    --intlist-section intList
    DEPENDS ${ZEPHYR_LINK_STAGE_EXECUTABLE}
    USES_TERMINAL
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    )
endif()

add_custom_target(
  dashboard
  ${PYTHON_EXECUTABLE}
  ${ZEPHYR_BASE}/scripts/dashboard/dashboard.py
  --output ${CMAKE_BINARY_DIR}/dashboard
  --zephyr-base ${ZEPHYR_BASE}
  --kernel-bin-name ${CONFIG_KERNEL_BIN_NAME}
  --open
  ${CMAKE_BINARY_DIR}
  DEPENDS ${logical_target_for_zephyr_elf}
  USES_TERMINAL
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  )
