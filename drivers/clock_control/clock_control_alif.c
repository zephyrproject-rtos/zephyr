/*
 * Copyright (c) 2025 Alif Semiconductor
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Clock control driver for Alif Semiconductor SoCs
 *
 * This driver provides clock control for Alif Semiconductor SoC families.
 */

#define DT_DRV_COMPAT alif_clockctrl

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/devicetree.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/dt-bindings/clock/alif-clocks-common.h>
#if defined(CONFIG_SOC_FAMILY_BALLETTO)
#include <zephyr/dt-bindings/clock/alif-balletto-clocks.h>
#else
#include <zephyr/dt-bindings/clock/alif-ensemble-clocks.h>
#endif

LOG_MODULE_REGISTER(alif_clock_control, CONFIG_CLOCK_CONTROL_LOG_LEVEL);

#define DEV_CFG(dev)  ((const struct alif_clock_control_config *)(dev)->config)
#define DEV_DATA(dev) ((struct alif_clock_control_data *)(dev)->data)

/* Clock Enable Register */
#define CGU_CLK_ENA 0x14

/**
 * @brief Alif clock controller data structure
 */
struct alif_clock_control_data {
	DEVICE_MMIO_NAMED_RAM(cgu);
	DEVICE_MMIO_NAMED_RAM(clkctl_per_mst);
	DEVICE_MMIO_NAMED_RAM(clkctl_per_slv);
	DEVICE_MMIO_NAMED_RAM(aon);
	DEVICE_MMIO_NAMED_RAM(vbat);
	DEVICE_MMIO_NAMED_RAM(m55he_cfg);
	/* m55hp_cfg is optional, see m55hp_cfg_phys in the config struct */
	mm_reg_t m55hp_cfg;
};

/**
 * @brief Alif clock controller configuration structure
 */
struct alif_clock_control_config {
	DEVICE_MMIO_NAMED_ROM(cgu);
	DEVICE_MMIO_NAMED_ROM(clkctl_per_mst);
	DEVICE_MMIO_NAMED_ROM(clkctl_per_slv);
	DEVICE_MMIO_NAMED_ROM(aon);
	DEVICE_MMIO_NAMED_ROM(vbat);
	DEVICE_MMIO_NAMED_ROM(m55he_cfg);
	/*
	 * m55hp_cfg is optional (absent on Balletto family and E1C series SoCs).
	 * The DEVICE_MMIO_NAMED_* helpers cannot express an optional region, so
	 * its physical address is stored here (0 if absent) and mapped manually
	 * with device_map() in the init function.
	 */
	uintptr_t m55hp_cfg_phys;
};

/*
 * Fixed-clock frequencies from device tree
 */
#define ALIF_CLOCK_SYST_ACLK_FREQ    DT_PROP(DT_NODELABEL(syst_aclk), clock_frequency)
#define ALIF_CLOCK_SYST_HCLK_FREQ    DT_PROP(DT_NODELABEL(syst_hclk), clock_frequency)
#define ALIF_CLOCK_SYST_PCLK_FREQ    DT_PROP(DT_NODELABEL(syst_pclk), clock_frequency)
/* S32K_CLK follows whichever oscillator the clk_s32k mux is switched to. */
#define ALIF_CLOCK_S32K_FREQ                                                       \
	DT_PROP(DT_CLOCKS_CTLR(DT_NODELABEL(clk_s32k)), clock_frequency)
/* 128K_CLK is the LFRC output multiplied by four. */
#define ALIF_CLOCK_128K_FREQ                                                       \
	(DT_PROP(DT_CLOCKS_CTLR(DT_NODELABEL(clk_128k)), clock_frequency) *        \
	 DT_PROP(DT_NODELABEL(clk_128k), clock_mult) /                             \
	 DT_PROP(DT_NODELABEL(clk_128k), clock_div))
/*
 * RMII reference clock, which runs at 50 MHz whether it comes from the
 * internal PLL output or from the ETH_REFCLK pin.
 */
