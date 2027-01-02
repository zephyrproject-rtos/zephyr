# Copyright (c) 2023 Intel Corporation.
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(llext_test)

target_sources(app PRIVATE
  src/test_llext.c
)

target_include_directories(app PRIVATE
  ${ZEPHYR_BASE}/include
  ${ZEPHYR_BASE}/kernel/include
  ${ZEPHYR_BASE}/arch/${ARCH}/include
)

set(ext_names
  hello_world
  logging
  relative_jump
  object
  syscalls
  inspect
  threads_kernel_objects
  export_dependent
  export_dependency
  align
)

if(CONFIG_ARM)
  if(NOT CONFIG_LLEXT_TYPE_ELF_SHAREDLIB AND
     NOT CONFIG_CPU_CORTEX_M0 AND NOT CONFIG_CPU_CORTEX_M0PLUS AND NOT CONFIG_CPU_CORTEX_M1)
    list(APPEND ext_names movwmovt)
  endif()
endif()

if(CONFIG_LLEXT_TYPE_ELF_RELOCATABLE AND NOT CONFIG_ARM)
    list(APPEND ext_names pre_located)
endif()

if(CONFIG_LLEXT_STORAGE_WRITABLE)
    list(APPEND ext_names find_section detached_fn)
endif()

if(NOT CONFIG_LLEXT_TYPE_ELF_SHAREDLIB)
    # ELF shared libraries do not support init sections
    list(APPEND ext_names init_fini)
endif()

if(CONFIG_LLEXT_RODATA_NO_RELOC AND NOT CONFIG_XTENSA)
    # Xtensa linker rejects relocations in .rodata even with -fPIC
    list(APPEND ext_names rodata_no_reloc)
endif()

# generate extension targets for each extension in 'ext_names'
foreach(ext_name ${ext_names})
  set(ext_src ${PROJECT_SOURCE_DIR}/src/${ext_name}_ext.c)
  set(ext_bin ${PROJECT_BINARY_DIR}/llext/${ext_name}.llext)
  set(ext_inc ${ZEPHYR_BINARY_DIR}/include/generated/${ext_name}.inc)
  add_llext_target(${ext_name}_ext
    OUTPUT  ${ext_bin}
    SOURCES ${ext_src}
  )
  generate_inc_file_for_target(app ${ext_bin} ${ext_inc})
endforeach()

if(CONFIG_LLEXT_VENEERS)
  set(ext_bin ${PROJECT_BINARY_DIR}/llext/veneer.llext)
  set(ext_inc ${ZEPHYR_BINARY_DIR}/include/generated/veneer.inc)
  add_llext_target(veneer_ext
    OUTPUT  ${ext_bin}
    SOURCES ${PROJECT_SOURCE_DIR}/src/veneer_ext.c
  )
  # -mno-long-calls overrides a global -mlong-calls so direct branches are
  # emitted, producing relocations that exercise the veneer.
  get_target_property(veneer_lib veneer_ext lib_target)
  target_compile_options(${veneer_lib} PRIVATE -mno-long-calls)
  generate_inc_file_for_target(app ${ext_bin} ${ext_inc})
endif()

