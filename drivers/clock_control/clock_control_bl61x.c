/*
 * Copyright (c) 2025-2026 MASSDRIVER EI (massdriver.space)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT bflb_bl61x_clock_controller

#include <zephyr/kernel.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/otp.h>
#include <zephyr/sys/minmax.h>
#include <zephyr/sys/util.h>
#include <zephyr/dt-bindings/clock/bflb_bl61x_clock.h>
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(clock_control_bl61x, CONFIG_CLOCK_CONTROL_LOG_LEVEL);

#include <soc.h>
#include <bouffalolab/bl61x/bflb_soc.h>
#include <bouffalolab/bl61x/aon_reg.h>
#include <bouffalolab/bl61x/cci_reg.h>
#include <bouffalolab/bl61x/glb_reg.h>
#include <bouffalolab/bl61x/hbn_reg.h>
#include <bouffalolab/bl61x/mcu_misc_reg.h>
#include <bouffalolab/bl61x/pds_reg.h>
#include <zephyr/drivers/clock_control/clock_control_bflb_common.h>

#define CLK_SRC_IS(clk, src)                                                                       \
	DT_SAME_NODE(DT_CLOCKS_CTLR_BY_IDX(DT_INST_CLOCKS_CTLR_BY_NAME(0, clk), 0),                \
		     DT_INST_CLOCKS_CTLR_BY_NAME(0, src))

#define CLOCK_TIMEOUT			1024
#define EFUSE_RC32M_TRIM_OFFSET		0x7C
#define EFUSE_RC32M_TRIM_EP_OFFSET	0x78
#define EFUSE_RC32M_TRIM_EP_EN_POS	1
#define EFUSE_RC32M_TRIM_EP_PARITY_POS	0
#define EFUSE_RC32M_TRIM_POS		4
#define EFUSE_RC32M_TRIM_MSK		0xFF0
#define EFUSE_RC32K_TRIM_OFFSET		0xEC
#define EFUSE_RC32K_TRIM_EN_POS		19
#define EFUSE_RC32K_TRIM_PARITY_POS	18
#define EFUSE_RC32K_TRIM_POS		8
#define EFUSE_RC32K_TRIM_MSK		0x3FF00

#define CRYSTAL_ID_FREQ_32000000	0
#define CRYSTAL_ID_FREQ_24000000	1
#define CRYSTAL_ID_FREQ_38400000	2
#define CRYSTAL_ID_FREQ_40000000	3
#define CRYSTAL_ID_FREQ_26000000	4
#define CRYSTAL_VALUES_CNT		5

#define BL61X_TARGET_BASIC_CLOCK	MHZ(40)

#define CRYSTAL_FREQ_TO_ID(freq) CONCAT(CRYSTAL_ID_FREQ_, freq)
#define CRYSTAL_FREQ DT_PROP(DT_INST_CLOCKS_CTLR_BY_NAME(0, crystal), clock_frequency)

#define ROOT_CLK_RANGE_DELIM	MHZ(500)

#if CLK_SRC_IS(root, wifipll_top)
#define CLK_AT_LEAST_MUL (BFLB_MUL_CLK_XIP(32,					\
	DT_PROP(DT_INST_CLOCKS_CTLR_BY_NAME(0, wifipll_top), top_frequency),	\
		BL61X_WIFIPLL_TOP_FREQ))
#elif CLK_SRC_IS(root, aupll_top)
#define CLK_AT_LEAST_MUL (BFLB_MUL_CLK_XIP(32,					\
	DT_PROP(DT_INST_CLOCKS_CTLR_BY_NAME(0, aupll_top), top_frequency),	\
		BL61X_AUPLL_TOP_FREQ))
#else
#define CLK_AT_LEAST_MUL 32
#endif

#define TARGET_TIMEBASE_FREQ DT_PROP(DT_PATH(cpus), timebase_frequency)

#define USBPLL_SDMIN	0x28000
#define SSCDIV_SDMIN	0x28000

#define CRYSTAL_CAPCODE_UNSET	0xffffffffU

enum bl61x_clkid {
	bl61x_clkid_clk_root = BL61X_CLKID_CLK_ROOT,
	bl61x_clkid_clk_rc32m = BL61X_CLKID_CLK_RC32M,
	bl61x_clkid_clk_crystal = BL61X_CLKID_CLK_CRYSTAL,
	bl61x_clkid_clk_wifipll = BL61X_CLKID_CLK_WIFIPLL,
	bl61x_clkid_clk_aupll = BL61X_CLKID_CLK_AUPLL,
	bl61x_clkid_clk_bclk = BL61X_CLKID_CLK_BCLK,
	bl61x_clkid_clk_160mux = BL61X_CLKID_CLK_160M,
	bl61x_clkid_clk_f32k = BL61X_CLKID_CLK_F32K,
	bl61x_clkid_clk_xtal32k = BL61X_CLKID_CLK_XTAL32K,
	bl61x_clkid_clk_rc32k = BL61X_CLKID_CLK_RC32K,
};

struct clock_control_bl61x_pll_config {
	enum bl61x_clkid	source;
	uint32_t		top_frequency;
	bool			enabled;
};

struct clock_control_bl61x_root_config {
	enum bl61x_clkid	source;
	uint8_t			pll_select;
	uint8_t			divider;
};

struct clock_control_bl61x_bclk_config {
	uint8_t	divider;
};

struct clock_control_bl61x_flashclk_config {
	enum bl61x_clkid	source;
	uint8_t			divider;
};

struct clock_control_bl61x_f32k_config {
	enum bl61x_clkid	source;
	bool			xtal_enabled;
};

struct clock_control_bl61x_crystal_config {
	bool enabled;
	uint32_t id;
	uint32_t capcode_in;
	uint32_t capcode_out;
};

struct clock_control_bl61x_data {
	struct clock_control_bl61x_crystal_config	crystal;
	struct clock_control_bl61x_pll_config		wifipll;
	struct clock_control_bl61x_pll_config		aupll;
	struct clock_control_bl61x_root_config		root;
	struct clock_control_bl61x_bclk_config		bclk;
	struct clock_control_bl61x_flashclk_config	flashclk;
	struct clock_control_bl61x_f32k_config		f32k;
};

typedef struct {
	uint8_t		pllRefdivRatio;
	uint8_t		pllIntFracSw;
	uint8_t		pllIcp1u;
	uint8_t		pllIcp5u;
	uint8_t		pllRz;
	uint8_t		pllCz;
	uint8_t		pllC3;
	uint8_t		pllR4Short;
	uint8_t		pllC4En;
	uint8_t		pllSelSampleClk;
	uint8_t		pllVcoSpeed;
	uint8_t		pllSdmCtrlHw;
	uint8_t		pllSdmBypass;
	uint32_t	pllSdmin;
	uint8_t		aupllPostDiv;
} bl61x_pll_config;

/* XCLK is 32M */
static const bl61x_pll_config wifipll_32M = {
	.pllRefdivRatio = 2,
	.pllIntFracSw = 0,
	.pllIcp1u = 0,
	.pllIcp5u = 2,
	.pllRz = 3,
	.pllCz = 1,
	.pllC3 = 2,
	.pllR4Short = 1,
	.pllC4En = 0,
	.pllSelSampleClk = 1,
	.pllVcoSpeed = 5,
	.pllSdmCtrlHw = 1,
	.pllSdmBypass = 1,
	.pllSdmin = 0x1E00000,
	.aupllPostDiv = 0,
};

/* XCLK is 38.4M */
static const bl61x_pll_config wifipll_38P4M = {
	.pllRefdivRatio = 2,
	.pllIntFracSw = 0,
	.pllIcp1u = 0,
	.pllIcp5u = 2,
	.pllRz = 3,
	.pllCz = 1,
	.pllC3 = 2,
	.pllR4Short = 1,
	.pllC4En = 0,
	.pllSelSampleClk = 1,
	.pllVcoSpeed = 5,
	.pllSdmCtrlHw = 1,
	.pllSdmBypass = 1,
	.pllSdmin = 0x1900000,
	.aupllPostDiv = 0,
};

/* XCLK is 40M */
static const bl61x_pll_config wifipll_40M = {
	.pllRefdivRatio = 2,
	.pllIntFracSw = 0,
	.pllIcp1u = 0,
	.pllIcp5u = 2,
	.pllRz = 3,
	.pllCz = 1,
	.pllC3 = 2,
	.pllR4Short = 1,
	.pllC4En = 0,
	.pllSelSampleClk = 1,
	.pllVcoSpeed = 5,
	.pllSdmCtrlHw = 1,
	.pllSdmBypass = 1,
	.pllSdmin = 0x1800000,
	.aupllPostDiv = 0,
};

/* XCLK is 24M */
static const bl61x_pll_config wifipll_24M = {
	.pllRefdivRatio = 1,
	.pllIntFracSw = 0,
	.pllIcp1u = 0,
	.pllIcp5u = 2,
	.pllRz = 3,
	.pllCz = 1,
	.pllC3 = 2,
	.pllR4Short = 1,
	.pllC4En = 0,
	.pllSelSampleClk = 1,
	.pllVcoSpeed = 5,
	.pllSdmCtrlHw = 1,
	.pllSdmBypass = 1,
	.pllSdmin = 0x1400000,
	.aupllPostDiv = 0,
};

/* XCLK is 26M */
static const bl61x_pll_config wifipll_26M = {
	.pllRefdivRatio = 1,
	.pllIntFracSw = 1,
	.pllIcp1u = 1,
	.pllIcp5u = 0,
	.pllRz = 5,
	.pllCz = 2,
	.pllC3 = 2,
	.pllR4Short = 0,
	.pllC4En = 1,
	.pllSelSampleClk = 1,
	.pllVcoSpeed = 5,
	.pllSdmCtrlHw = 0,
	.pllSdmBypass = 0,
	.pllSdmin = 0x1276276,
	.aupllPostDiv = 0,
};

/* XCLK is 32M, maximum VCO speed */
static const bl61x_pll_config wifipll_32M_500M = {
	.pllRefdivRatio = 2,
	.pllIntFracSw = 0,
	.pllIcp1u = 0,
	.pllIcp5u = 2,
	.pllRz = 3,
	.pllCz = 1,
	.pllC3 = 2,
	.pllR4Short = 1,
	.pllC4En = 0,
	.pllSelSampleClk = 1,
	.pllVcoSpeed = 7,
	.pllSdmCtrlHw = 1,
	.pllSdmBypass = 1,
	.pllSdmin = 0x1E00000,
	.aupllPostDiv = 0,
};

/* XCLK is 38.4M, maximum VCO speed */
static const bl61x_pll_config wifipll_38P4M_500M = {
	.pllRefdivRatio = 2,
	.pllIntFracSw = 0,
	.pllIcp1u = 0,
	.pllIcp5u = 2,
	.pllRz = 3,
	.pllCz = 1,
	.pllC3 = 2,
	.pllR4Short = 1,
	.pllC4En = 0,
	.pllSelSampleClk = 1,
	.pllVcoSpeed = 7,
	.pllSdmCtrlHw = 1,
	.pllSdmBypass = 1,
	.pllSdmin = 0x1900000,
	.aupllPostDiv = 0,
};

