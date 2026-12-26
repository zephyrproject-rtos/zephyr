/*
 * Copyright (c) 2025 Advanced Micro Devices, Inc. (AMD)
 * Copyright (c) 2026 Analog Devices Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT xlnx_versal_8_9a

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/irq.h>
#include <zephyr/drivers/sdhc.h>
#include <zephyr/sd/sd_spec.h>
#include <zephyr/sys/util.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/clock_control.h>
#include "sdhc_standard_core.h"
#include "xlnx_sdhc.h"

LOG_MODULE_REGISTER(xlnx_sdhc, CONFIG_SDHC_LOG_LEVEL);

#define XLNX_SDHC_SLOT_TYPE(dev) \
	((DEV_DATA(dev)->props.host_caps.slot_type != 0) ? \
	 XLNX_SDHC_EMMC_SLOT : XLNX_SDHC_SD_SLOT)

/**
 * @brief Holds device private data.
 */
struct xlnx_sdhc_data {
	/**< Data of the standard host controller, shall be the first member */
	struct sdhc_standard_host_common_data common;
	/**< Used to identify HC internal phy register */
	bool has_phy;
	/**< Speed mode the tap delays are programmed for */
	enum sdhc_timing_mode timing;
	/**< SD clock the DLL is programmed for, zero if it shall be programmed again */
	enum sdhc_clock_speed clk;
#ifdef CONFIG_XLNX_SDHC_ADMA2
	/**< ADMA descriptor table, sized for the 64-bit descriptors */
	uint8_t adma2_descrtbl[MAX(1, CONFIG_HOST_ADMA2_DESC_SIZE) *
			       sizeof(struct sdhc_adma2_desc64)] __aligned(4);
#endif
};

/**
 * @brief Holds SDHC configuration data.
 */
struct xlnx_sdhc_config {
	/**< Configuration of the standard host controller, shall be the first member */
	struct sdhc_standard_host_common_config common;
	/**< Pointer to the device structure representing the clock bus */
	const struct device *clock_dev;
	/**< Callback to the device interrupt configuration api */
	void (*irq_config_func)(const struct device *dev);
	/**< Card detection pin available or not */
	bool broken_cd;
	/**< Capabilities reports an embedded slot for a removable SD slot */
	bool broken_slot_type;
	/**< SD input/output tap-delay registers are present */
	bool has_tap_delay;
	/**< Maximum SD clock frequency */
	uint32_t f_max;
};

/**
 * @brief
 * Clear and set bits of a 32 bit vendor register
 */
static void xlnx_sdhc_update32(const struct device *dev, uint32_t reg, uint32_t clear,
			       uint32_t set)
{
	sdhc_standard_write32(dev, reg, (sdhc_standard_read32(dev, reg) & ~clear) | set);
}

#if DT_HAS_COMPAT_STATUS_OKAY(arasan_sdhci_8_9a)
/**
 * @brief
 * Read a 16 bit register of the Zynq-7000 controller
 *
 * The controller reports Version 2.00 of the specification, whose SDCLK Frequency Select
 * takes power of two divisors up to 256 only. That cannot divide the 200 MHz reference clock
 * down to 400 kHz. The controller has been run with any 8 bit divisor in that field, as in
 * the 10 bit divided clock mode of Version 3.00: report that version to the standard core,
 * which then calculates the same divisors.
 */
static uint16_t xlnx_sdhc_zynq_read16(const struct device *dev, uint32_t reg)
{
	uint16_t value = (uint16_t)(sdhc_standard_read32(dev, ROUND_DOWN(reg, 4U)) >>
				    (8U * (reg % 4U)));

	if (reg == SDHC_REG_HOST_CTRL_VER) {
		value &= ~SDHC_HOST_CTRL_VER_SPEC_MASK;
		value |= SDHC_HOST_CTRL_VER_SPEC_300;
	}

	return value;
}

static struct sdhc_standard_host_ops xlnx_sdhc_zynq_ops = {
	.read16 = xlnx_sdhc_zynq_read16,
};
#endif /* DT_HAS_COMPAT_STATUS_OKAY(arasan_sdhci_8_9a) */

/**
 * @brief
 * Check card is detected by host
 */
static int xlnx_sdhc_card_detect(const struct device *dev)
{
	const struct xlnx_sdhc_config *config = dev->config;

	/* In case of polling always treat card is detected */
	if (config->broken_cd) {
		return 1;
	}

	return sdhc_standard_get_card_present(dev);
}

