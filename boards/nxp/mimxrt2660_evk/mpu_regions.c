/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/arch/arm/mpu/arm_mpu.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/linker/linker-defs.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include <arm_cmse.h>
#include <errno.h>
#include <fsl_memory.h>

LOG_MODULE_REGISTER(board_mpu, CONFIG_MPU_LOG_LEVEL);

#define ITCM_NODE DT_NODELABEL(itcm)
#define DTCM_NODE DT_NODELABEL(dtcm)
#define SYS_SRAM_NODE DT_NODELABEL(sys_sram)
#define FLASH_NODE DT_NODELABEL(w25h512)
#define PSRAM_NODE DT_NODELABEL(psram)
#define RAM_NODE DT_CHOSEN(zephyr_sram)

#define PSRAM_WINDOW_SIZE (MEM_XSPI1_END - MEM_XSPI1_START + 1U)
#define PSRAM_CAPACITY MB(32)

#ifdef CONFIG_ARM_MPU_SRAM_WRITE_THROUGH
#define BOARD_RAM_ATTR REGION_RAM_WT_ATTR
#else
#define BOARD_RAM_ATTR REGION_RAM_ATTR
#endif

#define MPU_MEMORY_ASSERT(node)                                                                \
	BUILD_ASSERT(DT_REG_SIZE(node) > 0 &&                                                  \
		     IS_ALIGNED(DT_REG_ADDR(node), 32) &&                                      \
		     IS_ALIGNED(DT_REG_SIZE(node), 32) &&                                      \
		     (uint64_t)DT_REG_ADDR(node) + DT_REG_SIZE(node) <= BIT64(32),             \
		     "Invalid MPU memory region: "                                              \
		     DT_NODE_FULL_NAME(node))

/* The DTS selects the usable range; the HAL supplies the physical TCM limits. */
#define TCM_MEMORY_ASSERT(node, start, end) \
	MPU_MEMORY_ASSERT(node); \
	BUILD_ASSERT(DT_REG_ADDR(node) == (start) && DT_REG_SIZE(node) <= (end) - (start) + 1U, \
		     "Invalid TCM range: " DT_NODE_FULL_NAME(node))

#if DT_NODE_HAS_STATUS_OKAY(ITCM_NODE)
TCM_MEMORY_ASSERT(ITCM_NODE, MEM_ITCM_START, MEM_ITCM_END);
#endif
#if DT_NODE_HAS_STATUS_OKAY(DTCM_NODE)
TCM_MEMORY_ASSERT(DTCM_NODE, MEM_DTCM_START, MEM_DTCM_END);
#endif

#if DT_NODE_HAS_STATUS_OKAY(PSRAM_NODE)
MPU_MEMORY_ASSERT(PSRAM_NODE);
BUILD_ASSERT(DT_REG_ADDR(PSRAM_NODE) == MEM_XSPI1_LLC_START &&
	     DT_REG_SIZE(PSRAM_NODE) <= PSRAM_CAPACITY,
	     "PSRAM must fit the populated 32 MiB LLC window");
#endif

#if DT_NODE_HAS_STATUS_OKAY(FLASH_NODE)
MPU_MEMORY_ASSERT(FLASH_NODE);
BUILD_ASSERT(DT_REG_ADDR(FLASH_NODE) == MEM_XSPI0_START &&
	     DT_REG_SIZE(FLASH_NODE) <= DT_RANGES_LENGTH_BY_IDX(DT_PARENT(FLASH_NODE), 0),
	     "Flash must fit the controller's direct window");
#endif

#define REGION_ITCM_ATTR(base, size)                                                           \
	{                                                                                      \
		.rbar = P_RW_U_NA_Msk | NON_SHAREABLE_Msk,                                     \
		.mair_idx = MPU_MAIR_INDEX_SRAM_NOCACHE,                                       \
		.r_limit = REGION_LIMIT_ADDR(base, size),                                      \
	}

#define SRAM_END(node) (DT_REG_ADDR(node) + DT_REG_SIZE(node))

#if DT_NODE_HAS_STATUS_OKAY(SYS_SRAM_NODE)
MPU_MEMORY_ASSERT(SYS_SRAM_NODE);
/* RT266x divides this aperture into three equal physical banks. */
#define BANK_CAPACITY (DT_REG_SIZE(SYS_SRAM_NODE) / 3U)
BUILD_ASSERT(DT_REG_SIZE(SYS_SRAM_NODE) % 3U == 0 && IS_ALIGNED(BANK_CAPACITY, 32),
	     "System SRAM must contain three MPU-aligned banks");

