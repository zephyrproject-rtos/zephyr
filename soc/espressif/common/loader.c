/*
 * Copyright (c) 2024-2025 Espressif Systems (Shanghai) Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <soc.h>
#include <hal/mmu_hal.h>
#include <hal/mmu_ll.h>
#include <hal/mmu_types.h>
#include <hal/cache_types.h>
#include <hal/cache_ll.h>
#include <hal/cache_hal.h>
#include <rom/cache.h>
#include <esp_rom_sys.h>
#include <esp_err.h>

#include <esp_app_format.h>
#include <zephyr/devicetree.h>
#include <zephyr/storage/flash_map.h>
#include <esp_flash.h>
#include <esp_log.h>
#include <esp_rom_serial_output.h>
#include <bootloader_clock.h>
#include <bootloader_common.h>
#include <esp_cpu.h>

#include <zephyr/kernel.h>
#include <zephyr/linker/linker-defs.h>
#include <zephyr/arch/common/init.h>
#ifdef CONFIG_XTENSA
#include <zephyr/zsr.h>
#endif

#if CONFIG_SOC_SERIES_ESP32C5 || CONFIG_SOC_SERIES_ESP32C6
#include <soc/hp_apm_reg.h>
#include <soc/lp_apm_reg.h>
#include <soc/lp_apm0_reg.h>
#include <soc/pcr_reg.h>
#endif

#if CONFIG_SOC_SERIES_ESP32P4
#include <soc/hp_sys_clkrst_reg.h>
#endif /* CONFIG_SOC_SERIES_ESP32P4 */

#include <esp_flash_internal.h>
#include <bootloader_flash.h>
#include <bootloader_flash_priv.h>
#include <hal/efuse_ll.h>
#include <hal/efuse_hal.h>
#include <hal/wdt_hal.h>
#include <soc/chip_revision.h>
#include <soc/rtc.h>
#ifndef CONFIG_SOC_SERIES_ESP32
#include <soc/assist_debug_reg.h>
#include <soc/system_reg.h>
#endif

#include <memory.h>
#include <hw_init.h>
#include <soc_init.h>
#include "bootloader_random.h"

#ifdef CONFIG_THREAD_LOCAL_STORAGE
#include <kernel_tls.h>
#endif

#if defined(CONFIG_SOC_FAMILY_ESPRESSIF_APPCPU_TARGET)
#error "APPCPU does not need this file!"
#endif

#define TAG "boot"

#define CHECKSUM_ALIGN 16
#define IS_PADD(o) (o.load_addr == 0)
#define IS_DRAM(o) (o.load_addr >= SOC_DRAM_LOW && o.load_addr < SOC_DRAM_HIGH)
#define IS_IRAM(o) (o.load_addr >= SOC_IRAM_LOW && o.load_addr < SOC_IRAM_HIGH)
#define IS_IROM(o) (o.load_addr >= SOC_IROM_LOW && o.load_addr < SOC_IROM_HIGH)
#define IS_DROM(o) (o.load_addr >= SOC_DROM_LOW && o.load_addr < SOC_DROM_HIGH)
#ifdef SOC_RTC_MEM_SUPPORTED
#define IS_RTC_DRAM(o) (o.load_addr >= SOC_RTC_DRAM_LOW && o.load_addr < SOC_RTC_DRAM_HIGH)
#define IS_RTC_IRAM(o) (o.load_addr >= SOC_RTC_IRAM_LOW && o.load_addr < SOC_RTC_IRAM_HIGH)
#define IS_RTC_DATA(o) (o.load_addr >= SOC_RTC_DATA_LOW && o.load_addr < SOC_RTC_DATA_HIGH)
#else
#define IS_RTC_DRAM(o) 0
#define IS_RTC_IRAM(o) 0
#define IS_RTC_DATA(o) 0
#endif
#define IS_SRAM(o) (IS_IRAM(o) || IS_DRAM(o))
#define IS_MMAP(o) (IS_IROM(o) || IS_DROM(o))
#define IS_RTC(o) (IS_RTC_DRAM(o) || IS_RTC_IRAM(o) || IS_RTC_DATA(o))
#define IS_LAST(o) \
	(!IS_IROM(o) && !IS_DROM(o) && !IS_IRAM(o) && !IS_DRAM(o) && !IS_PADD(o) && !IS_RTC(o))

