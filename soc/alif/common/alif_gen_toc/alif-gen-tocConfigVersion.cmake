# Copyright (c) 2026 Analog Devices Inc
# SPDX-License-Identifier: Apache-2.0

find_program(ALIF_GEN_TOC
  NAMES app-gen-toc
  HINTS $ENV{ALIF_SE_TOOLS_DIR}
)

if(ALIF_GEN_TOC)
  cmake_path(GET ALIF_GEN_TOC PARENT_PATH se_tools_dir)
  set(ENV{ALIF_SE_TOOLS_DIR} "${se_tools_dir}")
  execute_process(
    COMMAND ${ALIF_GEN_TOC} --version
    WORKING_DIRECTORY ${se_tools_dir}
    OUTPUT_VARIABLE version
    RESULT_VARIABLE result
  )

  if(result EQUAL 0 AND version MATCHES "([0-9]+[.][0-9]+[.][0-9]+)")
    set(PACKAGE_VERSION ${CMAKE_MATCH_1})
    if(PACKAGE_VERSION VERSION_GREATER_EQUAL PACKAGE_FIND_VERSION)
      set(PACKAGE_VERSION_COMPATIBLE TRUE)
      if(PACKAGE_VERSION VERSION_EQUAL PACKAGE_FIND_VERSION)
        set(PACKAGE_VERSION_EXACT TRUE)
      endif()

      message(STATUS
        "Found alif-gen-toc ${PACKAGE_VERSION}"
      )
      set_property(GLOBAL PROPERTY alif_gen_toc_version ${PACKAGE_VERSION})
      return()
    endif()
  endif()
endif()

# We only get here if we don't pass the version check.
set(PACKAGE_VERSION_UNSUITABLE TRUE)
set(ALIF_GEN_TOC ALIF_GENTOC-NOTFOUND CACHE INTERNAL "Path to a program")