/* XCLK is 40M, maximum VCO speed */
static const bl61x_pll_config wifipll_40M_500M = {
	.pllRefdivRatio = 2,
	.pllIntFracSw = 0,
	.pllIcp1u = 0,
	.pllIcp5u = 2,
	.pllRz = 3,
	.pllCz = 1,
	.pllC3 = 2,
	.pllR4Short = 1,
	.pllC4En = 0,
	.pllSelSampleClk = 1,
	.pllVcoSpeed = 7,
	.pllSdmCtrlHw = 1,
	.pllSdmBypass = 1,
	.pllSdmin = 0x1800000,
	.aupllPostDiv = 0,
};

/* XCLK is 24M, maximum VCO speed */
static const bl61x_pll_config wifipll_24M_500M = {
	.pllRefdivRatio = 1,
	.pllIntFracSw = 0,
	.pllIcp1u = 0,
	.pllIcp5u = 2,
	.pllRz = 3,
	.pllCz = 1,
	.pllC3 = 2,
	.pllR4Short = 1,
	.pllC4En = 0,
	.pllSelSampleClk = 1,
	.pllVcoSpeed = 7,
	.pllSdmCtrlHw = 1,
	.pllSdmBypass = 1,
	.pllSdmin = 0x1400000,
	.aupllPostDiv = 0,
};

/* XCLK is 26M, maximum VCO speed */
static const bl61x_pll_config wifipll_26M_500M = {
	.pllRefdivRatio = 1,
	.pllIntFracSw = 1,
	.pllIcp1u = 1,
	.pllIcp5u = 0,
	.pllRz = 5,
	.pllCz = 2,
	.pllC3 = 2,
	.pllR4Short = 0,
	.pllC4En = 1,
	.pllSelSampleClk = 1,
	.pllVcoSpeed = 7,
	.pllSdmCtrlHw = 0,
	.pllSdmBypass = 0,
	.pllSdmin = 0x1276276,
	.aupllPostDiv = 0,
};

static const bl61x_pll_config *const bl61x_pll_configs[CRYSTAL_VALUES_CNT] = {
&wifipll_32M, &wifipll_24M, &wifipll_38P4M, &wifipll_40M, &wifipll_26M
};

static const bl61x_pll_config *const bl61x_pll_configs_500M[CRYSTAL_VALUES_CNT] = {
&wifipll_32M_500M, &wifipll_24M_500M, &wifipll_38P4M_500M, &wifipll_40M_500M, &wifipll_26M_500M
};

static const bl61x_pll_config aupll_32M = {
	.pllRefdivRatio = 2,
	.pllIntFracSw = 1,
	.pllIcp1u = 1,
	.pllIcp5u = 0,
	.pllRz = 5,
	.pllCz = 2,
	.pllC3 = 2,
	.pllR4Short = 0,
	.pllC4En = 1,
	.pllSelSampleClk = 1,
	.pllVcoSpeed = 3,
	.pllSdmCtrlHw = 0,
	.pllSdmBypass = 0,
	.pllSdmin = 0xA000,
	.aupllPostDiv = 8,
};

static const bl61x_pll_config aupll_38P4M = {
	.pllRefdivRatio = 2,
	.pllIntFracSw = 1,
	.pllIcp1u = 1,
	.pllIcp5u = 0,
	.pllRz = 5,
	.pllCz = 2,
	.pllC3 = 2,
	.pllR4Short = 0,
	.pllC4En = 1,
	.pllSelSampleClk = 1,
	.pllVcoSpeed = 3,
	.pllSdmCtrlHw = 0,
	.pllSdmBypass = 0,
	.pllSdmin = 0x8555,
	.aupllPostDiv = 8,
};

static const bl61x_pll_config aupll_40M = {
	.pllRefdivRatio = 2,
	.pllIntFracSw = 1,
	.pllIcp1u = 1,
	.pllIcp5u = 0,
	.pllRz = 5,
	.pllCz = 2,
	.pllC3 = 2,
	.pllR4Short = 0,
	.pllC4En = 1,
	.pllSelSampleClk = 1,
	.pllVcoSpeed = 3,
	.pllSdmCtrlHw = 0,
	.pllSdmBypass = 0,
	.pllSdmin = 0x8000,
	.aupllPostDiv = 8,
};

static const bl61x_pll_config aupll_24M = {
	.pllRefdivRatio = 2,
	.pllIntFracSw = 1,
	.pllIcp1u = 1,
	.pllIcp5u = 0,
	.pllRz = 5,
	.pllCz = 2,
	.pllC3 = 2,
	.pllR4Short = 0,
	.pllC4En = 1,
	.pllSelSampleClk = 1,
	.pllVcoSpeed = 3,
	.pllSdmCtrlHw = 0,
	.pllSdmBypass = 0,
	.pllSdmin = 0xD554,
	.aupllPostDiv = 8,
};

static const bl61x_pll_config aupll_26M = {
	.pllRefdivRatio = 2,
	.pllIntFracSw = 1,
	.pllIcp1u = 1,
	.pllIcp5u = 0,
	.pllRz = 5,
	.pllCz = 2,
	.pllC3 = 2,
	.pllR4Short = 0,
	.pllC4En = 1,
	.pllSelSampleClk = 1,
	.pllVcoSpeed = 3,
	.pllSdmCtrlHw = 0,
	.pllSdmBypass = 0,
	.pllSdmin = 0xC4EC,
	.aupllPostDiv = 8,
};

static const bl61x_pll_config *const bl61x_aupll_configs[CRYSTAL_VALUES_CNT] = {
&aupll_32M, &aupll_24M, &aupll_38P4M, &aupll_40M, &aupll_26M
};

static void clock_control_bl61x_clock_at_least_us(uint32_t us)
{
	for (uint32_t i = 0; i < us * CLK_AT_LEAST_MUL; i++) {
		clock_bflb_settle();
	}
}

/* 0: rc32k
 * 1: xtal32k
 * 3: dig32k
 */
static void clock_control_bl61x_set_f32k_src(uint8_t src)
{
	uint32_t tmp;

	tmp = sys_read32(HBN_BASE + HBN_GLB_OFFSET);
	tmp &= HBN_F32K_SEL_UMSK;
	tmp |= src << HBN_F32K_SEL_POS;
	sys_write32(tmp, HBN_BASE + HBN_GLB_OFFSET);
}

static int clock_control_bl61x_deinit_crystal(void)
{
	uint32_t tmp;

	/* power crystal */
	tmp = sys_read32(AON_BASE + AON_RF_TOP_AON_OFFSET);
	tmp = tmp & AON_PU_XTAL_AON_UMSK;
	tmp = tmp & AON_PU_XTAL_BUF_AON_UMSK;
	sys_write32(tmp, AON_BASE + AON_RF_TOP_AON_OFFSET);

	clock_bflb_settle();
	return 0;
}

static int clock_control_bl61x_init_crystal(uint32_t capcode_in, uint32_t capcode_out)
{
	uint32_t tmp;
	int count = CLOCK_TIMEOUT;

	if (capcode_in != CRYSTAL_CAPCODE_UNSET || capcode_out != CRYSTAL_CAPCODE_UNSET) {
		tmp = sys_read32(AON_BASE + AON_XTAL_CFG_OFFSET);
		if (capcode_in != CRYSTAL_CAPCODE_UNSET) {
			tmp &= AON_XTAL_CAPCODE_IN_AON_UMSK;
			tmp |= (capcode_in << AON_XTAL_CAPCODE_IN_AON_POS);
		}
		if (capcode_out != CRYSTAL_CAPCODE_UNSET) {
			tmp &= AON_XTAL_CAPCODE_OUT_AON_UMSK;
			tmp |= (capcode_out << AON_XTAL_CAPCODE_OUT_AON_POS);
		}
		sys_write32(tmp, AON_BASE + AON_XTAL_CFG_OFFSET);
	}

	/* power crystal */
	tmp = sys_read32(AON_BASE + AON_RF_TOP_AON_OFFSET);
	tmp = (tmp & AON_PU_XTAL_AON_UMSK) | (1U << AON_PU_XTAL_AON_POS);
	tmp = (tmp & AON_PU_XTAL_BUF_AON_UMSK) | (1U << AON_PU_XTAL_BUF_AON_POS);
	sys_write32(tmp, AON_BASE + AON_RF_TOP_AON_OFFSET);

	/* wait for crystal to be powered on */
	do {
		clock_bflb_settle();
		tmp = sys_read32(AON_BASE + AON_TSEN_OFFSET);
		count--;
	} while (!(tmp & AON_XTAL_RDY_MSK) && count > 0);

	clock_bflb_settle();
	if (count < 1) {
		return -1;
	}
	return 0;
}

/* /!\ on bl61x hclk is only for CLIC
 * FCLK is the core clock
 */
static __bflb_critfunc int clock_bflb_set_root_clock_dividers(uint32_t hclk_div, uint32_t bclk_div)
{
	uint32_t tmp;
	uint32_t old_rootclk;
	int count = CLOCK_TIMEOUT;

	old_rootclk = clock_bflb_get_root_clock();

	/* security RC32M */
	if (old_rootclk > 1) {
		clock_bflb_set_root_clock(BFLB_MAIN_CLOCK_RC32M);
	}

	/* set dividers */
	tmp = sys_read32(GLB_BASE + GLB_SYS_CFG0_OFFSET);
	tmp = (tmp & GLB_REG_HCLK_DIV_UMSK) | (hclk_div << GLB_REG_HCLK_DIV_POS);
	tmp = (tmp & GLB_REG_BCLK_DIV_UMSK) | (bclk_div << GLB_REG_BCLK_DIV_POS);
	sys_write32(tmp, GLB_BASE + GLB_SYS_CFG0_OFFSET);

	tmp = sys_read32(GLB_BASE + GLB_SYS_CFG1_OFFSET);
	tmp = (tmp & GLB_REG_BCLK_DIV_ACT_PULSE_UMSK) | (1U << GLB_REG_BCLK_DIV_ACT_PULSE_POS);
	sys_write32(tmp, GLB_BASE + GLB_SYS_CFG1_OFFSET);


	do {
		tmp = sys_read32(GLB_BASE + GLB_SYS_CFG1_OFFSET);
		tmp &= GLB_STS_BCLK_PROT_DONE_MSK;
		tmp = tmp >> GLB_STS_BCLK_PROT_DONE_POS;
		count--;
	} while (count > 0 && tmp == 0);

	clock_bflb_set_root_clock(old_rootclk);
	clock_bflb_settle();

	if (count < 1) {
		return -EIO;
	}

	return 0;
}

static void clock_control_bl61x_set_machine_timer_clock_enable(bool enable)
{
	uint32_t tmp;

	tmp = sys_read32(MCU_MISC_BASE + MCU_MISC_MCU_E907_RTC_OFFSET);
	if (enable) {
		tmp = (tmp & MCU_MISC_REG_MCU_RTC_EN_UMSK) | (1U << MCU_MISC_REG_MCU_RTC_EN_POS);
	} else {
		tmp = (tmp & MCU_MISC_REG_MCU_RTC_EN_UMSK) | (0U << MCU_MISC_REG_MCU_RTC_EN_POS);
	}
	sys_write32(tmp, MCU_MISC_BASE + MCU_MISC_MCU_E907_RTC_OFFSET);
}

