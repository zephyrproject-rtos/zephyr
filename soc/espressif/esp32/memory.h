/*
 * Copyright (c) 2024 Espressif Systems (Shanghai) Co., Ltd.
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#define ALIGN_UP(num, align) (((num) + ((align) - 1)) & ~((align) - 1))

/* SRAM0 (192kB)  instruction cache+memory */
#define SRAM0_IRAM_START    DT_REG_ADDR(DT_NODELABEL(sram0))
#define SRAM0_CACHE_SIZE    0x10000
#define SRAM0_SIZE          DT_REG_SIZE(DT_NODELABEL(sram0))

/* SRAM1 (128kB) instruction/data memory */
#define SRAM1_IRAM_START      (SRAM0_IRAM_START + SRAM0_SIZE)
#define SRAM1_DRAM_START      DT_REG_ADDR(DT_NODELABEL(sram1))
#define SRAM1_SIZE            DT_REG_SIZE(DT_NODELABEL(sram1))
#define SRAM1_DRAM_END        (SRAM1_DRAM_START + SRAM1_SIZE)
#define SRAM1_RESERVED_SIZE   0x8000
/* SRAM1_DRAM_USER_START and SRAM1_DRAM_USER_SIZE are defined below
 * as they depend on bootloader loader segments map
 */

/* SRAM2 (200kB) data memory */
#define SRAM2_DRAM_START      DT_REG_ADDR(DT_NODELABEL(sram2))
#define SRAM2_DRAM_SIZE       DT_REG_SIZE(DT_NODELABEL(sram2))
#define SRAM2_DRAM_SHM_SIZE   0x2000
#define SRAM2_DRAM_END        (SRAM2_DRAM_START + SRAM2_DRAM_SIZE)
#define SRAM2_DRAM_USER_START (SRAM2_DRAM_START + SRAM2_DRAM_SHM_SIZE)
#define SRAM2_DRAM_USER_SIZE  (SRAM2_DRAM_END - SRAM2_DRAM_USER_START)

/* RTC SLOW RAM (8kB) */
#define RCT_SLOW_RAM_START DT_REG_ADDR(DT_NODELABEL(rtc_slow_ram))
#define RCT_SLOW_RAM_SIZE  DT_REG_SIZE(DT_NODELABEL(rtc_slow_ram))

/* RTC FAST RAM (8kB) */
#define RCT_FAST_RAM_START        DT_REG_ADDR(DT_NODELABEL(rtc_fast_ram))
#define RCT_FAST_RAM_SIZE         DT_REG_SIZE(DT_NODELABEL(rtc_fast_ram))
#define RTC_FAST_IRAM_DRAM_OFFSET 0x140000;

/** Simplified memory map for the bootloader.
 *  Make sure the bootloader can load into main memory without overwriting itself.
 *
 *  ESP32 ROM static data usage is as follows:
 *  - 0x3ffae000 - 0x3ffb0000 (Reserved: data memory for ROM functions)
 *  - 0x3ffb0000 - 0x3ffe0000 (RAM bank 1 for application usage)
 *  - 0x3ffe0000 - 0x3ffe0440 (Reserved: data memory for ROM PRO CPU)
 *  - 0x3ffe3f20 - 0x3ffe4350 (Reserved: data memory for ROM APP CPU)
 *  - 0x3ffe4350 - 0x3ffe5230 (BT shm buffers)
 *  - 0x3ffe8000 - 0x3fffffff (RAM bank 2 for application usage)
 */

#define DRAM1_PROCPU_RESERVED_START 0x3ffe0000
#define DRAM1_APPCPU_RESERVED_START 0x3ffe3f20
#define DRAM1_BT_SHM_BUFFERS_START  0x3ffe4350
#define DRAM1_BT_SHM_BUFFERS_END    0x3ffe5230

/* The address is a limit set manually for AMP build */
#define DRAM1_AMP_SHM_BUFFERS_END   0x3ffe9800

/* Convert IRAM address to its DRAM counterpart in SRAM1 memory */
#define SRAM1_IRAM_DRAM_CALC(addr_iram) (SRAM1_SIZE - (addr_iram - SRAM1_IRAM_START) + \
					SRAM1_DRAM_START)
/* Convert DRAM address to its IRAM counterpart in SRAM1 memory */
#define SRAM1_DRAM_IRAM_CALC(addr_dram) (SRAM1_SIZE - (addr_dram - SRAM1_DRAM_START) + \
					SRAM1_IRAM_START)

#define BOOTLOADER_DRAM_LOADER_SEG_LEN 0x0C00

/* Bootloader segment start addresses (fixed by physical bank layout) */
#define BOOTLOADER_IRAM_LOADER_SEG_START 0x40078000
#define BOOTLOADER_IRAM_SEG_START        ALIGN_UP(SRAM1_IRAM_START, 0x400)

