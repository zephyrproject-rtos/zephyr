# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

# Usage:
#   zephyr_cbmc_proofs([UNITS <file>...] [HEADERS <file>...] HARNESS <file>...
#                      PROOFS <function>... [UNWIND <n>] [UNWINDSET <loop>:<n>...])
#
# Add a 'cbmc' target that verifies the UNITS, source files of this build given
# relative to ZEPHYR_BASE, with CBMC. HEADERS are headers whose inline functions
# the harness calls and verifies in the same way. Each of the PROOFS is a
# function defined in the HARNESS files and is verified on its own. UNWIND bounds the number of
# iterations CBMC explores per loop; a proof fails if a loop can run longer.
# UNWINDSET gives single loops their own bound, which keeps nested loops
# affordable; 'cbmc --show-loops <build-dir>/cbmc/proofs.goto' names the loops.
#
# The harness is analyzed with the compiler flags of the build but is never
# compiled or linked into the image.
function(zephyr_cbmc_proofs)
  cmake_parse_arguments(PARSE_ARGV 0 arg "" "UNWIND" "UNITS;HEADERS;HARNESS;PROOFS;UNWINDSET")

  if(NOT DEFINED arg_UNWIND)
    set(arg_UNWIND 1)
  endif()

  set(unwindset)
  if(DEFINED arg_UNWINDSET)
    set(unwindset --unwindset ${arg_UNWINDSET})
  endif()

  set(common_dir ${ZEPHYR_BASE}/tests/formal/cbmc/common)

  add_library(cbmc_harness OBJECT EXCLUDE_FROM_ALL
    ${arg_HARNESS}
    ${common_dir}/cbmc_kernel_model.c
  )
  target_link_libraries(cbmc_harness PRIVATE zephyr_interface)
  target_include_directories(cbmc_harness PRIVATE
    ${common_dir}
    ${ZEPHYR_BASE}/kernel/include
    ${ARCH_DIR}/${ARCH}/include
  )

  list(TRANSFORM arg_UNITS PREPEND ${ZEPHYR_BASE}/)
  list(TRANSFORM arg_HEADERS PREPEND ${ZEPHYR_BASE}/)
  get_target_property(harness_sources cbmc_harness SOURCES)
  list(TRANSFORM harness_sources PREPEND ${CMAKE_CURRENT_SOURCE_DIR}/
       REGEX "^[^/]")

  add_custom_target(cbmc
    COMMAND ${PYTHON_EXECUTABLE} ${ZEPHYR_BASE}/scripts/cbmc/run_proofs.py
      --build-dir ${CMAKE_BINARY_DIR}
      --output-dir ${CMAKE_BINARY_DIR}/cbmc
      --unwind ${arg_UNWIND}
      ${unwindset}
      --unit ${arg_UNITS}
      --header ${arg_HEADERS}
      --harness ${harness_sources}
      --proof ${arg_PROOFS}
    DEPENDS ${arg_UNITS} ${arg_HEADERS} ${harness_sources}
    USES_TERMINAL
    VERBATIM
  )
  add_dependencies(cbmc zephyr_generated_headers)
endfunction()