#define ALIF_CLOCK_50M_FREQ          MHZ(50)
/* 100M_CLK, a fixed division of the system PLL output */
#define ALIF_CLOCK_100M_FREQ         MHZ(100)
/* 400M_CLK, a fixed division of the system PLL output */
#define ALIF_CLOCK_400M_FREQ         MHZ(400)
/* HFOSC clock, Fixed to 38.4 MHz */
#define ALIF_CLOCK_HFOSC_FREQ        KHZ(38400)
/* 25M_CLK, a fixed division of the 100M_CLK */
#define ALIF_CLOCK_25M_FREQ          MHZ(25)
/* 266M_CLK, the 800 MHz PLL_CLK1 output divided by three */
#define ALIF_CLOCK_266M_FREQ         (MHZ(800) / 3U)
/* APSS_CLK, the CPUPLL_CLK output */
#define ALIF_CLOCK_APSS_FREQ         MHZ(800)
/* RTSS_HP_CLK, the ES0 PLL mux output */
#define ALIF_CLOCK_RTSS_HP_FREQ      MHZ(400)
/* RTSS_HE_CLK and PERIPH_CLK, the ES1 PLL mux output */
#define ALIF_CLOCK_RTSS_HE_FREQ      MHZ(160)
/* 76M8_CLK, the HFXO output doubled */
#define ALIF_CLOCK_76M8_FREQ         KHZ(76800)
/* USB_CLK, a fixed division of PLL_CLK1 */
#define ALIF_CLOCK_USB_FREQ          MHZ(20)
/* 10M_CLK, a fixed division of PLL_CLK1 */
#define ALIF_CLOCK_10M_FREQ          MHZ(10)
/*
 * PLL outputs and the system reference clock, whose rates differ between
 * SoC families. A family without the clock has no node and yields 0.
 */
#define ALIF_CLOCK_PLL_CLK1_FREQ     DT_PROP_OR(DT_NODELABEL(pll_clk1), clock_frequency, 0)
#define ALIF_CLOCK_PLL_CLK2_FREQ     DT_PROP_OR(DT_NODELABEL(pll_clk2), clock_frequency, 0)
#define ALIF_CLOCK_SYST_REFCLK_FREQ  DT_PROP_OR(DT_NODELABEL(syst_refclk), clock_frequency, 0)

/* CLK_ENA bit gating a parent clock, or 0 for a parent clock without one */
#define ALIF_CLK_ENA_BIT(parent_clk)                                               \
	(((parent_clk) < ALIF_PARENT_CLK_UNGATED_BASE) ? BIT(parent_clk) : 0U)

/*
 * CLK_ENA bits that gate a parent clock. The E1C uses the Ensemble parent
 * identifiers, but its clock generation unit has only the gates below, at
 * the same CLK_ENA bits as on the other Ensemble SoCs. The bits of the
 * other Ensemble parent clocks are reserved on the E1C and must not be set.
 */
#if defined(CONFIG_SOC_SERIES_E1C)
#define ALIF_CLK_ENA_PARENT_GATES                                                  \
	(BIT(ALIF_PARENT_CLK_SYST_ACLK) | BIT(ALIF_PARENT_CLK_RTSS_HE) |           \
	 BIT(ALIF_PARENT_CLK_PERIPH) | BIT(ALIF_PARENT_CLK_HFOSC))
#else
#define ALIF_CLK_ENA_PARENT_GATES    UINT32_MAX
#endif

/*
 * Clock Configuration Field Extraction Macros
 *
 * These macros extract specific fields from the 32-bit clock ID encoded
 * using ALIF_CLK_CFG() in the device tree. The encoding layout is:
 *
 *   Bits  31-26: Input clock source identifier (0-63)
 *   Bits  25-21: Clock source bit position (0-31)
 *   Bits  20-19: Clock source mask width (0-3, 0=no source select)
 *   Bits  18-17: Clock source value (0-3)
 *   Bit   16:    Enable control available flag (1=yes, 0=always-on)
 *   Bits  15-11: Enable bit position (0-31)
 *   Bits  10-3:  Register offset within module (0-255)
 *   Bits  2-0:   Clock module ID (0-6)
 */

/**
 * @brief Extract clock module ID from encoded clock ID
 * @param id Clock ID from device tree (encoded with ALIF_CLK_CFG)
 * @return Module ID (ALIF_CGU_MODULE, ALIF_CLKCTL_PER_MST_MODULE, etc)
 */