#define BOOTLOADER_DRAM_LOADER_SEG_START (SRAM1_DRAM_START + SRAM1_RESERVED_SIZE)
#define BOOTLOADER_DRAM_SEG_START \
	(BOOTLOADER_DRAM_LOADER_SEG_START + BOOTLOADER_DRAM_LOADER_SEG_LEN)

/* Bootloader segment sizes */
#define BOOTLOADER_IRAM_LOADER_SEG_LEN 0x2000
#define BOOTLOADER_IRAM_SEG_LEN    SRAM1_SIZE
#define BOOTLOADER_DRAM_SEG_LEN    (SRAM1_DRAM_END - BOOTLOADER_DRAM_SEG_START)

/* The `iram_loader_seg` which is the last memory the bootloader runs from
 * resides in the SRAM0 'cache' area and its counterpart data segment is
 * `dram_loader_seg` allocated at the beginning of SRAM1.
 * Since bootloader loader segments must not be overlapped by user
 * application static allocated memory, the end of `dram_loader_seg` will
 * set the limit boundary for user memory.
 * The `user_iram_end` applies for all build cases - Simple boot and the
 *  MCUboot application.
 */
#define SRAM1_DRAM_USER_START (BOOTLOADER_DRAM_LOADER_SEG_START + BOOTLOADER_DRAM_LOADER_SEG_LEN)
#define SRAM1_DRAM_USER_SIZE  (0x40000000 - SRAM1_DRAM_USER_START)

#if defined(CONFIG_SOC_FAMILY_ESPRESSIF_ENABLE_APPCPU) || defined(CONFIG_SOC_ESP32_APPCPU)
#define USER_DRAM1_START DRAM1_AMP_SHM_BUFFERS_END
#else
#define USER_DRAM1_START SRAM1_DRAM_USER_START
#endif

#define USER_IRAM_END SRAM1_DRAM_IRAM_CALC(USER_DRAM1_START)

/* AMP memory. CONFIG_SOC_FAMILY_ESPRESSIF_ENABLE_APPCPU is set on both images of an AMP
 * pair, so it is what tells the PROCPU image to keep the APPCPU areas
 * out of its own regions.
 */
#if defined(CONFIG_SOC_FAMILY_ESPRESSIF_ENABLE_APPCPU)
#define APPCPU_IRAM_SIZE CONFIG_SOC_FAMILY_ESPRESSIF_APPCPU_IRAM_SIZE
#define APPCPU_DRAM_SIZE CONFIG_SOC_FAMILY_ESPRESSIF_APPCPU_DRAM_SIZE
#elif defined(CONFIG_SOC_ESP32_APPCPU)
/* Fallback for non-AMP APPCPU builds */
#define APPCPU_IRAM_SIZE 0x8000
#define APPCPU_DRAM_SIZE 0x8000
#else
#define APPCPU_IRAM_SIZE 0
#define APPCPU_DRAM_SIZE 0
#endif /* CONFIG_SOC_FAMILY_ESPRESSIF_ENABLE_APPCPU */

#define APPCPU_SRAM_SIZE (APPCPU_IRAM_SIZE + APPCPU_DRAM_SIZE)

/* APPCPU regions: default_appcpu.ld places the APPCPU image in them and
 * default.ld keeps them out of the PROCPU image.
 */
#define APPCPU_IRAM_END   (USER_IRAM_END - APPCPU_DRAM_SIZE)
#define APPCPU_IRAM_START (APPCPU_IRAM_END - APPCPU_IRAM_SIZE)
#define APPCPU_DRAM_START USER_DRAM1_START
#define APPCPU_DRAM_END   (APPCPU_DRAM_START + APPCPU_DRAM_SIZE)

/* Cached memories */
#define ICACHE0_START DT_REG_ADDR(DT_NODELABEL(icache0))
#define ICACHE0_SIZE  DT_REG_SIZE(DT_NODELABEL(icache0))
#define DCACHE0_START DT_REG_ADDR(DT_NODELABEL(dcache0))
#define DCACHE0_SIZE  DT_REG_SIZE(DT_NODELABEL(dcache0))
#define DCACHE1_START DT_REG_ADDR(DT_NODELABEL(dcache1))
#define DCACHE1_SIZE  DT_REG_SIZE(DT_NODELABEL(dcache1))

#define CACHE_ALIGN        CONFIG_MMU_PAGE_SIZE

/* Flash */
#define FLASH_SIZE         DT_REG_SIZE(DT_CHOSEN(zephyr_flash))
#define FLASH_BASE_ADDRESS DT_REG_ADDR(DT_CHOSEN(zephyr_flash))
