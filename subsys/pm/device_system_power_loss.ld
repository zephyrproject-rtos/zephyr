/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/linker/iterable_sections.h>

ITERABLE_SECTION_ROM(pm_device_dependency_order, Z_LINK_ITERABLE_SUBALIGN)
ITERABLE_SECTION_ROM(pm_device_domain_member, Z_LINK_ITERABLE_SUBALIGN)
ITERABLE_SECTION_ROM(pm_device_notifying_domain, Z_LINK_ITERABLE_SUBALIGN)
