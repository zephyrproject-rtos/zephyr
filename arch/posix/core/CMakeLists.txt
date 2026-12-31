# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_sources(
  cpuhalt.c
  fatal.c
  irq.c
  swap.c
  thread.c
)

function(posix_generate_hostcalls)
  get_target_property(hostcall_headers native_simulator HOSTCALL_HEADERS)
  get_target_property(hostcall_dir native_simulator BINARY_DIR)
  set(hostcall_script "${ZEPHYR_BASE}/scripts/build/gen_hostcalls.py")
  set(hostcall_source "${hostcall_dir}/hostcalls.c")
  set(hostcall_options "${hostcall_dir}/hostcall_options.cmake")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    ${hostcall_headers}
    "${hostcall_script}"
    "${ZEPHYR_BASE}/scripts/build/gen_syscalls.py"
    "${ZEPHYR_BASE}/scripts/build/parse_syscalls.py"
  )

  execute_process(
    COMMAND "${PYTHON_EXECUTABLE}" "${hostcall_script}"
      --source "${hostcall_source}"
      --objcopy-options "${hostcall_options}"
      ${hostcall_headers}
    COMMAND_ERROR_IS_FATAL ANY
  )
  target_sources(native_simulator INTERFACE "${hostcall_source}")
  include("${hostcall_options}")
endfunction()

if(CONFIG_ARCH_POSIX_USE_GUEST_STACK)
  # Calls through the variadic trace front ends must reach the hostcall from the guest image.
  zephyr_library_sources("${NSI_DIR}/common/src/nsi_trace_varg.c")

  target_sources(native_simulator INTERFACE dual_stack_host.c)
  target_compile_options(native_simulator INTERFACE
    "-I${CMAKE_CURRENT_SOURCE_DIR}/../include"
  )
  # Resolve host symbols before running on the Zephyr stacks.
  target_link_options(native_simulator INTERFACE "-Wl,-z,now")
  set_property(TARGET native_simulator APPEND PROPERTY HOSTCALL_HEADERS
    "${NSI_DIR}/common/src/include/nce_if.h"
    "${NSI_DIR}/common/src/include/nct_if.h"
    "${NSI_DIR}/common/src/include/nsi_main.h"
    "${NSI_DIR}/common/src/include/nsi_tracing.h"
  )
  # Wait for applications and drivers to register their hostcall headers.
  cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL posix_generate_hostcalls)
endif()

if(CONFIG_ARCH_POSIX_TRAP_ON_FATAL)
  target_sources(native_simulator INTERFACE fatal_trap.c)
endif()

zephyr_library_sources(
  posix_core_nsi.c
)
