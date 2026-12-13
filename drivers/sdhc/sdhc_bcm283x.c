/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Jonathan Elliot Peace <jep@alphabetiq.com>
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/cache.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/regulator.h>
#include <zephyr/irq.h>
#include <zephyr/logging/log.h>

#include "sdhc_standard_core.h"

LOG_MODULE_REGISTER(sdhc_bcm283x, CONFIG_SDHC_LOG_LEVEL);

/* One descriptor line covers up to 64 KiB */
#define BCM283X_SDHCI_ADMA2_LINES 64U

/* Configuration registers of the BCM2712 controller */
#define BCM2712_CFG_CTRL                0x00U
#define BCM2712_CFG_CTRL_CD_TEST_ENABLE BIT(31)
#define BCM2712_CFG_CTRL_CD_TEST_LEVEL  BIT(30)
#define BCM2712_CFG_PIN_SELECT          0x44U
#define BCM2712_CFG_PIN_SELECT_MASK     GENMASK(1, 0)
#define BCM2712_CFG_PIN_SELECT_SD       BIT(1)
#define BCM2712_CFG_CQ_CAP              0x4cU
#define BCM2712_CFG_CQ_CAP_TIMER_MULT   (3U << 12)
#define BCM2712_CFG_MAX_50MHZ           0x1acU
#define BCM2712_CFG_MAX_50MHZ_OVERRIDE  BIT(31)
#define BCM2712_CFG_MAX_50MHZ_ENABLE    BIT(0)

struct bcm283x_sdhci_config {
	struct sdhc_standard_host_common_config common;
	void (*irq_config)(void);
	const struct device *clock_dev;
	clock_control_subsys_t clock_id;
	bool broken_cd;
	bool no_1_8_v;
#if DT_HAS_COMPAT_STATUS_OKAY(brcm_bcm2712_sdhci)
	uintptr_t cfg_addr;
	size_t cfg_size;
#endif
#ifdef CONFIG_GPIO
	struct gpio_dt_spec cd_gpio;
#endif
#ifdef CONFIG_SDHC_STANDARD_CORE_EXTERNAL_DMA
	const struct device *dma_dev;
	uint32_t dma_slot;
	uint32_t data_port;
#endif
#ifdef CONFIG_PINCTRL
	const struct pinctrl_dev_config *pcfg;
#endif
#ifdef CONFIG_REGULATOR
	const struct device *vmmc;
	const struct device *vqmmc;
#endif
};

struct bcm283x_sdhci_data {
	struct sdhc_standard_host_common_data common;
#if DT_HAS_COMPAT_STATUS_OKAY(brcm_bcm2712_sdhci)
	mm_reg_t cfg_base;
#endif
	uint8_t adma2_table[BCM283X_SDHCI_ADMA2_LINES * sizeof(struct sdhc_adma2_desc)]
		__aligned(sizeof(uint32_t));
#ifdef CONFIG_SDHC_STANDARD_CORE_EXTERNAL_DMA
	struct k_sem dma_sem;
	uint32_t dma_channel;
	int dma_status;
#endif
};

#ifdef CONFIG_SDHC_STANDARD_CORE_EXTERNAL_DMA
static void bcm283x_sdhci_dma_callback(const struct device *dma_dev, void *user_data,
				       uint32_t channel, int status)
{
	struct bcm283x_sdhci_data *data = user_data;

	data->dma_status = status;
	k_sem_give(&data->dma_sem);
}

