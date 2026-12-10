/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
 * SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
 * SPDX-FileCopyrightText: Copyright (c) 2026 Analog Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @brief SDHC driver for Infineon MCU family.
 *
 * The MXSDHC block wraps a Synopsys host controller that follows the SD Host Controller
 * Standard Specification: the standard host core drives it. This driver adds the wrapper
 * enable, the clock tree, the card clock delays and the card detect GPIO.
 *
 * This driver supports only the SD protocol of the SD interface:
 * * Default Speed (DS), High Speed (HS), SDR12, SDR25 and SDR50 speed modes
 * * 1-bit and 4-bit interfaces
 * * SDIO card interrupts
 */

#define DT_DRV_COMPAT infineon_sdhc_sdio

#include <zephyr/kernel.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/sdhc.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>
#include <soc.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/clock_control/clock_control_ifx_cat1.h>
#include <zephyr/dt-bindings/clock/ifx_clock_source_common.h>
#include <zephyr/sys/util.h>
#include "sdhc_standard_core.h"

#include "cy_sysclk.h"

LOG_MODULE_REGISTER(sdhc_infineon, CONFIG_SDHC_LOG_LEVEL);

#include <zephyr/irq.h>

/* Wrapper control register, at the start of the MXSDHC block */
#define IFX_SDHC_WRAP_CTL        0x0U
#define IFX_SDHC_WRAP_CTL_ENABLE BIT(31)

/* The standard register set follows the wrapper registers */
#define IFX_SDHC_CORE_OFFSET 0x1000U
#define IFX_SDHC_CORE_SIZE   0x1000U

/* General purpose output register, in the vendor area of the standard register set */
#define IFX_SDHC_GP_OUT                         0x534U
#define IFX_SDHC_GP_OUT_CARD_DETECT_EN          BIT(0)
#define IFX_SDHC_GP_OUT_CARD_MECH_WRITE_PROT_EN BIT(1)
#define IFX_SDHC_GP_OUT_CARD_CLOCK_OE           BIT(3)
#define IFX_SDHC_GP_OUT_CARD_IF_PWR_EN_OE       BIT(4)
#define IFX_SDHC_GP_OUT_IO_VOLT_SEL_OE          BIT(5)
#define IFX_SDHC_GP_OUT_CARD_CLOCK_OUT_DLY      GENMASK(7, 6)
#define IFX_SDHC_GP_OUT_CARD_CLOCK_IN_DLY       GENMASK(9, 8)
#define IFX_SDHC_GP_OUT_CARD_CLOCK_DLY                                                             \
	(IFX_SDHC_GP_OUT_CARD_CLOCK_OUT_DLY | IFX_SDHC_GP_OUT_CARD_CLOCK_IN_DLY)

/* Card clock delay selections of the bus speed modes */
#define IFX_SDHC_CLOCK_DLY_HS                                                                      \
	(FIELD_PREP(IFX_SDHC_GP_OUT_CARD_CLOCK_OUT_DLY, 0U) |                                      \
	 FIELD_PREP(IFX_SDHC_GP_OUT_CARD_CLOCK_IN_DLY, 2U))
#define IFX_SDHC_CLOCK_DLY_SDR25                                                                   \
	(FIELD_PREP(IFX_SDHC_GP_OUT_CARD_CLOCK_OUT_DLY, 1U) |                                      \
	 FIELD_PREP(IFX_SDHC_GP_OUT_CARD_CLOCK_IN_DLY, 1U))

/*
 * The timeout clock is the source clock divided by 100: the 1 MHz of the Capabilities
 * register only with the 100 MHz base clock that the register states.
 */
#define IFX_SDHC_TIMEOUT_CLOCK_DIV 100U

/* Three periods of the 400 kHz identification clock, in microseconds */
#define IFX_SDHC_CLOCK_STOP_DELAY_US 8U

/* Each ADMA2 descriptor line transfers up to 64 KiB */
#define IFX_SDHC_ADMA2_LINES 16U

