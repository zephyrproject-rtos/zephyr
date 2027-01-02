/*
 * Copyright (c) 2013-2014 Wind River Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Linker command/script file
 *
 * Linker script for the Cortex-M platforms.
 */

#include <zephyr/linker/sections.h>
#include <zephyr/devicetree.h>

#include <zephyr/linker/linker-defs.h>
#include <zephyr/linker/linker-tool.h>

/** enable CONFIG_SRAM2 or any other partition in soc Kconfig,
 * this is just an example to show relocation of code/data/bss script
 */
#if defined CONFIG_ARM
  #define CONFIG_SRAM2 1
  #define _SRAM2_DATA_SECTION_NAME  .sram2_data
  #define _SRAM2_BSS_SECTION_NAME   .sram2_bss
  #define _SRAM2_TEXT_SECTION_NAME  .sram2_text

  #define SRAM2_ADDR (DT_CHOSEN_SRAM_ADDR + RAM_SIZE2)
#endif

#define RAM_SIZE2 (DT_CHOSEN_SRAM_SIZE / 2)

MEMORY
    {
#ifdef CONFIG_SRAM2
    SRAM2                  (wx) : ORIGIN = SRAM2_ADDR, LENGTH = RAM_SIZE2
#endif
#ifdef CONFIG_TEST_LMA
    FLASH_2 (rx) : ORIGIN = CONFIG_FLASH_BASE_ADDRESS + CONFIG_FLASH_SIZE * 1024
                            - CONFIG_ROM_END_OFFSET, LENGTH = CONFIG_ROM_END_OFFSET
#endif
    }

/* Include the ARM Cortex-M linker file */
#include <zephyr/arch/arm/cortex_m/scripts/linker.ld>

#ifdef CONFIG_TEST_LMA
#define IN_REGION(addr, region) \
	((addr) >= ORIGIN(region) && (addr) < ORIGIN(region) + LENGTH(region))

ASSERT(IN_REGION(__sram2_text_rom_start, FLASH_2), "SRAM2 text not loaded from FLASH_2")
ASSERT(IN_REGION(__sram2_rodata_rom_start, FLASH_2), "SRAM2 rodata not loaded from FLASH_2")
ASSERT(IN_REGION(__sram2_data_rom_start, FLASH_2), "SRAM2 data not loaded from FLASH_2")
ASSERT(IN_REGION(__ram_text_rom_start, FLASH), "RAM text not loaded from FLASH")
#endif
