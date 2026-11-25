/*
 * Copyright (c) 2026 Microchip Technology Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Microchip LVDSC (LVDS controller), group g1: serializes the XLCDC output
 * for an LVDS panel.
 */

#define DT_DRV_COMPAT microchip_lvdsc_g1_display

#include <soc.h>
#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/mchp_sam_pmc.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(display_mchp_lvdsc_g1, CONFIG_DISPLAY_LOG_LEVEL);

/*
 * Bound on the wait for LVDSC_SR.CS = 0 ("LVDSC_CFGR and LVDSC_UCBR can be
 * modified", DS60001851E) after the serializer is disabled. The data sheet
 * gives no time for it.
 */
#define LVDSC_STOP_TIMEOUT_US 10000U

struct lvdsc_config {
	lvdsc_registers_t *regs;
	const struct device *pmc;
	struct sam_clk_cfg periph_clk;
	/* LCDC_PIXSIZE: 18-bit input (dpi-input-type "18-bit"), else 24-bit */
	bool pixsize_18;
	/* DC_BAL: DC-balanced coding (dc-mode "balanced") */
	bool dc_balanced;
	/* MAPPING: JEIDA bit mapping (mapping "jeida"), else VESA; unbalanced only */
	bool jeida;
	uint8_t lane_a3_bit;
	uint8_t dc_bias;
	uint8_t pre_emphasis_clk;
	uint8_t pre_emphasis_a0;
	uint8_t pre_emphasis_a1;
	uint8_t pre_emphasis_a2;
	uint8_t pre_emphasis_a3;
};

/* The link as the devicetree gives it, set up as a bootloader may have left it. */
static bool lvdsc_matches(const struct lvdsc_config *cfg, uint32_t cfgr, uint32_t ucbr,
			  uint32_t acr)
{
	lvdsc_registers_t *regs = cfg->regs;
	enum clock_control_status clk;

	clk = clock_control_get_status(cfg->pmc, (clock_control_subsys_t)&cfg->periph_clk);
	if (clk != CLOCK_CONTROL_STATUS_ON) {
		return false;
	}

	return (regs->LVDSC_CFGR == cfgr) && (regs->LVDSC_UCBR == ucbr) && (regs->LVDSC_ACR == acr);
}

static int mchp_lvdsc_g1_init(const struct device *dev)
{
	const struct lvdsc_config *cfg = dev->config;
	lvdsc_registers_t *regs = cfg->regs;
	uint32_t cfgr;
	uint32_t ucbr;
	uint32_t acr;
	int ret;

	cfgr = LVDSC_CFGR_LCDC_PIXSIZE(cfg->pixsize_18 ? 1U : 0U) |
	       LVDSC_CFGR_DC_BAL(cfg->dc_balanced ? 1U : 0U);
	if (!cfg->dc_balanced) {
		cfgr |= LVDSC_CFGR_MAPPING(cfg->jeida ? 1U : 0U);
	}
	ucbr = LVDSC_UCBR_RESA3(cfg->lane_a3_bit);
	acr = LVDSC_ACR_DCBIAS(cfg->dc_bias) | LVDSC_ACR_PREEMP_A0(cfg->pre_emphasis_a0) |
	      LVDSC_ACR_PREEMP_A1(cfg->pre_emphasis_a1) |
	      LVDSC_ACR_PREEMP_A2(cfg->pre_emphasis_a2) |
	      LVDSC_ACR_PREEMP_A3(cfg->pre_emphasis_a3) |
	      LVDSC_ACR_PREEMP_CLK1(cfg->pre_emphasis_clk);

	/*
	 * Already configured as here (by the bootloader): never stop it, a panel
	 * smears its image when the link drops. Its enable cannot be read back
	 * (LVDSC_CR is write-only), so assert it.
	 */
	if (IS_ENABLED(CONFIG_DISPLAY_MCHP_XLCDC_G1_BOOT_HANDOVER) &&
	    lvdsc_matches(cfg, cfgr, ucbr, acr)) {
		regs->LVDSC_CR = LVDSC_CR_SER_EN_Msk;
		LOG_DBG("Kept as the bootloader left it");

		return 0;
	}

	ret = clock_control_on(cfg->pmc, (clock_control_subsys_t)&cfg->periph_clk);
	if (ret != 0) {
		LOG_ERR("LVDSC clock on: %d", ret);

		return ret;
	}

	/* LVDSC_CFGR and LVDSC_UCBR change only once LVDSC_SR.CS reads 0. */
	regs->LVDSC_CR = 0U;
	if (!WAIT_FOR((regs->LVDSC_SR & LVDSC_SR_CS_Msk) == 0U, LVDSC_STOP_TIMEOUT_US,
		      k_busy_wait(1))) {
		LOG_ERR("LVDS serializer does not stop");

		return -ETIMEDOUT;
	}

	regs->LVDSC_CFGR = cfgr;
	regs->LVDSC_UCBR = ucbr;
	regs->LVDSC_ACR = acr;
	regs->LVDSC_CR = LVDSC_CR_SER_EN_Msk;

	LOG_DBG("%s input, DC-%s, %s mapping", cfg->pixsize_18 ? "18-bit" : "24-bit",
		cfg->dc_balanced ? "balanced" : "unbalanced", cfg->jeida ? "JEIDA" : "VESA");

	return 0;
}

/*
 * Devicetree enum indexes: dpi-input-type "24-bit" 0, "18-bit" 1; dc-mode
 * "unbalanced" 0, "balanced" 1; mapping "vesa" 0, "jeida" 1. Properties
 * with a binding default always resolve, so there is no fallback here.
 */
#define MCHP_LVDSC_G1_INIT(inst)                                                                   \
	static const struct lvdsc_config lvdsc_config_##inst = {                                   \
		.regs = (lvdsc_registers_t *)DT_INST_REG_ADDR(inst),                               \
		.pmc = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(inst)),                                   \
		.periph_clk = SAM_DT_INST_CLOCK_PMC_CFG(inst),                                     \
		.pixsize_18 = DT_INST_ENUM_IDX(inst, dpi_input_type) == 1,                         \
		.dc_balanced = DT_INST_ENUM_IDX(inst, dc_mode) == 1,                               \
		.jeida = DT_INST_ENUM_IDX(inst, mapping) == 1,                                     \
		.lane_a3_bit = DT_INST_PROP(inst, lane_a3_bit),                                    \
		.dc_bias = DT_INST_PROP(inst, dc_bias),                                            \
		.pre_emphasis_clk = DT_INST_PROP(inst, pre_emphasis_clk),                          \
		.pre_emphasis_a0 = DT_INST_PROP(inst, pre_emphasis_a0),                            \
		.pre_emphasis_a1 = DT_INST_PROP(inst, pre_emphasis_a1),                            \
		.pre_emphasis_a2 = DT_INST_PROP(inst, pre_emphasis_a2),                            \
		.pre_emphasis_a3 = DT_INST_PROP(inst, pre_emphasis_a3),                            \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(inst, mchp_lvdsc_g1_init, NULL, NULL, &lvdsc_config_##inst,          \
			      POST_KERNEL, CONFIG_DISPLAY_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(MCHP_LVDSC_G1_INIT)