struct sdhc_infineon_config {
	struct sdhc_standard_host_common_config common;
	const struct pinctrl_dev_config *pincfg;
	struct gpio_dt_spec cd_gpio;
	void (*irq_config_func)(void);
	/* Address of the MXSDHC block */
	mem_addr_t base;
#if defined(CONFIG_SOC_FAMILY_INFINEON_EDGE)
	en_clk_dst_t clk_dst;
#endif
	bool no_1_8_v;
};

struct sdhc_infineon_data {
	struct sdhc_standard_host_common_data common;
	uint8_t adma2_table[IFX_SDHC_ADMA2_LINES * sizeof(struct sdhc_adma2_desc)]
		__aligned(sizeof(uint32_t));
	/* Serializes requests and I/O setting changes */
	struct k_mutex lock;
	struct k_spinlock card_irq_lock;
	sdhc_interrupt_cb_t card_irq_cb;
	void *card_irq_user_data;
	bool card_irq_enabled;
#if defined(CONFIG_SOC_FAMILY_INFINEON_EDGE)
	struct ifx_cat1_clock clk;
#endif
};

/* Get the clock that the SD clock divider and the timeout clock derive from */
static void sdhc_infineon_clocks_update(const struct device *dev)
{
	struct sdhc_standard_host_common_data *host = DEV_DATA(dev);
	uint32_t source_hz;

#if defined(CONFIG_SOC_FAMILY_INFINEON_EDGE)
	const struct sdhc_infineon_config *config = dev->config;
	struct sdhc_infineon_data *data = dev->data;

	source_hz = ifx_cat1_utils_peri_pclk_get_frequency(config->clk_dst, &data->clk);
#else
	source_hz = Cy_SysClk_ClkHfGetFrequency(CLK_HF4);
#endif

	host->base_clock_hz = source_hz;
	host->timeout_clock_hz = source_hz / IFX_SDHC_TIMEOUT_CLOCK_DIV;
}

/* Select the card clock input and output delays of a bus speed mode */
static int sdhc_infineon_clock_delay_set(const struct device *dev, enum sdhc_timing_mode timing)
{
	uint32_t gp_out = sdhc_standard_read32(dev, IFX_SDHC_GP_OUT);
	uint32_t delay;
	bool supplied;
	int ret;

	switch (timing) {
	case SDHC_TIMING_HS:
		delay = IFX_SDHC_CLOCK_DLY_HS;
		break;
	case SDHC_TIMING_SDR25:
	case SDHC_TIMING_SDR50:
		delay = IFX_SDHC_CLOCK_DLY_SDR25;
		break;
	default:
		/* Default speed and SDR12 */
		delay = 0U;
		break;
	}

	if ((gp_out & IFX_SDHC_GP_OUT_CARD_CLOCK_DLY) == delay) {
		return 0;
	}

	/* Stop the SD clock while the delays change to avoid glitches */
	supplied = (sdhc_standard_read16(dev, SDHC_REG_CLOCK_CTRL) & SDHC_CLOCK_CONTROL_CARD) != 0U;
	ret = sdhc_standard_sd_clock_stop(dev);
	if (ret != 0) {
		return ret;
	}

	gp_out &= ~IFX_SDHC_GP_OUT_CARD_CLOCK_DLY;
	gp_out |= delay;
	sdhc_standard_write32(dev, IFX_SDHC_GP_OUT, gp_out);

	if (supplied) {
		sdhc_standard_sd_clock_supply(dev);
	}

	return 0;
}

static int sdhc_infineon_request(const struct device *dev, struct sdhc_command *cmd,
				 struct sdhc_data *data)
{
	struct sdhc_infineon_data *dev_data = dev->data;
	k_spinlock_key_t key;
	int ret;

