/* SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors */
/* SPDX-License-Identifier: Apache-2.0 */

PROVIDE(__macsw_conf_qcr373_wifi_ps_enable = 0);
PROVIDE(__macsw_conf_plat_dma_enable = 1);

SECTION_DATA_PROLOGUE(qcr373_wifi_ram, (NOLOAD),)
{
	. = ALIGN(64);
	__qcr373_wifi_ram_start = .;
	*(SHAREDRAMIPC)
	*(.SHAREDRAM)
	*(SHAREDRAM)
	*(.wifi_sharedram)
	*(.wifi_ram*)
	. = ALIGN(64);
	__qcr373_wifi_ram_end = .;
} GROUP_DATA_LINK_IN(WIFI_RAM, WIFI_RAM)

SECTION_PROLOGUE(.version.wifi,,)
{
	KEEP(*(.version.macsw))
	KEEP(*(.version.fhost))
	KEEP(*(.version.phyrf))
} GROUP_ROM_LINK_IN(ROMABLE_REGION, ROMABLE_REGION)