/* source_clock:
 * 0: XCLK (RC32M or XTAL)
 * 1: Root Clock (FCLK: RC32M, XTAL or PLLs)
 */
static void clock_control_bl61x_set_machine_timer_clock(bool enable, uint32_t source_clock,
							uint32_t divider)
{
	uint32_t tmp;

	if (source_clock > 1) {
		source_clock = 0;
	}

	tmp = sys_read32(MCU_MISC_BASE + MCU_MISC_MCU_E907_RTC_OFFSET);
	tmp = (tmp & MCU_MISC_REG_MCU_RTC_CLK_SEL_UMSK)
		| (source_clock << MCU_MISC_REG_MCU_RTC_CLK_SEL_POS);
	sys_write32(tmp, MCU_MISC_BASE + MCU_MISC_MCU_E907_RTC_OFFSET);

	/* disable first, then set div */
	clock_control_bl61x_set_machine_timer_clock_enable(false);

	tmp = sys_read32(MCU_MISC_BASE + MCU_MISC_MCU_E907_RTC_OFFSET);
	tmp = (tmp & MCU_MISC_REG_MCU_RTC_DIV_UMSK)
		| ((divider & 0x3FF) << MCU_MISC_REG_MCU_RTC_DIV_POS);
	sys_write32(tmp, MCU_MISC_BASE + MCU_MISC_MCU_E907_RTC_OFFSET);

	clock_control_bl61x_set_machine_timer_clock_enable(enable);
}

static void clock_control_bl61x_deinit_wifipll(void)
{
	uint32_t tmp;

	tmp = sys_read32(GLB_BASE + GLB_WIFI_PLL_CFG0_OFFSET);
	tmp &= GLB_PU_WIFIPLL_UMSK;
	tmp &= GLB_PU_WIFIPLL_SFREG_UMSK;
	sys_write32(tmp, GLB_BASE + GLB_WIFI_PLL_CFG0_OFFSET);
}

static void clock_control_bl61x_deinit_aupll(void)
{
	uint32_t tmp;

	tmp = sys_read32(CCI_BASE + CCI_AUDIO_PLL_CFG0_OFFSET);
	tmp &= CCI_PU_AUPLL_UMSK;
	tmp &= CCI_PU_AUPLL_SFREG_UMSK;
	sys_write32(tmp, CCI_BASE + CCI_AUDIO_PLL_CFG0_OFFSET);
}

/* RC32M : 0
 * XTAL : 1
 */
static void clock_control_bl61x_set_wifipll_source(uint32_t source)
{
	uint32_t tmp;

	tmp = sys_read32(GLB_BASE + GLB_WIFI_PLL_CFG1_OFFSET);
	if (source == 1) {
		tmp = (tmp & GLB_WIFIPLL_REFCLK_SEL_UMSK) | (1U << GLB_WIFIPLL_REFCLK_SEL_POS);
	} else {
		tmp = (tmp & GLB_WIFIPLL_REFCLK_SEL_UMSK) | (3U << GLB_WIFIPLL_REFCLK_SEL_POS);
	}
	sys_write32(tmp, GLB_BASE + GLB_WIFI_PLL_CFG1_OFFSET);
}

static void clock_control_bl61x_init_wifipll_setup(const bl61x_pll_config *const config,
						   uint32_t top_frequency)
{
	uint32_t tmp;

	tmp = sys_read32(GLB_BASE + GLB_WIFI_PLL_CFG1_OFFSET);
	tmp = (tmp & GLB_WIFIPLL_REFDIV_RATIO_UMSK)
		| (config->pllRefdivRatio << GLB_WIFIPLL_REFDIV_RATIO_POS);
	sys_write32(tmp, GLB_BASE + GLB_WIFI_PLL_CFG1_OFFSET);

	tmp = sys_read32(GLB_BASE + GLB_WIFI_PLL_CFG2_OFFSET);
	tmp = (tmp & GLB_WIFIPLL_INT_FRAC_SW_UMSK)
		| (config->pllIntFracSw << GLB_WIFIPLL_INT_FRAC_SW_POS);
	tmp = (tmp & GLB_WIFIPLL_ICP_1U_UMSK)
		| (config->pllIcp1u << GLB_WIFIPLL_ICP_1U_POS);
	tmp = (tmp & GLB_WIFIPLL_ICP_5U_UMSK)
		| (config->pllIcp5u << GLB_WIFIPLL_ICP_5U_POS);
	sys_write32(tmp, GLB_BASE + GLB_WIFI_PLL_CFG2_OFFSET);

	tmp = sys_read32(GLB_BASE + GLB_WIFI_PLL_CFG3_OFFSET);
	tmp = (tmp & GLB_WIFIPLL_RZ_UMSK)
		| (config->pllRz << GLB_WIFIPLL_RZ_POS);
	tmp = (tmp & GLB_WIFIPLL_CZ_UMSK)
		| (config->pllCz << GLB_WIFIPLL_CZ_POS);
	tmp = (tmp & GLB_WIFIPLL_C3_UMSK)
		| (config->pllC3 << GLB_WIFIPLL_C3_POS);
	tmp = (tmp & GLB_WIFIPLL_R4_SHORT_UMSK)
		| (config->pllR4Short << GLB_WIFIPLL_R4_SHORT_POS);
	tmp = (tmp & GLB_WIFIPLL_C4_EN_UMSK)
		| (config->pllC4En << GLB_WIFIPLL_C4_EN_POS);
	sys_write32(tmp, GLB_BASE + GLB_WIFI_PLL_CFG3_OFFSET);

	tmp = sys_read32(GLB_BASE + GLB_WIFI_PLL_CFG4_OFFSET);
	tmp = (tmp & GLB_WIFIPLL_SEL_SAMPLE_CLK_UMSK)
		| (config->pllSelSampleClk << GLB_WIFIPLL_SEL_SAMPLE_CLK_POS);
	sys_write32(tmp, GLB_BASE + GLB_WIFI_PLL_CFG4_OFFSET);

	tmp = sys_read32(GLB_BASE + GLB_WIFI_PLL_CFG5_OFFSET);
	tmp = (tmp & GLB_WIFIPLL_VCO_SPEED_UMSK)
		| (config->pllVcoSpeed << GLB_WIFIPLL_VCO_SPEED_POS);
	/* These VCOs allow producing the divided clock outputs, such as:
	 * DIV3: 320M 160M 80M
	 * DIV2: 240M 120M 160M 80M
	 */
	tmp |= GLB_WIFIPLL_VCO_DIV3_EN_MSK;
	tmp |= GLB_WIFIPLL_VCO_DIV2_EN_MSK;
	sys_write32(tmp, GLB_BASE + GLB_WIFI_PLL_CFG5_OFFSET);

	tmp = sys_read32(GLB_BASE + GLB_WIFI_PLL_CFG6_OFFSET);
	tmp = (tmp & GLB_WIFIPLL_SDM_CTRL_HW_UMSK)
		| (config->pllSdmCtrlHw << GLB_WIFIPLL_SDM_CTRL_HW_POS);
	tmp = (tmp & GLB_WIFIPLL_SDM_BYPASS_UMSK)
		| (config->pllSdmBypass << GLB_WIFIPLL_SDM_BYPASS_POS);
	tmp = (tmp & GLB_WIFIPLL_SDMIN_UMSK)
		| (BFLB_MUL_CLK_XIP(config->pllSdmin, top_frequency, BL61X_WIFIPLL_TOP_FREQ)
		<< GLB_WIFIPLL_SDMIN_POS);
	sys_write32(tmp, GLB_BASE + GLB_WIFI_PLL_CFG6_OFFSET);

	/* We need to overclock those as well for USB to work for some reason */
	tmp = sys_read32(GLB_BASE + GLB_WIFI_PLL_CFG10_OFFSET);
	tmp = (tmp & GLB_USBPLL_SDMIN_UMSK)
		| (BFLB_MUL_CLK_XIP(USBPLL_SDMIN, top_frequency, BL61X_WIFIPLL_TOP_FREQ)
		<< GLB_USBPLL_SDMIN_POS);
	sys_write32(tmp, GLB_BASE + GLB_WIFI_PLL_CFG10_OFFSET);

	tmp = sys_read32(GLB_BASE + GLB_WIFI_PLL_CFG12_OFFSET);
	tmp = (tmp & GLB_SSCDIV_SDMIN_UMSK)
		| (BFLB_MUL_CLK_XIP(SSCDIV_SDMIN, top_frequency, BL61X_WIFIPLL_TOP_FREQ)
		<< GLB_SSCDIV_SDMIN_POS);
	sys_write32(tmp, GLB_BASE + GLB_WIFI_PLL_CFG12_OFFSET);

	tmp = sys_read32(GLB_BASE + GLB_WIFI_PLL_CFG0_OFFSET);
	tmp = (tmp & GLB_PU_WIFIPLL_SFREG_UMSK)
		| (1U << GLB_PU_WIFIPLL_SFREG_POS);
	sys_write32(tmp, GLB_BASE + GLB_WIFI_PLL_CFG0_OFFSET);

	clock_control_bl61x_clock_at_least_us(8);

	tmp = sys_read32(GLB_BASE + GLB_WIFI_PLL_CFG0_OFFSET);
	tmp = (tmp & GLB_PU_WIFIPLL_UMSK)
		| (1U << GLB_PU_WIFIPLL_POS);
	sys_write32(tmp, GLB_BASE + GLB_WIFI_PLL_CFG0_OFFSET);

	clock_control_bl61x_clock_at_least_us(8);

	/* 'SDM reset' */
	tmp = sys_read32(GLB_BASE + GLB_WIFI_PLL_CFG0_OFFSET);
	tmp = (tmp & GLB_WIFIPLL_SDM_RSTB_UMSK)
		| (1U << GLB_WIFIPLL_SDM_RSTB_POS);
	sys_write32(tmp, GLB_BASE + GLB_WIFI_PLL_CFG0_OFFSET);
	clock_control_bl61x_clock_at_least_us(8);
	tmp = sys_read32(GLB_BASE + GLB_WIFI_PLL_CFG0_OFFSET);
	tmp = (tmp & GLB_WIFIPLL_SDM_RSTB_UMSK)
		| (0 << GLB_WIFIPLL_SDM_RSTB_POS);
	sys_write32(tmp, GLB_BASE + GLB_WIFI_PLL_CFG0_OFFSET);
	clock_control_bl61x_clock_at_least_us(8);
	tmp = sys_read32(GLB_BASE + GLB_WIFI_PLL_CFG0_OFFSET);
	tmp = (tmp & GLB_WIFIPLL_SDM_RSTB_UMSK)
		| (1U << GLB_WIFIPLL_SDM_RSTB_POS);
	sys_write32(tmp, GLB_BASE + GLB_WIFI_PLL_CFG0_OFFSET);

	/* 'pll reset' */
	tmp = sys_read32(GLB_BASE + GLB_WIFI_PLL_CFG0_OFFSET);
	tmp = (tmp & GLB_WIFIPLL_FBDV_RSTB_UMSK)
		| (1U << GLB_WIFIPLL_FBDV_RSTB_POS);
	sys_write32(tmp, GLB_BASE + GLB_WIFI_PLL_CFG0_OFFSET);
	clock_control_bl61x_clock_at_least_us(8);
	tmp = sys_read32(GLB_BASE + GLB_WIFI_PLL_CFG0_OFFSET);
	tmp = (tmp & GLB_WIFIPLL_FBDV_RSTB_UMSK)
		| (0 << GLB_WIFIPLL_FBDV_RSTB_POS);
	sys_write32(tmp, GLB_BASE + GLB_WIFI_PLL_CFG0_OFFSET);
	clock_control_bl61x_clock_at_least_us(8);
	tmp = sys_read32(GLB_BASE + GLB_WIFI_PLL_CFG0_OFFSET);
	tmp = (tmp & GLB_WIFIPLL_FBDV_RSTB_UMSK)
		| (1U << GLB_WIFIPLL_FBDV_RSTB_POS);
	sys_write32(tmp, GLB_BASE + GLB_WIFI_PLL_CFG0_OFFSET);

	/* enable PLL outputs */
	tmp = sys_read32(GLB_BASE + GLB_WIFI_PLL_CFG8_OFFSET);
	tmp = (tmp & GLB_WIFIPLL_EN_DIV3_UMSK)
		| (1U << GLB_WIFIPLL_EN_DIV3_POS);
	tmp = (tmp & GLB_WIFIPLL_EN_DIV4_UMSK)
		| (1U << GLB_WIFIPLL_EN_DIV4_POS);
	tmp = (tmp & GLB_WIFIPLL_EN_DIV5_UMSK)
		| (1U << GLB_WIFIPLL_EN_DIV5_POS);
	tmp = (tmp & GLB_WIFIPLL_EN_DIV6_UMSK)
		| (1U << GLB_WIFIPLL_EN_DIV6_POS);
	tmp = (tmp & GLB_WIFIPLL_EN_DIV8_UMSK)
		| (1U << GLB_WIFIPLL_EN_DIV8_POS);
	tmp = (tmp & GLB_WIFIPLL_EN_DIV10_UMSK)
		| (1U << GLB_WIFIPLL_EN_DIV10_POS);
	tmp = (tmp & GLB_WIFIPLL_EN_DIV12_UMSK)
		| (1U << GLB_WIFIPLL_EN_DIV12_POS);
	tmp = (tmp & GLB_WIFIPLL_EN_DIV20_UMSK)
		| (1U << GLB_WIFIPLL_EN_DIV20_POS);
	tmp = (tmp & GLB_WIFIPLL_EN_DIV30_UMSK)
		| (1U << GLB_WIFIPLL_EN_DIV30_POS);
	sys_write32(tmp, GLB_BASE + GLB_WIFI_PLL_CFG8_OFFSET);

	clock_control_bl61x_clock_at_least_us(50);
}