static int bcm283x_sdhci_dma_start(const struct device *dev, struct sdhc_data *xfer, bool read)
{
	const struct bcm283x_sdhci_config *config = dev->config;
	struct bcm283x_sdhci_data *data = dev->data;
	size_t len = (size_t)xfer->block_size * xfer->blocks;
	size_t cache_line = sys_cache_data_line_size_get();
	struct dma_block_config block = {
		.block_size = len,
	};
	struct dma_config dma_cfg = {
		.dma_slot = config->dma_slot,
		.source_data_size = sizeof(uint32_t),
		.dest_data_size = sizeof(uint32_t),
		.block_count = 1U,
		.head_block = &block,
		.dma_callback = bcm283x_sdhci_dma_callback,
		.user_data = data,
	};
	int ret;

	/* The engine moves 32-bit words */
	if (!IS_ALIGNED(xfer->data, sizeof(uint32_t)) || !IS_ALIGNED(len, sizeof(uint32_t))) {
		return -ENOTSUP;
	}

	/* The engine does not see the data cache: only whole cache lines are safe */
	if ((cache_line != 0U) &&
	    (!IS_ALIGNED(xfer->data, cache_line) || !IS_ALIGNED(len, cache_line))) {
		return -ENOTSUP;
	}

	if (read) {
		dma_cfg.channel_direction = PERIPHERAL_TO_MEMORY;
		block.source_address = config->data_port;
		block.source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
		block.dest_address = (uintptr_t)xfer->data;
		block.dest_addr_adj = DMA_ADDR_ADJ_INCREMENT;
		(void)sys_cache_data_flush_and_invd_range(xfer->data, len);
	} else {
		dma_cfg.channel_direction = MEMORY_TO_PERIPHERAL;
		block.source_address = (uintptr_t)xfer->data;
		block.source_addr_adj = DMA_ADDR_ADJ_INCREMENT;
		block.dest_address = config->data_port;
		block.dest_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
		(void)sys_cache_data_flush_range(xfer->data, len);
	}

	ret = dma_config(config->dma_dev, data->dma_channel, &dma_cfg);
	if (ret != 0) {
		LOG_ERR("Failed to configure DMA");
		return ret;
	}

	k_sem_reset(&data->dma_sem);

	ret = dma_start(config->dma_dev, data->dma_channel);
	if (ret != 0) {
		LOG_ERR("Failed to start DMA");
	}

	return ret;
}

static int bcm283x_sdhci_dma_stop(const struct device *dev, k_timepoint_t end, int status)
{
	const struct bcm283x_sdhci_config *config = dev->config;
	struct bcm283x_sdhci_data *data = dev->data;
	int ret = status;

	/* The controller is done: wait for the engine to move the last words */
	if (status == 0) {
		ret = k_sem_take(&data->dma_sem, sys_timepoint_timeout(end));
		if (ret != 0) {
			LOG_ERR("DMA timed out");
			ret = -ETIMEDOUT;
		} else if (data->dma_status != DMA_STATUS_COMPLETE) {
			LOG_ERR("DMA failed");
			ret = -EIO;
		}
	}

	(void)dma_stop(config->dma_dev, data->dma_channel);

	return ret;
}
#endif /* CONFIG_SDHC_STANDARD_CORE_EXTERNAL_DMA */

static int bcm283x_sdhci_set_io(const struct device *dev, struct sdhc_io *ios)
{
	int ret;

#ifdef CONFIG_REGULATOR
	const struct bcm283x_sdhci_config *config = dev->config;
	struct bcm283x_sdhci_data *data = dev->data;
	bool was_on = data->common.io.power_mode == SDHC_POWER_ON;
	bool power_on = (ios->power_mode == SDHC_POWER_ON) && !was_on;
	bool power_off = (ios->power_mode == SDHC_POWER_OFF) && was_on;

	if ((config->vqmmc != NULL) && (ios->signal_voltage != 0) &&
	    (ios->signal_voltage != data->common.io.signal_voltage)) {
		int32_t uv = (ios->signal_voltage == SD_VOL_1_8_V) ? 1800000 : 3300000;

		ret = regulator_set_voltage(config->vqmmc, uv, uv);
		if (ret != 0) {
			return ret;
		}
	}

	if ((config->vmmc != NULL) && power_on) {
		ret = regulator_enable(config->vmmc);
		if (ret != 0) {
			return ret;
		}
	}
#endif /* CONFIG_REGULATOR */

	ret = sdhc_standard_set_io(dev, ios);

#ifdef CONFIG_REGULATOR
	/* Power off after the controller, or after a failed power on */
	if ((config->vmmc != NULL) && (((ret == 0) && power_off) || ((ret != 0) && power_on))) {
		(void)regulator_disable(config->vmmc);
	}
#endif /* CONFIG_REGULATOR */

	return ret;
}

