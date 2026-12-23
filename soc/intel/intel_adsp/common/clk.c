/*
 * Copyright (c) 2022 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/util.h>

#include <adsp_clk.h>
#include <adsp_shim.h>

LOG_MODULE_REGISTER(adsp_clk, CONFIG_SOC_LOG_LEVEL);

static struct adsp_cpu_clock_info platform_cpu_clocks[CONFIG_MP_MAX_NUM_CPUS];
static struct k_spinlock lock;

int adsp_clock_freq_enc[] = ADSP_CPU_CLOCK_FREQ_ENC;
int adsp_clock_freq_mask[] = ADSP_CPU_CLOCK_FREQ_MASK;

#define HW_CLK_CHANGE_TIMEOUT_USEC 10000

static void select_cpu_clock_hw(uint32_t freq_idx)
{
	uint32_t enc = adsp_clock_freq_enc[freq_idx];

#ifdef CONFIG_SOC_SERIES_INTEL_ADSP_ACE
	uint32_t clk_ctl = ADSP_CLKCTL;

	clk_ctl &= ~ADSP_CLKCTL_OSC_SOURCE_MASK;
	clk_ctl |= (enc & ADSP_CLKCTL_OSC_SOURCE_MASK);

	ADSP_CLKCTL = clk_ctl;
#else
	uint32_t status_mask = adsp_clock_freq_mask[freq_idx];

	/* Request clock */
	ADSP_CLKCTL |= enc;

	/* Wait for requested clock to be on */
	if (!WAIT_FOR((ADSP_CLKCTL & status_mask) == status_mask,
		      HW_CLK_CHANGE_TIMEOUT_USEC, k_busy_wait(1))) {
		k_panic();
	}

	/* Switch to requested clock */
	ADSP_CLKCTL = (ADSP_CLKCTL & ~ADSP_CLKCTL_OSC_SOURCE_MASK) |
			    enc;

	/* Release other clocks */
	ADSP_CLKCTL &= ~ADSP_CLKCTL_OSC_REQUEST_MASK | enc;
#endif
}

int adsp_clock_set_cpu_freq(uint32_t freq_idx)
{
	k_spinlock_key_t k;
	int i;

	if (freq_idx >= ADSP_CPU_CLOCK_FREQ_LEN) {
		return -EINVAL;
	}

	k = k_spin_lock(&lock);

	select_cpu_clock_hw(freq_idx);

	unsigned int num_cpus = arch_num_cpus();

	for (i = 0; i < num_cpus; i++) {
		platform_cpu_clocks[i].current_freq = freq_idx;
	}

	k_spin_unlock(&lock, k);

	return 0;
}

struct adsp_cpu_clock_info *adsp_cpu_clocks_get(void)
{
	return platform_cpu_clocks;
}

#ifdef CONFIG_ADSP_CLOCK_HW_CAPS
/* Clocks declared as connected in the Power Management / Clock Capability register */
#define ACE_PMCCAP_WOVROSCC	BIT(5)
#define ACE_PMCCAP_IPLLROSCC	BIT(7)

/* Layout shared by all the clock frequency capability registers */
#define ACE_OSCCF_VAL		GENMASK(29, 0)
#define ACE_OSCCF_SCALE		GENMASK(31, 30)

static uint32_t clock_cap_to_hz(uint32_t cap)
{
	/* Hz, kHz, MHz, the last encoding is reserved */
	static const uint32_t scale[] = { 1U, 1000U, 1000000U, 0U };
	uint64_t hz = (uint64_t)FIELD_GET(ACE_OSCCF_VAL, cap) *
		      scale[FIELD_GET(ACE_OSCCF_SCALE, cap)];

	return hz > UINT32_MAX ? 0U : (uint32_t)hz;
}