static void clock_control_bl61x_init_wifipll(const bl61x_pll_config *const *config,
					     enum bl61x_clkid source, uint32_t crystal_id,
					     uint32_t top_frequency)
{
	uint32_t tmp;

	clock_control_bl61x_deinit_wifipll();

	if (source == BL61X_CLKID_CLK_CRYSTAL) {
		clock_control_bl61x_set_wifipll_source(1);
		clock_control_bl61x_init_wifipll_setup(config[crystal_id], top_frequency);
	} else {
		clock_control_bl61x_set_wifipll_source(0);
		clock_control_bl61x_init_wifipll_setup(config[CRYSTAL_ID_FREQ_32000000],
						       top_frequency);
	}

	/* enable PLL clock */
	tmp = sys_read32(GLB_BASE + GLB_SYS_CFG0_OFFSET);
	tmp |= GLB_REG_PLL_EN_MSK;
	sys_write32(tmp, GLB_BASE + GLB_SYS_CFG0_OFFSET);

	clock_bflb_settle();
}

/*
 * AUPLL   DIV1: 1
 * AUPLL   DIV2: 0
 * WIFIPLL 240Mhz: 2
 * WIFIPLL 320Mhz: 3
 */
static void clock_control_bl61x_select_PLL(uint8_t pll)
{
	uint32_t tmp;

	tmp = sys_read32(PDS_BASE + PDS_CPU_CORE_CFG1_OFFSET);
	tmp = (tmp & PDS_REG_PLL_SEL_UMSK) | (pll << PDS_REG_PLL_SEL_POS);
	sys_write32(tmp, PDS_BASE + PDS_CPU_CORE_CFG1_OFFSET);
}

/* 'just for safe'
 * ISP WIFIPLL 80M : 2
 * ISP AUPLL DIV5 : 3
 * ISP AUPLL DIV6 : 4
 * TOP AUPLL DIV5 : 5
 * TOP AUPLL DIV6 : 6
 * PSRAMB WIFIPLL 320M : 7
 * PSRAMB AUPLL DIV1 : 8
 * TOP WIFIPLL 240M : 13
 * TOP WIFIPLL 320M : 14
 * TOP AUPLL DIV2 : 15
 * TOP AUPLL DIV1 : 16
 */
static void clock_control_bl61x_ungate_pll(uint8_t pll)
{
	uint32_t tmp;

	tmp = sys_read32(PDS_BASE + GLB_CGEN_CFG3_OFFSET);
	tmp |= (1U << pll);
	sys_write32(tmp, PDS_BASE + GLB_CGEN_CFG3_OFFSET);
}

static void clock_control_bl61x_gate_pll(uint8_t pll)
{
	uint32_t tmp;

	tmp = sys_read32(PDS_BASE + GLB_CGEN_CFG3_OFFSET);
	tmp &= ~(1U << pll);
	sys_write32(tmp, PDS_BASE + GLB_CGEN_CFG3_OFFSET);
}

static int clock_control_bl61x_clock_trim_32M(void)
{
	uint32_t tmp;
	uint32_t trim, trim_ep;
	int err;
	const struct device *efuse = DEVICE_DT_GET_ONE(bflb_efuse);


	err = otp_read(efuse, EFUSE_RC32M_TRIM_OFFSET, &trim, sizeof(uint32_t));
	if (err < 0) {
		LOG_ERR("Error: Couldn't read efuses: err: %d.\n", err);
		return err;
	}
	err = otp_read(efuse, EFUSE_RC32M_TRIM_EP_OFFSET, &trim_ep, sizeof(uint32_t));
	if (err < 0) {
		LOG_ERR("Error: Couldn't read efuses: err: %d.\n", err);
		return err;
	}
	if (!((trim_ep >> EFUSE_RC32M_TRIM_EP_EN_POS) & 1)) {
		LOG_ERR("RC32M trim disabled!");
		return -EINVAL;
	}

	trim = (trim & EFUSE_RC32M_TRIM_MSK) >> EFUSE_RC32M_TRIM_POS;

	if (((trim_ep >> EFUSE_RC32M_TRIM_EP_PARITY_POS) & 1) != (POPCOUNT(trim) & 1)) {
		LOG_ERR("Bad trim parity");
		return -EINVAL;
	}

	tmp = sys_read32(PDS_BASE + PDS_RC32M_CTRL0_OFFSET);
	tmp = (tmp & PDS_RC32M_EXT_CODE_EN_UMSK) | 1U << PDS_RC32M_EXT_CODE_EN_POS;
	sys_write32(tmp, PDS_BASE + PDS_RC32M_CTRL0_OFFSET);
	clock_bflb_settle();

	tmp = sys_read32(PDS_BASE + PDS_RC32M_CTRL2_OFFSET);
	tmp = (tmp & PDS_RC32M_CODE_FR_EXT2_UMSK) | trim << PDS_RC32M_CODE_FR_EXT2_POS;
	sys_write32(tmp, PDS_BASE + PDS_RC32M_CTRL2_OFFSET);

	tmp = sys_read32(PDS_BASE + PDS_RC32M_CTRL2_OFFSET);
	tmp = (tmp & PDS_RC32M_EXT_CODE_SEL_UMSK) | 1U << PDS_RC32M_EXT_CODE_SEL_POS;
	sys_write32(tmp, PDS_BASE + PDS_RC32M_CTRL2_OFFSET);
	clock_bflb_settle();

	return 0;
}

/* source for most clocks, either XTAL or RC32M */
static __ramfunc uint32_t clock_control_bl61x_get_xclk(const struct device *dev)
{
	uint32_t tmp;

	tmp = sys_read32(HBN_BASE + HBN_GLB_OFFSET);
	tmp &= HBN_ROOT_CLK_SEL_MSK;
	tmp = tmp >> HBN_ROOT_CLK_SEL_POS;
	tmp &= 1;
	if (tmp == 0) {
		return BFLB_RC32M_FREQUENCY;
	} else if (tmp == 1) {
		return CRYSTAL_FREQ;
	} else {
		return 0;
	}
}

static uint32_t clock_control_bl61x_mtimer_get_xclk_src_div(const struct device *dev)
{
	if (clock_control_bl61x_get_xclk(dev) < TARGET_TIMEBASE_FREQ) {
		LOG_ERR("Timebase frequency is invalid for this configuration");
		return 0;
	}
	return (clock_control_bl61x_get_xclk(dev) / TARGET_TIMEBASE_FREQ - 1);
}

/* Almost always CPU, AXI bus, SRAM Memory, Cache, use HCLK query instead */
static __ramfunc uint32_t clock_control_bl61x_get_fclk(const struct device *dev)
{
	struct clock_control_bl61x_data *data = dev->data;
	uint32_t tmp;

	tmp = sys_read32(HBN_BASE + HBN_GLB_OFFSET);
	tmp &= HBN_ROOT_CLK_SEL_MSK;
	tmp = (tmp >> HBN_ROOT_CLK_SEL_POS) >> 1;
	tmp &= 1;

	if (tmp == 0) {
		return clock_control_bl61x_get_xclk(dev);
	}
	tmp = sys_read32(PDS_BASE + PDS_CPU_CORE_CFG1_OFFSET);
	tmp = (tmp & PDS_REG_PLL_SEL_MSK) >> PDS_REG_PLL_SEL_POS;
	if (tmp == BL61X_WIFIPLL_ID_DIV1) {
		return BFLB_MUL_CLK(MHZ(320), data->wifipll.top_frequency, BL61X_WIFIPLL_TOP_FREQ);
	} else if (tmp == BL61X_WIFIPLL_ID_DIV3_4) {
		return BFLB_MUL_CLK(MHZ(240), data->wifipll.top_frequency, BL61X_WIFIPLL_TOP_FREQ);
	} else if (tmp == BL61X_AUPLL_ID_DIV1) {
		return data->aupll.top_frequency;
	} else if (tmp == BL61X_AUPLL_ID_DIV2) {
		return data->aupll.top_frequency / 2;
	} else {
		return 0;
	}
	return 0;
}