	(void)k_mutex_lock(&dev_data->lock, K_FOREVER);

#if defined(CORE_NAME_CM55_0)
	/*
	 * The controller reaches the DTCM of the CM55 at another address than the CPU does,
	 * which the ADMA2 descriptors of the standard core cannot express. Hide the descriptor
	 * table to transfer such a buffer through the Buffer Data Port.
	 */
	if (data != NULL) {
		bool remapped = cy_DTCMRemapAddr(data->data) != (uint32_t)(uintptr_t)data->data;

		dev_data->common.adma2_table_size = remapped ? 0U : sizeof(dev_data->adma2_table);
	}
#endif

	ret = sdhc_standard_request(dev, cmd, data);

	k_mutex_unlock(&dev_data->lock);

	/*
	 * The card interrupt is masked when it is reported. Its users on this controller, the
	 * AIROC Wi-Fi drivers, enable it once and service the card with data transfers: unmask
	 * it when one ends.
	 */
	if (data != NULL) {
		key = k_spin_lock(&dev_data->card_irq_lock);
		if (dev_data->card_irq_enabled) {
			(void)sdhc_standard_enable_interrupt(dev, dev_data->card_irq_cb,
							     SDHC_INT_SDIO,
							     dev_data->card_irq_user_data);
		}
		k_spin_unlock(&dev_data->card_irq_lock, key);
	}

	return ret;
}

static int sdhc_infineon_set_io(const struct device *dev, struct sdhc_io *ios)
{
	struct sdhc_infineon_data *data = dev->data;
	int ret;

	(void)k_mutex_lock(&data->lock, K_FOREVER);

	/* The clock tree may have changed since the last call */
	sdhc_infineon_clocks_update(dev);

	ret = sdhc_standard_set_io(dev, ios);
	if ((ret == 0) && (ios->timing != 0)) {
		ret = sdhc_infineon_clock_delay_set(dev, ios->timing);
	}

	k_mutex_unlock(&data->lock);

	return ret;
}

static int sdhc_infineon_get_card_present(const struct device *dev)
{
	const struct sdhc_infineon_config *config = dev->config;

	/* Without a card detect GPIO the card is taken as always present */
	if (config->cd_gpio.port == NULL) {
		return 1;
	}

	/* The card detect GPIO is inactive with a card in the slot */
	return (gpio_pin_get_dt(&config->cd_gpio) == 0) ? 1 : 0;
}

static int sdhc_infineon_execute_tuning(const struct device *dev)
{
	ARG_UNUSED(dev);

	/* The controller has no sampling clock tuning, and does not use it for SDR50 */
	return 0;
}

static int sdhc_infineon_enable_interrupt(const struct device *dev, sdhc_interrupt_cb_t callback,
					  int sources, void *user_data)
{
	struct sdhc_infineon_data *data = dev->data;
	k_spinlock_key_t key;
	int ret;

	/* Card detection does not go through the controller */
	if (sources != SDHC_INT_SDIO) {
		return -ENOTSUP;
	}

	key = k_spin_lock(&data->card_irq_lock);
	ret = sdhc_standard_enable_interrupt(dev, callback, sources, user_data);
	if (ret == 0) {
		data->card_irq_cb = callback;
		data->card_irq_user_data = user_data;
		data->card_irq_enabled = true;
	}
	k_spin_unlock(&data->card_irq_lock, key);

	return ret;
}

static int sdhc_infineon_disable_interrupt(const struct device *dev, int sources)
{
	struct sdhc_infineon_data *data = dev->data;
	k_spinlock_key_t key;
	int ret;

	if (sources != SDHC_INT_SDIO) {
		return -ENOTSUP;
	}

	key = k_spin_lock(&data->card_irq_lock);
	data->card_irq_enabled = false;
	ret = sdhc_standard_disable_interrupt(dev, sources);
	k_spin_unlock(&data->card_irq_lock, key);

	return ret;
}

