# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

if(NOT EXISTS "${XEN_BINARY}" OR IS_DIRECTORY "${XEN_BINARY}")
  message(FATAL_ERROR "Set XEN_BINARY in the environment before configuring the build "
    "or pass -DXEN_BINARY=/path/to/xen/xen/xen to CMake")
endif()

get_filename_component(dtc_dir "${DTC}" DIRECTORY)
find_program(FDTOVERLAY fdtoverlay HINTS ${dtc_dir} REQUIRED)

file(SIZE "${GUEST}" MODULE_SIZE)
configure_file(${CMAKE_CURRENT_LIST_DIR}/xen.dtso.in xen.dtso @ONLY)
execute_process(COMMAND ${DTC} -I dts -O dtb -o xen.dtbo xen.dtso COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND ${FDTOVERLAY} -i qemu.dtb -o xen.dtb xen.dtbo COMMAND_ERROR_IS_FATAL ANY)
