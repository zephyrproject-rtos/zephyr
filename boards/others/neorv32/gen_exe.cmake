# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

# Generate an executable for the NEORV32 bootloader.
#
# The bootloader copies the image to the base address in the header of the executable and starts it
# there. Use the entry point of the ELF file, so the address always matches the linked image.
#
# Required arguments: IMAGE_GEN, READELF, ELF_FILE, BIN_FILE, EXE_FILE

execute_process(
  COMMAND ${CMAKE_COMMAND} -E env LC_ALL=C ${READELF} -h ${ELF_FILE}
  OUTPUT_VARIABLE elf_header
  COMMAND_ERROR_IS_FATAL ANY
  )

if(NOT elf_header MATCHES "Entry point address: *(0x[0-9a-fA-F]+)")
  message(FATAL_ERROR "No entry point address found in ${ELF_FILE}")
endif()

execute_process(
  COMMAND ${IMAGE_GEN} -t exe -b ${CMAKE_MATCH_1} -i ${BIN_FILE} -o ${EXE_FILE}
  COMMAND_ERROR_IS_FATAL ANY
  )