/**
 * @brief
 * Select frequency window for dll clock
 */
static uint32_t xlnx_sdhc_select_dll_feq(enum sdhc_clock_speed speed)
{
	uint32_t freq;
	uint32_t selfreq;

	freq = speed / XLNX_SDHC_KHZ_TO_MHZ;
	if ((freq <= XLNX_SDHC_200_FREQ) && (freq > XLNX_SDHC_170_FREQ)) {
		selfreq = XLNX_SDHC_FREQSEL_200M_170M;
	} else if ((freq <= XLNX_SDHC_170_FREQ) && (freq > XLNX_SDHC_140_FREQ)) {
		selfreq = XLNX_SDHC_FREQSEL_170M_140M;
	} else if ((freq <= XLNX_SDHC_140_FREQ) && (freq > XLNX_SDHC_110_FREQ)) {
		selfreq = XLNX_SDHC_FREQSEL_140M_110M;
	} else if ((freq <= XLNX_SDHC_110_FREQ) && (freq > XLNX_SDHC_80_FREQ)) {
		selfreq = XLNX_SDHC_FREQSEL_110M_80M;
	} else {
		selfreq = XLNX_SDHC_FREQSEL_80M_50M;
	}

	return selfreq;
}

/**
 * @brief
 * Disable and configure dll clock
 */
static void xlnx_sdhc_config_dll_clock(const struct device *dev, enum sdhc_clock_speed speed)
{
	/*
	 * Configure dll based clk if speed is greater than or equal to 50MHZ else configure
	 * delay chain based clock
	 */
	xlnx_sdhc_update32(dev, XLNX_SDHC_REG_PHY_CTRL2, XLNX_SDHC_PHYREG2_DLL_EN_MASK, 0U);
	if (speed >= SD_CLOCK_50MHZ) {
		xlnx_sdhc_update32(dev, XLNX_SDHC_REG_PHY_CTRL2,
				   XLNX_SDHC_PHYREG2_FREQ_SEL | XLNX_SDHC_PHYREG2_TRIM_ICP |
				   XLNX_SDHC_PHYREG2_DLYTX_SEL_MASK |
				   XLNX_SDHC_PHYREG2_DLYRX_SEL_MASK,
				   (XLNX_SDHC_PHYREG2_TRIM_ICP_DEF_VAL <<
				    XLNX_SDHC_PHYREG2_TRIM_ICP_SHIFT) |
				   (xlnx_sdhc_select_dll_feq(speed) <<
				    XLNX_SDHC_PHYREG2_FREQ_SEL_SHIFT));
	} else {
		xlnx_sdhc_update32(dev, XLNX_SDHC_REG_PHY_CTRL2, 0U,
				   XLNX_SDHC_PHYREG2_DLYTX_SEL_MASK |
				   XLNX_SDHC_PHYREG2_DLYRX_SEL_MASK);
	}
}

/**
 * @brief
 * Enable dll clock
 */
static int xlnx_sdhc_enable_dll_clock(const struct device *dev)
{
	xlnx_sdhc_update32(dev, XLNX_SDHC_REG_PHY_CTRL2, 0U, XLNX_SDHC_PHYREG2_DLL_EN_MASK);

	/* Wait max 100ms for dll clock to stable */
	if (!WAIT_FOR((sdhc_standard_read32(dev, XLNX_SDHC_REG_PHY_CTRL2) &
		       XLNX_SDHC_PHYREG2_DLL_RDY_MASK) != 0U,
		      100U * USEC_PER_MSEC, k_msleep(1))) {
		LOG_ERR("Failed to enable dll clock");
		return -ETIMEDOUT;
	}

	return 0;
}

/**
 * @brief
 * Set otap delay based on selected speed mode for SD 3.0
 */
static void xlnx_sdhc_config_sd_otap_delay(const struct device *dev,
		enum sdhc_timing_mode timing)
{
	uint32_t def_degrees[SDHC_TIMING_HS400 + 1] = XLNX_SDHC_SD_OTAP_DEFAULT_PHASES;
	uint32_t degrees = 0, otapdly = 0;
	uint8_t tap_max = 0;

