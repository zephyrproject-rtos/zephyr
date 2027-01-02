/*
 * Copyright (c) 2026 Fabien Proriol
 * SPDX-License-Identifier: Apache-2.0
 *
 * KNX packet pool.
 */

#include <zephyr/kernel.h>
#include <zephyr/knx/knx_pkt.h>

K_MEM_SLAB_DEFINE(knx_pkt_slab, sizeof(struct knx_pkt), CONFIG_KNX_PKT_POOL_SIZE, 4);