#define HDR_ATTR __attribute__((section(".entry_addr"))) __attribute__((used))

#if !defined(CONFIG_SOC_FAMILY_ESPRESSIF_APPCPU_TARGET)
#if DT_NODE_EXISTS(DT_CHOSEN(zephyr_code_partition))
#define PART_OFFSET DT_REG_ADDR(DT_CHOSEN(zephyr_code_partition))
#else
#define PART_OFFSET PARTITION_OFFSET(slot0_partition)
#endif
#else
#define PART_OFFSET PARTITION_OFFSET(slot0_appcpu_partition)
#endif

/* Image entry point: start.S on RISC-V, the C function below on Xtensa. */
void __start(void);
static HDR_ATTR void (*_entry_point)(void) = &__start;

esp_image_header_t WORD_ALIGNED_ATTR bootloader_image_hdr;
extern uint32_t _image_irom_start, _image_irom_size, _image_irom_vaddr;
extern uint32_t _image_drom_start, _image_drom_size, _image_drom_vaddr;

#ifdef CONFIG_MCUBOOT
extern uint32_t _loader_bss_start[];
extern uint32_t _loader_bss_end[];
#endif

#ifndef CONFIG_MCUBOOT

extern uint32_t _libc_heap_size;
static uint32_t libc_heap_size = (uint32_t)&_libc_heap_size;

static struct rom_segments map = {
	.irom_map_addr = (uint32_t)&_image_irom_vaddr,
	.irom_flash_offset = PART_OFFSET + (uint32_t)&_image_irom_start,
	.irom_size = (uint32_t)&_image_irom_size,
	.drom_map_addr = ((uint32_t)&_image_drom_vaddr),
	.drom_flash_offset = PART_OFFSET + (uint32_t)&_image_drom_start,
	.drom_size = (uint32_t)&_image_drom_size,
};

