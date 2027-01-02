/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/linker/iterable_sections.h>

	ITERABLE_SECTION_ROM_GC_ALLOWED(log_const, Z_LINK_ITERABLE_SUBALIGN)

	ITERABLE_SECTION_ROM(log_backend, Z_LINK_ITERABLE_SUBALIGN)

	ITERABLE_SECTION_ROM(log_link, Z_LINK_ITERABLE_SUBALIGN)