# An extension referencing the thread-local errno, exercising the AArch64
# local-exec TLS relocations (R_AARCH64_TLSLE_ADD_TPREL_*). Only arm64
# implements these in arch_elf_relocate(). Local-exec TLS relocations are not
# valid in an ET_DYN shared library. A libc whose errno is genuinely __thread
# (toolchain picolibc with thread-local storage) is enabled by the llext.tls
# scenario.
if(CONFIG_ARM64 AND CONFIG_THREAD_LOCAL_STORAGE AND
   NOT CONFIG_LLEXT_TYPE_ELF_SHAREDLIB)
  add_llext_target(tls_ext
    OUTPUT  ${PROJECT_BINARY_DIR}/llext/tls.llext
    SOURCES ${PROJECT_SOURCE_DIR}/src/tls_ext.c
  )
  generate_inc_file_for_target(app ${PROJECT_BINARY_DIR}/llext/tls.llext
    ${ZEPHYR_BINARY_DIR}/include/generated/tls.inc
  )

  # The same extension with the HI12 addend moved past 2**24, which is outside
  # the range AAELF64 defines for R_AARCH64_TLSLE_ADD_TPREL_HI12, so loading it
  # has to be refused.
  set(tls_oob_bin ${PROJECT_BINARY_DIR}/llext/tls_oob.llext)
  add_custom_command(
    OUTPUT ${tls_oob_bin}
    COMMAND ${PYTHON_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tprel_oob.py
            ${PROJECT_BINARY_DIR}/llext/tls.llext ${tls_oob_bin}
    DEPENDS ${PROJECT_BINARY_DIR}/llext/tls.llext
            ${PROJECT_SOURCE_DIR}/tprel_oob.py
  )
  generate_inc_file_for_target(app ${tls_oob_bin}
    ${ZEPHYR_BINARY_DIR}/include/generated/tls_oob.inc
  )

  # And one where the addend is untouched but the symbol value wraps the unsigned
  # offset back below 2**24, so only bounding the operands before the addition
  # catches it.
  set(tls_wrap_bin ${PROJECT_BINARY_DIR}/llext/tls_wrap.llext)
  add_custom_command(
    OUTPUT ${tls_wrap_bin}
    COMMAND ${PYTHON_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tprel_oob.py
            --wrap-symbol errno
            ${PROJECT_BINARY_DIR}/llext/tls.llext ${tls_wrap_bin}
    DEPENDS ${PROJECT_BINARY_DIR}/llext/tls.llext
            ${PROJECT_SOURCE_DIR}/tprel_oob.py
  )
  generate_inc_file_for_target(app ${tls_wrap_bin}
    ${ZEPHYR_BINARY_DIR}/include/generated/tls_wrap.inc
  )

  # And one where both operands stay inside the checked range and only their sum
  # crosses 2**24, so the guard on the computed offset is the one that fires.
  set(tls_sum_bin ${PROJECT_BINARY_DIR}/llext/tls_sum.llext)
  add_custom_command(
    OUTPUT ${tls_sum_bin}
    COMMAND ${PYTHON_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tprel_oob.py
            --sum-only
            ${PROJECT_BINARY_DIR}/llext/tls.llext ${tls_sum_bin}
    DEPENDS ${PROJECT_BINARY_DIR}/llext/tls.llext
            ${PROJECT_SOURCE_DIR}/tprel_oob.py
  )
  generate_inc_file_for_target(app ${tls_sum_bin}
    ${ZEPHYR_BINARY_DIR}/include/generated/tls_sum.inc
  )

  # And one where both operands stay inside the checked range and the offset
  # lands on -1, which is the signed side of the same guard.
  set(tls_neg_bin ${PROJECT_BINARY_DIR}/llext/tls_neg.llext)
  add_custom_command(
    OUTPUT ${tls_neg_bin}
    COMMAND ${PYTHON_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tprel_oob.py
            --negative
            ${PROJECT_BINARY_DIR}/llext/tls.llext ${tls_neg_bin}
    DEPENDS ${PROJECT_BINARY_DIR}/llext/tls.llext
            ${PROJECT_SOURCE_DIR}/tprel_oob.py
  )
  generate_inc_file_for_target(app ${tls_neg_bin}
    ${ZEPHYR_BINARY_DIR}/include/generated/tls_neg.inc
  )
endif()

if(NOT CONFIG_LLEXT_TYPE_ELF_OBJECT)
  add_llext_target(multi_file_ext
    OUTPUT  ${PROJECT_BINARY_DIR}/llext/multi_file.llext
    SOURCES ${PROJECT_SOURCE_DIR}/src/multi_file_ext1.c ${PROJECT_SOURCE_DIR}/src/multi_file_ext2.c
  )
  generate_inc_file_for_target(app ${PROJECT_BINARY_DIR}/llext/multi_file.llext
    ${ZEPHYR_BINARY_DIR}/include/generated/multi_file.inc
  )
endif()

get_property(TOPT GLOBAL PROPERTY TOPT)
get_property(COMPILER_TOPT TARGET compiler PROPERTY linker_script)
set_ifndef(  TOPT "${COMPILER_TOPT}")
set_ifndef(  TOPT -Wl,-T) # Use this if the compiler driver doesn't set a value

if(CONFIG_LLEXT_TYPE_ELF_RELOCATABLE AND CONFIG_XTENSA AND CONFIG_LLEXT_STORAGE_WRITABLE)
  # Manually fix the pre_located extension's text address at a multiple of 4
  get_target_property(pre_located_target pre_located_ext lib_target)
  get_target_property(pre_located_file pre_located_ext pkg_input)
  add_llext_command(
    TARGET pre_located_ext
    POST_BUILD
    COMMAND ${CMAKE_C_COMPILER}
    ${LLEXT_APPEND_FLAGS}
    -Wl,-r ${TOPT}text=0xbada110c -nostdlib -nodefaultlibs -nostartfiles
    $<TARGET_OBJECTS:${pre_located_target}> -o ${pre_located_file}
  )
endif()

if(CONFIG_LLEXT_TYPE_ELF_RELOCATABLE AND CONFIG_XTENSA)
  # A copy of hello_world with a relocation offset past the end of .text
  set(ext_bin ${PROJECT_BINARY_DIR}/llext/reloc_offset_oob.llext)
  add_custom_command(
    OUTPUT ${ext_bin}
    COMMAND ${PYTHON_EXECUTABLE} ${PROJECT_SOURCE_DIR}/reloc_offset_oob.py
            ${PROJECT_BINARY_DIR}/llext/hello_world.llext ${ext_bin}
    DEPENDS ${PROJECT_BINARY_DIR}/llext/hello_world.llext
            ${PROJECT_SOURCE_DIR}/reloc_offset_oob.py
  )
  generate_inc_file_for_target(app ${ext_bin}
    ${ZEPHYR_BINARY_DIR}/include/generated/reloc_offset_oob.inc
  )
endif()

# Non-PIC PCREL_HI20, which a shared link rejects
if(NOT CONFIG_LLEXT_TYPE_ELF_OBJECT AND NOT CONFIG_LLEXT_TYPE_ELF_SHAREDLIB AND
   CONFIG_RISCV AND CONFIG_RISCV_ISA_EXT_C)
  add_llext_target(riscv_edge_case_cb_type_ext
    OUTPUT  ${PROJECT_BINARY_DIR}/llext/riscv_edge_case_cb_type_ext.llext
    SOURCES ${PROJECT_SOURCE_DIR}/src/riscv_edge_case_cb_type.c ${PROJECT_SOURCE_DIR}/src/riscv_edge_case_cb_type_trigger.S
  )
  generate_inc_file_for_target(app ${PROJECT_BINARY_DIR}/llext/riscv_edge_case_cb_type_ext.llext
    ${ZEPHYR_BINARY_DIR}/include/generated/riscv_edge_case_cb_type.inc
  )
endif()

if(NOT CONFIG_LLEXT_TYPE_ELF_OBJECT AND NOT CONFIG_LLEXT_TYPE_ELF_SHAREDLIB AND CONFIG_RISCV)
  add_llext_target(riscv_edge_case_non_paired_hi20_lo12_ext
    OUTPUT  ${PROJECT_BINARY_DIR}/llext/riscv_edge_case_non_paired_hi20_lo12_ext.llext
    SOURCES ${PROJECT_SOURCE_DIR}/src/riscv_edge_case_non_paired_hi20_lo12.c ${PROJECT_SOURCE_DIR}/src/riscv_edge_case_non_paired_hi20_lo12_trigger.S
  )
  generate_inc_file_for_target(app ${PROJECT_BINARY_DIR}/llext/riscv_edge_case_non_paired_hi20_lo12_ext.llext
    ${ZEPHYR_BINARY_DIR}/include/generated/riscv_edge_case_non_paired_hi20_lo12.inc
  )
endif()

# R_RISCV_JAL at both ends of the 21-bit J-type range and one step past each
if(NOT CONFIG_LLEXT_TYPE_ELF_SHAREDLIB AND CONFIG_RISCV)
  foreach(jal_case min:-1048576 max:1048574 below_min:-1048578 above_max:1048576)
    string(REPLACE ":" ";" jal_case ${jal_case})
    list(GET jal_case 0 jal_name)
    list(GET jal_case 1 jal_offset)
    add_llext_target(riscv_jal_${jal_name}_ext
      OUTPUT  ${PROJECT_BINARY_DIR}/llext/riscv_jal_${jal_name}.llext
      SOURCES ${PROJECT_SOURCE_DIR}/src/riscv_jal_range.S
    )
    llext_compile_definitions(riscv_jal_${jal_name}_ext RISCV_JAL_OFFSET=${jal_offset})
    generate_inc_file_for_target(app ${PROJECT_BINARY_DIR}/llext/riscv_jal_${jal_name}.llext
      ${ZEPHYR_BINARY_DIR}/include/generated/riscv_jal_${jal_name}.inc
    )
  endforeach()
endif()
