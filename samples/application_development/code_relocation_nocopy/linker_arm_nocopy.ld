/*
 * Copyright (c) 2022 Carlo Caione <ccaione@baylibre.com>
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

#if defined(CONFIG_NORDIC_QSPI_NOR) && defined(CONFIG_SOC_NRF5340_CPUAPP)

/* On nRF5340, external flash is mapped in XIP region at 0x1000_0000. */

#define EXTFLASH_NODE	DT_INST(0, nordic_qspi_nor)
#define EXTFLASH_ADDR	0x10000000
#define EXTFLASH_SIZE	DT_PROP_OR(EXTFLASH_NODE, size_in_bytes, \
				   DT_PROP(EXTFLASH_NODE, size) / 8)

#elif defined(CONFIG_FLASH_ADI_MAX32_SPIXF) && DT_NODE_EXISTS(DT_INST(0, adi_max32_spixf_nor))

/* On MAX32 SPIXF, external flash is mapped in XIP region at 0x8000_0000. */

#define EXTFLASH_NODE	DT_INST(0, adi_max32_spixf_nor)
#define EXTFLASH_ADDR	DT_REG_ADDR(DT_INST(0, adi_max32_spixf_nor))
#define EXTFLASH_SIZE	DT_REG_SIZE(DT_INST(0, adi_max32_spixf_nor))

#elif defined(CONFIG_FLASH_STM32_NOR_MEMMAP) && DT_NODE_EXISTS(DT_INST(0, st_stm32_ospi_nor))
/* On stm32 OSPI, external flash is mapped in XIP region at address given by the reg property. */

#define EXTFLASH_NODE	DT_INST(0, st_stm32_ospi_nor)
#define EXTFLASH_ADDR	DT_REG_ADDR_BY_IDX(DT_PARENT(EXTFLASH_NODE), 1)
#define EXTFLASH_SIZE	(DT_PROP(EXTFLASH_NODE, size) / 8)

#elif defined(CONFIG_FLASH_STM32_NOR_MEMMAP) && DT_NODE_EXISTS(DT_INST(0, st_stm32_qspi_nor))
/* On stm32 QSPI, external flash is mapped in XIP region at address given by the reg property. */

#define EXTFLASH_NODE	DT_INST(0, st_stm32_qspi_nor)
#define EXTFLASH_ADDR	DT_REG_ADDR_BY_IDX(DT_PARENT(EXTFLASH_NODE), 1)
#define EXTFLASH_SIZE	(DT_PROP(EXTFLASH_NODE, size) / 8)

#elif defined(CONFIG_FLASH_STM32_NOR_MEMMAP) && DT_NODE_EXISTS(DT_INST(0, st_stm32_xspi_nor))
/* On stm32 XSPI, external flash is mapped in XIP region at address given by the reg property. */

#define EXTFLASH_NODE	DT_INST(0, st_stm32_xspi_nor)
#define EXTFLASH_ADDR	DT_REG_ADDR_BY_IDX(DT_PARENT(EXTFLASH_NODE), 1)
#define EXTFLASH_SIZE	(DT_PROP(EXTFLASH_NODE, size) / 8)

#elif defined(CONFIG_FLASH_STM32_NOR_MEMMAP) && DT_NODE_EXISTS(DT_INST(0, st_nor))
/* On stm32 MSPI, external flash is mapped in XIP region at address given by the reg property. */

#define EXTFLASH_NODE	DT_INST(0, st_nor)
#define EXTFLASH_ADDR	DT_REG_ADDR_BY_IDX(DT_PARENT(EXTFLASH_NODE), 1) + \
	DT_PROP_BY_IDX(EXTFLASH_NODE, memmap_config, 1)
#define EXTFLASH_SIZE	DT_PROP_BY_IDX(EXTFLASH_NODE, memmap_config, 2)

#elif defined(CONFIG_FLASH_MSPI_NOR) && defined(CONFIG_MSPI_STM32_QSPI) && \
	defined(CONFIG_MSPI_MEMMAP) && \
	DT_NODE_HAS_PROP(DT_CHOSEN(zephyr_flash_controller), memmap_config) && \
	DT_NODE_HAS_COMPAT(DT_PARENT(DT_CHOSEN(zephyr_flash_controller)), st_stm32_qspi_controller)

#define EXTFLASH_NODE	DT_CHOSEN(zephyr_flash_controller)
#define EXTFLASH_ADDR	DT_REG_ADDR_BY_IDX(DT_PARENT(EXTFLASH_NODE), 1) + \
	DT_PROP_BY_IDX(EXTFLASH_NODE, memmap_config, 1)
#define EXTFLASH_SIZE	DT_PROP_BY_IDX(EXTFLASH_NODE, memmap_config, 2)

#elif defined(CONFIG_FLASH_MSPI_NOR) && defined(CONFIG_SOC_NRF54H20_CPUAPP)

#define EXTFLASH_NODE	DT_INST(0, jedec_nor)
#define EXTFLASH_ADDR	0x60000000
#define EXTFLASH_SIZE	DT_PROP_OR(EXTFLASH_NODE, size_in_bytes, \
				   DT_PROP(EXTFLASH_NODE, size) / 8)

#elif defined(CONFIG_FLASH_MSPI_NOR) && \
	(defined(CONFIG_SOC_NRF7120_CPUAPP) || defined(CONFIG_SOC_NRF7120E_CPUAPP))

/* Cached memory-mapped aperture used for execute-in-place. */
#define EXTFLASH_NODE	DT_NODELABEL(memmap_aperture_cached)
#define EXTFLASH_ADDR	DT_REG_ADDR(EXTFLASH_NODE)
#define EXTFLASH_SIZE	DT_REG_SIZE(EXTFLASH_NODE)

#else

/*
 * Add another fake portion of FLASH to simulate a secondary or external FLASH
 * that we can do XIP from.
 */
#define EXTFLASH_ADDR	0x7000
#define EXTFLASH_SIZE	(CONFIG_FLASH_SIZE * 1K - EXTFLASH_ADDR)

#endif

MEMORY
{
	EXTFLASH (rx) : ORIGIN = EXTFLASH_ADDR, LENGTH = EXTFLASH_SIZE
}

#include <zephyr/arch/arm/cortex_m/scripts/linker.ld>
