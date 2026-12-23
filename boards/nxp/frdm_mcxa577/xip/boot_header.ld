/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

. = CONFIG_SOC_MCXA577_FLEXSPI_BOOT_HEADER_FCB_OFFSET;
KEEP(*(.flexspi_fcb))
