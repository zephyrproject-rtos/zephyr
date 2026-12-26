/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Microchip Technology Inc.
 * SPDX-FileCopyrightText: Copyright (c) 2026 CisLunar Industries
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/** @file
 * @brief Microchip SAMRH7X MCU series initialization code
 *
 * The clock setup follows the datasheet (DS60001634F), section 28.13. There are no flash wait
 * states to set: the flash controller runs from its own clock, independent of the CPU clock.
 */

#include <zephyr/cache.h>
#include <zephyr/devicetree.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/util.h>
#include <cmsis_core.h>
#include <soc.h>

/*
 * The VCO ranges overlap (40-80, 70-150 and 125-275MHz), so switch near the middle of each
 * overlap.
 */
static ALWAYS_INLINE uint32_t samrh7x_pll_vco(uint32_t pll_hz)
{
	if (pll_hz < MHZ(75)) {
		return CKGR_PLLAR_FREQ_VCO_VCO0_Val;
	}

	return pll_hz < MHZ(138) ? CKGR_PLLAR_FREQ_VCO_VCO1_Val : CKGR_PLLAR_FREQ_VCO_VCO2_Val;
}

/*
 * From 90MHz up, the current and capacitor are those of datasheet Table 27-1, which has no rows
 * below that. 75-90MHz uses the 90MHz row, and the lowest VCO range uses the reset values. The
 * resistor is 24K for all of them.
 */
static ALWAYS_INLINE uint32_t samrh7x_pll_outcur(uint32_t pll_hz)
{
	if (pll_hz < MHZ(75)) {
		return PMC_PLL_CFG_OUTCUR_PLLA_ICP0_Val;
	}

	return pll_hz < MHZ(100) ? PMC_PLL_CFG_OUTCUR_PLLA_ICP2_Val
				 : PMC_PLL_CFG_OUTCUR_PLLA_ICP3_Val;
}

static ALWAYS_INLINE uint32_t samrh7x_pll_sc(uint32_t pll_hz)
{
	return pll_hz < MHZ(75) ? PMC_PLL_CFG_SCA_SC_VAL_20p_Val : PMC_PLL_CFG_SCA_SC_VAL_60p_Val;
}

static ALWAYS_INLINE void samrh7x_pll_cfg_init(uint32_t plla_hz, uint32_t pllb_hz)
{
	PMC_REGS->PMC_PLL_CFG =
		PMC_PLL_CFG_SRB_SR_VAL_24K | PMC_PLL_CFG_SCB(samrh7x_pll_sc(pllb_hz)) |
		PMC_PLL_CFG_OUTCUR_PLLB(samrh7x_pll_outcur(pllb_hz)) | PMC_PLL_CFG_SRA_SR_VAL_24K |
		PMC_PLL_CFG_SCA(samrh7x_pll_sc(plla_hz)) |
		PMC_PLL_CFG_OUTCUR_PLLA(samrh7x_pll_outcur(plla_hz));
}

static ALWAYS_INLINE void samrh7x_plla_enable(uint32_t vco, uint32_t mula, uint32_t pllacount,
					      uint32_t diva)
{
	PMC_REGS->CKGR_PLLAR = CKGR_PLLAR_ONE_Msk | CKGR_PLLAR_FREQ_VCO(vco) |
			       CKGR_PLLAR_PLLACOUNT(pllacount) | CKGR_PLLAR_MULA(mula) |
			       CKGR_PLLAR_DIVA(diva);

	while ((PMC_REGS->PMC_SR & PMC_SR_LOCKA_Msk) == 0) {
	}
}

static ALWAYS_INLINE void samrh7x_pllb_enable(uint32_t srcb, uint32_t vco, uint32_t mulb,
					      uint32_t pllbcount, uint32_t divb)
{
	PMC_REGS->CKGR_PLLBR = srcb | CKGR_PLLBR_FREQ_VCO(vco) | CKGR_PLLBR_PLLBCOUNT(pllbcount) |
			       CKGR_PLLBR_MULB(mulb) | CKGR_PLLBR_DIVB(divb);

	while ((PMC_REGS->PMC_SR & PMC_SR_LOCKB_Msk) == 0) {
	}
}