static int bcm283x_sdhci_get_card_present(const struct device *dev)
{
	const struct bcm283x_sdhci_config *config = dev->config;

	if (config->broken_cd) {
		return 1;
	}

#ifdef CONFIG_GPIO
	if (config->cd_gpio.port != NULL) {
		return gpio_pin_get_dt(&config->cd_gpio);
	}
#endif /* CONFIG_GPIO */

	return sdhc_standard_get_card_present(dev);
}

static int bcm283x_sdhci_enable_interrupt(const struct device *dev, sdhc_interrupt_cb_t callback,
					  int sources, void *user_data)
{
	const struct bcm283x_sdhci_config *config = dev->config;
	int detect_sources = sources & (SDHC_INT_INSERTED | SDHC_INT_REMOVED);
	bool detect_line = !config->broken_cd;

#ifdef CONFIG_GPIO
	if (config->cd_gpio.port != NULL) {
		detect_line = false;
	}
#endif /* CONFIG_GPIO */

	/* The controller reports changes of its own card detect line only */
	if ((detect_sources != 0) && !detect_line) {
		return -ENOTSUP;
	}

	return sdhc_standard_enable_interrupt(dev, callback, sources, user_data);
}

static int bcm283x_sdhci_get_host_props(const struct device *dev, struct sdhc_host_props *props)
{
	const struct bcm283x_sdhci_config *config = dev->config;
	int ret;

	ret = sdhc_standard_get_host_props(dev, props);
	if (ret != 0) {
		return ret;
	}

#ifdef CONFIG_REGULATOR
	if ((config->vqmmc != NULL) && !config->no_1_8_v) {
		return 0;
	}
#else
	ARG_UNUSED(config);
#endif /* CONFIG_REGULATOR */

	/* The controller does not switch the I/O supply of the slot */
	props->host_caps.vol_180_support = 0U;

	return 0;
}

static int bcm283x_sdhci_host_init(const struct device *dev)
{
	const struct bcm283x_sdhci_config *config = dev->config;
	struct bcm283x_sdhci_data *data = dev->data;
	int ret;

#ifdef CONFIG_REGULATOR
	if ((config->vmmc != NULL) && !device_is_ready(config->vmmc)) {
		LOG_ERR_DEVICE_NOT_READY(config->vmmc);
		return -ENODEV;
	}

	if ((config->vqmmc != NULL) && !device_is_ready(config->vqmmc)) {
		LOG_ERR_DEVICE_NOT_READY(config->vqmmc);
		return -ENODEV;
	}
#endif /* CONFIG_REGULATOR */

#ifdef CONFIG_PINCTRL
	if (config->pcfg != NULL) {
		ret = pinctrl_apply_state(config->pcfg, PINCTRL_STATE_DEFAULT);
		if (ret != 0) {
			return ret;
		}
	}
#endif /* CONFIG_PINCTRL */

#ifdef CONFIG_GPIO
	if (config->cd_gpio.port != NULL) {
		if (!gpio_is_ready_dt(&config->cd_gpio)) {
			LOG_ERR_DEVICE_NOT_READY(config->cd_gpio.port);
			return -ENODEV;
		}

		ret = gpio_pin_configure_dt(&config->cd_gpio, GPIO_INPUT);
		if (ret != 0) {
			return ret;
		}
	}
#endif /* CONFIG_GPIO */

#ifdef CONFIG_SDHC_STANDARD_CORE_EXTERNAL_DMA
	if (config->dma_dev != NULL) {
		if (!device_is_ready(config->dma_dev)) {
			LOG_ERR_DEVICE_NOT_READY(config->dma_dev);
			return -ENODEV;
		}

		ret = dma_request_channel(config->dma_dev, NULL);
		if (ret < 0) {
			LOG_ERR("Failed to get a DMA channel");
			return ret;
		}

		data->dma_channel = ret;
		k_sem_init(&data->dma_sem, 0, 1);
		data->common.ext_dma_start = bcm283x_sdhci_dma_start;
		data->common.ext_dma_stop = bcm283x_sdhci_dma_stop;
	}
#endif /* CONFIG_SDHC_STANDARD_CORE_EXTERNAL_DMA */

	ret = clock_control_on(config->clock_dev, config->clock_id);
	if (ret != 0) {
		LOG_ERR("Failed to enable clock control");
		return ret;
	}

	sdhc_standard_host_init(dev);

	/* The Capabilities register does not hold the rate of the input clock */
	ret = clock_control_get_rate(config->clock_dev, config->clock_id,
				     &data->common.base_clock_hz);
	if (ret != 0) {
		LOG_ERR("Failed to get clock rate");
		return ret;
	}

	data->common.adma2_table = data->adma2_table;
	data->common.adma2_table_size = sizeof(data->adma2_table);

	return 0;
}

