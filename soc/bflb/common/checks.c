/*
 * Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * Check basic configuration facts
 */

#include <zephyr/kernel.h>
#include <zephyr/devicetree.h>

/* Ensure we are setup to use the required drivers */
#if defined(CONFIG_CLOCK_CONTROL) || defined(CONFIG_OTP) || defined(CONFIG_CACHE_MANAGEMENT) \
	|| defined(CONFIG_FLASH)
BUILD_ASSERT(IS_ENABLED(CONFIG_CODE_DATA_RELOCATION),
	     "Bouffalolab Platforms require usage of relocation");
#endif

/* E24 Platforms need their special CPU-tight TCMs, namely for clock control, BL61x with E907
 * does not have this issue as the SRAM is coupled to CPU clock instead of bus clock
 */
#if (defined(CONFIG_SOC_SERIES_BL60X) || defined(CONFIG_SOC_SERIES_BL70X) \
	|| defined(CONFIG_SOC_SERIES_BL70XL)) && defined(CONFIG_CODE_DATA_RELOCATION)
BUILD_ASSERT(DT_HAS_CHOSEN(zephyr_itcm),
	     "BFLB E24 Platforms requires usage of dedicated CPU TCM relocation");
#endif

/* The PSRAM heaps must not be touched before the memory controller is up */
#if DT_HAS_CHOSEN(bflb_heap_ram_late) && defined(CONFIG_MEMC)
BUILD_ASSERT(CONFIG_MEMC_INIT_PRIORITY < CONFIG_KERNEL_INIT_PRIORITY_LIBC,
	     "PSRAM must be initialized before the libc heap");
#endif

/* Sanity check RAM and EM sizing compared to BLE blob variants */
#if (defined(CONFIG_SOC_SERIES_BL61X) || defined(CONFIG_SOC_SERIES_BL616CL) \
	|| defined(CONFIG_SOC_SERIES_BL808)) && defined(CONFIG_BT_BFLB)

#if defined(CONFIG_BFLB_BL61X_BLE_EM_64K)
#define EM_SIZE			KB(64)
#elif defined(CONFIG_SOC_SERIES_BL616CL) && !defined(CONFIG_BFLB_BL616CL_BLE_EM_32K)
#define EM_SIZE			KB(16)
#else
#define EM_SIZE			KB(32)
#endif

/* Always 160KB */
#define DEFAULT_WRAM_SIZE	KB(160)
#define WRAM_SIZE		DT_REG_SIZE(DT_NODELABEL(wram))
#define WIFI_RAM_SIZE		COND_CODE_1(DT_NODE_EXISTS(DT_NODELABEL(wifi_ram)), \
				  (DT_REG_SIZE(DT_NODELABEL(wifi_ram))), (0))

/* The EM snippets shrink wram by the size they reserve */
BUILD_ASSERT(EM_SIZE <= (DEFAULT_WRAM_SIZE - WRAM_SIZE),
	     "Not enough EM reserved, include the matching bl*_em_*.dtsi");

/* The WiFi snippets do not shrink wram, check that both fit */
BUILD_ASSERT((WIFI_RAM_SIZE + EM_SIZE) <= DEFAULT_WRAM_SIZE,
	     "WRAM can not fit both WiFi RAM and EM");

#endif

#if (defined(CONFIG_SOC_SERIES_BL60X) || defined(CONFIG_SOC_SERIES_BL70X) \
	|| defined(CONFIG_SOC_SERIES_BL70XL)) && defined(CONFIG_BT_BFLB)

#if defined(CONFIG_SOC_SERIES_BL60X)
/* SRAM (64KB) + WRAM (112KB) */
#define DEFAULT_SRAM_SIZE	KB(176)
#define SRAM_SIZE		(DT_REG_SIZE(DT_CHOSEN(zephyr_sram)) \
				 - DT_REG_SIZE(DT_NODELABEL(dtcm)))
#else
#define DEFAULT_SRAM_SIZE	DT_REG_SIZE(DT_NODELABEL(sram0))
#define SRAM_SIZE		DT_REG_SIZE(DT_CHOSEN(zephyr_sram))
#endif

BUILD_ASSERT(DEFAULT_SRAM_SIZE != SRAM_SIZE, "No EM-resizing was applied, expected one");

#if defined(CONFIG_BFLB_BL70X_BLE_EM_16K) || defined(CONFIG_BFLB_BL70XL_BLE_EM_16K)
BUILD_ASSERT(SRAM_SIZE <= (DEFAULT_SRAM_SIZE - KB(16)), "Expected 16KB EM configuration");
#endif

#endif