static ALWAYS_INLINE void samrh7x_mck_set_divider(uint32_t divider)
{
	uint32_t reg_val;

	switch (divider) {
	case 1:
		reg_val = PMC_MCKR_MDIV_EQ_PCK;
		break;
	case 2:
		reg_val = PMC_MCKR_MDIV_PCK_DIV2;
		break;
	default:
		__ASSERT(false, "Invalid MCK divider");
		reg_val = PMC_MCKR_MDIV_EQ_PCK;
		break;
	}

	PMC_REGS->PMC_MCKR = (PMC_REGS->PMC_MCKR & ~PMC_MCKR_MDIV_Msk) | reg_val;

	while (!(PMC_REGS->PMC_SR & PMC_SR_MCKRDY_Msk)) {
	}
}

/*
 * XIN takes an external clock signal, not a crystal, although the MOSCXT* fields are named after a
 * crystal oscillator.
 */
static ALWAYS_INLINE void samrh7x_switch_mainck_to_ext(uint32_t startup_time)
{
	PMC_REGS->CKGR_MOR = (PMC_REGS->CKGR_MOR & ~CKGR_MOR_MOSCXTEN_Msk) | CKGR_MOR_KEY_PASSWD |
			     CKGR_MOR_MOSCXTEN_Msk | CKGR_MOR_MOSCXTST(startup_time);

	while (!(PMC_REGS->PMC_SR & PMC_SR_MOSCXTS_Msk)) {
	}

	PMC_REGS->CKGR_MOR |= CKGR_MOR_KEY_PASSWD | CKGR_MOR_MOSCSEL_Msk;

	/* The switch must be complete before the PLLs are configured */
	while (!(PMC_REGS->PMC_SR & PMC_SR_MOSCSELS_Msk)) {
	}
}

/* The main RC oscillator starts at 4MHz. MOSCRCF may only be changed while MOSCRCS is set. */
static ALWAYS_INLINE void samrh7x_set_main_rc_freq(uint32_t moscrcf)
{
	while (!(PMC_REGS->PMC_SR & PMC_SR_MOSCRCS_Msk)) {
	}

	PMC_REGS->CKGR_MOR =
		(PMC_REGS->CKGR_MOR & ~CKGR_MOR_MOSCRCF_Msk) | CKGR_MOR_KEY_PASSWD | moscrcf;

	while (!(PMC_REGS->PMC_SR & PMC_SR_MOSCRCS_Msk)) {
	}
}

/*
 * PLLB must be off while the frequency changes, if this is its source. There is no ready flag; the
 * lock time in samrh7x_pllb_enable() covers the change.
 */
static ALWAYS_INLINE void samrh7x_set_rc2_freq(uint32_t oscrcf)
{
	PMC_REGS->PMC_OSC2 = PMC_OSC2_KEY_PASSWD | PMC_OSC2_EN_Msk | oscrcf;
}

static ALWAYS_INLINE void samrh7x_mck_set_prescaler(uint32_t prescaler)
{
	uint32_t reg_val;

	switch (prescaler) {
	case 1:
		reg_val = PMC_MCKR_PRES_CLK_1;
		break;
	case 2:
		reg_val = PMC_MCKR_PRES_CLK_2;
		break;
	case 4:
		reg_val = PMC_MCKR_PRES_CLK_4;
		break;
	case 8:
		reg_val = PMC_MCKR_PRES_CLK_8;
		break;
	case 16:
		reg_val = PMC_MCKR_PRES_CLK_16;
		break;
	case 32:
		reg_val = PMC_MCKR_PRES_CLK_32;
		break;
	case 64:
		reg_val = PMC_MCKR_PRES_CLK_64;
		break;
	default:
		__ASSERT(false, "Invalid MCK prescaler");
		reg_val = PMC_MCKR_PRES_CLK_1;
		break;
	}

	PMC_REGS->PMC_MCKR = (PMC_REGS->PMC_MCKR & ~PMC_MCKR_PRES_Msk) | reg_val;

	while (!(PMC_REGS->PMC_SR & PMC_SR_MCKRDY_Msk)) {
	}
}

