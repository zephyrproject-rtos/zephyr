/*
 * Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifdef CONFIG_SOC_FAMILY_ESPRESSIF_SIMPLE_BOOT
. = ALIGN(4);
_image_digest_reserve = ABSOLUTE(.);
QUAD(0);
QUAD(0);
QUAD(0);
QUAD(0);
#endif
