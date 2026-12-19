# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_sources(
  cpuhalt.c
  fatal.c
  irq.c
  swap.c
  thread.c
)

if(CONFIG_ARCH_POSIX_USE_GUEST_STACK)
  target_sources(native_simulator INTERFACE dual_stack_host.c)
  target_compile_options(native_simulator INTERFACE
    "-I${CMAKE_CURRENT_SOURCE_DIR}/../include"
  )
  set(hostcall_script ${ZEPHYR_BASE}/scripts/build/gen_hostcalls.py)
  set(hostcall_source ${CMAKE_CURRENT_BINARY_DIR}/hostcalls.c)
  set(hostcall_options ${CMAKE_CURRENT_BINARY_DIR}/hostcall_options.cmake)
  file(GLOB_RECURSE hostcall_headers CONFIGURE_DEPENDS
    "${NSI_DIR}/common/src/include/*.h"
    "${NSI_DIR}/native/src/include/*.h"
    "${APPLICATION_SOURCE_DIR}/include/*.h"
    "${APPLICATION_SOURCE_DIR}/src/*.h"
  )
  file(GLOB application_headers CONFIGURE_DEPENDS "${APPLICATION_SOURCE_DIR}/*.h")
  list(APPEND hostcall_headers ${application_headers})
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    ${hostcall_headers}
    ${hostcall_script}
    ${ZEPHYR_BASE}/scripts/build/gen_syscalls.py
    ${ZEPHYR_BASE}/scripts/build/parse_syscalls.py
  )

  execute_process(
    COMMAND ${PYTHON_EXECUTABLE} ${hostcall_script}
      --source ${hostcall_source}
      --link-options ${hostcall_options}
      ${hostcall_headers}
    COMMAND_ERROR_IS_FATAL ANY
  )
  target_sources(native_simulator INTERFACE ${hostcall_source})
  include(${hostcall_options})
endif()

if(CONFIG_ARCH_POSIX_TRAP_ON_FATAL)
  target_sources(native_simulator INTERFACE fatal_trap.c)
endif()

zephyr_library_sources(
  posix_core_nsi.c
)
