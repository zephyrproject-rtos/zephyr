# Copyright (c) 2024-2026 Espressif Systems (Shanghai) Co., Ltd.
# SPDX-License-Identifier: Apache-2.0

# Make sure the esptool package is available
find_program(ESPTOOL_EXECUTABLE esptool)

if(NOT ESPTOOL_EXECUTABLE)
  message(FATAL_ERROR
    "esptool>=5.0.2 not found in PATH.\n"
    "Please install it using:\n"
    "  west packages pip --install")
endif()

if(CONFIG_SOC_FAMILY_ESPRESSIF_ENABLE_APPCPU AND NOT CONFIG_BOOTLOADER_MCUBOOT AND
   NOT CONFIG_SOC_FAMILY_ESPRESSIF_APPCPU_TARGET)
  message(FATAL_ERROR
    "APPCPU (AMP) requires the PROCPU image to be booted by MCUboot.\n"
    "Build with --sysbuild and SB_CONFIG_BOOTLOADER_MCUBOOT=y.")
endif()

# Continue to prepare the build environment
zephyr_include_directories(include)

# Arch-facing interrupt entry points (arch_irq_*, z_soc_irq_*) and the flash-path
# esp_intr_noniram_disable/enable. The espressif,esp32-intc device they route
# into is drivers/interrupt_controller/intc_esp32.c.
if(CONFIG_INTC_ESP32)
  # z_get_sw_isr_table_idx() is declared in the
  # arch-private sw_isr_common.h, as for every other multi-level controller.
  zephyr_library_named(soc_espressif_irq)
  zephyr_library_include_directories(${ZEPHYR_BASE}/arch/common/include)
  zephyr_library_sources(irq.c)
endif()

if(NOT CONFIG_MCUBOOT AND NOT CONFIG_SOC_FAMILY_ESPRESSIF_APPCPU_TARGET)
  zephyr_sources_ifdef(CONFIG_SOC_FAMILY_ESPRESSIF_SPIRAM esp_psram.c)
endif()

# Generate linker snippets for BSS relocation to PSRAM.
# The snippet files are always created so that #include directives in the
# linker scripts resolve regardless of the current configuration.
set(_bss_inc "${PROJECT_BINARY_DIR}/include/generated/esp_spiram_relocate_bss.ld.inc")
set(_extram_inc "${PROJECT_BINARY_DIR}/include/generated/esp_spiram_relocate_bss_ext_ram.ld.inc")

set(_relocate_objects "")

if(CONFIG_SOC_FAMILY_ESPRESSIF_SPIRAM AND NOT "${CONFIG_SOC_FAMILY_ESPRESSIF_SPIRAM_BSS_RELOC_LIBS_AND_OBJS}" STREQUAL "")
  string(REPLACE " " ";" _tmp "${CONFIG_SOC_FAMILY_ESPRESSIF_SPIRAM_BSS_RELOC_LIBS_AND_OBJS}")
  foreach(obj IN LISTS _tmp)
    string(STRIP "${obj}" obj)
    if(NOT obj STREQUAL "")
      list(APPEND _relocate_objects "${obj}")
    endif()
  endforeach()
  list(REMOVE_DUPLICATES _relocate_objects)
endif()

if(_relocate_objects)
  set(_exclude "")
  set(_extram "")
  foreach(obj IN LISTS _relocate_objects)
    string(APPEND _exclude "*${obj}:* ")
    string(APPEND _extram "    *${obj}:(.bss .bss.*)\n")
  endforeach()
  string(STRIP "${_exclude}" _exclude)

  file(WRITE "${_bss_inc}"
    "    *(EXCLUDE_FILE(${_exclude}) .bss)\n"
    "    *(EXCLUDE_FILE(${_exclude}) .bss.*)\n")
  file(WRITE "${_extram_inc}" "${_extram}")
else()
  file(WRITE "${_bss_inc}"
    "    *(.bss)\n"
    "    *(.bss.*)\n")
  file(WRITE "${_extram_inc}" "")