#if DT_HAS_COMPAT_STATUS_OKAY(brcm_bcm2835_sdhci)
static int bcm2835_sdhci_set_io(const struct device *dev, struct sdhc_io *ios)
{
	struct sdhc_io host_ios = *ios;

	/* The controller has no High Speed Enable */
	if (ios->timing == SDHC_TIMING_HS) {
		host_ios.timing = SDHC_TIMING_LEGACY;
	}

	return bcm283x_sdhci_set_io(dev, &host_ios);
}

static int bcm2835_sdhci_init(const struct device *dev)
{
	const struct bcm283x_sdhci_config *config = dev->config;
	struct bcm283x_sdhci_data *data = dev->data;
	int ret;

	ret = bcm283x_sdhci_host_init(dev);
	if (ret != 0) {
		return ret;
	}

	/* The data timeout counts SD clock cycles: the fastest clock gives the shortest */
	data->common.timeout_clock_hz = data->common.props.f_max;

	ret = sdhc_standard_init(dev);
	if (ret != 0) {
		return ret;
	}

	/* The Capabilities register reads as zero */
	data->common.props.host_caps.vol_330_support = 1U;
	data->common.props.host_caps.high_spd_support = 1U;

	/*
	 * Software Reset For All leaves earlier data in the buffer and Command Inhibit set.
	 * The line resets need the internal clock.
	 */
	ret = sdhc_standard_clock_set(dev, data->common.props.f_min);
	if (ret != 0) {
		return ret;
	}

	ret = sdhc_standard_sw_reset(dev, SDHC_REG_SW_RESET_CMD | SDHC_REG_SW_RESET_DAT);
	if (ret != 0) {
		return ret;
	}

	ret = sdhc_standard_clock_set(dev, 0U);
	if (ret != 0) {
		return ret;
	}

	config->irq_config();

	return 0;
}
#endif /* DT_HAS_COMPAT_STATUS_OKAY(brcm_bcm2835_sdhci) */

#if DT_HAS_COMPAT_STATUS_OKAY(brcm_bcm2711_emmc2)
static int bcm2711_sdhci_init(const struct device *dev)
{
	const struct bcm283x_sdhci_config *config = dev->config;
	int ret;

	ret = bcm283x_sdhci_host_init(dev);
	if (ret != 0) {
		return ret;
	}

	ret = sdhc_standard_init(dev);
	if (ret != 0) {
		return ret;
	}

	config->irq_config();

	return 0;
}
#endif /* DT_HAS_COMPAT_STATUS_OKAY(brcm_bcm2711_emmc2) */