static ALWAYS_INLINE void samrh7x_mck_set_source(uint32_t css)
{
	PMC_REGS->PMC_MCKR = (PMC_REGS->PMC_MCKR & ~PMC_MCKR_CSS_Msk) | css;

	while (!(PMC_REGS->PMC_SR & PMC_SR_MCKRDY_Msk)) {
	}
}

/*
 * Check the clock settings at build time, since a wrong one can hang or overclock the CPU at
 * boot. The frequency of an external main clock isn't known here, so it is worked back from the
 * CPU clock (HCLK) in the devicetree.
 */
#define SAMRH7X_HCLK_HZ ((uint64_t)DT_PROP(DT_PATH(cpus, cpu_0), clock_frequency))

/* Ratio of the master clock source to the main clock */
#if defined(CONFIG_SOC_SAMRH7X_MCK_SOURCE_PLLA)
#define SAMRH7X_MCK_SRC_MUL (CONFIG_SOC_SAMRH7X_PLLA_MULA + 1)
#define SAMRH7X_MCK_SRC_DIV CONFIG_SOC_SAMRH7X_PLLA_DIVA
#else
#define SAMRH7X_MCK_SRC_MUL 1
#define SAMRH7X_MCK_SRC_DIV 1
#endif

BUILD_ASSERT(IS_POWER_OF_TWO(CONFIG_SOC_SAMRH7X_MCK_PRESCALER),
	     "SOC_SAMRH7X_MCK_PRESCALER must be 1, 2, 4, 8, 16, 32 or 64");

#if defined(CONFIG_SOC_SAMRH7X_EXT_MAINCK)
#define SAMRH7X_MAINCK_HZ                                                                          \
	(SAMRH7X_HCLK_HZ * CONFIG_SOC_SAMRH7X_MCK_PRESCALER * SAMRH7X_MCK_SRC_DIV /                \
	 SAMRH7X_MCK_SRC_MUL)

BUILD_ASSERT(
	IN_RANGE(SAMRH7X_MAINCK_HZ, MHZ(3), MHZ(20)),
	"External main clock must be 3-20MHz: check the clock settings and cpu0 clock-frequency");
#else
#define SAMRH7X_MAINCK_HZ                                                                          \
	((uint64_t)(IS_ENABLED(CONFIG_SOC_SAMRH7X_RC_MAINCK_4MHZ)    ? MHZ(4)                      \
		    : IS_ENABLED(CONFIG_SOC_SAMRH7X_RC_MAINCK_8MHZ)  ? MHZ(8)                      \
		    : IS_ENABLED(CONFIG_SOC_SAMRH7X_RC_MAINCK_10MHZ) ? MHZ(10)                     \
								     : MHZ(12)))

BUILD_ASSERT(SAMRH7X_HCLK_HZ == SAMRH7X_MAINCK_HZ * SAMRH7X_MCK_SRC_MUL / SAMRH7X_MCK_SRC_DIV /
					CONFIG_SOC_SAMRH7X_MCK_PRESCALER,
	     "cpu0 clock-frequency doesn't match the main RC oscillator and clock settings");
#endif

BUILD_ASSERT(SAMRH7X_HCLK_HZ <= MHZ(50), "HCLK must not exceed 50MHz");

#if defined(CONFIG_SOC_SAMRH7X_MCK_SOURCE_PLLA)
#define SAMRH7X_PLLA_HZ (SAMRH7X_MAINCK_HZ * SAMRH7X_MCK_SRC_MUL / SAMRH7X_MCK_SRC_DIV)

BUILD_ASSERT(IN_RANGE(SAMRH7X_MAINCK_HZ, MHZ(8), MHZ(20)),
	     "PLLA input (main clock) must be 8-20MHz");
BUILD_ASSERT(IN_RANGE(SAMRH7X_PLLA_HZ, MHZ(40), MHZ(200)), "PLLA output must be 40-200MHz");
#else
#define SAMRH7X_PLLA_HZ 0
#endif

