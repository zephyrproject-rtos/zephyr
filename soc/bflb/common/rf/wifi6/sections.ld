/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Placed at the end of WIFI_RAM, so that RAM can use what is left below */
SECTION_DATA_PROLOGUE(SHAREDRAM,
		      (ORIGIN(WIFI_RAM) + LENGTH(WIFI_RAM) - SIZEOF(SHAREDRAM)) (NOLOAD),)
{
	__sharedram_start = .;
	*(.SHAREDRAM)
	*(SHAREDRAM)
	*(.bss.txdesc_array)
	*(.wifi_sharedram)
	. = ALIGN(32);
	__sharedram_end = .;
} GROUP_DATA_LINK_IN(WIFI_RAM, WIFI_RAM)

/* WIFI_RAM is the non-cached alias, RAM is the cached one */
__sharedram_cached_start = ADDR(SHAREDRAM) + 0x40000000;

/* End of the libc heap */
_heap_sentry = __sharedram_cached_start;

ASSERT(__sharedram_start >= ORIGIN(WIFI_RAM), "WiFi shared RAM does not fit in WIFI_RAM")
ASSERT(_image_ram_end <= __sharedram_cached_start, "RAM overlaps the WiFi shared RAM")

/* libbl616_phyrf.a build-tag -- referenced by wl_get_version; keep in ROM
 * (an explicit placement avoids an orphan-section warning at link time).
 */
SECTION_PROLOGUE(.version.phyrf,,)
{
	*(.version.phyrf)
} GROUP_ROM_LINK_IN(ROMABLE_REGION, ROMABLE_REGION)