endif()

# Get flash size in MB for esptool from the chosen zephyr,flash node
dt_chosen(dts_flash PROPERTY "zephyr,flash")
dt_reg_size(flash_size_bytes PATH ${dts_flash})
math(EXPR esptoolpy_flashsize "${flash_size_bytes} / 0x100000")

# Get UART baudrate from DT
dt_chosen(dts_shell_uart PROPERTY "zephyr,shell-uart")
if(DEFINED dts_shell_uart AND dts_shell_uart)
  dt_prop(monitor_baud PATH ${dts_shell_uart} PROPERTY "current-speed")
endif()

message("-- Espressif HAL path: ${ESP_IDF_PATH}")

if((CONFIG_SOC_FAMILY_ESPRESSIF_SIMPLE_BOOT OR CONFIG_MCUBOOT) AND NOT CONFIG_SOC_FAMILY_ESPRESSIF_LPCORE_TARGET)
  if(CONFIG_BUILD_OUTPUT_BIN)
    set(ELF2IMAGE_ARG "")
    if(NOT CONFIG_MCUBOOT)
      set(ELF2IMAGE_ARG "--ram-only-header")
    endif()

    set_property(GLOBAL APPEND PROPERTY extra_post_build_commands
      COMMAND esptool
      ARGS --chip ${CONFIG_SOC} elf2image ${ELF2IMAGE_ARG}
      --flash-mode dio
      --flash-freq ${CONFIG_SOC_FAMILY_ESPRESSIF_FLASH_FREQ}
      --flash-size ${esptoolpy_flashsize}MB
      -o ${CMAKE_BINARY_DIR}/zephyr/${KERNEL_BIN_NAME}
      ${CMAKE_BINARY_DIR}/zephyr/${KERNEL_ELF_NAME})
  endif()
endif()

if(CONFIG_SOC_FAMILY_ESPRESSIF_SIMPLE_BOOT AND NOT CONFIG_SOC_FAMILY_ESPRESSIF_LPCORE_TARGET)
  dt_nodelabel(image_part_path NODELABEL "boot_partition")
else()
  dt_chosen(image_part_path PROPERTY "zephyr,code-partition")
endif()
dt_reg_addr(image_off PATH ${image_part_path})

if(DEFINED CONFIG_BUILD_OUTPUT_ADJUST_LMA)
  math(EXPR image_off "${image_off} + ${CONFIG_BUILD_OUTPUT_ADJUST_LMA}" OUTPUT_FORMAT HEXADECIMAL)
endif()

board_runner_args(esp32 "--esp-app-address=${image_off}")
board_runner_args(esp32 "--esp-flash-size=${esptoolpy_flashsize}MB")
board_runner_args(esp32 "--esp-flash-freq=${CONFIG_SOC_FAMILY_ESPRESSIF_FLASH_FREQ}")
board_runner_args(esp32 "--esp-flash-mode=${CONFIG_SOC_FAMILY_ESPRESSIF_FLASH_MODE}")
board_runner_args(esp32 "--esp-idf-path=${ESP_IDF_PATH}")
board_finalize_runner_args(esp32 "--esp-monitor-baud=${monitor_baud}")

message(STATUS "Image partition address: ${image_off}")

