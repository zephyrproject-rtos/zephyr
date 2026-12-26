# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

#[=======================================================================[.rst:
zvisor
******

Give the virtual machines of a ZVisor host their images, see :ref:`zvisor`.

The host application includes this module to embed guest binaries at build time. Virtual machines
not bound with :cmake:command:`zvisor_bind_vm` can supply their image at runtime with
:c:func:`zvisor_vm_image_set`.

Commands
========

.. cmake:command:: zvisor_bind_sysbuild_guests

   Use the guests that :file:`sysbuild.cmake` added with :cmake:command:`zvisor_sysbuild_add_guest`.

   .. code-block:: cmake

      zvisor_bind_sysbuild_guests(TARGET <target>)

.. cmake:command:: zvisor_add_image

   Embed a raw binary in the read-only data of a target.

   .. code-block:: cmake

      zvisor_add_image(TARGET <target> NAME <name> BIN <file> [DEPENDS <target>...])

   ``DEPENDS`` lists the targets that build the file.

.. cmake:command:: zvisor_bind_vm

   Start virtual machines from an embedded image, at the first address of their RAM.

   .. code-block:: cmake

      zvisor_bind_vm(TARGET <target> IMAGE <name> VM_IDS <id>...)

   All virtual machines bound to the same image must have the same hardware description in the host
   devicetree. Binding the same virtual machine more than once fails the build.

#]=======================================================================]

include_guard(GLOBAL)

function(zvisor_add_image)
  cmake_parse_arguments(PARSE_ARGV 0 IMAGE "" "TARGET;NAME;BIN" "DEPENDS")
  zephyr_check_arguments_required_all(zvisor_add_image IMAGE TARGET NAME BIN)

  set(source ${ZEPHYR_BINARY_DIR}/zvisor/images/${IMAGE_NAME}.S)
  set_property(TARGET ${IMAGE_TARGET} PROPERTY ZVISOR_IMAGE_${IMAGE_NAME}_REGISTERED TRUE)

  set(start_syms "$<TARGET_PROPERTY:${IMAGE_TARGET},ZVISOR_IMAGE_${IMAGE_NAME}_START_SYMS>")
  set(end_syms "$<TARGET_PROPERTY:${IMAGE_TARGET},ZVISOR_IMAGE_${IMAGE_NAME}_END_SYMS>")
  file(GENERATE
    OUTPUT ${source}
    CONTENT
"/* SPDX-License-Identifier: Apache-2.0 */

\t.section .rodata.zvisor_image_${IMAGE_NAME}, \"a\"
\t.balign 8
\t.global zvisor_image_${IMAGE_NAME}_start
zvisor_image_${IMAGE_NAME}_start:
${start_syms}\t.incbin \"${IMAGE_BIN}\"
\t.global zvisor_image_${IMAGE_NAME}_end
zvisor_image_${IMAGE_NAME}_end:
${end_syms}"
  )

  target_sources(${IMAGE_TARGET} PRIVATE ${source})
  set_source_files_properties(${source} TARGET_DIRECTORY ${IMAGE_TARGET}
    PROPERTIES OBJECT_DEPENDS ${IMAGE_BIN}
  )
  if(DEFINED IMAGE_DEPENDS)
    add_dependencies(${IMAGE_TARGET} ${IMAGE_DEPENDS})
  endif()
endfunction()

