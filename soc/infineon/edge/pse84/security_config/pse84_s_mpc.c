/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
 * SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "pse84_s_mpc.h"
#include "pse84_s_protection.h"
#include <errno.h>
#include <string.h>
#include <ifx_se_platform.h>

/* Value generated through device-configurator settings */
#define CY_MPC_PC_LAST (8)

static cy_rslt_t mpc_init(const cy_stc_mpc_regions_t *region, const cy_stc_mpc_rot_cfg_t *config,
			  uint8_t cfg_count)
{
	/* Will return an error if one occurs at all in the setup process */
	cy_rslt_t return_result = CY_RSLT_SUCCESS;
	/* Will track the current iteration for errors */
	cy_rslt_t current_result = CY_RSLT_SUCCESS;

	for (uint32_t cfg_idx = 0; cfg_idx < cfg_count; ++cfg_idx) {
		/* Call the configuration function for each region and config */
		current_result = Cy_Mpc_ConfigRotMpcStruct(region->base, region->offset,
							   region->size, &config[cfg_idx]);
		if (CY_RSLT_SUCCESS != current_result) {
			return_result = current_result;
		}
	}

	return return_result;
}

/* The RRAM MPC is owned by the secure enclave and is configured through SE RT services. */
static int mpc_rram_init_region(const cy_stc_mpc_regions_t *region,
				   const cy_stc_mpc_rot_cfg_t *config, uint8_t cfg_count)
{
	int ret = 0;
	ifx_se_mpc_rot_cfg_crc_t rot_cfg_crc = {
		.mpc_config = {
			.addr_offset = region->offset,
			.size = region->size,
			.region_size = IFX_SE_MPC_SIZE_4KB,
		},
	};

	for (uint32_t cfg_idx = 0; cfg_idx < cfg_count; ++cfg_idx) {
		ifx_se_status_t status;

		rot_cfg_crc.mpc_config.pc = (ifx_se_mpc_prot_context_t)config[cfg_idx].pc;
		rot_cfg_crc.mpc_config.secure = (ifx_se_mpc_sec_attr_t)config[cfg_idx].secure;
		rot_cfg_crc.mpc_config.access = (ifx_se_mpc_access_attr_t)config[cfg_idx].access;
		rot_cfg_crc.crc = IFX_CRC32_CALC((uint8_t *)&rot_cfg_crc,
						 sizeof(rot_cfg_crc) - sizeof(rot_cfg_crc.crc));

		status = ifx_se_mpc_config_rot_mpc_struct(&rot_cfg_crc, IFX_SE_NULL_CTX);
		if (!IFX_SE_IS_STATUS_SUCCESS(status)) {
			ret = -EIO;
		}
	}

	return ret;
}

int mpc_rram_init(void)
{
	int ret = 0;

	for (size_t domain_idx = 0; domain_idx < unified_mpc_domains_count; ++domain_idx) {
		const cy_stc_mpc_unified_t *domain = &unified_mpc_domains[domain_idx];

		for (uint32_t region_idx = 0; region_idx < domain->region_count; ++region_idx) {
			const cy_stc_mpc_regions_t *region = &domain->regions[region_idx];
			int err;

			if (region->base != (MPC_Type *)RRAMC0_MPC0) {
				continue;
			}

			err = mpc_rram_init_region(region, domain->cfg, domain->cfg_count);
			if (err != 0) {
				ret = err;
			}
		}
	}

	return ret;
}

cy_rslt_t cy_mpc_init(void)
{
	/* Will return an error if one occurs at all in the setup process */
	cy_rslt_t return_result = CY_RSLT_SUCCESS;
	/* Will track the current iteration for errors */
	cy_rslt_t current_result = CY_RSLT_SUCCESS;

#if (SOCMEM_0_MPC_0_REGION_COUNT > 0U)
	/* Enable SOCMEM */
	Cy_SysEnableSOCMEM(true);
#endif /* (SOCMEM_0_MPC_0_REGION_COUNT > 0U) */

	for (size_t memory_idx = 0; memory_idx < cy_response_mpcs_count; memory_idx++) {
		Cy_Mpc_SetViolationResponse(cy_response_mpcs[memory_idx].base,
					    cy_response_mpcs[memory_idx].response);
	}

	for (size_t domain_idx = 0; domain_idx < unified_mpc_domains_count; ++domain_idx) {
		const cy_stc_mpc_unified_t *domain = &unified_mpc_domains[domain_idx];

		for (uint32_t region_idx = 0; region_idx < domain->region_count; ++region_idx) {
			const cy_stc_mpc_regions_t *region = &domain->regions[region_idx];

			/* RRAM regions are configured by mpc_rram_init() */
			if (region->base != (MPC_Type *)RRAMC0_MPC0) {
				/* Check for an empty regions struct */
				if (region->base != NULL) {
					current_result = mpc_init(region, &(domain->cfg[0]),
								  domain->cfg_count);
				}
			}

			if (CY_RSLT_SUCCESS != current_result) {
				return_result = current_result;
			}
		}
	}

	return return_result;
}
