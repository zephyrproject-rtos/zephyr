# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

#[=======================================================================[.rst:
zvisor_sysbuild
***************

Build Zephyr applications as guests of a ZVisor host, see :ref:`zvisor`.

:file:`sysbuild.cmake` of the host application includes this module.

Commands
========

.. cmake:command:: zvisor_sysbuild_add_guest

   Add a guest to the build.

   .. code-block:: cmake

      zvisor_sysbuild_add_guest(
        APPLICATION <name> SOURCE_DIR <dir> BOARD <board> VM_IDS <id>...
        [BIN_NAME <file>]
      )

   The name is the one of the Sysbuild image, and has to be a C identifier. The guest receives the
   devicetree of its first virtual machine via ``DTS_SOURCE`` (overriding any user-supplied
   ``<name>_DTS_SOURCE``); standard guest overlays such as ``app.overlay`` or ``DTC_OVERLAY_FILE``
   still apply on top and must not contradict host-assigned hardware. The virtual machines that
   share an image need the same hardware. ``BIN_NAME`` defaults to ``zephyr.bin`` and should match
   ``${CONFIG_KERNEL_BIN_NAME}.bin`` when customized.

   The host uses the image with :cmake:command:`zvisor_bind_sysbuild_guests`.

#]=======================================================================]

include_guard(GLOBAL)

# Each run of CMake registers the guests again
set(${DEFAULT_IMAGE}_ZVISOR_GUESTS "" CACHE INTERNAL "")

function(zvisor_sysbuild_add_guest)
  cmake_parse_arguments(PARSE_ARGV 0 GUEST "" "APPLICATION;SOURCE_DIR;BOARD;BIN_NAME" "VM_IDS")
  zephyr_check_arguments_required_all(zvisor_sysbuild_add_guest GUEST
    APPLICATION SOURCE_DIR BOARD VM_IDS
  )
  set(guest ${GUEST_APPLICATION})
  if(DEFINED GUEST_BIN_NAME)
    set(bin_name ${GUEST_BIN_NAME})
  else()
    set(bin_name zephyr.bin)
  endif()

  ExternalZephyrProject_Add(
    APPLICATION ${guest}
    SOURCE_DIR ${GUEST_SOURCE_DIR}
    BOARD ${GUEST_BOARD}
    BUILD_ONLY TRUE
  )

  # The guest needs the devicetree of the host, and the host the binary of the guest
  sysbuild_add_dependencies(CONFIGURE ${guest} ${DEFAULT_IMAGE})
  add_dependencies(${DEFAULT_IMAGE} ${guest})

  ExternalProject_Get_Property(${guest} BINARY_DIR)
  set(host_vars ${DEFAULT_IMAGE}_ZVISOR)
  set(${host_vars}_GUESTS ${${host_vars}_GUESTS} ${guest} CACHE INTERNAL "")
  set(${host_vars}_${guest}_VM_IDS ${GUEST_VM_IDS} CACHE INTERNAL "")
  set(${host_vars}_${guest}_BINARY_DIR ${BINARY_DIR} CACHE INTERNAL "")
  set(${host_vars}_${guest}_BIN_NAME ${bin_name} CACHE INTERNAL "")

  ExternalProject_Get_Property(${DEFAULT_IMAGE} BINARY_DIR)
  list(GET GUEST_VM_IDS 0 first_id)
  set(${guest}_DTS_SOURCE ${BINARY_DIR}/zephyr/zvisor/vm${first_id}.dts
      CACHE INTERNAL "ZVisor guest devicetree" FORCE
  )

  # The dependencies are known once the host is configured. A deferred call expands the variables in
  # its arguments late, so expand them here.
  cmake_language(EVAL CODE "
    cmake_language(DEFER DIRECTORY [[${CMAKE_SOURCE_DIR}]]
      CALL zvisor_track_host_dts [[${BINARY_DIR}/zephyr/zephyr.dts.d]])
  ")
endfunction()

# Configure all images again when the devicetree of the host changes
function(zvisor_track_host_dts deps_file)
  toolchain_parse_make_rule(${deps_file} dts_files)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${dts_files})
endfunction()