uint32_t adsp_clock_cpu_source_frequency(enum adsp_cpu_clock_source source)
{
	uint32_t pmccap = ACE_DfPMCCU.dfpmccap;

	switch (source) {
	case ADSP_CPU_CLOCK_SOURCE_WOVCRO:
		if ((pmccap & ACE_PMCCAP_WOVROSCC) == 0U) {
			return 0U;
		}
		/* WoV ring oscillator always runs at the XTAL frequency */
		__fallthrough;
	case ADSP_CPU_CLOCK_SOURCE_XTAL:
		return clock_cap_to_hz(ACE_DfPMCCU.dfxosccf);
	case ADSP_CPU_CLOCK_SOURCE_IPLL:
		if ((pmccap & ACE_PMCCAP_IPLLROSCC) == 0U) {
			return 0U;
		}
		return clock_cap_to_hz(ACE_DfPMCCU.dfipllrosccf);
	default:
		/* The frequency registers of the LP and HP ring oscillators exist only
		 * when the clock does and must not be read otherwise.
		 */
		return 0U;
	}
}

/* Report what hardware declares and how it differs from the build values. Warnings,
 * so that the report passes the log filters of the development builds that enable
 * the option.
 */
static int adsp_clock_caps_log(void)
{
	uint32_t xtal = adsp_clock_cpu_source_frequency(ADSP_CPU_CLOCK_SOURCE_XTAL);
	uint32_t ipll = adsp_clock_cpu_source_frequency(ADSP_CPU_CLOCK_SOURCE_IPLL);
	uint32_t xtal_build = DT_PROP(DT_NODELABEL(sysclk), clock_frequency);

	LOG_WRN("clock caps: PMCCAP %#x XOSCCF %#x", ACE_DfPMCCU.dfpmccap, ACE_DfPMCCU.dfxosccf);
	LOG_WRN("clock caps: XTAL %u Hz, WoV RO %u Hz, IPLL %u Hz", xtal,
		adsp_clock_cpu_source_frequency(ADSP_CPU_CLOCK_SOURCE_WOVCRO), ipll);

	if (xtal == 0U) {
		LOG_WRN("clock caps: XTAL not declared, using the build value %u Hz", xtal_build);
	} else if (xtal != xtal_build) {
		LOG_WRN("clock caps: XTAL %u Hz used, build value is %u Hz", xtal, xtal_build);
	}

#if DT_NODE_EXISTS(DT_NODELABEL(ipllclk))
	uint32_t ipll_build = DT_PROP(DT_NODELABEL(ipllclk), clock_frequency);

	/* Informative only, the build value is always used for the integrated PLL */
	if (ipll != 0U && ipll != ipll_build) {
		LOG_WRN("clock caps: IPLL declared as %u Hz, build value %u Hz is used",
			ipll, ipll_build);
	}
#endif

	return 0;
}

SYS_INIT(adsp_clock_caps_log, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
#endif /* CONFIG_ADSP_CLOCK_HW_CAPS */

struct adsp_clock_source_desc adsp_clk_src_info[ADSP_CLOCK_SOURCE_COUNT] = {
#ifndef CONFIG_DAI_DMIC_HW_IOCLK
	[ADSP_CLOCK_SOURCE_XTAL_OSC] = { DT_PROP(DT_NODELABEL(sysclk), clock_frequency) },
#else
	/* With CONFIG_ADSP_CLOCK_HW_CAPS, used only when hardware does not declare the
	 * XTAL frequency
	 */
	[ADSP_CLOCK_SOURCE_XTAL_OSC] = { CONFIG_DAI_DMIC_HW_IOCLK },
#endif
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(audioclk))
	[ADSP_CLOCK_SOURCE_AUDIO_CARDINAL] = { DT_PROP(DT_NODELABEL(audioclk), clock_frequency) },
#endif
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(pllclk))
	[ADSP_CLOCK_SOURCE_AUDIO_PLL_FIXED] = { DT_PROP(DT_NODELABEL(pllclk), clock_frequency) },
