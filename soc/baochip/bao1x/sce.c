/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>

#include "bao1x_sce.h"

static K_MUTEX_DEFINE(bao1x_sce_mutex);
static uint32_t bao1x_sce_clear_count;

void bao1x_sce_lock(void)
{
	(void)k_mutex_lock(&bao1x_sce_mutex, K_FOREVER);
}

void bao1x_sce_unlock(void)
{
	k_mutex_unlock(&bao1x_sce_mutex);
}

void bao1x_sce_cleared(void)
{
	bao1x_sce_clear_count++;
}

uint32_t bao1x_sce_clears(void)
{
	return bao1x_sce_clear_count;
}
