# SPDX-License-Identifier: Apache-2.0
# Copyright 2022, 2026 NXP

cmake_minimum_required(VERSION 3.28.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(code_relocation)

cmake_file_api(QUERY API_VERSION 1 CODEMODEL 2)

FILE(GLOB app_sources src/*.c)
target_sources(app PRIVATE ${app_sources})

if(CONFIG_TEST_RELOCATE_TO_DEFAULT_RAM)
  set(RELOC_REGION RAM)
else()
  set(RELOC_REGION SRAM2)
endif()

if(CONFIG_TEST_RELOCATE_NOINIT_TO_EXTMEM)
  set(NOINIT_REGION EXTMEM)
else()
  set(NOINIT_REGION ${RELOC_REGION})
endif()

add_custom_target(check_relocation_metadata
  COMMAND "${CMAKE_COMMAND}"
    "-DBUILD_DIR=${CMAKE_BINARY_DIR}"
    "-DRELOCATION_DICT=${ZEPHYR_BINARY_DIR}/relocation_dict.txt"
    "-DRELOC_REGION=${RELOC_REGION}"
    "-DTEST_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/check_relocation.cmake"
  COMMENT "Checking code relocation metadata"
  VERBATIM
)
add_dependencies(app check_relocation_metadata)

if(CONFIG_BOARD_QEMU_XTENSA)
    set(RAM_PHDR PHDR sram0_phdr)
    set(SRAM2_PHDR PHDR sram2_phdr)
endif()

# Code relocation feature
zephyr_code_relocate(FILES src/test_file1.c ${SRAM2_PHDR} LOCATION ${RELOC_REGION})

zephyr_code_relocate(FILES ${CMAKE_CURRENT_SOURCE_DIR}/src/test_file2.c ${RAM_PHDR} LOCATION RAM
                     FILTER "^\\.text\\..*sram$")

# Add custom library that we can relocate code for
add_subdirectory(test_lib)
target_link_libraries(app PUBLIC test_lib)
target_include_directories(app PUBLIC ${CMAKE_CURRENT_LIST_DIR}/test_lib)
# Relocate library code
zephyr_code_relocate(LIBRARY test_lib LOCATION ${RELOC_REGION})

# Forward a generator expression through multiple target properties.
set(reloc_files src/test_file4.c src/test_file5.c)
set(genex_expr
  ${CMAKE_CURRENT_LIST_DIR}/$<JOIN:${reloc_files},$<SEMICOLON>${CMAKE_CURRENT_LIST_DIR}/>)
add_library(relocation_sources INTERFACE)
target_sources(relocation_sources INTERFACE "${genex_expr}")
add_library(forwarded_relocation_sources INTERFACE)
target_sources(forwarded_relocation_sources INTERFACE
  "$<TARGET_PROPERTY:relocation_sources,INTERFACE_SOURCES>"
)
zephyr_code_relocate(
  FILES "$<TARGET_PROPERTY:forwarded_relocation_sources,INTERFACE_SOURCES>" LOCATION ${RELOC_REGION}
)

zephyr_code_relocate(FILES src/test_file3.c LOCATION ${RELOC_REGION}_LITERAL)
zephyr_code_relocate(FILES src/test_file3.c LOCATION ${RELOC_REGION}_TEXT)
zephyr_code_relocate(FILES src/test_file3.c LOCATION RAM_DATA)
zephyr_code_relocate(FILES src/test_file3.c LOCATION ${RELOC_REGION}_BSS)

zephyr_code_relocate(FILES src/test_file6.c LOCATION ${NOINIT_REGION}_NOINIT)

# Test NOKEEP support. Placing both KEEP and NOKEEP symbols in the same location
# (this and test_file2.c in RAM) should work fine.
zephyr_code_relocate(FILES ${ZEPHYR_BASE}/kernel/sem.c ${RAM_PHDR} LOCATION RAM NOKEEP)

zephyr_code_relocate_ifdef(CONFIG_TEST_RELOCATE_TO_DEFAULT_RAM FILES src/main.c LOCATION RAM_TEXT)

if(CONFIG_RELOCATE_TO_ITCM)
zephyr_code_relocate(FILES ${ZEPHYR_BASE}/lib/libc/minimal/source/string/string.c
  LOCATION ITCM_TEXT)
endif()

zephyr_linker_sources(SECTIONS custom-sections.ld)
