/*
 * Copyright 2025-2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/logging/log.h>
#include <fsl_reset.h>

LOG_MODULE_REGISTER(hwinfo_nxp_rstctl, CONFIG_HWINFO_LOG_LEVEL);

#if defined(RSTCTL3_SYSRSTSTAT_VDD_POR_MASK)
/* RT7xx: the reset source bits are defined in the rstctl_reset_source_t enum. */
#define NXP_RESET_POR_FLAG      RSTCTL3_SYSRSTSTAT_VDD_POR_MASK
#define NXP_RESET_PIN_FLAG      RSTCTL3_SYSRSTSTAT_RESETN_RESET_MASK
#define NXP_RESET_DEBUG_FLAG    RSTCTL3_SYSRSTSTAT_ISP_AP_RESET_MASK
#define NXP_RESET_SOFTWARE_FLAG RSTCTL3_SYSRSTSTAT_ITRC_SW_RESET_MASK
#define NXP_RESET_CPU_FLAG                                                         \
	(RSTCTL3_SYSRSTSTAT_CPU0_RESET_MASK | RSTCTL3_SYSRSTSTAT_CPU1_RESET_MASK)
#define NXP_RESET_WATCHDOG_FLAG                                                    \
	(RSTCTL3_SYSRSTSTAT_WWDT0_RESET_MASK | RSTCTL3_SYSRSTSTAT_WWDT1_RESET_MASK |    \
	 RSTCTL3_SYSRSTSTAT_WWDT2_RESET_MASK | RSTCTL3_SYSRSTSTAT_WWDT3_RESET_MASK |    \
	 RSTCTL3_SYSRSTSTAT_CDOG0_RESET_MASK | RSTCTL3_SYSRSTSTAT_CDOG1_RESET_MASK |    \
	 RSTCTL3_SYSRSTSTAT_CDOG2_RESET_MASK | RSTCTL3_SYSRSTSTAT_CDOG3_RESET_MASK |    \
	 RSTCTL3_SYSRSTSTAT_CDOG4_RESET_MASK)

#define NXP_RESET_GET_SOURCES()          RESET_GetPreviousResetSources()
#define NXP_RESET_CLEAR_SOURCES(sources) RESET_ClearResetSources(sources)
#define NXP_RESET_SUPPORTED                                                        \
	(RESET_WATCHDOG | RESET_PIN | RESET_POR | RESET_USER | RESET_SOFTWARE |    \
	 RESET_DEBUG)

#elif defined(RSTCTL0_SYSRSTSTAT_VDD_POR_MASK)
/*
 * RT6xx/RT5xx: the SDK has no reset source API, so access RSTCTL0->SYSRSTSTAT
 * directly. ARM_APD_RESET (RT6xx) / ARM_RESET (RT5xx) flags an Arm system
 * reset (e.g. SYSRESETREQ). All status bits are write-1-to-clear.
 */
#if defined(RSTCTL0_SYSRSTSTAT_ARM_APD_RESET_MASK)
#define NXP_RESET_SOFTWARE_FLAG RSTCTL0_SYSRSTSTAT_ARM_APD_RESET_MASK
#else
#define NXP_RESET_SOFTWARE_FLAG RSTCTL0_SYSRSTSTAT_ARM_RESET_MASK
#endif
#define NXP_RESET_POR_FLAG      RSTCTL0_SYSRSTSTAT_VDD_POR_MASK
#define NXP_RESET_PIN_FLAG      RSTCTL0_SYSRSTSTAT_PAD_RESET_MASK
#define NXP_RESET_DEBUG_FLAG    0U
#define NXP_RESET_CPU_FLAG      0U
#define NXP_RESET_WATCHDOG_FLAG                                                    \
	(RSTCTL0_SYSRSTSTAT_WDT0_RESET_MASK | RSTCTL0_SYSRSTSTAT_WDT1_RESET_MASK)
#define NXP_RESET_ALL_FLAGS                                                        \
	(NXP_RESET_POR_FLAG | NXP_RESET_PIN_FLAG | NXP_RESET_SOFTWARE_FLAG |       \
	 NXP_RESET_WATCHDOG_FLAG)

#define NXP_RESET_GET_SOURCES()          (RSTCTL0->SYSRSTSTAT & NXP_RESET_ALL_FLAGS)
#define NXP_RESET_CLEAR_SOURCES(sources) (RSTCTL0->SYSRSTSTAT = (sources))
#define NXP_RESET_SUPPORTED              (RESET_WATCHDOG | RESET_PIN | RESET_POR | RESET_SOFTWARE)

#else
#error "Unsupported RSTCTL reset status register layout"
#endif

/**
 * @brief Translate from RSTCTL reset source mask to Zephyr hwinfo sources mask.
 *
 * Translate bitmask from NXP RSTCTL reset source bitmask to Zephyr
 * hwinfo reset source bitmask.
 *
 * @param NXP RSTCTL reset source mask.
 * @retval Zephyr hwinfo reset source mask.
 */
static uint32_t hwinfo_nxp_rstctl_xlate_reset_sources(uint32_t sources)
{
	uint32_t mask = 0;

	if (sources & NXP_RESET_POR_FLAG) {
		mask |= RESET_POR;
	}

	if (sources & NXP_RESET_PIN_FLAG) {
		mask |= RESET_PIN;
	}

	if (sources & NXP_RESET_DEBUG_FLAG) {
		mask |= RESET_DEBUG;
	}

	if (sources & NXP_RESET_SOFTWARE_FLAG) {
		mask |= RESET_SOFTWARE;
	}

	if (sources & NXP_RESET_CPU_FLAG) {
		mask |= RESET_SOFTWARE;
	}

	if (sources & NXP_RESET_WATCHDOG_FLAG) {
		mask |= RESET_WATCHDOG;
	}

	return mask;
}

int z_impl_hwinfo_get_reset_cause(uint32_t *cause)
{
	const uint32_t sources = NXP_RESET_GET_SOURCES();

	*cause = hwinfo_nxp_rstctl_xlate_reset_sources(sources);

	LOG_DBG("sources = 0x%08x, cause = 0x%08x", sources, *cause);

	return 0;
}

int z_impl_hwinfo_clear_reset_cause(void)
{
	const uint32_t sources = NXP_RESET_GET_SOURCES();

	NXP_RESET_CLEAR_SOURCES(sources);

	return 0;
}

int z_impl_hwinfo_get_supported_reset_cause(uint32_t *supported)
{
	*supported = NXP_RESET_SUPPORTED;

	return 0;
}
