/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Filip Stojanovic <filipembedded@gmail.com>
 * SPDX-License-Identifier: Apache-2.0
 *
 * A loadable section, so that the data ends up in zephyr.hex. The sections
 * that Zephyr generates for memory regions from the devicetree are NOLOAD.
 */

SECTION_PROLOGUE(.ext_flash_data,,)
{
	KEEP(*(.ext_flash_data))
} GROUP_LINK_IN(EXT_FLASH)