#define ALIF_CLOCK_CFG_MODULE(id) \
	(((id) >> ALIF_CLOCK_MODULE_SHIFT) & ALIF_CLOCK_MODULE_MASK)

/**
 * @brief Extract register offset from encoded clock ID
 * @param id Clock ID from device tree (encoded with ALIF_CLK_CFG)
 * @return Register offset within the clock module (0-255 bytes)
 */
#define ALIF_CLOCK_CFG_REG(id) \
	(((id) >> ALIF_CLOCK_REG_SHIFT) & ALIF_CLOCK_REG_MASK)

/**
 * @brief Extract enable bit position from encoded clock ID
 * @param id Clock ID from device tree (encoded with ALIF_CLK_CFG)
 * @return Bit position for clock enable control (0-31)
 */
#define ALIF_CLOCK_CFG_ENABLE(id) \
	(((id) >> ALIF_CLOCK_EN_BIT_POS_SHIFT) & ALIF_CLOCK_EN_BIT_POS_MASK)

/**
 * @brief Check if clock has enable control from encoded clock ID
 * @param id Clock ID from device tree (encoded with ALIF_CLK_CFG)
 * @return 1 if clock has enable/disable control, 0 if always-on
 */
#define ALIF_CLOCK_CFG_EN_MASK(id) \
	(((id) >> ALIF_CLOCK_EN_MASK_SHIFT) & 0x1U)

/**
 * @brief Extract clock source value from encoded clock ID
 * @param id Clock ID from device tree (encoded with ALIF_CLK_CFG)
 * @return Clock source selection value (0-3)
 */
#define ALIF_CLOCK_CFG_SRC_VAL(id) \
	(((id) >> ALIF_CLOCK_SRC_VAL_SHIFT) & ALIF_CLOCK_SRC_VAL_MASK)

/**
 * @brief Extract clock source field width from encoded clock ID
 * @param id Clock ID from device tree (encoded with ALIF_CLK_CFG)
 * @return Field width for source selection (0=no source select, 1-3=field width in bits)
 */
#define ALIF_CLOCK_CFG_SRC_FIELD_WIDTH(id) \
	(((id) >> ALIF_CLOCK_SRC_FIELD_WIDTH_SHIFT) & ALIF_CLOCK_SRC_FIELD_WIDTH_MASK)

/**
 * @brief Extract clock source field position from encoded clock ID
 * @param id Clock ID from device tree (encoded with ALIF_CLK_CFG)
 * @return Bit position for clock source selection field (0-31)
 */
#define ALIF_CLOCK_CFG_SRC_FIELD_POS(id) \
	(((id) >> ALIF_CLOCK_SRC_FIELD_POS_SHIFT) & ALIF_CLOCK_SRC_FIELD_POS_MASK)

/**
 * @brief Extract parent clock source from encoded clock ID
 * @param id Clock ID from device tree (encoded with ALIF_CLK_CFG)
 * @return Parent clock source identifier (0-63, see ALIF_PARENT_CLK_*)
 */
#define ALIF_CLOCK_CFG_PARENT_CLK(id) \
	(((id) >> ALIF_CLOCK_PARENT_CLK_SHIFT) & ALIF_CLOCK_PARENT_CLK_MASK)

/**
 * @brief Get the register address for a clock ID
 * @param dev Clock control device
 * @param clk_id Encoded clock ID from device tree
 * @return Register address for the clock control
 */
static mem_addr_t alif_get_clk_reg_addr(const struct device *dev, uint32_t clk_id)
{
	struct alif_clock_control_data *data = DEV_DATA(dev);
	mem_addr_t base;
	uint32_t reg_offset = ALIF_CLOCK_CFG_REG(clk_id);

	switch (ALIF_CLOCK_CFG_MODULE(clk_id)) {
	case ALIF_CGU_MODULE:
		base = DEVICE_MMIO_NAMED_GET(dev, cgu);
		break;
	case ALIF_CLKCTL_PER_MST_MODULE:
		base = DEVICE_MMIO_NAMED_GET(dev, clkctl_per_mst);
		break;
	case ALIF_CLKCTL_PER_SLV_MODULE:
		base = DEVICE_MMIO_NAMED_GET(dev, clkctl_per_slv);
		break;
	case ALIF_AON_MODULE:
		base = DEVICE_MMIO_NAMED_GET(dev, aon);
		break;
	case ALIF_VBAT_MODULE:
		base = DEVICE_MMIO_NAMED_GET(dev, vbat);
		break;
	case ALIF_M55HE_CFG_MODULE:
		base = DEVICE_MMIO_NAMED_GET(dev, m55he_cfg);
		break;
	case ALIF_M55HP_CFG_MODULE:
		/* Optional region, mapped manually in init (see m55hp_cfg_phys) */
		if (data->m55hp_cfg == 0) {
			__ASSERT(false, "M55HP_CFG module not available on this SoC");
			return 0;
		}
		base = data->m55hp_cfg;
		break;
	default:
		__ASSERT(false, "Invalid clock module: %u", ALIF_CLOCK_CFG_MODULE(clk_id));
		return 0;
	}

	return base + reg_offset;
}