/* CLIC, should be same as FCLK ideally */
static __ramfunc uint32_t clock_control_bl61x_get_hclk(const struct device *dev)
{
	uint32_t tmp;
	uint32_t clock_f;

	tmp = sys_read32(GLB_BASE + GLB_SYS_CFG0_OFFSET);
	tmp = (tmp & GLB_REG_HCLK_DIV_MSK) >> GLB_REG_HCLK_DIV_POS;
	clock_f = clock_control_bl61x_get_fclk(dev);
	return clock_f / (tmp + 1);
}

/* most peripherals clock */
static __ramfunc uint32_t clock_control_bl61x_get_bclk(const struct device *dev)
{
	uint32_t tmp;
	uint32_t source_clock;

	tmp = sys_read32(GLB_BASE + GLB_SYS_CFG0_OFFSET);
	tmp = (tmp & GLB_REG_BCLK_DIV_MSK) >> GLB_REG_BCLK_DIV_POS;
	source_clock = clock_control_bl61x_get_hclk(dev);
	return source_clock / (tmp + 1);
}

/* Alternative clock for SPI, DBI, UART, PKA peripherals */
static uint32_t clock_control_bl61x_get_160m(const struct device *dev)
{
	uint32_t tmp;
	uint32_t source_clock;

	tmp = sys_read32(GLB_BASE + GLB_DIG_CLK_CFG1_OFFSET);
	tmp = (tmp & GLB_REG_TOP_MUXPLL_160M_SEL_MSK) >> GLB_REG_TOP_MUXPLL_160M_SEL_POS;
	source_clock = clock_control_bl61x_get_fclk(dev);
	switch (tmp) {
	default:
	case 0:
		return source_clock / 2;
	case 1:
		return source_clock / 3;
	case 2:
		return source_clock / 2;
	case 3:
		return source_clock * 2 / 5;
	}
	return 0;
}

static void clock_control_bl61x_setup_wifipll(const struct device *dev)
{
	struct clock_control_bl61x_data *data = dev->data;
	const bl61x_pll_config *const *pll_configs = bl61x_pll_configs;

	if (data->wifipll.top_frequency >= ROOT_CLK_RANGE_DELIM) {
		pll_configs = bl61x_pll_configs_500M;
	}

	clock_control_bl61x_init_wifipll(pll_configs, data->wifipll.source,
					 data->crystal.id, data->wifipll.top_frequency);

	clock_control_bl61x_ungate_pll(GLB_CGEN_TOP_WIFIPLL_320M_POS);
	clock_control_bl61x_ungate_pll(GLB_CGEN_TOP_WIFIPLL_240M_POS);
	clock_control_bl61x_ungate_pll(GLB_CGEN_PSRAMB_WIFIPLL_320M_POS);

}

static void clock_control_bl61x_set_aupll_source(uint32_t source)
{
	uint32_t tmp;

	tmp = sys_read32(CCI_BASE + CCI_AUDIO_PLL_CFG1_OFFSET);
	if (source == 1) {
		tmp &= CCI_AUPLL_REFCLK_SEL_UMSK;
	} else {
		tmp = (tmp & CCI_AUPLL_REFCLK_SEL_UMSK) | (3U << CCI_AUPLL_REFCLK_SEL_POS);
	}
	sys_write32(tmp, CCI_BASE + CCI_AUDIO_PLL_CFG1_OFFSET);
}

static void clock_control_bl61x_init_aupll_setup(const bl61x_pll_config *const config,
						  uint32_t top_frequency)
{
	uint32_t tmp;

	tmp = sys_read32(CCI_BASE + CCI_AUDIO_PLL_CFG1_OFFSET);
	tmp = (tmp & CCI_AUPLL_POSTDIV_UMSK)
		| (config->aupllPostDiv << CCI_AUPLL_POSTDIV_POS);
	tmp = (tmp & CCI_AUPLL_REFDIV_RATIO_UMSK)
		| (config->pllRefdivRatio << CCI_AUPLL_REFDIV_RATIO_POS);
	sys_write32(tmp, CCI_BASE + CCI_AUDIO_PLL_CFG1_OFFSET);

	tmp = sys_read32(CCI_BASE + CCI_AUDIO_PLL_CFG2_OFFSET);
	tmp = (tmp & CCI_AUPLL_INT_FRAC_SW_UMSK)
		| (config->pllIntFracSw << CCI_AUPLL_INT_FRAC_SW_POS);
	tmp = (tmp & CCI_AUPLL_ICP_1U_UMSK)
		| (config->pllIcp1u << CCI_AUPLL_ICP_1U_POS);
	tmp = (tmp & CCI_AUPLL_ICP_5U_UMSK)
		| (config->pllIcp5u << CCI_AUPLL_ICP_5U_POS);
	sys_write32(tmp, CCI_BASE + CCI_AUDIO_PLL_CFG2_OFFSET);

	tmp = sys_read32(CCI_BASE + CCI_AUDIO_PLL_CFG3_OFFSET);
	tmp = (tmp & CCI_AUPLL_RZ_UMSK)
		| (config->pllRz << CCI_AUPLL_RZ_POS);
	tmp = (tmp & CCI_AUPLL_CZ_UMSK)
		| (config->pllCz << CCI_AUPLL_CZ_POS);
	tmp = (tmp & CCI_AUPLL_C3_UMSK)
		| (config->pllC3 << CCI_AUPLL_C3_POS);
	tmp = (tmp & CCI_AUPLL_R4_SHORT_UMSK)
		| (config->pllR4Short << CCI_AUPLL_R4_SHORT_POS);
	tmp = (tmp & CCI_AUPLL_C4_EN_UMSK)
		| (config->pllC4En << CCI_AUPLL_C4_EN_POS);
	sys_write32(tmp, CCI_BASE + CCI_AUDIO_PLL_CFG3_OFFSET);

	tmp = sys_read32(CCI_BASE + CCI_AUDIO_PLL_CFG4_OFFSET);
	tmp = (tmp & CCI_AUPLL_SEL_SAMPLE_CLK_UMSK)
		| (config->pllSelSampleClk << CCI_AUPLL_SEL_SAMPLE_CLK_POS);
	sys_write32(tmp, CCI_BASE + CCI_AUDIO_PLL_CFG4_OFFSET);

	tmp = sys_read32(CCI_BASE + CCI_AUDIO_PLL_CFG5_OFFSET);
	tmp = (tmp & CCI_AUPLL_VCO_SPEED_UMSK)
		| (config->pllVcoSpeed << CCI_AUPLL_VCO_SPEED_POS);
	sys_write32(tmp, CCI_BASE + CCI_AUDIO_PLL_CFG5_OFFSET);

	tmp = sys_read32(CCI_BASE + CCI_AUDIO_PLL_CFG6_OFFSET);
	tmp = (tmp & CCI_AUPLL_SDM_BYPASS_UMSK)
		| (config->pllSdmBypass << CCI_AUPLL_SDM_BYPASS_POS);
	tmp = (tmp & CCI_AUPLL_SDMIN_UMSK)
		| (BFLB_MUL_CLK_XIP(config->pllSdmin, top_frequency, BL61X_AUPLL_TOP_FREQ)
		<< CCI_AUPLL_SDMIN_POS);
	sys_write32(tmp, CCI_BASE + CCI_AUDIO_PLL_CFG6_OFFSET);

	tmp = sys_read32(CCI_BASE + CCI_AUDIO_PLL_CFG0_OFFSET);
	tmp |= CCI_PU_AUPLL_SFREG_MSK;
	sys_write32(tmp, CCI_BASE + CCI_AUDIO_PLL_CFG0_OFFSET);

	clock_control_bl61x_clock_at_least_us(3);

	tmp = sys_read32(CCI_BASE + CCI_AUDIO_PLL_CFG0_OFFSET);
	tmp |= CCI_PU_AUPLL_MSK;
	sys_write32(tmp, CCI_BASE + CCI_AUDIO_PLL_CFG0_OFFSET);

	clock_control_bl61x_clock_at_least_us(3);

	/* 'SDM reset' */
	tmp = sys_read32(CCI_BASE + CCI_AUDIO_PLL_CFG0_OFFSET);
	tmp = (tmp & CCI_AUPLL_SDM_RSTB_UMSK)
		| (1U << CCI_AUPLL_SDM_RSTB_POS);
	sys_write32(tmp, CCI_BASE + CCI_AUDIO_PLL_CFG0_OFFSET);
	clock_control_bl61x_clock_at_least_us(8);
	tmp = sys_read32(CCI_BASE + CCI_AUDIO_PLL_CFG0_OFFSET);
	tmp = (tmp & CCI_AUPLL_SDM_RSTB_UMSK)
		| (0 << CCI_AUPLL_SDM_RSTB_POS);
	sys_write32(tmp, CCI_BASE + CCI_AUDIO_PLL_CFG0_OFFSET);
	clock_control_bl61x_clock_at_least_us(8);
	tmp = sys_read32(CCI_BASE + CCI_AUDIO_PLL_CFG0_OFFSET);
	tmp = (tmp & CCI_AUPLL_SDM_RSTB_UMSK)
		| (1U << CCI_AUPLL_SDM_RSTB_POS);
	sys_write32(tmp, CCI_BASE + CCI_AUDIO_PLL_CFG0_OFFSET);

	/* 'pll reset' */
	tmp = sys_read32(CCI_BASE + CCI_AUDIO_PLL_CFG0_OFFSET);
	tmp = (tmp & CCI_AUPLL_FBDV_RSTB_UMSK)
		| (1U << CCI_AUPLL_FBDV_RSTB_POS);
	sys_write32(tmp, CCI_BASE + CCI_AUDIO_PLL_CFG0_OFFSET);
	clock_control_bl61x_clock_at_least_us(8);
	tmp = sys_read32(CCI_BASE + CCI_AUDIO_PLL_CFG0_OFFSET);
	tmp = (tmp & CCI_AUPLL_FBDV_RSTB_UMSK)
		| (0 << CCI_AUPLL_FBDV_RSTB_POS);
	sys_write32(tmp, CCI_BASE + CCI_AUDIO_PLL_CFG0_OFFSET);
	clock_control_bl61x_clock_at_least_us(8);
	tmp = sys_read32(CCI_BASE + CCI_AUDIO_PLL_CFG0_OFFSET);
	tmp = (tmp & CCI_AUPLL_FBDV_RSTB_UMSK)
		| (1U << CCI_AUPLL_FBDV_RSTB_POS);
	sys_write32(tmp, CCI_BASE + CCI_AUDIO_PLL_CFG0_OFFSET);

	/* enable PLL outputs */
	tmp = sys_read32(CCI_BASE + CCI_AUDIO_PLL_CFG8_OFFSET);
	tmp |= CCI_AUPLL_EN_DIV1_MSK;
	tmp |= CCI_AUPLL_EN_DIV2_MSK;
	tmp |= CCI_AUPLL_EN_DIV2P5_MSK;
	tmp |= CCI_AUPLL_EN_DIV5_MSK;
	tmp |= CCI_AUPLL_EN_DIV6_MSK;
	sys_write32(tmp, CCI_BASE + CCI_AUDIO_PLL_CFG8_OFFSET);

	clock_control_bl61x_clock_at_least_us(50);
}

