# SPDX-FileCopyrightText: Copyright (c) 2026 Microchip Technology Inc.
# SPDX-License-Identifier: Apache-2.0

zephyr_include_directories(common)

add_subdirectory(${CONFIG_SOC_SERIES})

set(signed_script "${CMAKE_CURRENT_LIST_DIR}/gen_signed_hex.py")
set(input_hex "${CMAKE_BINARY_DIR}/zephyr/${CONFIG_KERNEL_BIN_NAME}.hex")
set(input_bin "${CMAKE_BINARY_DIR}/zephyr/${CONFIG_KERNEL_BIN_NAME}.bin")
set(output_hex "${CMAKE_BINARY_DIR}/zephyr/zephyr.signed.hex")
set(input_elf "${CMAKE_BINARY_DIR}/zephyr/${KERNEL_ELF_NAME}")
set(image_bin "${CMAKE_BINARY_DIR}/zephyr/mchp-image.bin")

set(seq_num "${CONFIG_SOC_VENDOR_MICROCHIP_IMAGE_HEADER_MD_SEQ_NUM}")
set(auth_mthd "${CONFIG_SOC_VENDOR_MICROCHIP_IMAGE_HEADER_AUTH_MTHD}")
set(fw_img_rev "${CONFIG_SOC_VENDOR_MICROCHIP_IMAGE_HEADER_FW_IMG_REV}")

# From zephyr/CMakeLists.txt
# Add --remove-section=.mchp_bcfg*
if(NOT CONFIG_CPP_EXCEPTIONS)
  set(eh_frame_section ".eh_frame")
else()
  set(eh_frame_section "")
endif()
set(remove_sections_argument_list "")

foreach(section .comment .mchp_bcfg* COMMON ${eh_frame_section})
  list(APPEND remove_sections_argument_list
    $<TARGET_PROPERTY:bintools,elfconvert_flag_section_remove>${section})
endforeach()


#arm-zephyr-eabi-objcopy.exe --output-target=binary
#--remove-section=.comment --remove-section=COMMON --remove-section=.eh_frame --remove-section=.mchp_bcfg* zephyr.elf ${image_bin}
add_custom_command(
  OUTPUT "${image_bin}"
  COMMAND "${CMAKE_OBJCOPY}"
    --output-target=binary
    ${remove_sections_argument_list}
    "${input_elf}" "${image_bin}"
  DEPENDS "${input_elf}"
  COMMENT "Converting ${KERNEL_ELF_NAME} to mchp-image.bin"
)

add_custom_command(
  OUTPUT "${output_hex}"
  COMMAND "${PYTHON_EXECUTABLE}" "${signed_script}"
    "${input_hex}" "${image_bin}" "${output_hex}"
    "${seq_num}" "${auth_mthd}" "${fw_img_rev}"
  DEPENDS "${input_hex}"
  COMMENT "Converting ${CONFIG_KERNEL_BIN_NAME}.hex to zephyr.signed.hex"
)

add_custom_target(
    add_metadata ALL
    DEPENDS "${output_hex}" "${image_bin}"
)