static int sdhc_infineon_init(const struct device *dev)
{
	const struct sdhc_infineon_config *config = dev->config;
	struct sdhc_infineon_data *data = dev->data;
	struct sdhc_host_props *props = &data->common.props;
	int result;

	/* Configure DT provided device signals when available */
	result = pinctrl_apply_state(config->pincfg, PINCTRL_STATE_DEFAULT);
	if (result != 0) {
		return result;
	}

	if (config->cd_gpio.port != NULL) {
		if (!device_is_ready(config->cd_gpio.port)) {
			LOG_ERR("Card detect GPIO device not ready");
			return -ENODEV;
		}

		result = gpio_pin_configure_dt(&config->cd_gpio, GPIO_INPUT);
		if (result < 0) {
			LOG_ERR("Couldn't configure card-detect pin; (%d)", result);
			return result;
		}
	}

#if defined(CONFIG_SOC_FAMILY_INFINEON_EDGE)
	if ((SDHC_Type *)config->base == SDHC0) {
		Cy_SysClk_PeriGroupSlaveInit(CY_MMIO_SDHC0_PERI_NR, CY_MMIO_SDHC0_GROUP_NR,
					     CY_MMIO_SDHC0_SLAVE_NR, CY_MMIO_SDHC0_CLK_HF_NR);
	} else if ((SDHC_Type *)config->base == SDHC1) {
		Cy_SysClk_PeriGroupSlaveInit(CY_MMIO_SDHC1_PERI_NR, CY_MMIO_SDHC1_GROUP_NR,
					     CY_MMIO_SDHC1_SLAVE_NR, CY_MMIO_SDHC1_CLK_HF_NR);
	}

	/* Connect to the peripheral clock */
	if (ifx_cat1_utils_peri_pclk_assign_divider(config->clk_dst, &data->clk) !=
	    CY_RSLT_SUCCESS) {
		return -EIO;
	}
#endif

	k_mutex_init(&data->lock);

	/* Enable the MXSDHC block, which gives access to the standard register set */
	sys_write32(sys_read32(config->base + IFX_SDHC_WRAP_CTL) | IFX_SDHC_WRAP_CTL_ENABLE,
		    config->base + IFX_SDHC_WRAP_CTL);

	sdhc_infineon_clocks_update(dev);
	data->common.adma2_table = data->adma2_table;
	data->common.adma2_table_size = sizeof(data->adma2_table);

	sdhc_standard_host_init(dev);

	/* Stop the clocks of the controller before Software Reset For All, as the PDL does */
	sdhc_standard_write16(dev, SDHC_REG_CLOCK_CTRL, 0U);
	k_busy_wait(IFX_SDHC_CLOCK_STOP_DELAY_US);

	result = sdhc_standard_init(dev);
	if (result != 0) {
		return result;
	}

	/*
	 * Advertise what this driver handles: SD cards, on up to four data lines, and the
	 * UHS-I modes that need no sampling clock tuning and have card clock delays.
	 */
	props->host_caps.bus_8_bit_support = 0U;
	props->host_caps.sdr104_support = 0U;
	props->host_caps.ddr50_support = 0U;
	if (config->no_1_8_v) {
		props->host_caps.sdr50_support = 0U;
	}

	/* Drive the card clock, card power enable and I/O voltage select signals */
	sdhc_standard_write32(dev, IFX_SDHC_GP_OUT,
			      IFX_SDHC_GP_OUT_CARD_DETECT_EN |
				      IFX_SDHC_GP_OUT_CARD_MECH_WRITE_PROT_EN |
				      IFX_SDHC_GP_OUT_CARD_CLOCK_OE |
				      IFX_SDHC_GP_OUT_CARD_IF_PWR_EN_OE |
				      IFX_SDHC_GP_OUT_IO_VOLT_SEL_OE);

	/*
	 * Start the internal clock undivided, as the PDL does when it enables the block: the
	 * CMD and DAT line resets can be requested before the first SD clock is set.
	 */
	result = sdhc_standard_internal_clock_setup(dev, 0U);
	if (result != 0) {
		return result;
	}

	config->irq_config_func();

	return 0;
}