static void clock_control_bl61x_init_aupll(const bl61x_pll_config *const *config,
					   enum bl61x_clkid source, uint32_t crystal_id,
					   uint32_t top_frequency)
{
	uint32_t tmp;

	clock_control_bl61x_deinit_aupll();

	if (source == BL61X_CLKID_CLK_CRYSTAL) {
		clock_control_bl61x_set_aupll_source(1);
		clock_control_bl61x_init_aupll_setup(config[crystal_id], top_frequency);
	} else {
		clock_control_bl61x_set_aupll_source(0);
		clock_control_bl61x_init_aupll_setup(config[CRYSTAL_ID_FREQ_32000000],
						     top_frequency);
	}

	tmp = sys_read32(GLB_BASE + GLB_SYS_CFG0_OFFSET);
	tmp |= GLB_REG_PLL_EN_MSK;
	sys_write32(tmp, GLB_BASE + GLB_SYS_CFG0_OFFSET);

	clock_bflb_settle();
}

static void clock_control_bl61x_setup_aupll(const struct device *dev)
{
	struct clock_control_bl61x_data *data = dev->data;

	clock_control_bl61x_init_aupll(bl61x_aupll_configs, data->aupll.source,
				       data->crystal.id, data->aupll.top_frequency);

	clock_control_bl61x_ungate_pll(GLB_CGEN_TOP_AUPLL_DIV1_POS);
	clock_control_bl61x_ungate_pll(GLB_CGEN_TOP_AUPLL_DIV2_POS);
	clock_control_bl61x_ungate_pll(GLB_CGEN_PSRAMB_AUPLL_DIV1_POS);
	clock_control_bl61x_ungate_pll(GLB_CGEN_TOP_AUPLL_DIV6_POS);
	clock_control_bl61x_ungate_pll(GLB_CGEN_TOP_AUPLL_DIV5_POS);
}

static __bflb_critfunc void clock_control_bl61x_init_root_as_wifipll(const struct device *dev)
{
	struct clock_control_bl61x_data *data = dev->data;

	clock_control_bl61x_select_PLL(data->root.pll_select);

	/* 2T rom access goes here */

	if (data->wifipll.source == bl61x_clkid_clk_crystal) {
		clock_bflb_set_root_clock(BFLB_MAIN_CLOCK_PLL_XTAL);
	} else {
		clock_bflb_set_root_clock(BFLB_MAIN_CLOCK_PLL_RC32M);
	}
}

static __bflb_critfunc void clock_control_bl61x_init_root_as_aupll(const struct device *dev)
{
	struct clock_control_bl61x_data *data = dev->data;

	clock_control_bl61x_select_PLL(data->root.pll_select);

	if (data->aupll.source == bl61x_clkid_clk_crystal) {
		clock_bflb_set_root_clock(BFLB_MAIN_CLOCK_PLL_XTAL);
	} else {
		clock_bflb_set_root_clock(BFLB_MAIN_CLOCK_PLL_RC32M);
	}
}

static __bflb_critfunc void clock_control_bl61x_init_root_as_crystal(const struct device *dev)
{
	clock_bflb_set_root_clock(BFLB_MAIN_CLOCK_XTAL);
}

static __ramfunc void clock_control_bl61x_update_flash_clk(const struct device *dev,
							   const enum bl61x_clkid source,
							   bool final)
{
	struct clock_control_bl61x_data *data = dev->data;
	volatile uint32_t tmp;
	uint32_t clk;

	tmp = *(volatile uint32_t *)(GLB_BASE + GLB_SF_CFG0_OFFSET);
	tmp &= GLB_SF_CLK_DIV_UMSK;
	tmp &= GLB_SF_CLK_EN_UMSK;
	*(volatile uint32_t *)(GLB_BASE + GLB_SF_CFG0_OFFSET) = tmp;

	tmp = *(volatile uint32_t *)(GLB_BASE + GLB_SF_CFG0_OFFSET);
	tmp &= GLB_SF_CLK_SEL_UMSK;
	tmp &= GLB_SF_CLK_SEL2_UMSK;
	if (source == bl61x_clkid_clk_wifipll) {
		clk = clock_control_bl61x_get_hclk(dev);
		tmp |= 0U << GLB_SF_CLK_SEL_POS;
		tmp |= 0U << GLB_SF_CLK_SEL2_POS;
	} else if (source == bl61x_clkid_clk_crystal) {
		clk = clock_control_bl61x_get_xclk(dev);
		tmp |= 0U << GLB_SF_CLK_SEL_POS;
		tmp |= 1U << GLB_SF_CLK_SEL2_POS;
	} else {
		clk = clock_control_bl61x_get_bclk(dev);
		/* If using RC32M or BCLK, use BCLK */
		tmp |= 2U << GLB_SF_CLK_SEL_POS;
	}

	/* If flash controller will manage flash, set to standard speed
	 * and let it set the divider.
	 */
	if (IS_ENABLED(CONFIG_SOC_FLASH_BFLB) || !final) {
		clk = DIV_ROUND_CLOSEST(clk, BL61X_TARGET_BASIC_CLOCK);
		tmp |= clamp(clk - 1, 0x0, 0x7) << GLB_SF_CLK_DIV_POS;
	} else {
		tmp |= (data->flashclk.divider - 1) << GLB_SF_CLK_DIV_POS;
	}

	*(volatile uint32_t *)(GLB_BASE + GLB_SF_CFG0_OFFSET) = tmp;

	tmp = *(volatile uint32_t *)(GLB_BASE + GLB_SF_CFG0_OFFSET);
	tmp |= GLB_SF_CLK_EN_MSK;
	*(volatile uint32_t *)(GLB_BASE + GLB_SF_CFG0_OFFSET) = tmp;

	clock_bflb_settle();
}

static int clock_control_bl61x_clock_trim_32K(void)
{
	uint32_t tmp;
	int err;
	uint32_t trim, trim_parity;
	const struct device *efuse = DEVICE_DT_GET_ONE(bflb_efuse);

	err = otp_read(efuse, EFUSE_RC32K_TRIM_OFFSET, &trim, sizeof(uint32_t));
	if (err < 0) {
		LOG_ERR("Error: Couldn't read efuses: err: %d.\n", err);
		return err;
	}
	if (!((trim >> EFUSE_RC32K_TRIM_EN_POS) & 1)) {
		LOG_ERR("RC32K trim disabled!");
		return -EINVAL;
	}

	trim_parity = (trim >> EFUSE_RC32K_TRIM_PARITY_POS) & 1;
	trim = (trim & EFUSE_RC32K_TRIM_MSK) >> EFUSE_RC32K_TRIM_POS;

	if (trim_parity != (POPCOUNT(trim) & 1)) {
		LOG_ERR("Bad trim parity");
		return -EINVAL;
	}

	tmp = sys_read32(HBN_BASE + HBN_RC32K_CTRL0_OFFSET);
	tmp |= HBN_RC32K_EXT_CODE_EN_MSK;
	tmp = (tmp & HBN_RC32K_CODE_FR_EXT_UMSK) | trim << HBN_RC32K_CODE_FR_EXT_POS;
	sys_write32(tmp, HBN_BASE + HBN_RC32K_CTRL0_OFFSET);

	clock_bflb_settle();

	return 0;
}

static int clock_control_bl61x_update_f32k(const struct device *dev)
{
	struct clock_control_bl61x_data *data = dev->data;
	uint32_t tmp, tmpold;
	int ret;

	if (data->f32k.source != bl61x_clkid_clk_xtal32k
		&& data->f32k.source != bl61x_clkid_clk_rc32k) {
		return -EINVAL;
	}

	/* Reset to RC32K for safety */
	clock_control_bl61x_set_f32k_src(0);

	if (data->f32k.xtal_enabled) {
		/* Ensure XTAL32K muxing is enabled */
		tmp = sys_read32(HBN_BASE + HBN_PAD_CTRL_0_OFFSET);
		tmp |= (0x3 << HBN_REG_EN_AON_CTRL_GPIO_POS);
		sys_write32(tmp, HBN_BASE + HBN_PAD_CTRL_0_OFFSET);

		/* Disable HBN pull up */
		tmp = sys_read32(HBN_BASE + HBN_IRQ_MODE_OFFSET);
		tmp &= HBN_REG_EN_HW_PU_PD_UMSK;
		sys_write32(tmp, HBN_BASE + HBN_IRQ_MODE_OFFSET);

		tmp = sys_read32(HBN_BASE + HBN_XTAL32K_OFFSET);
		tmpold = tmp;
		tmp &= HBN_XTAL32K_HIZ_EN_UMSK;
		tmp &= HBN_XTAL32K_INV_STRE_UMSK;
		tmp &= HBN_XTAL32K_REG_UMSK;
		/* Always 3 */
		tmp |= 3U << HBN_XTAL32K_INV_STRE_POS;
		tmp |= 3U << HBN_XTAL32K_REG_POS;
		tmp |= HBN_PU_XTAL32K_MSK;
		tmp |= HBN_PU_XTAL32K_BUF_MSK;
		if (tmpold != tmp) {
			sys_write32(tmp, HBN_BASE + HBN_XTAL32K_OFFSET);
			clock_control_bl61x_clock_at_least_us(1000);
		}
	} else {
		tmp = sys_read32(HBN_BASE + HBN_XTAL32K_OFFSET);
		tmp |= HBN_XTAL32K_HIZ_EN_MSK;
		tmp &= HBN_PU_XTAL32K_UMSK;
		tmp &= HBN_PU_XTAL32K_BUF_UMSK;
		sys_write32(tmp, HBN_BASE + HBN_XTAL32K_OFFSET);
	}

	if (data->f32k.source == bl61x_clkid_clk_rc32k) {
		ret = clock_control_bl61x_clock_trim_32K();
		if (ret < 0) {
			return ret;
		}
		clock_control_bl61x_set_f32k_src(0);
	} else {
		clock_control_bl61x_set_f32k_src(1);
	}

	return 0;
}