#endif
	[ADSP_CLOCK_SOURCE_MLCK_INPUT] = { 0 },
#ifdef ADSP_CLOCK_HAS_WOVCRO
	[ADSP_CLOCK_SOURCE_WOV_RING_OSC] = { DT_PROP(DT_NODELABEL(sysclk), clock_frequency) },
#endif
};

void adsp_clock_init(void)
{
	uint32_t platform_lowest_freq_idx = ADSP_CPU_CLOCK_FREQ_LOWEST;
	int i;

#ifdef ADSP_CLOCK_HAS_WOVCRO
#ifdef CONFIG_SOC_SERIES_INTEL_ADSP_ACE
	ACE_DfPMCCU.dfclkctl |= ACE_CLKCTL_WOVCRO;
	if (ACE_DfPMCCU.dfclkctl & ACE_CLKCTL_WOVCRO) {
		ACE_DfPMCCU.dfclkctl = ACE_DfPMCCU.dfclkctl & ~ACE_CLKCTL_WOVCRO;
	} else {
		platform_lowest_freq_idx = ADSP_CPU_CLOCK_FREQ_IPLL;
	}
#if defined(CONFIG_BOARD_INTEL_ADSP_ACE30_PTL) || defined(CONFIG_BOARD_INTEL_ADSP_ACE30_PTL_SIM)
	/* Set the Cardinal clock divider to 18 to get 24.576MHz */
	ACE_DfPMCCU.dfcrodiv &= ACE_CRODIV_CARCDS_MASK;
	ACE_DfPMCCU.dfcrodiv |= ACE_CRODIV_CARCDS(0x12);
#endif
#else
	CAVS_SHIM.clkctl |= CAVS_CLKCTL_WOVCRO;
	if (CAVS_SHIM.clkctl & CAVS_CLKCTL_WOVCRO) {
		CAVS_SHIM.clkctl = CAVS_SHIM.clkctl & ~CAVS_CLKCTL_WOVCRO;
	} else {
		platform_lowest_freq_idx = ADSP_CPU_CLOCK_FREQ_LPRO;
	}
#endif /* CONFIG_SOC_SERIES_INTEL_ADSP_ACE */
#endif /* ADSP_CLOCK_HAS_WOVCRO */

#ifdef CONFIG_ADSP_CLOCK_HW_CAPS
	uint32_t xtal_freq = adsp_clock_cpu_source_frequency(ADSP_CPU_CLOCK_SOURCE_XTAL);

	/* The XTAL frequency depends on a strap, prefer the one declared by hardware */
	if (xtal_freq != 0U) {
		adsp_clk_src_info[ADSP_CLOCK_SOURCE_XTAL_OSC].frequency = xtal_freq;
#ifdef ADSP_CLOCK_SOURCE_WOV_RING_OSC
		adsp_clk_src_info[ADSP_CLOCK_SOURCE_WOV_RING_OSC].frequency = xtal_freq;
#endif
	}
#endif /* CONFIG_ADSP_CLOCK_HW_CAPS */

	unsigned int num_cpus = arch_num_cpus();

	for (i = 0; i < num_cpus; i++) {
		platform_cpu_clocks[i].default_freq = ADSP_CPU_CLOCK_FREQ_DEFAULT;
		platform_cpu_clocks[i].current_freq = ADSP_CPU_CLOCK_FREQ_DEFAULT;
		platform_cpu_clocks[i].lowest_freq = platform_lowest_freq_idx;
	}
}

bool adsp_clock_source_is_supported(int source)
{
	if (source < 0 || source >= ADSP_CLOCK_SOURCE_COUNT) {
		return false;
	}

	return !!adsp_clk_src_info[source].frequency;
}

uint32_t adsp_clock_source_frequency(int source)
{
	if (source < 0 || source >= ADSP_CLOCK_SOURCE_COUNT) {
		return 0;
	}

	return adsp_clk_src_info[source].frequency;
}