#define BANK_AT(addr) DT_CHILD_BY_UNIT_ADDR_INT(SYS_SRAM_NODE, addr)
#define CHECK_SRAM_BANK(node) \
	MPU_MEMORY_ASSERT(node); \
	BUILD_ASSERT(DT_SAME_NODE(node, BANK_AT(DT_REG_ADDR_RAW(node))) && \
		     DT_REG_ADDR(node) >= DT_REG_ADDR(SYS_SRAM_NODE) && \
		     DT_REG_ADDR(node) < SRAM_END(SYS_SRAM_NODE) && \
		     (DT_REG_ADDR(node) - DT_REG_ADDR(SYS_SRAM_NODE)) % BANK_CAPACITY == 0 && \
		     DT_REG_SIZE(node) <= BANK_CAPACITY, \
		     "Invalid system SRAM bank: " DT_NODE_FULL_NAME(node));
DT_FOREACH_CHILD_STATUS_OKAY(SYS_SRAM_NODE, CHECK_SRAM_BANK)

#define ADD_BANK_SIZE(node) + DT_REG_SIZE(node)
#define SYS_SRAM_FULL \
	((0 DT_FOREACH_CHILD_STATUS_OKAY(SYS_SRAM_NODE, ADD_BANK_SIZE)) == \
	 DT_REG_SIZE(SYS_SRAM_NODE))

#if DT_SAME_NODE(RAM_NODE, SYS_SRAM_NODE)
BUILD_ASSERT(SYS_SRAM_FULL, "Choosing sys_sram requires all three complete SRAM banks");
#endif
#elif DT_SAME_NODE(RAM_NODE, SYS_SRAM_NODE) || DT_SAME_NODE(DT_PARENT(RAM_NODE), SYS_SRAM_NODE)
#error "Chosen system SRAM is disabled"
#endif

#define SRAM_NODE_ENTRY(node) \
	MPU_REGION_ENTRY("SRAM", DT_REG_ADDR(node), \
			 BOARD_RAM_ATTR(DT_REG_ADDR(node), DT_REG_SIZE(node)))

/*
 * Bounds follow SDK BOARD_ConfigMPU(); attribute indexes and RAM execution
 * permissions follow Zephyr. ARMv8-M regions must not overlap.
 */
static const struct arm_mpu_region mpu_regions[] = {
#if DT_NODE_HAS_STATUS_OKAY(ITCM_NODE)
	MPU_REGION_ENTRY("ITCM", DT_REG_ADDR(ITCM_NODE),
			 REGION_ITCM_ATTR(DT_REG_ADDR(ITCM_NODE), DT_REG_SIZE(ITCM_NODE))),
#endif
#if DT_NODE_HAS_STATUS_OKAY(DTCM_NODE)
	MPU_REGION_ENTRY("DTCM", DT_REG_ADDR(DTCM_NODE),
			 REGION_RAM_NOCACHE_ATTR(DT_REG_ADDR(DTCM_NODE), DT_REG_SIZE(DTCM_NODE))),
#endif
#if DT_NODE_HAS_STATUS_OKAY(SYS_SRAM_NODE)
#if SYS_SRAM_FULL
	SRAM_NODE_ENTRY(SYS_SRAM_NODE),
#elif DT_CHILD_NUM_STATUS_OKAY(SYS_SRAM_NODE) > 0
	DT_FOREACH_CHILD_STATUS_OKAY_SEP(SYS_SRAM_NODE, SRAM_NODE_ENTRY, (,)),
#endif
#endif
	/* Include the non-secure and secure peripheral aliases, as in the SDK. */
	MPU_REGION_ENTRY("PERIPHERALS", 0x40000000U,
			 REGION_DEVICE_ATTR(0x40000000U, 0x20000000U)),
#if DT_NODE_HAS_STATUS_OKAY(FLASH_NODE)
	MPU_REGION_ENTRY("FLASH_DIRECT", DT_REG_ADDR(FLASH_NODE),
			 REGION_FLASH_ATTR(DT_REG_ADDR(FLASH_NODE), DT_REG_SIZE(FLASH_NODE))),
	MPU_REGION_ENTRY("FLASH_LLC", DT_REG_ADDR(FLASH_NODE) + MEM_XSPI_LLC_OFFSET,
			 REGION_FLASH_ATTR((DT_REG_ADDR(FLASH_NODE) + MEM_XSPI_LLC_OFFSET),
					   DT_REG_SIZE(FLASH_NODE))),
#endif
#if DT_NODE_HAS_STATUS_OKAY(PSRAM_NODE)
	/*
	 * Future GPU carve-outs belong here: split the affected PSRAM entries
	 * and reserve the same bytes in the linker layout, never append overlaps.
	 * Fitted capacity, not kernel RAM size, determines the unused tails.
	 */
	MPU_REGION_ENTRY("PSRAM_DIRECT", MEM_XSPI1_START,
			 BOARD_RAM_ATTR(MEM_XSPI1_START, PSRAM_CAPACITY)),
	/* Device/XN prevents speculative reads from poisoning LLC beyond fitted RAM. */
	MPU_REGION_ENTRY("XSPI1_DIRECT_UNUSED", MEM_XSPI1_START + PSRAM_CAPACITY,
			 REGION_DEVICE_ATTR((MEM_XSPI1_START + PSRAM_CAPACITY),
					    PSRAM_WINDOW_SIZE - PSRAM_CAPACITY)),
	MPU_REGION_ENTRY("PSRAM_LLC", MEM_XSPI1_LLC_START,
			 BOARD_RAM_ATTR(MEM_XSPI1_LLC_START, PSRAM_CAPACITY)),
	MPU_REGION_ENTRY("XSPI1_LLC_UNUSED", MEM_XSPI1_LLC_START + PSRAM_CAPACITY,
			 REGION_DEVICE_ATTR((MEM_XSPI1_LLC_START + PSRAM_CAPACITY),
					    PSRAM_WINDOW_SIZE - PSRAM_CAPACITY)),
#endif
};

