/*
 * Copyright (c) 2024-2025 Renesas Electronics Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/arch/arm/nmi.h>
#include <zephyr/cache.h>
#include <bsp_api.h>
#include <power.h>
#ifdef CONFIG_SOC_RA_PM_DEEP_STANDBY_IO_PORT_KEEP
#include <r_lpm.h>
#endif

extern void NMI_Handler(void);

void soc_early_init_hook(void)
{
#ifdef CONFIG_RUNTIME_NMI
	z_arm_nmi_set_handler(NMI_Handler);
#endif /* CONFIG_RUNTIME_NMI */

#if defined(CONFIG_DCACHE)
	sys_cache_data_enable();
#endif /* CONFIG_DCACHE */

#if defined(CONFIG_ICACHE)
	/* Invalidate I-Cache after initializing the .ram_from_flash section. */
	sys_cache_instr_invd_all();
#endif /* CONFIG_ICACHE */
}

void soc_late_init_hook(void)
{
#ifdef CONFIG_SOC_RA_ENABLE_START_SECOND_CORE
	R_BSP_SecondaryCoreStart();
#endif /* CONFIG_SOC_RA_ENABLE_START_SECOND_CORE */
}

#ifdef CONFIG_SOC_RA_PM_DEEP_STANDBY_IO_PORT_KEEP
int ra_lpm_io_keep_release(void)
{
	fsp_err_t err = R_LPM_IoKeepClear(NULL);

	return (err == FSP_SUCCESS) ? 0 : -ENOTSUP;
}
#endif /* CONFIG_SOC_RA_PM_DEEP_STANDBY_IO_PORT_KEEP */