#if defined(CONFIG_SOC_SAMRH7X_PLLB)
#if defined(CONFIG_SOC_SAMRH7X_PLLB_SOURCE_RC2)
#define SAMRH7X_PLLB_SRCB CKGR_PLLBR_SRCB_RC2CK
#define SAMRH7X_PLLB_IN_HZ                                                                         \
	((uint64_t)(IS_ENABLED(CONFIG_SOC_SAMRH7X_RC2_4MHZ)    ? MHZ(4)                            \
		    : IS_ENABLED(CONFIG_SOC_SAMRH7X_RC2_8MHZ)  ? MHZ(8)                            \
		    : IS_ENABLED(CONFIG_SOC_SAMRH7X_RC2_10MHZ) ? MHZ(10)                           \
							       : MHZ(12)))

BUILD_ASSERT(SAMRH7X_PLLB_IN_HZ >= MHZ(8),
	     "PLLB input (second RC oscillator) must be at least 8MHz");
#else
#define SAMRH7X_PLLB_SRCB  CKGR_PLLBR_SRCB_MAINCK
#define SAMRH7X_PLLB_IN_HZ SAMRH7X_MAINCK_HZ

BUILD_ASSERT(IN_RANGE(SAMRH7X_PLLB_IN_HZ, MHZ(8), MHZ(20)),
	     "PLLB input (main clock) must be 8-20MHz");
#endif
#define SAMRH7X_PLLB_HZ                                                                            \
	(SAMRH7X_PLLB_IN_HZ * (CONFIG_SOC_SAMRH7X_PLLB_MULB + 1) / CONFIG_SOC_SAMRH7X_PLLB_DIVB)

BUILD_ASSERT(IN_RANGE(SAMRH7X_PLLB_HZ, MHZ(40), MHZ(200)), "PLLB output must be 40-200MHz");
#else
#define SAMRH7X_PLLB_HZ 0
#endif

static ALWAYS_INLINE void clock_init(void)
{
	/* Keep both caches off until the clocks are set up */
	sys_cache_data_disable();
	sys_cache_instr_disable();

	if (IS_ENABLED(CONFIG_SOC_SAMRH7X_EXT_MAINCK)) {
		/* Maximum startup time */
		samrh7x_switch_mainck_to_ext(0xff);
	} else if (IS_ENABLED(CONFIG_SOC_SAMRH7X_RC_MAINCK_4MHZ)) {
		samrh7x_set_main_rc_freq(CKGR_MOR_MOSCRCF_4_MHz);
	} else if (IS_ENABLED(CONFIG_SOC_SAMRH7X_RC_MAINCK_8MHZ)) {
		samrh7x_set_main_rc_freq(CKGR_MOR_MOSCRCF_8_MHz);
	} else if (IS_ENABLED(CONFIG_SOC_SAMRH7X_RC_MAINCK_10MHZ)) {
		samrh7x_set_main_rc_freq(CKGR_MOR_MOSCRCF_10_MHz);
	} else {
		samrh7x_set_main_rc_freq(CKGR_MOR_MOSCRCF_12_MHz);
	}

	if (IS_ENABLED(CONFIG_SOC_SAMRH7X_RC2_4MHZ)) {
		samrh7x_set_rc2_freq(PMC_OSC2_OSCRCF_4_MHz);
	} else if (IS_ENABLED(CONFIG_SOC_SAMRH7X_RC2_8MHZ)) {
		samrh7x_set_rc2_freq(PMC_OSC2_OSCRCF_8_MHz);
	} else if (IS_ENABLED(CONFIG_SOC_SAMRH7X_RC2_10MHZ)) {
		samrh7x_set_rc2_freq(PMC_OSC2_OSCRCF_10_MHz);
	} else {
		samrh7x_set_rc2_freq(PMC_OSC2_OSCRCF_12_MHz);
	}

	samrh7x_pll_cfg_init(SAMRH7X_PLLA_HZ, SAMRH7X_PLLB_HZ);

#if defined(CONFIG_SOC_SAMRH7X_MCK_SOURCE_PLLA)
	samrh7x_plla_enable(samrh7x_pll_vco(SAMRH7X_PLLA_HZ), CONFIG_SOC_SAMRH7X_PLLA_MULA, 0x3f,
			    CONFIG_SOC_SAMRH7X_PLLA_DIVA);
#endif

#if defined(CONFIG_SOC_SAMRH7X_PLLB)
	samrh7x_pllb_enable(SAMRH7X_PLLB_SRCB, samrh7x_pll_vco(SAMRH7X_PLLB_HZ),
			    CONFIG_SOC_SAMRH7X_PLLB_MULB, 0x3f, CONFIG_SOC_SAMRH7X_PLLB_DIVB);
#endif

	/*
	 * CSS, MDIV and PRES must never be written together, and each of these waits for
	 * PMC_SR.MCKRDY. The datasheet's order depends on the source: a PLL is selected last,
	 * MAINCK first.
	 */
	if (IS_ENABLED(CONFIG_SOC_SAMRH7X_MCK_SOURCE_PLLA)) {
		samrh7x_mck_set_prescaler(CONFIG_SOC_SAMRH7X_MCK_PRESCALER);
		samrh7x_mck_set_divider(CONFIG_SOC_SAMRH7X_MDIV);
		samrh7x_mck_set_source(PMC_MCKR_CSS_PLLA_CLK);
	} else {
		samrh7x_mck_set_source(PMC_MCKR_CSS_MAIN_CLK);
		samrh7x_mck_set_prescaler(CONFIG_SOC_SAMRH7X_MCK_PRESCALER);
		samrh7x_mck_set_divider(CONFIG_SOC_SAMRH7X_MDIV);
	}

	sys_cache_instr_enable();
	sys_cache_data_enable();
}