	switch (timing) {
	case SDHC_TIMING_SDR104:
	case SDHC_TIMING_HS200:
		tap_max = XLNX_SDHC_SD_200HZ_MAX_OTAP;
		break;

	case SDHC_TIMING_DDR50:
	case SDHC_TIMING_SDR25:
	case SDHC_TIMING_HS:
		tap_max = XLNX_SDHC_SD_50HZ_MAX_OTAP;
		break;

	case SDHC_TIMING_SDR50:
		tap_max = XLNX_SDHC_SD_100HZ_MAX_OTAP;
		break;

	default:
		return;
	}

	if ((timing == SDHC_TIMING_HS) && (XLNX_SDHC_SLOT_TYPE(dev) == XLNX_SDHC_EMMC_SLOT)) {
		degrees = def_degrees[XLNX_SDHC_TIMING_MMC_HS];
	} else {
		degrees = def_degrees[timing];
	}

	otapdly = (degrees * tap_max) / XLNX_SDHC_MAX_CLK_PHASE;

	/* Set the clock phase */
	sdhc_standard_write32(dev, XLNX_SDHC_REG_OTAP_DLY, otapdly);
}

/**
 * @brief
 * Set itap delay based on selected speed mode for SD 3.0
 */
static void xlnx_sdhc_config_sd_itap_delay(const struct device *dev,
		enum sdhc_timing_mode timing)
{
	uint32_t def_degrees[SDHC_TIMING_HS400 + 1] = XLNX_SDHC_SD_ITAP_DEFAULT_PHASES;
	uint32_t degrees = 0, itapdly = 0;
	uint8_t tap_max = 0;

	switch (timing) {
	case SDHC_TIMING_SDR104:
	case SDHC_TIMING_HS200:
		tap_max = XLNX_SDHC_SD_200HZ_MAX_ITAP;
		break;

	case SDHC_TIMING_DDR50:
	case SDHC_TIMING_SDR25:
	case SDHC_TIMING_HS:
		tap_max = XLNX_SDHC_SD_50HZ_MAX_ITAP;
		break;

	case SDHC_TIMING_SDR50:
		tap_max = XLNX_SDHC_SD_100HZ_MAX_ITAP;
		break;

	default:
		return;
	}

	if ((timing == SDHC_TIMING_HS) && (XLNX_SDHC_SLOT_TYPE(dev) == XLNX_SDHC_EMMC_SLOT)) {
		degrees = def_degrees[XLNX_SDHC_TIMING_MMC_HS];
	} else {
		degrees = def_degrees[timing];
	}

	itapdly = (degrees * tap_max) / XLNX_SDHC_MAX_CLK_PHASE;

	/* Set the clock phase */
	if (itapdly != 0U) {
		sdhc_standard_write32(dev, XLNX_SDHC_REG_ITAP_DLY, XLNX_SDHC_ITAPCHGWIN);
		xlnx_sdhc_update32(dev, XLNX_SDHC_REG_ITAP_DLY, 0U, XLNX_SDHC_ITAPDLYENA);
		xlnx_sdhc_update32(dev, XLNX_SDHC_REG_ITAP_DLY, 0U, itapdly);
		xlnx_sdhc_update32(dev, XLNX_SDHC_REG_ITAP_DLY, XLNX_SDHC_ITAPCHGWIN, 0U);
	}
}

/**
 * @brief
 * Set otap delay based on selected speed mode for EMMC 5.1
 */
static void xlnx_sdhc_config_emmc_otap_delay(const struct device *dev,
		enum sdhc_timing_mode timing)
{
	uint32_t def_degrees[SDHC_TIMING_HS400 + 1] = XLNX_SDHC_EMMC_OTAP_DEFAULT_PHASES;
	uint32_t degrees = 0, otapdly = 0;
	uint8_t tap_max = 0;

	switch (timing) {
	case SDHC_TIMING_HS400:
	case SDHC_TIMING_HS200:
		tap_max = XLNX_SDHC_EMMC_200HZ_MAX_OTAP;
		break;
	case SDHC_TIMING_HS:
		tap_max = XLNX_SDHC_EMMC_50HZ_MAX_OTAP;
		break;
	default:
		return;
	}

	if (timing == SDHC_TIMING_HS) {
		degrees = def_degrees[XLNX_SDHC_TIMING_MMC_HS];
	} else {
		degrees = def_degrees[timing];
	}

	otapdly = (degrees * tap_max) / XLNX_SDHC_MAX_CLK_PHASE;

