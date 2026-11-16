/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
 * SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_IFX_CAT1_CLOCK_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_IFX_CAT1_CLOCK_H_

/* Encode a CAT1 peripheral clock group and instance in the DT property. */
#define IFX_PERI_GRP_INST_SEL(grpnum, instnum) ((grpnum << 8U) | (instnum << 16U))

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_IFX_CAT1_CLOCK_H_ */