#if DT_HAS_COMPAT_STATUS_OKAY(brcm_bcm2712_sdhci)
static void bcm2712_sdhci_setup(const struct device *dev)
{
	const struct bcm283x_sdhci_config *config = dev->config;
	struct bcm283x_sdhci_data *data = dev->data;
	uint32_t val;

	val = sys_read32(data->cfg_base + BCM2712_CFG_PIN_SELECT);
	val &= ~BCM2712_CFG_PIN_SELECT_MASK;
	val |= BCM2712_CFG_PIN_SELECT_SD;
	sys_write32(val, data->cfg_base + BCM2712_CFG_PIN_SELECT);

	/* The card detect input is not wired: hold it at card inserted */
	val = sys_read32(data->cfg_base + BCM2712_CFG_CTRL);
	val &= ~BCM2712_CFG_CTRL_CD_TEST_LEVEL;
	val |= BCM2712_CFG_CTRL_CD_TEST_ENABLE;
	sys_write32(val, data->cfg_base + BCM2712_CFG_CTRL);

	/* Rate of the input clock in MHz, for the timers of the controller */
	sys_write32(BCM2712_CFG_CQ_CAP_TIMER_MULT | MAX(data->common.base_clock_hz / MHZ(1), 1U),
		    data->cfg_base + BCM2712_CFG_CQ_CAP);

	if (!config->no_1_8_v) {
		/* Above high speed the clock goes through the delay line */
		val = sys_read32(data->cfg_base + BCM2712_CFG_MAX_50MHZ);
		val &= ~BCM2712_CFG_MAX_50MHZ_ENABLE;
		val |= BCM2712_CFG_MAX_50MHZ_OVERRIDE;
		sys_write32(val, data->cfg_base + BCM2712_CFG_MAX_50MHZ);
	}
}

static int bcm2712_sdhci_reset(const struct device *dev)
{
	int ret;

	ret = sdhc_standard_reset(dev);
	if (ret == 0) {
		bcm2712_sdhci_setup(dev);
	}

	return ret;
}

static int bcm2712_sdhci_init(const struct device *dev)
{
	const struct bcm283x_sdhci_config *config = dev->config;
	struct bcm283x_sdhci_data *data = dev->data;
	int ret;

	ret = bcm283x_sdhci_host_init(dev);
	if (ret != 0) {
		return ret;
	}

	ret = sdhc_standard_init(dev);
	if (ret != 0) {
		return ret;
	}

	device_map(&data->cfg_base, config->cfg_addr, config->cfg_size, K_MEM_CACHE_NONE);
	bcm2712_sdhci_setup(dev);

	config->irq_config();

	return 0;
}
#endif /* DT_HAS_COMPAT_STATUS_OKAY(brcm_bcm2712_sdhci) */