/**
 * @brief Get clock frequency for a given clock ID
 *
 * Returns the frequency of the clock represented by the given clock ID.
 *
 * @param clock_id Encoded clock ID from device tree
 * @return Clock frequency in Hz, or 0 if unknown
 */
static int alif_get_input_clock_freq(uint32_t clock_id)
{
	uint32_t parent_clk = ALIF_CLOCK_CFG_PARENT_CLK(clock_id);

	switch (parent_clk) {
	case ALIF_PARENT_CLK_SYST_ACLK:
		return ALIF_CLOCK_SYST_ACLK_FREQ;
	case ALIF_PARENT_CLK_SYST_HCLK:
		return ALIF_CLOCK_SYST_HCLK_FREQ;
	case ALIF_PARENT_CLK_SYST_PCLK:
		return ALIF_CLOCK_SYST_PCLK_FREQ;
	case ALIF_PARENT_CLK_S32K:
		return ALIF_CLOCK_S32K_FREQ;
	case ALIF_PARENT_CLK_128K:
		return ALIF_CLOCK_128K_FREQ;
	case ALIF_PARENT_CLK_ETH_REFCLK:
		__fallthrough;
	case ALIF_PARENT_CLK_50M:
		return ALIF_CLOCK_50M_FREQ;
	case ALIF_PARENT_CLK_100M:
		return ALIF_CLOCK_100M_FREQ;
	case ALIF_PARENT_CLK_400M:
		return ALIF_CLOCK_400M_FREQ;
	case ALIF_PARENT_CLK_HFOSC:
		return ALIF_CLOCK_HFOSC_FREQ;
	case ALIF_PARENT_CLK_25M:
		return ALIF_CLOCK_25M_FREQ;
	case ALIF_PARENT_CLK_266M:
		return ALIF_CLOCK_266M_FREQ;
	case ALIF_PARENT_CLK_APSS:
		return ALIF_CLOCK_APSS_FREQ;
	case ALIF_PARENT_CLK_RTSS_HP:
		return ALIF_CLOCK_RTSS_HP_FREQ;
	case ALIF_PARENT_CLK_RTSS_HE:
	case ALIF_PARENT_CLK_PERIPH:
		return ALIF_CLOCK_RTSS_HE_FREQ;
	case ALIF_PARENT_CLK_76M8:
		return ALIF_CLOCK_76M8_FREQ;
	case ALIF_PARENT_CLK_USB:
		return ALIF_CLOCK_USB_FREQ;
	case ALIF_PARENT_CLK_10M:
		return ALIF_CLOCK_10M_FREQ;
	case ALIF_PARENT_CLK_PLL_CLK1:
		return ALIF_CLOCK_PLL_CLK1_FREQ;
	case ALIF_PARENT_CLK_PLL_CLK2:
		return ALIF_CLOCK_PLL_CLK2_FREQ;
	case ALIF_PARENT_CLK_SYST_REFCLK:
		return ALIF_CLOCK_SYST_REFCLK_FREQ;
	case ALIF_PARENT_CLK_AUDIO_PLL:
		/* Programmed at runtime, rate not tracked by this driver */
		__fallthrough;
	case ALIF_PARENT_GATE_ONLY:
		return 0;
	default:
		__ASSERT(false, "Invalid parent clock: %u", parent_clk);
		return 0;
	}
}

/**
 * @brief Enable parent clock
 *
 * @return 0 on success
 * @param dev Clock control device
 * @param clock_id Encoded clock ID from device tree
 */
