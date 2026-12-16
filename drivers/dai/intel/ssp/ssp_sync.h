/*
 * Copyright 2026 Intel Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef __INTEL_DAI_DRIVER_SSP_SYNC_H__
#define __INTEL_DAI_DRIVER_SSP_SYNC_H__

#include <stdbool.h>
#include "ssp.h"

#if CONFIG_DAI_INTEL_SSP_SYNC
int ssp_sync_parse(const struct ssp_intel_sync_ctl *sync);
bool ssp_sync_is_clk_member(struct dai_intel_ssp *dp);
int ssp_sync_port_enable(struct dai_intel_ssp *dp);
bool ssp_sync_start(struct dai_intel_ssp *dp, int dir);
bool ssp_sync_stop(struct dai_intel_ssp *dp, int dir, bool *disabled);
bool ssp_sync_port_release(struct dai_intel_ssp *dp);
#else
/* stubs keep the config, trigger and release paths free of #if */
static inline bool ssp_sync_is_clk_member(struct dai_intel_ssp *dp)
{
	return false;
}

static inline int ssp_sync_port_enable(struct dai_intel_ssp *dp)
{
	return 0;
}

static inline bool ssp_sync_start(struct dai_intel_ssp *dp, int dir)
{
	return false;
}

static inline bool ssp_sync_stop(struct dai_intel_ssp *dp, int dir, bool *disabled)
{
	return false;
}

static inline bool ssp_sync_port_release(struct dai_intel_ssp *dp)
{
	return false;
}
#endif /* CONFIG_DAI_INTEL_SSP_SYNC */

#endif /* __INTEL_DAI_DRIVER_SSP_SYNC_H__ */