	/* Set the clock phase */
	if (otapdly != 0U) {
		xlnx_sdhc_update32(dev, XLNX_SDHC_REG_PHY_CTRL1, 0U,
				   XLNX_SDHC_PHYREG1_OTAP_EN_MASK);
		xlnx_sdhc_update32(dev, XLNX_SDHC_REG_PHY_CTRL1, XLNX_SDHC_PHYREG1_OTAP_DLY,
				   otapdly << XLNX_SDHC_PHYREG1_OTAP_DLY_SHIFT);
	}
}

/**
 * @brief
 * Set itap delay based on selected speed mode for EMMC 5.1
 */
static void xlnx_sdhc_config_emmc_itap_delay(const struct device *dev,
		enum sdhc_timing_mode timing)
{
	uint32_t def_degrees[SDHC_TIMING_HS400 + 1] = XLNX_SDHC_EMMC_ITAP_DEFAULT_PHASES;
	uint32_t degrees = 0, itapdly = 0;
	uint8_t tap_max = 0;

	/* Select max tap based on speed mode */
	switch (timing) {
	case SDHC_TIMING_HS400:
	case SDHC_TIMING_HS200:
		/* Strobe select tap point for strb90 and strb180 */
		xlnx_sdhc_update32(dev, XLNX_SDHC_REG_PHY_CTRL1, XLNX_SDHC_PHYREG1_STROBE_SEL,
				   (timing == SDHC_TIMING_HS400)
					   ? (XLNX_SDHC_PHY_STRB_SEL_SIG
					      << XLNX_SDHC_PHYREG1_STROBE_SEL_SHIFT)
					   : 0U);
		break;
	case SDHC_TIMING_HS:
		tap_max = XLNX_SDHC_EMMC_50HZ_MAX_ITAP;
		break;
	default:
		return;
	}

	/* default clock phase based on speed mode */
	if (timing == SDHC_TIMING_HS) {
		degrees = def_degrees[XLNX_SDHC_TIMING_MMC_HS];
	} else {
		degrees = def_degrees[timing];
	}

	itapdly = (degrees * tap_max) / XLNX_SDHC_MAX_CLK_PHASE;

	/* Set the clock phase */
	if (itapdly != 0U) {
		xlnx_sdhc_update32(dev, XLNX_SDHC_REG_PHY_CTRL1, 0U,
				   XLNX_SDHC_PHYREG1_ITAP_CHGWIN_MASK);
		xlnx_sdhc_update32(dev, XLNX_SDHC_REG_PHY_CTRL1, 0U,
				   XLNX_SDHC_PHYREG1_ITAP_EN_MASK);
		xlnx_sdhc_update32(dev, XLNX_SDHC_REG_PHY_CTRL1, XLNX_SDHC_PHYREG1_ITAP_DLY,
				   itapdly << XLNX_SDHC_PHYREG1_ITAP_DLY_SHIFT);
		xlnx_sdhc_update32(dev, XLNX_SDHC_REG_PHY_CTRL1,
				   XLNX_SDHC_PHYREG1_ITAP_CHGWIN_MASK, 0U);
	}
}

/**
 * @brief
 * Select the vendor speed mode and config tap delay. The SD clock shall be stopped.
 */
static void xlnx_sdhc_set_timing(const struct device *dev, enum sdhc_timing_mode timing)
{
	const struct xlnx_sdhc_config *config = dev->config;
	const struct xlnx_sdhc_data *dev_data = dev->data;
	uint16_t mode;

	/*
	 * The standard core selects SDR104 for HS200, and for HS400 as well, which has no
	 * UHS mode in the specification. Select the vendor UHS mode of HS400.
	 */
	if ((timing == SDHC_TIMING_HS400) || (timing == SDHC_TIMING_HS200)) {
		mode = sdhc_standard_read16(dev, SDHC_REG_HOST_CTRL2) & ~SDHC_HOST_CTRL2_UHS_MASK;
		mode |= (timing == SDHC_TIMING_HS400) ? XLNX_SDHC_UHS_SPEED_MODE_DDR200
						      : SDHC_HOST_CTRL2_UHS_SDR104;
		sdhc_standard_write16(dev, SDHC_REG_HOST_CTRL2, mode);
	}

	/* clock phase delays are different for SD 3.0 and EMMC 5.1 */
	if (dev_data->has_phy) {
		xlnx_sdhc_config_emmc_otap_delay(dev, timing);
		xlnx_sdhc_config_emmc_itap_delay(dev, timing);
	} else if (config->has_tap_delay) {
		xlnx_sdhc_config_sd_otap_delay(dev, timing);
		xlnx_sdhc_config_sd_itap_delay(dev, timing);
	} else {
		/* No tap delay registers */
	}
}