# Publish the flash layout needed to assemble an Espressif QEMU image. The
# merge itself happens in cmake/emu/espressif_qemu.cmake: under MCUboot
# the application is signed by a post-build command that is appended to
# extra_post_build_commands after this file is processed, so the image can only
# be assembled once the whole ELF target (including that step) has completed.
if(CONFIG_ESPRESSIF_QEMU AND CONFIG_BUILD_OUTPUT_BIN AND NOT CONFIG_MCUBOOT)
  # Pad to the board flash size from DT so the image header and QEMU MTD match.
  set_property(GLOBAL PROPERTY espressif_qemu_flash_size_mb ${esptoolpy_flashsize})
  set_property(GLOBAL PROPERTY espressif_qemu_image_off ${image_off})

  if(CONFIG_BOOTLOADER_MCUBOOT)
    dt_nodelabel(_qemu_boot_path NODELABEL "boot_partition" REQUIRED)
    dt_reg_addr(_qemu_boot_off PATH ${_qemu_boot_path} REQUIRED)
    dt_nodelabel(_qemu_slot0_path NODELABEL "slot0_partition" REQUIRED)
    dt_reg_addr(_qemu_slot0_off PATH ${_qemu_slot0_path} REQUIRED)
    set_property(GLOBAL PROPERTY espressif_qemu_mcuboot_off ${_qemu_boot_off})
    set_property(GLOBAL PROPERTY espressif_qemu_slot0_off ${_qemu_slot0_off})
  endif()
endif()

# Look for cross references between bootloader sections
if(CONFIG_MCUBOOT)
    message("check_callgraph using: ${ESP_IDF_PATH}/tools/ci/check_callgraph.py")
    set_property(GLOBAL APPEND PROPERTY extra_post_build_commands
      COMMAND
        ${PYTHON_EXECUTABLE} ${ESP_IDF_PATH}/tools/ci/check_callgraph.py
      ARGS
        --rtl-dirs ${CMAKE_BINARY_DIR}/zephyr
        --elf-file ${CMAKE_BINARY_DIR}/zephyr/${KERNEL_ELF_NAME}
        find-reachable-from-loader-func
        --map ${CMAKE_BINARY_DIR}/zephyr/${KERNEL_MAP_NAME}
        --roots='do_boot,start_cpu0_image'
        --outplacers
        --summary)
endif()

if(CONFIG_MCUBOOT)
  set(SOC_LINKER_SCRIPT ${CMAKE_CURRENT_SOURCE_DIR}/../${CONFIG_SOC}/mcuboot.ld CACHE INTERNAL "")
elseif(CONFIG_SOC_FAMILY_ESPRESSIF_APPCPU_TARGET)
  set(SOC_LINKER_SCRIPT ${CMAKE_CURRENT_SOURCE_DIR}/../${CONFIG_SOC}/default_appcpu.ld CACHE INTERNAL "")
elseif(CONFIG_SOC_FAMILY_ESPRESSIF_LPCORE_TARGET)
  set(SOC_LINKER_SCRIPT ${CMAKE_CURRENT_SOURCE_DIR}/../${CONFIG_SOC}/default_lpcore.ld CACHE INTERNAL "")
else()
  set(SOC_LINKER_SCRIPT ${CMAKE_CURRENT_SOURCE_DIR}/../${CONFIG_SOC}/default.ld CACHE INTERNAL "")
endif()

zephyr_sources_ifdef(CONFIG_DT_HAS_ESPRESSIF_ESP32_BROWNOUT_ENABLED esp_brownout.c)
zephyr_sources_ifdef(CONFIG_SOC_FAMILY_ESPRESSIF_LCD_CAM esp_lcd_cam.c)
zephyr_sources_ifdef(CONFIG_SOC_FAMILY_ESPRESSIF_ETM esp_etm_alloc.c)
if(NOT CONFIG_SOC_FAMILY_ESPRESSIF_LPCORE_TARGET)
  zephyr_sources_ifdef(CONFIG_SOC_FAMILY_ESPRESSIF_PM_SLEEP_STATS pmstats.c)
endif()
zephyr_sources_ifdef(CONFIG_SOC_FAMILY_ESPRESSIF_PPA esp_ppa.c)
zephyr_sources_ifdef(CONFIG_SOC_FAMILY_ESPRESSIF_SDM esp_sdm.c)
zephyr_sources(instr_mem.c)

if(CONFIG_SOC_HAS_TIMING_FUNCTIONS AND NOT CONFIG_BOARD_HAS_TIMING_FUNCTIONS)
  zephyr_sources_ifdef(CONFIG_TIMING_FUNCTIONS soc_timing.c)
endif()
