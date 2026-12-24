/* SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors */
/* SPDX-License-Identifier: Apache-2.0 */

/*
 * The linker normally reorders code sections. This can move a short jump's
 * destination too far away and cause the build to fail. Keep these SDK
 * sections in their original order.
 */
*float_aeabi_rp2040.S.obj(SORT_NONE(.text.*))
*float_v1_rom_shim_rp2040.S.obj(SORT_NONE(.text.*))
*double_aeabi_rp2040.S.obj(SORT_NONE(.text.*))
*double_v1_rom_shim_rp2040.S.obj(SORT_NONE(.text.*))
*libmodules__hal_rpi_pico.a:divider.S.obj(SORT_NONE(.text.*))