/**
 * @brief
 * Set voltage, power, clock, timing, bus width on host controller
 *
 * The standard core applies the settings. The tap delays are programmed in between, when the
 * speed mode changed and while the SD clock is stopped, and the DLL of the PHY is disabled
 * before the SD clock frequency changes and enabled after it.
 */
static int xlnx_sdhc_set_io(const struct device *dev, struct sdhc_io *ios)
{
	struct xlnx_sdhc_data *dev_data = dev->data;
	struct sdhc_io std_ios = *ios;
	bool timing_changed = (ios->timing != 0) && (ios->timing != dev_data->timing);
	int ret;

	if (ios->timing == SDHC_TIMING_HS400) {
		if (!dev_data->common.props.hs400_support) {
			return -ENOTSUP;
		}
		/* Not a mode of the standard core: xlnx_sdhc_set_timing() selects it */
		std_ios.timing = SDHC_TIMING_HS200;
	}

	if (!timing_changed && (ios->clock == dev_data->clk) &&
	    (ios->power_mode != SDHC_POWER_OFF)) {
		return sdhc_standard_set_io(dev, &std_ios);
	}

	/* Apply all settings but the clock, which leaves the SD clock stopped */
	dev_data->clk = 0;
	std_ios.clock = 0;
	ret = sdhc_standard_set_io(dev, &std_ios);
	if (ret != 0) {
		return ret;
	}

	/* The standard core cleared the power control register: hold the eMMC in reset */
	if ((ios->power_mode == SDHC_POWER_OFF) &&
	    (XLNX_SDHC_SLOT_TYPE(dev) == XLNX_SDHC_EMMC_SLOT)) {
		sdhc_standard_write8(dev, SDHC_REG_POWER_CTRL, XLNX_SDHC_PC_EMMC_HW_RST_MASK);
	}

	if (timing_changed) {
		xlnx_sdhc_set_timing(dev, ios->timing);
		dev_data->timing = ios->timing;
	}

	if (ios->clock == 0) {
		return 0;
	}

	/* Configure dll clock */
	if (dev_data->has_phy) {
		xlnx_sdhc_config_dll_clock(dev, ios->clock);
	}

	/* Set clock */
	std_ios.clock = ios->clock;
	ret = sdhc_standard_set_io(dev, &std_ios);
	if (ret != 0) {
		return ret;
	}

	/* Enable dll clock */
	if (dev_data->has_phy && (ios->clock >= SD_CLOCK_50MHZ)) {
		ret = xlnx_sdhc_enable_dll_clock(dev);
		if (ret != 0) {
			return ret;
		}
	}

	dev_data->clk = ios->clock;

	return 0;
}

/**
 * @brief
 * Perform early system init for SDHC
 */
static int xlnx_sdhc_init(const struct device *dev)
{
	const struct xlnx_sdhc_config *config = dev->config;
	struct xlnx_sdhc_data *dev_data = dev->data;
	struct sdhc_host_props *props = &dev_data->common.props;
	uint32_t current;
	int ret;

	if (!device_is_ready(config->clock_dev)) {
		LOG_ERR_DEVICE_NOT_READY(config->clock_dev);
		return -ENODEV;
	}

	/* The input clock is the base clock of the SD clock divider */
	ret = clock_control_get_rate(config->clock_dev, NULL, &dev_data->common.base_clock_hz);
	if (ret != 0) {
		LOG_ERR("Failed to get clock");
		return ret;
	}

	sdhc_standard_host_init(dev);

#ifdef CONFIG_XLNX_SDHC_ADMA2
	dev_data->common.adma2_table = dev_data->adma2_descrtbl;
	dev_data->common.adma2_table_size = sizeof(dev_data->adma2_descrtbl);
#endif
	dev_data->common.polling = config->irq_config_func == NULL;

	ret = sdhc_standard_init(dev);
	if (ret != 0) {
		return ret;
	}

	/* Properties that do not come from the devicetree or the standard capabilities */
	props->f_max = config->f_max;
	props->bus_4_bit_support = true;
	props->hs400_enhanced_strobe_support = false;

	current = sdhc_standard_read32(dev, SDHC_REG_MAX_CURRENT_CAP);
	props->max_current_330 = current & XLNX_SDHC_CURRENT_BYTE;
	props->max_current_300 = (current >> XLNX_SDHC_3P0_CURRENT_SUPPORT_SHIFT) &
				 XLNX_SDHC_CURRENT_BYTE;
	props->max_current_180 = (current >> XLNX_SDHC_1P8_CURRENT_SUPPORT_SHIFT) &
				 XLNX_SDHC_CURRENT_BYTE;

	if (config->broken_slot_type) {
		props->host_caps.slot_type = XLNX_SDHC_SD_SLOT;
	}

	/* HS400 needs the PHY of the eMMC 5.1 controller */
	dev_data->has_phy = (sdhc_standard_read64(dev, SDHC_REG_CAPABILITIES) &
			     BIT64(XLNX_SDHC_SDR400_SUPPORT)) != 0U;
	if (!dev_data->has_phy) {
		props->hs400_support = false;
	}

	if (config->irq_config_func != NULL) {
		config->irq_config_func(dev);
	}

	return 0;
}

