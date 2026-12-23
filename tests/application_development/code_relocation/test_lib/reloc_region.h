/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef RELOC_REGION_H_
#define RELOC_REGION_H_

#include <stdint.h>

#ifdef CONFIG_TEST_RELOCATE_TO_DEFAULT_RAM
#define RELOC_START(kind) __ram_##kind##_reloc_start
#define RELOC_END(kind)   __ram_##kind##_reloc_end
#else
#define RELOC_START(kind) __sram2_##kind##_reloc_start
#define RELOC_END(kind)   __sram2_##kind##_reloc_end
#endif

#ifdef CONFIG_TEST_RELOCATE_NOINIT_TO_EXTMEM
#define NOINIT_RELOC_START __extmem_noinit_reloc_start
#define NOINIT_RELOC_END   __extmem_noinit_reloc_end
#else
#define NOINIT_RELOC_START RELOC_START(noinit)
#define NOINIT_RELOC_END   RELOC_END(noinit)
#endif

#define RELOC_DECLARE(start, end) extern uintptr_t start, end

RELOC_DECLARE(RELOC_START(text), RELOC_END(text));
RELOC_DECLARE(RELOC_START(rodata), RELOC_END(rodata));
RELOC_DECLARE(RELOC_START(data), RELOC_END(data));
RELOC_DECLARE(RELOC_START(bss), RELOC_END(bss));
RELOC_DECLARE(NOINIT_RELOC_START, NOINIT_RELOC_END);

#endif /* RELOC_REGION_H_ */