#define BCM283X_SDHCI_INIT(node_id, init_fn, reset_fn, set_io_fn)                                  \
	IF_ENABLED(DT_PINCTRL_HAS_IDX(node_id, 0), (PINCTRL_DT_DEFINE(node_id);))                  \
                                                                                                   \
	static void bcm283x_sdhci_irq_config_##node_id(void)                                       \
	{                                                                                          \
		IF_ENABLED(DT_IRQ_HAS_IDX(node_id, 0),                                             \
			   (IRQ_CONNECT(DT_IRQN(node_id), DT_IRQ(node_id, priority),               \
					sdhc_standard_isr, DEVICE_DT_GET(node_id),                 \
					DT_IRQ(node_id, flags));                                   \
			    irq_enable(DT_IRQN(node_id));))                                        \
	}                                                                                          \
                                                                                                   \
	static const struct bcm283x_sdhci_config bcm283x_sdhci_config_##node_id = {                \
		.common = SDHC_STANDARD_COMMON_CONFIG_DT_INIT(node_id, NULL),                      \
		.irq_config = bcm283x_sdhci_irq_config_##node_id,                                  \
		.broken_cd = DT_PROP(node_id, broken_cd) ||                                        \
			     DT_PROP_OR(node_id, non_removable, false),                            \
		.no_1_8_v = DT_PROP_OR(node_id, no_1_8_v, false),                                  \
		.clock_dev = DEVICE_DT_GET(DT_CLOCKS_CTLR(node_id)),                               \
		IF_ENABLED(DT_PHA_HAS_CELL_AT_IDX(node_id, clocks, 0, id),                         \
			   (.clock_id = (clock_control_subsys_t)DT_CLOCKS_CELL(node_id, id),))     \
		IF_ENABLED(DT_NODE_HAS_COMPAT(node_id, brcm_bcm2712_sdhci),                        \
			   (.cfg_addr = DT_REG_ADDR_BY_NAME(node_id, cfg),                         \
			    .cfg_size = DT_REG_SIZE_BY_NAME(node_id, cfg),))                       \
		IF_ENABLED(CONFIG_GPIO,                                                            \
			   (.cd_gpio = GPIO_DT_SPEC_GET_OR(node_id, cd_gpios, {0}),))              \
		IF_ENABLED(DT_PINCTRL_HAS_IDX(node_id, 0),                                         \
			   (.pcfg = PINCTRL_DT_DEV_CONFIG_GET(node_id),))                          \
		IF_ENABLED(CONFIG_REGULATOR,                                                       \
			   (.vmmc = DEVICE_DT_GET_OR_NULL(DT_PHANDLE(node_id, vmmc_supply)),       \
			    .vqmmc = DEVICE_DT_GET_OR_NULL(DT_PHANDLE(node_id, vqmmc_supply)),))   \
		IF_ENABLED(CONFIG_SDHC_STANDARD_CORE_EXTERNAL_DMA,                                 \
			   (.dma_dev = DEVICE_DT_GET_OR_NULL(DT_DMAS_CTLR_BY_IDX(node_id, 0)),     \
			    .dma_slot = DT_PHA_BY_IDX_OR(node_id, dmas, 0, dreq, 0),               \
			    .data_port = DT_REG_ADDR(node_id) + SDHC_REG_BUF_DATA_PORT,))          \
	};                                                                                         \
                                                                                                   \
	static struct bcm283x_sdhci_data bcm283x_sdhci_data_##node_id = {                          \
		.common.polling = !DT_IRQ_HAS_IDX(node_id, 0),                                     \
	};                                                                                         \
                                                                                                   \
	static DEVICE_API(sdhc, bcm283x_sdhci_api_##node_id) = {                                   \
		.reset = reset_fn,                                                                 \
		.request = sdhc_standard_request,                                                  \
		.set_io = set_io_fn,                                                               \
		.get_card_present = bcm283x_sdhci_get_card_present,                                \
		.execute_tuning = sdhc_standard_execute_tuning,                                    \
		.card_busy = sdhc_standard_card_busy,                                              \
		.get_host_props = bcm283x_sdhci_get_host_props,                                    \
		.enable_interrupt = bcm283x_sdhci_enable_interrupt,                                \
		.disable_interrupt = sdhc_standard_disable_interrupt,                              \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_DEFINE(node_id, init_fn, NULL, &bcm283x_sdhci_data_##node_id,                    \
			 &bcm283x_sdhci_config_##node_id, POST_KERNEL, CONFIG_SDHC_INIT_PRIORITY,  \
			 &bcm283x_sdhci_api_##node_id);

DT_FOREACH_STATUS_OKAY_VARGS(brcm_bcm2835_sdhci, BCM283X_SDHCI_INIT, bcm2835_sdhci_init,
			     sdhc_standard_reset, bcm2835_sdhci_set_io)
DT_FOREACH_STATUS_OKAY_VARGS(brcm_bcm2711_emmc2, BCM283X_SDHCI_INIT, bcm2711_sdhci_init,
			     sdhc_standard_reset, bcm283x_sdhci_set_io)
DT_FOREACH_STATUS_OKAY_VARGS(brcm_bcm2712_sdhci, BCM283X_SDHCI_INIT, bcm2712_sdhci_init,
			     bcm2712_sdhci_reset, bcm283x_sdhci_set_io)
