# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

zephyr_include_directories(.)

zephyr_sources(soc.c)

# The boot ROM only starts an image whose first eight vector table words sum to zero. Patch the
# checksum into the ELF so that the hex and bin files and an image loaded by a debugger carry it.
set(lpc8n04_vectors ${PROJECT_BINARY_DIR}/lpc8n04_vectors.bin)
set_property(GLOBAL APPEND PROPERTY post_build_patch_elf_commands
  COMMAND ${CMAKE_OBJCOPY} -O binary --only-section=rom_start
          ${PROJECT_BINARY_DIR}/${KERNEL_ELF_NAME} ${lpc8n04_vectors}
  COMMAND lpc_checksum -f bin ${lpc8n04_vectors}
  COMMAND ${CMAKE_OBJCOPY} --update-section rom_start=${lpc8n04_vectors}
          ${PROJECT_BINARY_DIR}/${KERNEL_ELF_NAME}
)
set_property(GLOBAL APPEND PROPERTY extra_post_build_byproducts ${lpc8n04_vectors})

set(SOC_LINKER_SCRIPT ${ZEPHYR_BASE}/include/zephyr/arch/arm/cortex_m/scripts/linker.ld CACHE INTERNAL "")
