# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

if(CONFIG_BOARD_QEMU_X86_64_KVM)
  function(custom_qemu_validator result_var prog)
    # Start qemu stopped and quit it from the monitor, so that it only exits
    # successfully if it could start with the requested options.
    set(qemu_validator_flags -display none -nodefaults -S -monitor stdio --enable-kvm)
    if(CONFIG_X86_CET)
      # CET needs qemu >= 11.0, a CET aware host kernel and a CET capable host
      # CPU. Any of those missing makes qemu complain about cet-ss/cet-ibt.
      list(APPEND qemu_validator_flags -cpu ${QEMU_CPU_TYPE}${QEMU_CPU_FLAGS})
    endif()
    set(qemu_validator_input ${CMAKE_BINARY_DIR}/qemu_validator_input)
    file(WRITE ${qemu_validator_input} "quit\n")
    execute_process(
      COMMAND ${prog} ${qemu_validator_flags}
      INPUT_FILE ${qemu_validator_input}
      RESULT_VARIABLE qemu_validator_result
      OUTPUT_VARIABLE qemu_validator_output
      ERROR_VARIABLE qemu_validator_error
      TIMEOUT 1
    )
    string(STRIP "${qemu_validator_error}" qemu_validator_error)
    if("${qemu_validator_error}" MATCHES "kvm")
      set(${result_var} FALSE PARENT_SCOPE)
      message(STATUS "QEMU binary ${prog} does not support KVM (is KVM enabled on kernel?)")
    elseif(CONFIG_X86_CET AND "${qemu_validator_error}" MATCHES "cet-")
      set(${result_var} FALSE PARENT_SCOPE)
      message(STATUS "QEMU binary ${prog} does not support CET with KVM "
                     "(needs qemu >= 11.0, Linux >= 6.18 and a CET capable CPU)")
    elseif(NOT "${qemu_validator_result}" STREQUAL "0")
      set(${result_var} FALSE PARENT_SCOPE)
      message(STATUS "QEMU binary ${prog} failed to run (${qemu_validator_result}): "
                     "${qemu_validator_error}")
    else()
      set(${result_var} TRUE PARENT_SCOPE)
      message(STATUS "QEMU binary ${prog} does support KVM.")
    endif()
  endfunction()
endif()