static DEVICE_API(sdhc, xlnx_sdhc_api) = {
	.reset = sdhc_standard_reset,
	.request = sdhc_standard_request,
	.set_io = xlnx_sdhc_set_io,
	.get_card_present = xlnx_sdhc_card_detect,
	.execute_tuning = sdhc_standard_execute_tuning,
	.card_busy = sdhc_standard_card_busy,
	.get_host_props = sdhc_standard_get_host_props,
	.enable_interrupt = sdhc_standard_enable_interrupt,
	.disable_interrupt = sdhc_standard_disable_interrupt,
};

#define XLNX_SDHC_INTR_CONFIG(n)                                                                  \
	static void xlnx_sdhc_config_intr##n(const struct device *dev)                            \
	{                                                                                         \
		ARG_UNUSED(dev);                                                                  \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority),                            \
				sdhc_standard_isr, DEVICE_DT_INST_GET(n),                         \
				DT_INST_IRQ(n, flags));                                           \
		irq_enable(DT_INST_IRQN(n));                                                      \
	}
#define XLNX_SDHC_INTR_FUNC_REG(n) .irq_config_func = xlnx_sdhc_config_intr##n,

#define XLNX_SDHC_INTR_CONFIG_NULL
#define XLNX_SDHC_INTR_FUNC_REG_NULL .irq_config_func = NULL,

#define XLNX_SDHC_INTR_CONFIG_API(n) COND_CODE_1(DT_INST_NODE_HAS_PROP(n, interrupts),            \
		(XLNX_SDHC_INTR_CONFIG(n)), (XLNX_SDHC_INTR_CONFIG_NULL))

#define XLNX_SDHC_INTR_FUNC_REG_API(n) COND_CODE_1(DT_INST_NODE_HAS_PROP(n, interrupts),          \
		(XLNX_SDHC_INTR_FUNC_REG(n)), (XLNX_SDHC_INTR_FUNC_REG_NULL))

#define XLNX_SDHC_INIT(n, max_freq, slot_type_broken, tap_delay, ops)                             \
	XLNX_SDHC_INTR_CONFIG_API(n)                                                              \
	const static struct xlnx_sdhc_config xlnx_sdhc_inst_##n = {                               \
		.common = SDHC_STANDARD_COMMON_CONFIG_DT_INST_INIT(n, ops),                       \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                               \
		XLNX_SDHC_INTR_FUNC_REG_API(n)                                                    \
		.broken_cd = DT_INST_PROP_OR(n, broken_cd, 0),                                    \
		.broken_slot_type = slot_type_broken,                                             \
		.f_max = max_freq,                                                                \
		.has_tap_delay = tap_delay,                                                       \
	};                                                                                        \
	static struct xlnx_sdhc_data data##n;                                                     \
	                                                                                          \
	DEVICE_DT_INST_DEFINE(n, xlnx_sdhc_init, NULL, &data##n,                                  \
			&xlnx_sdhc_inst_##n, POST_KERNEL,                                         \
			CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &xlnx_sdhc_api);

DT_INST_FOREACH_STATUS_OKAY_VARGS(XLNX_SDHC_INIT, SD_CLOCK_208MHZ, false, true, NULL)

/* Zynq-7000: no PHY/tap-delay block (no UHS); Capabilities misreports the slot type */
#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT arasan_sdhci_8_9a
DT_INST_FOREACH_STATUS_OKAY_VARGS(XLNX_SDHC_INIT, SD_CLOCK_50MHZ, true, false,
				  &xlnx_sdhc_zynq_ops)