static int alif_enable_parent_clock(const struct device *dev, uint32_t clock_id)
{
	mem_addr_t cgu = DEVICE_MMIO_NAMED_GET(dev, cgu);
	uint32_t parent_clk = ALIF_CLOCK_CFG_PARENT_CLK(clock_id);
	uint32_t mask = ALIF_CLK_ENA_BIT(parent_clk);

	if (parent_clk == ALIF_PARENT_CLK_25M) {
		/* Enable 100MHz clock as well, this sources it */
		mask |= ALIF_CLK_ENA_BIT(ALIF_PARENT_CLK_100M);
	} else if (parent_clk == ALIF_PARENT_CLK_10M) {
		/* 10M_CLK shares its gate with USB_CLK where the SoC has one */
		mask |= ALIF_CLK_ENA_BIT(ALIF_PARENT_CLK_USB);
	}

	/*
	 * The CAN controller accepts either the peripheral clock or HFOSC
	 * as its functional clock. On Alif hardware it does not operate
	 * unless HFOSC is enabled, even when the peripheral clock is the
	 * selected source.
	 */
	if (ALIF_CLOCK_CFG_REG(clock_id) == ALIF_CAN_CTRL_REG) {
		mask |= ALIF_CLK_ENA_BIT(ALIF_PARENT_CLK_HFOSC);
	}

	mask &= ALIF_CLK_ENA_PARENT_GATES;
	if (mask != 0U) {
		sys_set_bits(cgu + CGU_CLK_ENA, mask);
	}

	return 0;
}

/**
 * @brief Select the clock source and enable a peripheral clock
 *
 * Programs the clock source for peripherals fed by a source mux and enables
 * the clock for peripherals that have an enable bit. Both are described by
 * the device tree encoding and either may be absent for a given clock ID:
 * a clock with a fixed source has no mux to program, and an always-on clock
 * has no enable bit.
 *
 * @param dev Clock control device
 * @param sub_system Encoded clock ID from device tree
 * @return 0 on success
 */
static int alif_clock_control_on(const struct device *dev,
			clock_control_subsys_t sub_system)
{
	uint32_t clk_id = (uint32_t)sub_system;
	mem_addr_t reg_addr;
	uint32_t reg_value;
	int ret;

	ret = alif_enable_parent_clock(dev, clk_id);
	if (ret) {
		return ret;
	}

	if (!ALIF_CLOCK_CFG_EN_MASK(clk_id) && !ALIF_CLOCK_CFG_SRC_FIELD_WIDTH(clk_id)) {
		/* Always-on clock with a fixed source, nothing to program */
		return 0;
	}

	reg_addr = alif_get_clk_reg_addr(dev, clk_id);

	reg_value = sys_read32(reg_addr);

	/*
	 * Set the clock source if a mux is available.
	 */
	if (ALIF_CLOCK_CFG_SRC_FIELD_WIDTH(clk_id)) {
		uint32_t src_bit = ALIF_CLOCK_CFG_SRC_FIELD_POS(clk_id);
		uint32_t src_mask = BIT_MASK(ALIF_CLOCK_CFG_SRC_FIELD_WIDTH(clk_id));
		uint32_t src_value = ALIF_CLOCK_CFG_SRC_VAL(clk_id);

		/* Clear and set source bits */
		reg_value &= ~(src_mask << src_bit);
		reg_value |= (src_value << src_bit);
	}

	/* Enable the clock if it has an enable bit */
	if (ALIF_CLOCK_CFG_EN_MASK(clk_id)) {
		reg_value |= BIT(ALIF_CLOCK_CFG_ENABLE(clk_id));
	}

	sys_write32(reg_value, reg_addr);

	return 0;
}

/**
 * @brief Disable a peripheral clock
 *
 * Disables the specified peripheral clock. Always-on clocks cannot be
 * disabled and will return an error.
 *
 * @param dev Clock control device (unused)
 * @param sub_system Encoded clock ID from device tree
 * @return 0 on success, -ENOTSUP if clock is always-on
 */
