/*
 * Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

KEEP(*(.vectors.__bflb_reset.ram_remap))
KEEP(*(.vectors.__bflb_reset.sf_offset))
KEEP(*(.vectors.__bflb_reset))
KEEP(*(.vectors.__bflb_reset*))
. = ALIGN(4);