static DEVICE_API(sdhc, sdhc_infineon_api) = {
	.reset = sdhc_standard_reset,
	.request = sdhc_infineon_request,
	.set_io = sdhc_infineon_set_io,
	.get_card_present = sdhc_infineon_get_card_present,
	.execute_tuning = sdhc_infineon_execute_tuning,
	.card_busy = sdhc_standard_card_busy,
	.get_host_props = sdhc_standard_get_host_props,
	.enable_interrupt = sdhc_infineon_enable_interrupt,
	.disable_interrupt = sdhc_infineon_disable_interrupt,
};

#if defined(CONFIG_SOC_FAMILY_INFINEON_EDGE)
/* The devicetree lists the SDIO wakeup interrupt, then the general interrupt */
#define IFX_SDHC_IRQN(n)     DT_INST_IRQN_BY_IDX(n, 1)
#define IFX_SDHC_IRQ_PRIO(n) DT_INST_IRQ_BY_IDX(n, 1, priority)

#define IFX_SDHC_PERI_CLOCK_INIT(n)                                                                \
	.clk = {                                                                                   \
		.block = IFX_CAT1_PERIPHERAL_GROUP_ADJUST(                                         \
			DT_PROP_BY_IDX(DT_INST_PHANDLE(n, clocks), peri_group, 0),                 \
			DT_PROP_BY_IDX(DT_INST_PHANDLE(n, clocks), peri_group, 1),                 \
			DT_INST_PROP_BY_PHANDLE(n, clocks, div_type)),                             \
	},
#elif defined(COMPONENT_CAT1A)
/* The devicetree lists the SDIO wakeup interrupt, which the general interrupt follows */
#define IFX_SDHC_IRQN(n)     (DT_INST_IRQN_BY_IDX(n, 0) + 1)
#define IFX_SDHC_IRQ_PRIO(n) DT_INST_IRQ_BY_IDX(n, 0, priority)

#define IFX_SDHC_PERI_CLOCK_INIT(n)
#endif

#define IFX_SDHC_INIT(n)                                                                           \
                                                                                                   \
	PINCTRL_DT_INST_DEFINE(n);                                                                 \
                                                                                                   \
	static void sdhc_infineon_irq_config_##n(void)                                             \
	{                                                                                          \
		IRQ_CONNECT(IFX_SDHC_IRQN(n), IFX_SDHC_IRQ_PRIO(n), sdhc_standard_isr,             \
			    DEVICE_DT_INST_GET(n), 0);                                             \
		irq_enable(IFX_SDHC_IRQN(n));                                                      \
	}                                                                                          \
                                                                                                   \
	static const struct sdhc_infineon_config sdhc_infineon_##n##_config = {                    \
		.common = SDHC_STANDARD_COMMON_CONFIG_DT_INST_INIT_REG(                            \
			n, NULL, DT_INST_REG_ADDR(n) + IFX_SDHC_CORE_OFFSET, IFX_SDHC_CORE_SIZE),  \
		.pincfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),                                       \
		.cd_gpio = GPIO_DT_SPEC_INST_GET_OR(n, cd_gpios, {0}),                             \
		.irq_config_func = sdhc_infineon_irq_config_##n,                                   \
		.base = DT_INST_REG_ADDR(n),                                                       \
		.no_1_8_v = DT_INST_PROP(n, no_1_8_v),                                             \
		IF_ENABLED(CONFIG_SOC_FAMILY_INFINEON_EDGE,                                        \
			   (.clk_dst = DT_INST_PROP(n, clk_dst),)) };                              \
                                                                                                   \
	static struct sdhc_infineon_data sdhc_infineon_##n##_data = {                              \
		IFX_SDHC_PERI_CLOCK_INIT(n)};                                                      \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, &sdhc_infineon_init, NULL, &sdhc_infineon_##n##_data,             \
			      &sdhc_infineon_##n##_config, POST_KERNEL, CONFIG_SDHC_INIT_PRIORITY, \
			      &sdhc_infineon_api);

DT_INST_FOREACH_STATUS_OKAY(IFX_SDHC_INIT)