static __bflb_critfunc int clock_control_bl61x_update_clocks(const struct device *dev)
{
	struct clock_control_bl61x_data *data = dev->data;
	uint32_t tmp;
	int ret;

	/* make sure all clocks are enabled */
	tmp = sys_read32(GLB_BASE + GLB_SYS_CFG0_OFFSET);
	tmp = (tmp & GLB_REG_BCLK_EN_UMSK) | (1U << GLB_REG_BCLK_EN_POS);
	tmp = (tmp & GLB_REG_HCLK_EN_UMSK) | (1U << GLB_REG_HCLK_EN_POS);
	tmp = (tmp & GLB_REG_FCLK_EN_UMSK) | (1U << GLB_REG_FCLK_EN_POS);
	sys_write32(tmp, GLB_BASE + GLB_SYS_CFG0_OFFSET);

	/* set root clock to internal 32MHz Oscillator as failsafe */
	clock_bflb_set_root_clock(BFLB_MAIN_CLOCK_RC32M);
	if (clock_bflb_set_root_clock_dividers(0, 0) != 0) {
		return -EIO;
	}

	clock_control_bl61x_update_flash_clk(dev, bl61x_clkid_clk_rc32m, false);

	ret = clock_control_bl61x_update_f32k(dev);
	if (ret < 0) {
		return ret;
	}

	if (data->crystal.enabled) {
		if (clock_control_bl61x_init_crystal(data->crystal.capcode_in,
						     data->crystal.capcode_out) < 0) {
			return -EIO;
		}
	} else {
		clock_control_bl61x_deinit_crystal();
	}

	ret = clock_bflb_set_root_clock_dividers(data->root.divider - 1, data->bclk.divider - 1);
	if (ret < 0) {
		return ret;
	}

	clock_control_bl61x_gate_pll(GLB_CGEN_TOP_AUPLL_DIV1_POS);
	clock_control_bl61x_gate_pll(GLB_CGEN_TOP_AUPLL_DIV2_POS);
	clock_control_bl61x_gate_pll(GLB_CGEN_TOP_WIFIPLL_320M_POS);
	clock_control_bl61x_gate_pll(GLB_CGEN_TOP_WIFIPLL_240M_POS);
	clock_control_bl61x_gate_pll(GLB_CGEN_PSRAMB_AUPLL_DIV1_POS);
	clock_control_bl61x_gate_pll(GLB_CGEN_PSRAMB_WIFIPLL_320M_POS);
	clock_control_bl61x_gate_pll(GLB_CGEN_TOP_AUPLL_DIV6_POS);
	clock_control_bl61x_gate_pll(GLB_CGEN_TOP_AUPLL_DIV5_POS);
	clock_control_bl61x_gate_pll(GLB_CGEN_ISP_AUPLL_DIV6_POS);
	clock_control_bl61x_gate_pll(GLB_CGEN_ISP_AUPLL_DIV5_POS);
	clock_control_bl61x_gate_pll(GLB_CGEN_ISP_WIFIPLL_80M_POS);

	if (data->wifipll.enabled) {
		clock_control_bl61x_setup_wifipll(dev);
	} else {
		clock_control_bl61x_deinit_wifipll();
	}

	if (data->aupll.enabled) {
		clock_control_bl61x_setup_aupll(dev);
	} else {
		clock_control_bl61x_deinit_aupll();
	}

	if (data->root.source == bl61x_clkid_clk_wifipll) {
		if (!data->wifipll.enabled) {
			return -EINVAL;
		}
		clock_control_bl61x_init_root_as_wifipll(dev);
	} else if (data->root.source == bl61x_clkid_clk_aupll) {
		if (!data->aupll.enabled) {
			return -EINVAL;
		}
		clock_control_bl61x_init_root_as_aupll(dev);
	} else if (data->root.source == bl61x_clkid_clk_crystal) {
		if (!data->crystal.enabled) {
			return -EINVAL;
		}
		clock_control_bl61x_init_root_as_crystal(dev);
	} else {
		/* Root clock already setup as RC32M */
	}

	clock_control_bl61x_update_flash_clk(dev, data->flashclk.source, true);

	ret = clock_control_bl61x_clock_trim_32M();
	if (ret < 0) {
		return ret;
	}
	clock_control_bl61x_set_machine_timer_clock(
		1, 0, clock_control_bl61x_mtimer_get_xclk_src_div(dev));

	clock_bflb_settle();

	return ret;
}

static void clock_control_bl61x_uart_set_clock_enable(bool enable)
{
	uint32_t tmp;

	tmp = sys_read32(GLB_BASE + GLB_UART_CFG0_OFFSET);
	if (enable) {
		tmp = (tmp & GLB_UART_CLK_EN_UMSK) | (1U << GLB_UART_CLK_EN_POS);
	} else {
		tmp = (tmp & GLB_UART_CLK_EN_UMSK) | (0U << GLB_UART_CLK_EN_POS);
	}
	sys_write32(tmp, GLB_BASE + GLB_UART_CFG0_OFFSET);
}

/* Clock:
 * BCLK: 0
 * 160 Mhz PLL: 1
 * XCLK: 2
 */
static void clock_control_bl61x_uart_set_clock(bool enable, uint32_t source_clock, uint32_t divider)
{
	uint32_t tmp;

	if (divider > 0x7) {
		divider = 0x7;
	}
	if (source_clock > 2) {
		source_clock = 2;
	}
	/* disable uart clock */
	clock_control_bl61x_uart_set_clock_enable(false);


	tmp = sys_read32(GLB_BASE + GLB_UART_CFG0_OFFSET);
	tmp = (tmp & GLB_UART_CLK_DIV_UMSK) | (divider << GLB_UART_CLK_DIV_POS);
	sys_write32(tmp, GLB_BASE + GLB_UART_CFG0_OFFSET);

	tmp = sys_read32(HBN_BASE + HBN_GLB_OFFSET);
	if (source_clock < 2) {
		tmp = (tmp & HBN_UART_CLK_SEL_UMSK) | (source_clock << HBN_UART_CLK_SEL_POS);
		tmp = (tmp & HBN_UART_CLK_SEL2_UMSK) | (0U << HBN_UART_CLK_SEL2_POS);
	} else {
		tmp = (tmp & HBN_UART_CLK_SEL_UMSK) | (0U << HBN_UART_CLK_SEL_POS);
		tmp = (tmp & HBN_UART_CLK_SEL2_UMSK) | (1U << HBN_UART_CLK_SEL2_POS);
	}
	sys_write32(tmp, HBN_BASE + HBN_GLB_OFFSET);

	clock_control_bl61x_uart_set_clock_enable(enable);
}

/* Leave only minimal peripherals on */
static void clock_control_bl61x_gate_all_peripherals(void)
{
	uint32_t tmp = 0;

	/* Enable CPU clock routing */
	tmp |= (1U << 0);
	/* Enable SEC clock routing */
	tmp |= (1U << 2);
	sys_write32(tmp, GLB_BASE + GLB_CGEN_CFG0_OFFSET);

	tmp = 0;
	/* Enable SEC clock routing */
	tmp |= (1U << 3);
	tmp |= (1U << 4);
	/* Enable EF CTRL (Efuses) clock routing */
	tmp |= (1U << 7);
	/* Enable SF CTRL (Flash) clock routing */
	tmp |= (1U << 11);
	/* enable UART0 clock routing (in case of log during init) */
	tmp |= (1U << 16);
	sys_write32(tmp, GLB_BASE + GLB_CGEN_CFG1_OFFSET);

	tmp = 0;
	sys_write32(tmp, GLB_BASE + GLB_CGEN_CFG2_OFFSET);

	/* CFG3 is left alone and set when updating root as bootrom typically boots to PLL */
}

/* Simple function to enable all peripherals for now */
static void clock_control_bl61x_peripheral_clock_init(void)
{
	uint32_t regval;

	regval = sys_read32(GLB_BASE + GLB_CGEN_CFG0_OFFSET);
	/* Enable DMA clock routing */
	regval |= (1U << 3);
	sys_write32(regval, GLB_BASE + GLB_CGEN_CFG0_OFFSET);

	regval = sys_read32(GLB_BASE + GLB_CGEN_CFG1_OFFSET);
	/* Enable WO clock routing */
	regval |= (1U << 0);
	/* enable ADC / GPIP clock routing */
	regval |= (1U << 2);
	/* enable SEC clock routing */
	regval |= (1U << 3);
	regval |= (1U << 4);
	/* enable DMA clock routing */
	regval |= (1U << 12);
	/* enable USB clock routing */
	regval |= (1U << 13);
	/* enable UART0 clock routing */
	regval |= (1U << 16);
	/* enable UART1 clock routing */
	regval |= (1U << 17);
	/* enable SPI0 clock routing */
	regval |= (1U << 18);
	/* enable I2C0 clock routing */
	regval |= (1U << 19);
	/* enable PWM clock routing */
	regval |= (1U << 20);
	/* enable Timers clock routing */
	regval |= (1U << 21);
	/* enable IR clock routing */
	regval |= (1U << 22);
	/* enable DBI clock routing */
	regval |= (1U << 24);
	/* enable I2C1 clock routing */
	regval |= (1U << 25);
	sys_write32(regval, GLB_BASE + GLB_CGEN_CFG1_OFFSET);

	regval = sys_read32(GLB_BASE + GLB_CGEN_CFG2_OFFSET);
	/* enable PSRAM clock routing */
	regval |= (1U << 18);
	/* enable SDH clock routing */
	regval |= (1 << 22);
	sys_write32(regval, GLB_BASE + GLB_CGEN_CFG2_OFFSET);

	/*
	 * BCLK / 4 = 20 MHz. Must divide evenly into standard CAN bitrates:
	 * the BL61x CAN controller core clock is the UART clock / 2.
	 */
	clock_control_bl61x_uart_set_clock(true, 0, 3);
}

static int clock_control_bl61x_on(const struct device *dev, clock_control_subsys_t sys)
{
	struct clock_control_bl61x_data *data = dev->data;
	int ret = -EINVAL;
	uint32_t key;
	enum bl61x_clkid oldroot;

	key = irq_lock();

	if ((enum bl61x_clkid)sys == bl61x_clkid_clk_crystal) {
		if (data->crystal.enabled) {
			ret = 0;
		} else {
			data->crystal.enabled = true;
			ret = clock_control_bl61x_update_clocks(dev);
			if (ret < 0) {
				data->crystal.enabled = false;
			}
		}
	} else if ((enum bl61x_clkid)sys == bl61x_clkid_clk_wifipll) {
		if (data->wifipll.enabled) {
			ret = 0;
		} else {
			data->wifipll.enabled = true;
			ret = clock_control_bl61x_update_clocks(dev);
			if (ret < 0) {
				data->wifipll.enabled = false;
			}
		}
	} else if ((enum bl61x_clkid)sys == bl61x_clkid_clk_aupll) {
		if (data->aupll.enabled) {
			ret = 0;
		} else {
			data->aupll.enabled = true;
			ret = clock_control_bl61x_update_clocks(dev);
			if (ret < 0) {
				data->aupll.enabled = false;
			}
		}
	} else if ((int)sys == BFLB_FORCE_ROOT_RC32M) {
		if (data->root.source == bl61x_clkid_clk_rc32m) {
			ret = 0;
		} else {
			/* Cannot fail to set root to rc32m */
			data->root.source = bl61x_clkid_clk_rc32m;
			ret = clock_control_bl61x_update_clocks(dev);
		}
	} else if ((int)sys == BFLB_FORCE_ROOT_CRYSTAL) {
		if (data->root.source == bl61x_clkid_clk_crystal) {
			ret = 0;
		} else {
			oldroot = data->root.source;
			data->root.source = bl61x_clkid_clk_crystal;
			ret = clock_control_bl61x_update_clocks(dev);
			if (ret < 0) {
				data->root.source = oldroot;
			}
		}
	} else if ((int)sys == BFLB_FORCE_ROOT_PLL) {
		if (data->root.source == bl61x_clkid_clk_wifipll) {
			ret = 0;
		} else {
			oldroot = data->root.source;
			data->root.source = bl61x_clkid_clk_wifipll;
			ret = clock_control_bl61x_update_clocks(dev);
			if (ret < 0) {
				data->root.source = oldroot;
			}
		}
	}

	irq_unlock(key);
	return ret;
}