void soc_reset_hook(void)
{
	clock_init();
}

/*
 * ITCM/DTCM/FlexRAM are ECC-protected and must be scrubbed before first use, or reads fault
 * (datasheet section 14.4.2). The chunk and ECC functions below are a line-for-line port of
 * Microchip's startup code (SAMRH707_DFP 1.4.194, xc32/ATSAMRH707F18A/
 * startup_atsamrh707f18a.c, Apache-2.0), so keep them in step with it. FPU double registers,
 * not a memory buffer, are used as scratch: a buffer on the stack would be inside the memory
 * being scrubbed, and overwriting it corrupts the function's own saved return address.
 */
#define TRANSFER_CHUNK_SIZE 0x80U

static ALWAYS_INLINE void Read_Chunk(uint32_t address)
{
	__asm__ volatile("MOV      r8, %[addr]\n"
			 "PLD      [r8, #0xC0]\n"
			 "VLDM     r8,{d0-d15}\n"
			 :
			 : [addr] "l"(address)
			 : "r8");
}

static ALWAYS_INLINE void Write_Chunk(uint32_t address)
{
	__asm__ volatile("MOV      r8, %[addr]\n"
			 "VSTM     r8,{d0-d15}\n"
			 :
			 : [addr] "l"(address)
			 : "r8");
}

static void TCM_EccInitOne(uint32_t addr, uint32_t size)
{
	uint32_t pTcm;

	for (pTcm = addr; pTcm < (addr + size); pTcm += TRANSFER_CHUNK_SIZE) {
		TCMECC_REGS->TCMECC_CR = 0x0U;
		barrier_dsync_fence_full();
		barrier_isync_fence_full();
		Read_Chunk(pTcm);

		TCMECC_REGS->TCMECC_CR = 0x1U;
		barrier_dsync_fence_full();
		barrier_isync_fence_full();
		Write_Chunk(pTcm);
		barrier_dsync_fence_full();
		barrier_isync_fence_full();
	}
}

