# Copyright (c) 2026 Baochip contributors
# SPDX-License-Identifier: Apache-2.0

if(CONFIG_SOC_BAO1X_VEX)
  zephyr_sources(
    ${ZEPHYR_BASE}/soc/common/riscv-privileged/soc_irq.S
    ${ZEPHYR_BASE}/soc/common/riscv-privileged/vector.S
    vex_idle.c
  )
endif()

zephyr_sources_ifdef(CONFIG_SOC_BAO1X_BIO bio_start.S bio_soc.c)

# The lock that the drivers of the blocks of the security engine share
zephyr_sources_ifdef(CONFIG_SOC_BAO1X_VEX sce.c)

# A BIO core reads the registers that the fields of an instruction name even where the
# instruction has an immediate value there, and its registers x16 to x31 are I/O ports.
# The instructions with such an effect are replaced in the binary once it is linked.
if(CONFIG_SOC_BAO1X_BIO)
  zephyr_linker_sources(TEXT_SECTIONS bio_erratum.ld)
  set_property(GLOBAL APPEND PROPERTY extra_post_build_commands
    COMMAND ${PYTHON_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/bio_erratum.py
            ${KERNEL_ELF_NAME} ${KERNEL_BIN_NAME}
  )
endif()

if(CONFIG_SOC_BAO1X_VEX AND CONFIG_XIP)
  zephyr_sources(rram_entry.S)
  # Before the vector table, at the start of the image
  zephyr_linker_sources(ROM_START SORT_KEY 0x0entry rram_entry.ld)
endif()

# boot1 starts an image in RRAM only after it has checked its signature. The tools of the
# Dabao SDK sign the binary with the key for development and make a UF2 file of it, for
# the signature block 0x300 bytes before the code.
if(CONFIG_BAO1X_SIGNED_UF2)
  find_program(BAO1X_SIGN dabao-sign-and-uf2)
  if(BAO1X_SIGN)
    dt_chosen(bao1x_code_partition PROPERTY "zephyr,code-partition")
    dt_reg_addr(bao1x_code_addr PATH ${bao1x_code_partition})
    math(EXPR bao1x_image_base "${bao1x_code_addr} - 0x300" OUTPUT_FORMAT HEXADECIMAL)
    set_property(GLOBAL APPEND PROPERTY extra_post_build_commands
      COMMAND ${BAO1X_SIGN} ${KERNEL_BIN_NAME} ${KERNEL_NAME}.signed.uf2
              ${bao1x_image_base} ${CONFIG_BAO1X_UF2_FAMILY_ID}
    )
    set_property(GLOBAL APPEND PROPERTY extra_post_build_byproducts
      ${PROJECT_BINARY_DIR}/${KERNEL_NAME}.signed.uf2
    )
  else()
    message(STATUS "dabao-sign-and-uf2 not found: no signed image for boot1. "
                   "It is in the dabao-sdk-tools Python package.")
  endif()
endif()
zephyr_include_directories(.)

set(SOC_LINKER_SCRIPT ${ZEPHYR_BASE}/include/zephyr/arch/riscv/common/linker.ld CACHE INTERNAL "")

# Make the binary of another image of the sysbuild build, such as one for a BIO
# core, available to the sources of a target as the bytes in <image>.inc. The
# image does not exist yet when the target is configured, so the rule to convert
# it is spelled out here.
function(bao1x_embed_image target image)
  set(image_bin ${APPLICATION_BINARY_DIR}/../${image}/zephyr/zephyr.bin)
  set(image_inc ${ZEPHYR_BINARY_DIR}/include/generated/${image}.inc)

  add_custom_command(
    OUTPUT ${image_inc}
    COMMAND ${PYTHON_EXECUTABLE} ${ZEPHYR_BASE}/scripts/build/file2hex.py
            --file ${image_bin} > ${image_inc}
    DEPENDS ${image_bin}
  )
  add_custom_target(${image}_inc DEPENDS ${image_inc})
  add_dependencies(${target} ${image}_inc)
endfunction()