BUILD_ASSERT(ARRAY_SIZE(mpu_regions) <= Z_ARM_MPU_MAX_REGIONS,
	     "Board MPU table exceeds the architecture region limit");

const struct arm_mpu_config mpu_config = {
	.num_regions = ARRAY_SIZE(mpu_regions),
	.mpu_regions = mpu_regions,
};

#ifdef CONFIG_NOCACHE_MEMORY
/* Zephyr uses MAIR slots 0-3. Keep its standard nocache slot unchanged. */
#define BOARD_NOCACHE_INDEX 4U
/* Match the SDK: transient outer write-back, read/write allocation; inner non-cacheable. */
#define BOARD_NOCACHE_ATTR \
	ARM_MPU_ATTR(ARM_MPU_ATTR_MEMORY_(0U, 1U, 1U, 1U), ARM_MPU_ATTR_NON_CACHEABLE)

static int configure_nocache(void)
{
	uint32_t base = (uintptr_t)&_nocache_ram_start;
	uint32_t end = (uintptr_t)&_nocache_ram_end;

	if (base == end) {
		return 0;
	}

	if (end < base || base < DT_REG_ADDR(RAM_NODE) ||
	    end - DT_REG_ADDR(RAM_NODE) > DT_REG_SIZE(RAM_NODE) ||
	    (MPU->CTRL & MPU_CTRL_ENABLE_Msk) == 0U) {
		return -EINVAL;
	}

	unsigned int key = irq_lock();
	cmse_address_info_t info = cmse_TT((void *)base);

	if (!info.flags.mpu_region_valid) {
		irq_unlock(key);
		return -EINVAL;
	}

	uint32_t saved_rnr = MPU->RNR;

	MPU->RNR = info.flags.mpu_region;
	uint32_t rbar = MPU->RBAR;
	uint32_t rlar = MPU->RLAR;
	/* RLAR omits the low address bits of the inclusive limit. */
	uint32_t region_last = rlar | ~MPU_RLAR_LIMIT_Msk;

	/* TT identifies the containing region; never retag a larger RAM mapping. */
	if ((rbar & MPU_RBAR_BASE_Msk) != base || region_last != end - 1U ||
	    FIELD_GET(MPU_RLAR_AttrIndx_Msk, rlar) != MPU_MAIR_INDEX_SRAM_NOCACHE) {
		MPU->RNR = saved_rnr;
		irq_unlock(key);
		return -EINVAL;
	}

	__DSB();
	MPU->RLAR = rlar & ~MPU_RLAR_EN_Msk;
	ARM_MPU_SetMemAttr(BOARD_NOCACHE_INDEX, BOARD_NOCACHE_ATTR);
	MPU->RBAR = rbar & ~MPU_RBAR_SH_Msk;
	MPU->RLAR = (rlar & ~MPU_RLAR_AttrIndx_Msk) |
		    FIELD_PREP(MPU_RLAR_AttrIndx_Msk, BOARD_NOCACHE_INDEX);
	__DSB();
	__ISB();
	MPU->RNR = saved_rnr;
	irq_unlock(key);

	return 0;
}
#endif

void board_early_init_hook(void)
{
#ifdef CONFIG_NOCACHE_MEMORY
	int ret = configure_nocache();

	if (ret != 0) {
		LOG_ERR("Cannot configure nocache MPU region (%d)", ret);
		k_panic();
	}
#endif
}