void map_rom_segments(int core, struct rom_segments *map)
{
	uint32_t app_irom_vaddr_align = map->irom_map_addr & MMU_FLASH_MASK;
	uint32_t app_irom_start_align = map->irom_flash_offset & MMU_FLASH_MASK;

	uint32_t app_drom_vaddr_align = map->drom_map_addr & MMU_FLASH_MASK;
	uint32_t app_drom_start_align = map->drom_flash_offset & MMU_FLASH_MASK;

	/* Traverse segments to fix flash offset changes due to post-build processing */
#ifndef CONFIG_BOOTLOADER_MCUBOOT
	esp_image_segment_header_t WORD_ALIGNED_ATTR segment_hdr;
	size_t offset = PARTITION_OFFSET(boot_partition);
	bool checksum = false;
	bool irom_found = (map->irom_size == 0);
	bool drom_found = (map->drom_size == 0);
	unsigned int segments = 0;
	unsigned int ram_segments = 0;

	/* ROM path: runs before flash stack is ready under Simple Boot */
	if (esp_rom_flash_read(offset, &bootloader_image_hdr, sizeof(esp_image_header_t),
			       true) != 0) {
		ESP_EARLY_LOGE(TAG, "Failed to read image header at %x", offset);
		abort();
	}

	offset += sizeof(esp_image_header_t);

	while (segments++ < ESP_IMAGE_MAX_SEGMENTS) {

		if (esp_rom_flash_read(offset, &segment_hdr,
				       sizeof(esp_image_segment_header_t), true) != 0) {
			ESP_EARLY_LOGE(TAG, "Failed to read segment header at %x", offset);
			abort();
		}

		if (IS_LAST(segment_hdr) || (segment_hdr.data_len & 3) != 0 ||
		    segment_hdr.data_len > (SOC_DROM_HIGH - SOC_DROM_LOW)) {
			/* End of valid segments: either the marker or garbage past
			 * the legitimate image (e.g. residue from a previously
			 * flashed larger image when flash wasn't erased). The DROM
			 * mapping window bounds the largest possible legitimate
			 * segment.
			 */
			break;
		}

		if (segment_hdr.load_addr) {
			ESP_EARLY_LOGI(TAG, "%s\t: lma=%08xh vma=%08xh size=%05xh (%6d)",
				       segment_hdr.load_addr == map->drom_map_addr ? "DROM"
				       : segment_hdr.load_addr == map->irom_map_addr ? "IROM"
				       : IS_DRAM(segment_hdr)     ? "DRAM"
				       : IS_IRAM(segment_hdr)     ? "IRAM"
				       : IS_RTC_IRAM(segment_hdr) ? "RTC_IRAM"
				       : IS_RTC_DRAM(segment_hdr) ? "RTC_DRAM"
				       : IS_RTC_DATA(segment_hdr) ? "RTC_DATA"
								  : "???",
				       offset + sizeof(esp_image_segment_header_t),
				       segment_hdr.load_addr, segment_hdr.data_len,
				       segment_hdr.data_len);
		}

		/* Fix drom and irom produced be the linker, as it could
		 * be invalidated by the elf2image and flash load offset
		 */
		if (map->drom_map_addr >= segment_hdr.load_addr &&
		    map->drom_map_addr < segment_hdr.load_addr + segment_hdr.data_len) {
			map->drom_flash_offset = offset + sizeof(esp_image_segment_header_t) +
						 (map->drom_map_addr - segment_hdr.load_addr);
			app_drom_start_align = map->drom_flash_offset & MMU_FLASH_MASK;
			drom_found = true;
		}
		if (map->irom_map_addr >= segment_hdr.load_addr &&
		    map->irom_map_addr < segment_hdr.load_addr + segment_hdr.data_len) {
			map->irom_flash_offset = offset + sizeof(esp_image_segment_header_t) +
						 (map->irom_map_addr - segment_hdr.load_addr);
			app_irom_start_align = map->irom_flash_offset & MMU_FLASH_MASK;
			irom_found = true;
		}
		if (IS_SRAM(segment_hdr) || IS_RTC(segment_hdr)) {
			ram_segments++;
		}

		offset += sizeof(esp_image_segment_header_t) + segment_hdr.data_len;

		if (ram_segments == bootloader_image_hdr.segment_count && !checksum) {
			offset += (CHECKSUM_ALIGN - 1) - (offset % CHECKSUM_ALIGN) + 1;
			checksum = true;
		}

		if (irom_found && drom_found) {
			break;
		}
	}
	if (segments == 0 || segments > ESP_IMAGE_MAX_SEGMENTS) {
		ESP_EARLY_LOGE(TAG, "Error parsing segments");
		abort();
	}
	if (!irom_found || !drom_found) {
		ESP_EARLY_LOGE(TAG, "%s segment not found", irom_found ? "DROM" : "IROM");
#if CONFIG_SOC_FAMILY_ESPRESSIF_CONSOLE_UART_NUM >= 0
		esp_rom_output_tx_wait_idle(CONFIG_SOC_FAMILY_ESPRESSIF_CONSOLE_UART_NUM);
#endif
		abort();
	}
#else /* CONFIG_BOOTLOADER_MCUBOOT */
	/* Show map segments continue using same log format as during MCUboot phase */
	ESP_EARLY_LOGI(TAG, "%s\t: lma=%08xh vma=%08xh size=%05Xh (%6d) map", "IROM",
		map->irom_flash_offset, map->irom_map_addr, map->irom_size, map->irom_size);
	ESP_EARLY_LOGI(TAG, "%s\t: lma=%08xh vma=%08xh size=%05Xh (%6d) map", "DROM",
		map->drom_flash_offset, map->drom_map_addr, map->drom_size, map->drom_size);
#endif /* !CONFIG_BOOTLOADER_MCUBOOT */

#if CONFIG_SOC_FAMILY_ESPRESSIF_CONSOLE_UART_NUM >= 0
	esp_rom_output_tx_wait_idle(CONFIG_SOC_FAMILY_ESPRESSIF_CONSOLE_UART_NUM);
#endif

#if CONFIG_SOC_SERIES_ESP32
	Cache_Read_Disable(core);
	Cache_Flush(core);
#elif defined(CONFIG_SOC_SERIES_ESP32P4)
	/* Only disable the L2 (external memory) cache for MMU remapping;
	 * L1 is internal and does not need to be disabled.
	 */
	cache_hal_disable(CACHE_LL_LEVEL_EXT_MEM, CACHE_TYPE_ALL);
#else
	cache_hal_disable(1, CACHE_TYPE_ALL);
#endif /* CONFIG_SOC_SERIES_ESP32 */

	/* Clear the MMU entries that are already set up,
	 * so the new app only has the mappings it creates.
	 */
	if (core == 0) {
#if defined(CONFIG_SOC_SERIES_ESP32P4) || defined(CONFIG_SOC_SERIES_ESP32S31)
		/* Flash (SPI_MEM_C) and PSRAM (SPI_MEM_S) have separate MMUs. Only
		 * unmap the flash MMU: the PSRAM MMU is not initialized yet, and on
		 * ESP32-P4 accessing it before PSRAM init hangs the CPU.
		 */
		mmu_ll_unmap_all(MMU_LL_FLASH_MMU_ID);
#else
		mmu_hal_unmap_all();
#endif
	}

#if CONFIG_SOC_SERIES_ESP32
	int rc = 0;
	uint32_t drom_page_count =
		(map->drom_size + CONFIG_MMU_PAGE_SIZE - 1) / CONFIG_MMU_PAGE_SIZE;

	rc |= cache_flash_mmu_set(core, 0, app_drom_vaddr_align, app_drom_start_align, 64,
				  drom_page_count);

	uint32_t irom_page_count =
		(map->irom_size + CONFIG_MMU_PAGE_SIZE - 1) / CONFIG_MMU_PAGE_SIZE;

	rc |= cache_flash_mmu_set(core, 0, app_irom_vaddr_align, app_irom_start_align, 64,
				  irom_page_count);
#if CONFIG_MP_MAX_NUM_CPUS > 1
	rc |= cache_flash_mmu_set(1, 0, app_drom_vaddr_align, app_drom_start_align, 64,
				  drom_page_count);
	rc |= cache_flash_mmu_set(1, 0, app_irom_vaddr_align, app_irom_start_align, 64,
				  irom_page_count);
#endif
	if (rc != 0) {
		ESP_EARLY_LOGE(TAG, "Failed to setup flash cache (e=0x%X). Aborting!", rc);
		abort();
	}
#else
	uint32_t actual_mapped_len = 0;

	mmu_hal_map_region(core, MMU_TARGET_FLASH0, app_drom_vaddr_align, app_drom_start_align,
			   map->drom_size, &actual_mapped_len);

	mmu_hal_map_region(core, MMU_TARGET_FLASH0, app_irom_vaddr_align, app_irom_start_align,
			   map->irom_size, &actual_mapped_len);
#endif /* CONFIG_SOC_SERIES_ESP32 */

	/* ----------------------Enable corresponding buses---------------- */
	cache_bus_mask_t bus_mask;

	bus_mask = cache_ll_l1_get_bus(core, app_drom_vaddr_align, map->drom_size);
	cache_ll_l1_enable_bus(core, bus_mask);
	bus_mask = cache_ll_l1_get_bus(core, app_irom_vaddr_align, map->irom_size);
	cache_ll_l1_enable_bus(core, bus_mask);

#if CONFIG_MP_MAX_NUM_CPUS > 1
	bus_mask = cache_ll_l1_get_bus(1, app_drom_vaddr_align, map->drom_size);
	cache_ll_l1_enable_bus(1, bus_mask);
	bus_mask = cache_ll_l1_get_bus(1, app_irom_vaddr_align, map->irom_size);
	cache_ll_l1_enable_bus(1, bus_mask);
#endif

	/* ----------------------Enable Cache---------------- */
#if CONFIG_SOC_SERIES_ESP32
	/* Application will need to do Cache_Flush(1) and Cache_Read_Enable(1) */
	Cache_Read_Enable(core);
#elif defined(CONFIG_SOC_SERIES_ESP32P4)
	/*
	 * Invalidate L1+L2 cache for the IROM/DROM range before re-enabling.
	 * Required after MMU remap because the ROM bootloader may have left
	 * stale lines in L1 D-cache for these virtual addresses.
	 */
	cache_ll_invalidate_addr(CACHE_LL_LEVEL_ALL, CACHE_TYPE_ALL, CACHE_LL_ID_ALL,
				 app_drom_vaddr_align, map->drom_size);
	cache_ll_invalidate_addr(CACHE_LL_LEVEL_ALL, CACHE_TYPE_ALL, CACHE_LL_ID_ALL,
				 app_irom_vaddr_align, map->irom_size);
	cache_hal_enable(CACHE_LL_LEVEL_EXT_MEM, CACHE_TYPE_ALL);
#else
	cache_hal_enable(1, CACHE_TYPE_ALL);
#endif /* CONFIG_SOC_SERIES_ESP32 */

#if !defined(CONFIG_SOC_SERIES_ESP32) && !defined(CONFIG_SOC_SERIES_ESP32S2) &&                    \
	!defined(CONFIG_SOC_SERIES_ESP32P4) && !defined(CONFIG_SOC_SERIES_ESP32S31)
	/* Configure the Cache MMU size for instruction and rodata in flash. */
	uint32_t cache_mmu_irom_size =
		((map->irom_size + CONFIG_MMU_PAGE_SIZE - 1) / CONFIG_MMU_PAGE_SIZE) *
		sizeof(uint32_t);

	/* Split the cache usage by the segment sizes */
	Cache_Set_IDROM_MMU_Size(cache_mmu_irom_size, CACHE_DROM_MMU_MAX_END - cache_mmu_irom_size);
#endif
}
#endif /* !CONFIG_MCUBOOT */