static ALWAYS_INLINE void TCM_EccInitialize(void)
{
	barrier_dsync_fence_full();
	barrier_isync_fence_full();

	TCMECC_REGS->TCMECC_CR = 0x0U;
	barrier_dsync_fence_full();
	barrier_isync_fence_full();
	SCB->ITCMCR = SCB_ITCMCR_EN_Msk;
	SCB->DTCMCR = SCB_DTCMCR_EN_Msk;
	barrier_dsync_fence_full();
	barrier_isync_fence_full();

	sys_cache_instr_enable();
	sys_cache_data_enable();

	TCM_EccInitOne(ITCM_ADDR, ITCM_SIZE);
	TCM_EccInitOne(DTCM_ADDR, DTCM_SIZE);

	sys_cache_instr_disable();
	sys_cache_data_disable();

	barrier_dsync_fence_full();
	barrier_isync_fence_full();

	TCMECC_REGS->TCMECC_CR = 0x0U;

	SCB->ITCMCR = SCB_ITCMCR_EN_Msk | SCB_ITCMCR_RMW_Msk | SCB_ITCMCR_RETEN_Msk;
	SCB->DTCMCR = SCB_DTCMCR_EN_Msk | SCB_DTCMCR_RMW_Msk | SCB_DTCMCR_RETEN_Msk;
	barrier_dsync_fence_full();
	barrier_isync_fence_full();

	TCMECC_REGS->TCMECC_CR = 0x1U;
	barrier_dsync_fence_full();
	barrier_isync_fence_full();
}

static ALWAYS_INLINE void FlexRAM_EccInitialize(void)
{
	uint32_t pFlexRam;

	barrier_dsync_fence_full();
	barrier_isync_fence_full();

	for (pFlexRam = FLEXRAM_ADDR; pFlexRam < (FLEXRAM_ADDR + FlexRAM_SIZE);
	     pFlexRam += TRANSFER_CHUNK_SIZE) {
		Read_Chunk(pFlexRam);
		barrier_dsync_fence_full();
		barrier_isync_fence_full();
		Write_Chunk(pFlexRam);
		barrier_dsync_fence_full();
		barrier_isync_fence_full();
	}

	barrier_dsync_fence_full();
	barrier_isync_fence_full();
}

static ALWAYS_INLINE void FPU_Enable(void)
{
	unsigned int key = irq_lock();

	SCB->CPACR |= (((uint32_t)0xFU) << 20);
	barrier_dsync_fence_full();
	barrier_isync_fence_full();

	irq_unlock(key);
}

/*
 * Same order as the Reset_Handler in Microchip's startup code: the FPU first, because the ECC
 * scrub uses its registers, then the TCMs, then FlexRAM. SCB->VTOR isn't set here; Zephyr sets
 * it later in z_prep_c().
 */
void soc_early_reset_hook(void)
{
	FPU_Enable();

	TCM_EccInitialize();
	FlexRAM_EccInitialize();
}

/*
 * Two bus matrix registers have wrong reset values (errata DS60001723B, items 2 and 9). They
 * affect DMA and the other bus masters, not the CPU:
 * - Item 9: the flash region size is 4KB, so DMA can't read flash above that. PRTOP0 = 5 is 128KB.
 * - Item 2: SpaceWire RMAP, IP1553, ICM and CRCCU (masters 9 to 12) don't see ITCM at address 0.
 *   CRCCU then reads wrong data there without reporting an error.
 */
static void matrix_errata_init(void)
{
	MATRIX0_REGS->MATRIX_PRTSR[2] = MATRIX_PRTSR_PRTOP0(5);
	MATRIX0_REGS->MATRIX_MRCR |= MATRIX_MRCR_RCB9_Msk | MATRIX_MRCR_RCB10_Msk |
				     MATRIX_MRCR_RCB11_Msk | MATRIX_MRCR_RCB12_Msk;
}

/*
 * The watchdog runs after every reset, and resets the chip after about 16s unless it is fed or
 * disabled (datasheet section 22.4). By default it stops while the CPU sleeps, so an application
 * that is mostly idle can hide this. WDT_MR isn't write-once on this chip, so an application can
 * still set up the watchdog later. The second watchdog (RSWDT) is disabled after reset.
 *
 * Runs in z_cstart(), before board_early_init_hook(), so later than soc_reset_hook() above.
 */
void soc_early_init_hook(void)
{
	/* WDV and WDD must keep their values when WDDIS is set */
	WDT_REGS->WDT_MR |= WDT_MR_WDDIS_Msk;

	matrix_errata_init();
}
