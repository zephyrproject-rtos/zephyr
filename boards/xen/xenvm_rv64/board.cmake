# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

set(SUPPORTED_EMU_PLATFORMS qemu)
set(QEMU_BINARY_SUFFIX riscv64)
set(QEMU_CPU_TYPE rv64)
set(QEMU_BOARD_FLAGS
  -machine virt,aia=aplic-imsic,aia-guests=1
  -cpu ${QEMU_CPU_TYPE},svpbmt=on
  -m 2G
  -smp 1
)

zephyr_get(XEN_BINARY)
zephyr_get(OPENSBI_FIRMWARE)

set(QEMU_KERNEL_FILE ${XEN_BINARY})
if(OPENSBI_FIRMWARE)
  list(APPEND QEMU_EXTRA_FLAGS -bios ${OPENSBI_FIRMWARE})
endif()

# Xen relocates the boot module from host RAM to the guest's RAM base.
set(xen_module_addr 90000000)
set(xen_guest ${PROJECT_BINARY_DIR}/${KERNEL_BIN_NAME})
string(REPLACE "," ",," xen_loader_file "${xen_guest}")
list(APPEND QEMU_EXTRA_FLAGS
  -dtb xen.dtb
  -device loader,file=${xen_loader_file},addr=0x${xen_module_addr},force-raw=on
)

# Only the emulation targets need Xen and the host devicetree tools.
add_custom_target(xen_dtb
  COMMAND ${CMAKE_COMMAND}
          -DDTC=${DTC}
          -DXEN_BINARY=${XEN_BINARY}
          -DGUEST=${xen_guest}
          -DMODULE_ADDR=${xen_module_addr}
          -DRAM_KIB=${CONFIG_SRAM_SIZE}
          -P ${CMAKE_CURRENT_LIST_DIR}/support/xen_dtb.cmake
  WORKING_DIRECTORY ${APPLICATION_BINARY_DIR}
  COMMENT "Adding the Zephyr domain to QEMU's devicetree"
  VERBATIM
)

# The QEMU targets and final application image are defined after board.cmake.
cmake_language(DEFER CALL add_dependencies xen_dtb qemu_dumpdtb ${logical_target_for_zephyr_elf})
cmake_language(DEFER CALL add_dependencies run_qemu xen_dtb)
cmake_language(DEFER CALL add_dependencies debugserver_qemu xen_dtb)

include(${ZEPHYR_BASE}/boards/common/qemu.board.cmake)