/* Common boot path, entered once the arch-specific entry has zeroed .bss. */
static void boot_start(void)
{
#ifdef CONFIG_MCUBOOT
	memset(&_loader_bss_start, 0,
		(size_t)((uint8_t *)_loader_bss_end - (uint8_t *)_loader_bss_start));
#endif

/* Initialize hardware only during 1st boot  */
#if defined(CONFIG_MCUBOOT) || defined(CONFIG_SOC_FAMILY_ESPRESSIF_SIMPLE_BOOT)
	if (hardware_init()) {
		ESP_EARLY_LOGE(TAG, "HW init failed, aborting");
		abort();
	}

	bootloader_random_enable();
#endif

#if defined(CONFIG_SOC_FAMILY_ESPRESSIF_SIMPLE_BOOT) || defined(CONFIG_BOOTLOADER_MCUBOOT)
	map_rom_segments(0, &map);

#if defined(CONFIG_RISCV) && defined(CONFIG_THREAD_LOCAL_STORAGE)
	/* Load the boot TLS initializers now that flash rodata is mapped. */
	z_tls_copy(__builtin_thread_pointer());
#endif

#ifdef CONFIG_SOC_FAMILY_ESPRESSIF_SIMPLE_BOOT
	/* Disable random number generator before jumping to the application.
	 * Note: MCUboot bootloader disables the RNG later in the boot process.
	 */
	bootloader_random_disable();
#endif

	/* Disable glitch detection as it can be falsely triggered by EMI interference */
	ana_clock_glitch_reset_config(false);

	ESP_EARLY_LOGI(TAG, "libc heap size %d kB.", libc_heap_size / 1024);

	__esp_platform_app_start();
#endif /* CONFIG_SOC_FAMILY_ESPRESSIF_SIMPLE_BOOT || CONFIG_BOOTLOADER_MCUBOOT */

#if defined(CONFIG_MCUBOOT)
	__esp_platform_mcuboot_start();
#endif
}

#ifdef CONFIG_RISCV

/* Entered from start.S, which has set up gp, the stack and the vector table. */
void start_riscv(void)
{
	arch_bss_zero();

#if defined(CONFIG_USERSPACE)
	csr_write(mscratch, &_kernel.cpus[0]);
#endif

	boot_start();
}

#else /* xtensa */

void __start(void)
{
	extern uint32_t _init_start;

	/* Move the exception vector table to IRAM. */
	__asm__ __volatile__("wsr %0, vecbase" : : "r"(&_init_start));

	arch_bss_zero();

	__asm__ __volatile__("" : : "g"(&__bss_start) : "memory");

	/* Disable normal interrupts. */
	__asm__ __volatile__("wsr %0, PS" : : "r"(PS_INTLEVEL(XCHAL_EXCM_LEVEL) | PS_UM | PS_WOE));

	/* Initialize the architecture CPU pointer.  Some of the
	 * initialization code wants a valid arch_curr_cpu() before
	 * arch_kernel_init() is invoked.
	 */
	__asm__ __volatile__("wsr %0, " ZSR_CPU_STR "; rsync" : : "r"(&_kernel.cpus[0]));

	boot_start();
}

#endif /* CONFIG_RISCV */