static int alif_clock_control_off(const struct device *dev,
			clock_control_subsys_t sub_system)
{
	uint32_t clk_id = (uint32_t)sub_system;
	mem_addr_t reg_addr;

	if (!ALIF_CLOCK_CFG_EN_MASK(clk_id)) {
		LOG_ERR("Clock is always-on and cannot be disabled");
		return -ENOTSUP;
	}

	reg_addr = alif_get_clk_reg_addr(dev, clk_id);
	sys_clear_bit(reg_addr, ALIF_CLOCK_CFG_ENABLE(clk_id));

	return 0;
}

/*
 * Get a clock subsystem's divider mask and offset.
 *
 * @param clk_id Encoded clock ID from device tree
 * @param div_mask Pointer to store the divider mask
 * @param div_off Pointer to store the divider offset
 * @return true if clock has divider, false otherwise
 */
static bool alif_clock_control_get_div_info(uint32_t clk_id,
					    uint32_t *div_mask,
					    uint32_t *div_off)
{
	switch (clk_id) {
#ifdef CONFIG_SOC_FAMILY_ENSEMBLE
	case ALIF_CDC200_PIX_SYST_ACLK:
	case ALIF_CDC200_PIX_CLK_400M:
		*div_mask = GENMASK(24, 16);
		*div_off = 16;
		return true;
#endif
	case ALIF_CAN0_HFOSC_CLK:
	case ALIF_CAN0_PERIPH_CLK:
		*div_mask = ALIF_CAN0_CTRL_CKDIV_MASK;
		*div_off = ALIF_CAN0_CTRL_CKDIV_POS;
		return true;

	/* Add cases for specific clock IDs if needed */
	default:
		return false;
	}
}

/**
 * @brief Get the clock rate for a peripheral clock
 *
 * Returns the input clock frequency for the specified peripheral.
 *
 * @param dev Clock control device (unused)
 * @param sub_system Encoded clock ID from device tree
 * @param rate Pointer to store the clock rate in Hz
 * @return 0 on success
 */
static int alif_clock_control_get_rate(const struct device *dev,
				clock_control_subsys_t sub_system,
				uint32_t *rate)
{
	uint32_t clk_id = (uint32_t)sub_system;
	int ret, clk_div = 1;
	uint32_t div_mask = 0U, div_off = 0U;

	ret = alif_get_input_clock_freq(clk_id);
	if (ret < 0) {
		return ret;
	}

	if (alif_clock_control_get_div_info(clk_id, &div_mask, &div_off)) {
		clk_div = (sys_read32(alif_get_clk_reg_addr(dev, clk_id)) & div_mask) >> div_off;
	}
	if (clk_div == 0) {
		return -EINVAL;
	}
	*rate = ret / clk_div;
	return 0;
}

/**
 * @brief Get the status of a peripheral clock
 *
 * Returns whether the clock is currently enabled or disabled.
 * Always-on clocks always return ON status.
 *
 * @param dev Clock control device (unused)
 * @param sub_system Encoded clock ID from device tree
 * @return CLOCK_CONTROL_STATUS_ON if enabled, CLOCK_CONTROL_STATUS_OFF if disabled
 */
static enum clock_control_status
	alif_clock_control_get_status(const struct device *dev,
				clock_control_subsys_t sub_system)
{
	uint32_t clk_id = (uint32_t)sub_system;
	mem_addr_t reg_addr;

	if (!ALIF_CLOCK_CFG_EN_MASK(clk_id)) {
		/* Clock is always-on */
		return CLOCK_CONTROL_STATUS_ON;
	}

	reg_addr = alif_get_clk_reg_addr(dev, clk_id);

	if (sys_test_bit(reg_addr, ALIF_CLOCK_CFG_ENABLE(clk_id)) != 0) {
		return CLOCK_CONTROL_STATUS_ON;
	}

	return CLOCK_CONTROL_STATUS_OFF;
}

