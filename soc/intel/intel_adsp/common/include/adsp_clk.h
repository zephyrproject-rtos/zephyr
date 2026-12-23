/*
 * Copyright (c) 2022 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef ZEPHYR_SOC_INTEL_ADSP_CAVS_CLK_H_
#define ZEPHYR_SOC_INTEL_ADSP_CAVS_CLK_H_

#include <stddef.h>
#include <stdint.h>
#include <adsp_shim.h>

struct adsp_cpu_clock_info {
	uint32_t default_freq;
	uint32_t current_freq;
	uint32_t lowest_freq;
};

void adsp_clock_init(void);

/** @brief Set cAVS clock frequency
 *
 * Set xtensa core clock speed.
 *
 * @param freq Clock frequency index to be set
 *
 * @return 0 on success, -EINVAL if freq_idx is not valid
 */
int adsp_clock_set_cpu_freq(uint32_t freq_idx);

/** @brief Get list of cAVS clock information
 *
 * Returns an array of clock information, one for each core.
 *
 * @return array with clock information
 */
struct adsp_cpu_clock_info *adsp_cpu_clocks_get(void);

/** @brief Clock sources whose frequency hardware declares */
enum adsp_cpu_clock_source {
	ADSP_CPU_CLOCK_SOURCE_XTAL,	/**< XTAL oscillator */
	ADSP_CPU_CLOCK_SOURCE_WOVCRO,	/**< WoV ring oscillator */
	ADSP_CPU_CLOCK_SOURCE_IPLL,	/**< Integrated PLL */
};

/** @brief Get the frequency of a DSP core clock source as declared by hardware
 *
 * Reads the power management / clock capability registers. Only ACE platforms
 * declare clock frequencies this way.
 *
 * Available with @kconfig{CONFIG_ADSP_CLOCK_HW_CAPS}, otherwise no register is
 * read and 0 is returned.
 *
 * @param source Clock source to query
 *
 * @return Frequency in Hz
 * @retval 0 Clock is not connected to the DSP or hardware does not declare its frequency
 */
#ifdef CONFIG_ADSP_CLOCK_HW_CAPS
uint32_t adsp_clock_cpu_source_frequency(enum adsp_cpu_clock_source source);
#else
static inline uint32_t adsp_clock_cpu_source_frequency(enum adsp_cpu_clock_source source)
{
	(void)source;

	return 0U;
}
#endif /* CONFIG_ADSP_CLOCK_HW_CAPS */

struct pstate;

/** @brief Get the performance states of the DSP cores
 *
 * The states come from the performance-states devicetree node and are ordered
 * from the highest to the lowest performance. States whose clock the hardware
 * does not provide are left out. A state is applied with cpu_freq_pstate_set().
 * All cores share one clock, so the state applies to all of them. Only
 * available on ACE.
 *
 * @param count Set to the number of performance states
 *
 * @return Array of performance states
 */
const struct pstate *const *adsp_clock_pstates_get(size_t *count);

/** @brief Get the core clock frequency of a performance state
 *
 * @param state Performance state
 *
 * @return Frequency in Hz
 */
uint32_t adsp_clock_pstate_frequency(const struct pstate *state);

/** @brief Get the performance state the DSP cores are in
 *
 * @return Current performance state, NULL if the selected clock matches none
 */
const struct pstate *adsp_clock_pstate_current(void);

/* Device tree defined constants */
#ifdef CONFIG_SOC_SERIES_INTEL_ADSP_ACE
#define ADSP_CLKCTL		ACE_DfPMCCU.dfclkctl
#else
#define ADSP_CLKCTL		CAVS_SHIM.clkctl
#endif

#define ADSP_CPU_CLOCK_FREQ_ENC		DT_PROP(DT_NODELABEL(clkctl), adsp_clkctl_freq_enc)
#define ADSP_CPU_CLOCK_FREQ_MASK	DT_PROP(DT_NODELABEL(clkctl), adsp_clkctl_freq_mask)
#define ADSP_CPU_CLOCK_FREQ_LEN		DT_PROP_LEN(DT_NODELABEL(clkctl), adsp_clkctl_freq_enc)

#define ADSP_CPU_CLOCK_FREQ_DEFAULT	DT_PROP(DT_NODELABEL(clkctl), adsp_clkctl_freq_default)
#define ADSP_CPU_CLOCK_FREQ_LOWEST	DT_PROP(DT_NODELABEL(clkctl), adsp_clkctl_freq_lowest)

#define ADSP_CPU_CLOCK_FREQ(name)	DT_PROP(DT_NODELABEL(clkctl), adsp_clkctl_clk_##name)

#define ADSP_CLOCK_HAS_WOVCRO		DT_PROP(DT_NODELABEL(clkctl), wovcro_supported)

#define ADSP_CPU_CLOCK_FREQ_LPRO	ADSP_CPU_CLOCK_FREQ(lpro)
#define ADSP_CPU_CLOCK_FREQ_HPRO	ADSP_CPU_CLOCK_FREQ(hpro)
#if ADSP_CLOCK_HAS_WOVCRO
#define ADSP_CPU_CLOCK_FREQ_WOVCRO	ADSP_CPU_CLOCK_FREQ(wovcro)
#endif

#define ADSP_CPU_CLOCK_FREQ_IPLL	ADSP_CPU_CLOCK_FREQ(ipll)


/* Clock sources used by dai */
#define ADSP_CLOCK_SOURCE_XTAL_OSC		0
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(audioclk))
#define ADSP_CLOCK_SOURCE_AUDIO_CARDINAL	1
#endif
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(pllclk))
#define ADSP_CLOCK_SOURCE_AUDIO_PLL_FIXED	2
#endif

#define ADSP_CLOCK_SOURCE_MLCK_INPUT		3
#if ADSP_CLOCK_HAS_WOVCRO
#define ADSP_CLOCK_SOURCE_WOV_RING_OSC		4
#endif
#define ADSP_CLOCK_SOURCE_COUNT			5

struct adsp_clock_source_desc {
	uint32_t frequency;
};

/** @brief Check if clock source is supported
 *
 * @param freq Clock frequency index
 *
 * @return true if clock source is supported
 */
bool adsp_clock_source_is_supported(int source);

/** @brief Get clock source frequency
 *
 * @param freq Clock frequency index
 *
 * @return frequency on success, 0 on error
 */
uint32_t adsp_clock_source_frequency(int source);

#endif /* ZEPHYR_SOC_INTEL_ADSP_CAVS_CLK_H_ */
