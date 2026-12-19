/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Linumiz
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_MUX_INFINEON_TRIGMUX_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_MUX_INFINEON_TRIGMUX_H_

/* TR_CTL.TR_EDGE and TR_CTL.TR_INV, combined with the TR_SEL value of a state */
#define IFX_TRIGMUX_LEVEL 0x000
#define IFX_TRIGMUX_EDGE  0x200
#define IFX_TRIGMUX_INV   0x100

/* TR_SEL values that disconnect and connect the fixed input of a one-to-one group output */
#define IFX_TRIGMUX_1TO1_OFF 0
#define IFX_TRIGMUX_1TO1_ON  1

/* Trigger group number of one-to-one group n */
#define IFX_TRIGMUX_1TO1_GROUP(n) (16 + (n))

#endif
