/*
 * Copyright (c) 2022 Antmicro <www.antmicro.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifdef CONFIG_RISCV_IMAGE_HEADER
KEEP(*(.riscv_image_header))
ASSERT(ABSOLUTE(.) == __rom_region_start + 64,
       "RISC-V Image header must occupy the first 64 bytes");
#endif

#if defined(CONFIG_ISR_TABLES_LOCAL_DECLARATION) && defined(CONFIG_GEN_IRQ_VECTOR_TABLE) && \
	(defined(LINKER_ZEPHYR_PREBUILT) || defined(LINKER_ZEPHYR_FINAL))
KEEP(*(.vectors.__start))
. = ALIGN(CONFIG_ARCH_IRQ_VECTOR_TABLE_ALIGN);
INCLUDE isr_tables_vt.ld
#else
KEEP(*(.vectors.*))
#endif