static int alif_clock_control_set_rate(const struct device *dev,
			       clock_control_subsys_t sub_system,
			       clock_control_subsys_rate_t rate)
{
	uint32_t clk_id = (uint32_t)sub_system;
	uint32_t req_rate = (uint32_t)rate;
	uint32_t curr_rate = 0;
	uint32_t input_clk, div_mask, div_off, clk_div, reg;
	mem_addr_t reg_addr;

	/*
	 * Check current rate first. We ignore the return because
	 * the divider might not be programmed at boot.
	 */
	alif_clock_control_get_rate(dev, sub_system, &curr_rate);

	if (curr_rate == req_rate) {
		return -EALREADY;
	}

	if (!alif_clock_control_get_div_info(clk_id, &div_mask, &div_off)) {
		/* Clock does not have divider */
		return -ENOTSUP;
	}

	reg_addr = alif_get_clk_reg_addr(dev, clk_id);
	input_clk = alif_get_input_clock_freq(clk_id);

	clk_div = DIV_ROUND_CLOSEST(input_clk, req_rate);
	reg = sys_read32(reg_addr);
	reg &= ~div_mask;
	reg |= (clk_div << div_off) & div_mask;
	sys_write32(reg, reg_addr);

	return 0;
}


static DEVICE_API(clock_control, alif_clock_control_driver_api) = {
	.on = alif_clock_control_on,
	.off = alif_clock_control_off,
	.get_rate = alif_clock_control_get_rate,
	.get_status = alif_clock_control_get_status,
	.set_rate = alif_clock_control_set_rate,
};

/**
 * @brief Map clock controller MMIO regions into the virtual address space
 *
 * Map the clock module register regions using the device MMIO API during
 * driver initialization. On non-MMU targets this is a no-op that records
 * the physical address as the linear address.
 *
 * @param dev Clock control device
 * @return 0 on success
 */
static int alif_clock_control_init(const struct device *dev)
{
	struct alif_clock_control_data *data = DEV_DATA(dev);
	const struct alif_clock_control_config *config = DEV_CFG(dev);

	DEVICE_MMIO_NAMED_MAP(dev, cgu, K_MEM_CACHE_NONE);
	DEVICE_MMIO_NAMED_MAP(dev, clkctl_per_mst, K_MEM_CACHE_NONE);
	DEVICE_MMIO_NAMED_MAP(dev, clkctl_per_slv, K_MEM_CACHE_NONE);
	DEVICE_MMIO_NAMED_MAP(dev, aon, K_MEM_CACHE_NONE);
	DEVICE_MMIO_NAMED_MAP(dev, vbat, K_MEM_CACHE_NONE);
	DEVICE_MMIO_NAMED_MAP(dev, m55he_cfg, K_MEM_CACHE_NONE);

	/* Optional m55hp_cfg: map manually only when present (phys != 0) */
	if (config->m55hp_cfg_phys != 0) {
		device_map(&data->m55hp_cfg, config->m55hp_cfg_phys,
			   DT_REG_SIZE_BY_NAME_OR(DT_NODELABEL(clockctrl), m55hp_cfg, 0),
			   K_MEM_CACHE_NONE);
	}

	return 0;
}

/* Clock controller configuration from device tree */
static const struct alif_clock_control_config alif_clock_config = {
	DEVICE_MMIO_NAMED_ROM_INIT_BY_NAME(cgu, DT_NODELABEL(clockctrl)),
	DEVICE_MMIO_NAMED_ROM_INIT_BY_NAME(clkctl_per_mst, DT_NODELABEL(clockctrl)),
	DEVICE_MMIO_NAMED_ROM_INIT_BY_NAME(clkctl_per_slv, DT_NODELABEL(clockctrl)),
	DEVICE_MMIO_NAMED_ROM_INIT_BY_NAME(aon, DT_NODELABEL(clockctrl)),
	DEVICE_MMIO_NAMED_ROM_INIT_BY_NAME(vbat, DT_NODELABEL(clockctrl)),
	DEVICE_MMIO_NAMED_ROM_INIT_BY_NAME(m55he_cfg, DT_NODELABEL(clockctrl)),
	/* Optional region: 0 when m55hp_cfg is absent from the DT node */
	.m55hp_cfg_phys = DT_REG_ADDR_BY_NAME_OR(DT_NODELABEL(clockctrl), m55hp_cfg, 0),
};

static struct alif_clock_control_data alif_clock_data;

DEVICE_DT_DEFINE(DT_NODELABEL(clockctrl),
		 alif_clock_control_init,
		 NULL,
		 &alif_clock_data,
		 &alif_clock_config,
		 PRE_KERNEL_1,
		 CONFIG_CLOCK_CONTROL_INIT_PRIORITY,
		 &alif_clock_control_driver_api);