function(zvisor_bind_vm)
  cmake_parse_arguments(PARSE_ARGV 0 BIND "" "TARGET;IMAGE" "VM_IDS")
  zephyr_check_arguments_required_all(zvisor_bind_vm BIND TARGET IMAGE VM_IDS)

  get_property(registered TARGET ${BIND_TARGET} PROPERTY ZVISOR_IMAGE_${BIND_IMAGE}_REGISTERED)
  if(NOT registered)
    message(FATAL_ERROR
      "zvisor_bind_vm: image '${BIND_IMAGE}' was not added to target '${BIND_TARGET}'"
    )
  endif()

  set(fp_file ${ZEPHYR_BINARY_DIR}/zvisor/fingerprints.txt)
  if(NOT EXISTS ${fp_file})
    message(FATAL_ERROR "zvisor_bind_vm: ${fp_file} was not generated from the host devicetree")
  endif()
  file(STRINGS ${fp_file} fp_lines)
  foreach(line IN LISTS fp_lines)
    string(REGEX MATCH "^([0-9]+) ([0-9a-f]+)$" matched "${line}")
    if(matched)
      set(vm_fp_${CMAKE_MATCH_1} "${CMAKE_MATCH_2}")
    endif()
  endforeach()

  get_property(bound_vms TARGET ${BIND_TARGET} PROPERTY ZVISOR_BOUND_VMS)
  get_property(image_fp TARGET ${BIND_TARGET} PROPERTY ZVISOR_IMAGE_${BIND_IMAGE}_FP)
  get_property(image_first_vm TARGET ${BIND_TARGET} PROPERTY ZVISOR_IMAGE_${BIND_IMAGE}_FIRST_VM)

  foreach(id IN LISTS BIND_VM_IDS)
    if(NOT id MATCHES "^(0|[1-9][0-9]*)$")
      message(FATAL_ERROR "zvisor_bind_vm: invalid VM identifier '${id}'")
    endif()
    if(NOT DEFINED vm_fp_${id})
      message(FATAL_ERROR "zvisor_bind_vm: VM ${id} is not enabled in the host devicetree")
    endif()
    if(id IN_LIST bound_vms)
      message(FATAL_ERROR "zvisor_bind_vm: VM ${id} is bound more than once")
    endif()
    list(APPEND bound_vms ${id})

    if(NOT image_fp)
      set(image_fp "${vm_fp_${id}}")
      set(image_first_vm "${id}")
    elseif(NOT vm_fp_${id} STREQUAL image_fp)
      message(FATAL_ERROR
        "zvisor_bind_vm: VMs ${image_first_vm} and ${id} have different hardware "
        "and cannot share image '${BIND_IMAGE}'"
      )
    endif()

    set_property(TARGET ${BIND_TARGET} APPEND_STRING PROPERTY
      ZVISOR_IMAGE_${BIND_IMAGE}_START_SYMS
      "\t.global zvisor_vm${id}_payload_start\nzvisor_vm${id}_payload_start:\n"
    )
    set_property(TARGET ${BIND_TARGET} APPEND_STRING PROPERTY
      ZVISOR_IMAGE_${BIND_IMAGE}_END_SYMS
      "\t.global zvisor_vm${id}_payload_end\nzvisor_vm${id}_payload_end:\n"
    )
  endforeach()

  set_property(TARGET ${BIND_TARGET} PROPERTY ZVISOR_BOUND_VMS "${bound_vms}")
  set_property(TARGET ${BIND_TARGET} PROPERTY ZVISOR_IMAGE_${BIND_IMAGE}_FP "${image_fp}")
  set_property(TARGET ${BIND_TARGET} PROPERTY ZVISOR_IMAGE_${BIND_IMAGE}_FIRST_VM "${image_first_vm}")
endfunction()

function(zvisor_bind_sysbuild_guests)
  cmake_parse_arguments(PARSE_ARGV 0 BIND "" "TARGET" "")
  zephyr_check_arguments_required_all(zvisor_bind_sysbuild_guests BIND TARGET)

  zephyr_get(ZVISOR_GUESTS SYSBUILD LOCAL)
  foreach(guest IN LISTS ZVISOR_GUESTS)
    zephyr_get(ZVISOR_${guest}_VM_IDS SYSBUILD LOCAL)
    zephyr_get(ZVISOR_${guest}_BINARY_DIR SYSBUILD LOCAL)
    zephyr_get(ZVISOR_${guest}_BIN_NAME SYSBUILD LOCAL)
    set(dir ${ZVISOR_${guest}_BINARY_DIR}/zephyr)
    if(NOT DEFINED ZVISOR_${guest}_BIN_NAME)
      set(ZVISOR_${guest}_BIN_NAME zephyr.bin)
    endif()

    zvisor_add_image(TARGET ${BIND_TARGET} NAME ${guest} BIN ${dir}/${ZVISOR_${guest}_BIN_NAME})
    zvisor_bind_vm(TARGET ${BIND_TARGET} IMAGE ${guest} VM_IDS ${ZVISOR_${guest}_VM_IDS})
  endforeach()
endfunction()