static int clock_control_bl61x_off(const struct device *dev, clock_control_subsys_t sys)
{
	struct clock_control_bl61x_data *data = dev->data;
	int ret = -EINVAL;
	uint32_t key;

	key = irq_lock();

	if ((enum bl61x_clkid)sys == bl61x_clkid_clk_crystal) {
		if (!data->crystal.enabled) {
			ret = 0;
		} else {
			data->crystal.enabled = false;
			ret = clock_control_bl61x_update_clocks(dev);
			if (ret < 0) {
				data->crystal.enabled = true;
			}
		}
	} else if ((enum bl61x_clkid)sys == bl61x_clkid_clk_wifipll) {
		if (!data->wifipll.enabled) {
			ret = 0;
		} else {
			data->wifipll.enabled = false;
			ret = clock_control_bl61x_update_clocks(dev);
			if (ret < 0) {
				data->wifipll.enabled = true;
			}
		}
	} else if ((enum bl61x_clkid)sys == bl61x_clkid_clk_aupll) {
		if (!data->aupll.enabled) {
			ret = 0;
		} else {
			data->aupll.enabled = false;
			ret = clock_control_bl61x_update_clocks(dev);
			if (ret < 0) {
				data->aupll.enabled = true;
			}
		}
	}

	irq_unlock(key);
	return ret;
}

static enum clock_control_status clock_control_bl61x_get_status(const struct device *dev,
								   clock_control_subsys_t sys)
{
	struct clock_control_bl61x_data *data = dev->data;

	if ((enum bl61x_clkid)sys == bl61x_clkid_clk_root) {
		return CLOCK_CONTROL_STATUS_ON;
	} else if ((enum bl61x_clkid)sys == bl61x_clkid_clk_bclk) {
		return CLOCK_CONTROL_STATUS_ON;
	} else if ((enum bl61x_clkid)sys == bl61x_clkid_clk_crystal) {
		if (data->crystal.enabled) {
			return CLOCK_CONTROL_STATUS_ON;
		} else {
			return CLOCK_CONTROL_STATUS_OFF;
		}
	} else if ((enum bl61x_clkid)sys == bl61x_clkid_clk_rc32m) {
		return CLOCK_CONTROL_STATUS_ON;
	} else if ((enum bl61x_clkid)sys == bl61x_clkid_clk_wifipll) {
		if (data->wifipll.enabled) {
			return CLOCK_CONTROL_STATUS_ON;
		} else {
			return CLOCK_CONTROL_STATUS_OFF;
		}
	} else if ((enum bl61x_clkid)sys == bl61x_clkid_clk_aupll) {
		if (data->aupll.enabled) {
			return CLOCK_CONTROL_STATUS_ON;
		} else {
			return CLOCK_CONTROL_STATUS_OFF;
		}
	}
	return -EINVAL;
}

static int clock_control_bl61x_get_rate(const struct device *dev, clock_control_subsys_t sys,
					   uint32_t *rate)
{
	struct clock_control_bl61x_data *data = dev->data;

	if ((enum bl61x_clkid)sys == bl61x_clkid_clk_root) {
		*rate = clock_control_bl61x_get_hclk(dev);
	} else if  ((enum bl61x_clkid)sys == bl61x_clkid_clk_bclk) {
		*rate = clock_control_bl61x_get_bclk(dev);
	} else if  ((enum bl61x_clkid)sys == bl61x_clkid_clk_crystal) {
		*rate = CRYSTAL_FREQ;
	} else if  ((enum bl61x_clkid)sys == bl61x_clkid_clk_160mux) {
		if (data->wifipll.enabled || data->aupll.enabled) {
			*rate = clock_control_bl61x_get_160m(dev);
		} else {
			return -EINVAL;
		}
	} else if  ((enum bl61x_clkid)sys == bl61x_clkid_clk_rc32m) {
		*rate = BFLB_RC32M_FREQUENCY;
	} else {
		return -EINVAL;
	}
	return 0;
}

static int clock_control_bl61x_init(const struct device *dev)
{
	int ret;
	uint32_t key;

	key = irq_lock();

	clock_control_bl61x_gate_all_peripherals();

	ret = clock_control_bl61x_update_clocks(dev);
	if (ret < 0) {
		irq_unlock(key);
		return ret;
	}

	clock_control_bl61x_peripheral_clock_init();

	clock_bflb_settle();

	irq_unlock(key);

	return 0;
}

static DEVICE_API(clock_control, clock_control_bl61x_api) = {
	.on = clock_control_bl61x_on,
	.off = clock_control_bl61x_off,
	.get_rate = clock_control_bl61x_get_rate,
	.get_status = clock_control_bl61x_get_status,
};

static struct clock_control_bl61x_data clock_control_bl61x_data_ = {
	.crystal = {
		.enabled = DT_NODE_HAS_STATUS_OKAY(DT_INST_CLOCKS_CTLR_BY_NAME(0, crystal)),
		.id = CRYSTAL_FREQ_TO_ID(CRYSTAL_FREQ),
		.capcode_in = DT_PROP_OR(DT_INST_CLOCKS_CTLR_BY_NAME(0, crystal),
					 capcode_in, CRYSTAL_CAPCODE_UNSET),
		.capcode_out = DT_PROP_OR(DT_INST_CLOCKS_CTLR_BY_NAME(0, crystal),
					  capcode_out, CRYSTAL_CAPCODE_UNSET),
	},

	.root = {
#if CLK_SRC_IS(root, wifipll_top)
		.pll_select = DT_CLOCKS_CELL(DT_INST_CLOCKS_CTLR_BY_NAME(0, root), select),
		.source = bl61x_clkid_clk_wifipll,
#elif CLK_SRC_IS(root, aupll_top)
		.pll_select = DT_CLOCKS_CELL(DT_INST_CLOCKS_CTLR_BY_NAME(0, root), select),
		.source = bl61x_clkid_clk_aupll,
#elif CLK_SRC_IS(root, crystal)
		.source = bl61x_clkid_clk_crystal,
#else
		.source = bl61x_clkid_clk_rc32m,
#endif
		.divider = DT_PROP(DT_INST_CLOCKS_CTLR_BY_NAME(0, root), divider),
	},

	.wifipll = {
#if CLK_SRC_IS(wifipll_top, crystal)
		.source = bl61x_clkid_clk_crystal,
#else
		.source = bl61x_clkid_clk_rc32m,
#endif
		.top_frequency = DT_PROP(DT_INST_CLOCKS_CTLR_BY_NAME(0, wifipll_top),
					 top_frequency),
		.enabled = DT_NODE_HAS_STATUS_OKAY(DT_INST_CLOCKS_CTLR_BY_NAME(0, wifipll_top)),
	},

	.aupll = {
#if CLK_SRC_IS(aupll_top, crystal)
		.source = bl61x_clkid_clk_crystal,
#else
		.source = bl61x_clkid_clk_rc32m,
#endif
		.top_frequency = DT_PROP(DT_INST_CLOCKS_CTLR_BY_NAME(0, aupll_top),
					 top_frequency),
		.enabled = DT_NODE_HAS_STATUS_OKAY(DT_INST_CLOCKS_CTLR_BY_NAME(0, aupll_top)),
	},

	.bclk = {
		.divider = DT_PROP(DT_INST_CLOCKS_CTLR_BY_NAME(0, bclk), divider),
	},

	.flashclk = {
#if CLK_SRC_IS(flash, crystal)
		.source = bl61x_clkid_clk_crystal,
#elif CLK_SRC_IS(flash, bclk)
		.source = bl61x_clkid_clk_bclk,
#elif CLK_SRC_IS(flash, wifipll_top)
		.source = bl61x_clkid_clk_wifipll,
#elif CLK_SRC_IS(flash, aupll_top)
		.source = bl61x_clkid_clk_aupll,
#else
		.source = bl61x_clkid_clk_rc32m,
#endif
		.divider = DT_PROP(DT_INST_CLOCKS_CTLR_BY_NAME(0, flash), divider),
	},

	.f32k = {
#if CLK_SRC_IS(f32k, xtal32k)
		.source = bl61x_clkid_clk_xtal32k,
#else
		.source = bl61x_clkid_clk_rc32k,
#endif
		.xtal_enabled = DT_NODE_HAS_STATUS_OKAY(DT_INST_CLOCKS_CTLR_BY_NAME(0, xtal32k)),
	},
};

BUILD_ASSERT((CLK_SRC_IS(aupll_top, crystal)
	|| CLK_SRC_IS(wifipll_top, crystal)
	|| CLK_SRC_IS(root, crystal)
	) ? DT_NODE_HAS_STATUS_OKAY(DT_INST_CLOCKS_CTLR_BY_NAME(0, crystal)) : 1,
	     "Crystal must be enabled to use it");

BUILD_ASSERT((CLK_SRC_IS(root, wifipll_top)
	|| CLK_SRC_IS(flash, wifipll_top)
	) ? DT_NODE_HAS_STATUS_OKAY(DT_INST_CLOCKS_CTLR_BY_NAME(0, wifipll_top)) : 1,
	     "Wifi PLL must be enabled to use it");

BUILD_ASSERT((CLK_SRC_IS(root, aupll_top)
	|| CLK_SRC_IS(flash, aupll_top)
	) ? DT_NODE_HAS_STATUS_OKAY(DT_INST_CLOCKS_CTLR_BY_NAME(0, aupll_top)) : 1,
	     "Audio PLL must be enabled to use it");

BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(DT_INST_CLOCKS_CTLR_BY_NAME(0, rc32m)), "RC32M is always on");
BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(DT_INST_CLOCKS_CTLR_BY_NAME(0, rc32k)), "RC32K is always on");

BUILD_ASSERT(CLK_SRC_IS(f32k, xtal32k)
	? DT_NODE_HAS_STATUS_OKAY(DT_INST_CLOCKS_CTLR_BY_NAME(0, xtal32k)) : 1,
	"XTAL32K must be enabled to use it");

BUILD_ASSERT(DT_PROP(DT_INST_CLOCKS_CTLR_BY_NAME(0, rc32m),
		     clock_frequency) == BFLB_RC32M_FREQUENCY, "RC32M must be 32M");

BUILD_ASSERT(TARGET_TIMEBASE_FREQ > KHZ(40)
	     && TARGET_TIMEBASE_FREQ <=
	     (CRYSTAL_FREQ > BFLB_RC32M_FREQUENCY ? CRYSTAL_FREQ : BFLB_RC32M_FREQUENCY),
	     "Timebase frequency should be greater than 40 KHz and <= than the fastest XCLK");

BUILD_ASSERT(DT_PROP_OR(DT_INST_CLOCKS_CTLR_BY_NAME(0, crystal), capcode_in, 0)
	     < BIT(AON_XTAL_CAPCODE_IN_AON_LEN)
	     && DT_PROP_OR(DT_INST_CLOCKS_CTLR_BY_NAME(0, crystal), capcode_out, 0)
	     < BIT(AON_XTAL_CAPCODE_OUT_AON_LEN),
	     "Crystal capcodes are 0-63 on BL61x");

DEVICE_DT_INST_DEFINE(0, clock_control_bl61x_init, NULL, &clock_control_bl61x_data_, NULL,
		      PRE_KERNEL_1, CONFIG_CLOCK_CONTROL_INIT_PRIORITY,
		      &clock_control_bl61x_api);
