/*
 * Copyright (C) 2023 Intel Corporation
 * Copyright (C) 2026 Altera Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT cdns_sdhc

#include "sdhc_cdns.h"

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(cdns_sdhc, CONFIG_SDHC_LOG_LEVEL);

static int sdhc_cdns_get_card_present(const struct device *dev)
{
	const struct sdhc_cdns_config *config = dev->config;

	if (config->broken_cd) {
		return 1;
	}

	return sdhc_standard_get_card_present(dev);
}

/*
 * The standard core offers 1.8 V signalling only with SDR50 or a faster mode,
 * which the PHY is not configured for. SD cards also signal at 1.8 V in
 * SDR12 and SDR25, so the driver switches the bus IO lines supply and the
 * 1.8V Signaling Enable bit itself.
 */
static int sdhc_cdns_signal_voltage_switch(const struct device *dev, enum sd_voltage voltage)
{
	const struct sdhc_cdns_config *config = dev->config;
	bool to_1v8 = (voltage == SD_VOL_1_8_V);
	int32_t supply_uv = to_1v8 ? SDHC_CDNS_VQMMC_1_8_UV : SDHC_CDNS_VQMMC_3_3_UV;
	uint16_t clock_ctrl;
	uint16_t host_ctrl2;
	bool clock_was_on;
	bool is_1v8;
	int ret;

	clock_ctrl = sdhc_standard_read16(dev, SDHC_REG_CLOCK_CTRL);
	clock_was_on = (clock_ctrl & SDHC_REG_CLOCK_CTRL_SD_CLK_EN) != 0U;

	ret = sdhc_standard_sd_clock_stop(dev);
	if (ret != 0) {
		return ret;
	}

	ret = regulator_set_voltage(config->vqmmc, supply_uv, supply_uv);
	if (ret != 0) {
		LOG_ERR("Failed to set the bus IO supply to %d uV: %d", supply_uv, ret);
		return ret;
	}

	host_ctrl2 = sdhc_standard_read16(dev, SDHC_REG_HOST_CTRL2);
	if (to_1v8) {
		host_ctrl2 |= SDHC_REG_HOST_CTRL2_18V_SIG_EN;
	} else {
		host_ctrl2 &= ~SDHC_REG_HOST_CTRL2_18V_SIG_EN;
	}
	sdhc_standard_write16(dev, SDHC_REG_HOST_CTRL2, host_ctrl2);

	k_msleep(SDHC_CDNS_VQMMC_SETTLE_MS);

	/* The controller clears 1.8V Signaling Enable when the switch fails */
	host_ctrl2 = sdhc_standard_read16(dev, SDHC_REG_HOST_CTRL2);
	is_1v8 = (host_ctrl2 & SDHC_REG_HOST_CTRL2_18V_SIG_EN) != 0U;
	if (is_1v8 != to_1v8) {
		LOG_ERR("Signal voltage switch to %s failed", sd_voltage_str(voltage));
		ret = -EIO;
	}

	if (clock_was_on) {
		sdhc_standard_sd_clock_supply(dev);
	}

	return ret;
}

static int sdhc_cdns_signal_voltage_set(const struct device *dev, enum sd_voltage voltage)
{
	struct sdhc_cdns_data *sd_data = dev->data;
	struct sdhc_standard_host_common_data *standard = &sd_data->standard;
	int ret;

	(void)k_mutex_lock(&standard->lock, K_FOREVER);

	ret = sdhc_cdns_signal_voltage_switch(dev, voltage);
	if (ret == 0) {
		/* Keeps sdhc_standard_set_io() from switching the voltage again */
		standard->io.signal_voltage = voltage;
	}

	k_mutex_unlock(&standard->lock);

	return ret;
}

static int sdhc_cdns_set_io(const struct device *dev, struct sdhc_io *ios)
{
	const struct sdhc_cdns_config *config = dev->config;
	struct sdhc_cdns_data *sd_data = dev->data;
	bool voltage_changes;
	int ret;

	voltage_changes = (ios->signal_voltage != 0) &&
			  (ios->signal_voltage != sd_data->standard.io.signal_voltage);

	if ((config->vqmmc != NULL) && voltage_changes) {
		ret = sdhc_cdns_signal_voltage_set(dev, ios->signal_voltage);
		if (ret != 0) {
			return ret;
		}
	}

	if ((ios->timing != 0) && (ios->timing != sd_data->timing_mode)) {
		/* The core supplies the SD clock again once it has changed the timing */
		ret = sdhc_standard_sd_clock_stop(dev);
		if (ret != 0) {
			return ret;
		}

		sd_data->timing_mode = ios->timing;
		ret = sdhc_cdns_quirk_phy_config(dev);
		if (ret != 0) {
			LOG_ERR("Failed to configure phy %d", ret);
			sd_data->timing_mode = 0U;
			return ret;
		}
	}

	return sdhc_standard_set_io(dev, ios);
}

static bool sdhc_cdns_supports_1v8(const struct device *dev)
{
	const struct sdhc_cdns_config *config = dev->config;
	const struct sdhc_cdns_data *sd_data = dev->data;

	if (config->vqmmc == NULL) {
		return false;
	}

	/* The controller must support 1.8 V and the bus IO lines supply must provide it */
	if (sd_data->standard.props.host_caps.vol_180_support == 0U) {
		return false;
	}

	return regulator_is_supported_voltage(config->vqmmc, SDHC_CDNS_VQMMC_1_8_UV,
					      SDHC_CDNS_VQMMC_1_8_UV);
}

static int sdhc_cdns_get_host_props(const struct device *dev, struct sdhc_host_props *props)
{
	int ret;

	ret = sdhc_standard_get_host_props(dev, props);
	if (ret != 0) {
		return ret;
	}

	props->host_caps.vol_180_support = sdhc_cdns_supports_1v8(dev) ? 1U : 0U;

	return 0;
}

static int sdhc_cdns_supplies_init(const struct device *dev)
{
	const struct sdhc_cdns_config *config = dev->config;
	int ret;

	if (config->vqmmc == NULL) {
		return 0;
	}

	if (!device_is_ready(config->vqmmc)) {
		LOG_ERR_DEVICE_NOT_READY(config->vqmmc);
		return -ENODEV;
	}

	/* Cards start at 3.3 V signalling */
	ret = regulator_set_voltage(config->vqmmc, SDHC_CDNS_VQMMC_3_3_UV, SDHC_CDNS_VQMMC_3_3_UV);
	if (ret != 0) {
		LOG_ERR("Failed to set the bus IO supply to 3.3 V: %d", ret);
		return ret;
	}

	ret = regulator_enable(config->vqmmc);
	if (ret != 0) {
		LOG_ERR("Failed to enable the bus IO supply: %d", ret);
	}

	return ret;
}

static int sdhc_cdns_resets_toggle(const struct device *dev)
{
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(resets)
	const struct sdhc_cdns_config *config = dev->config;
	int ret;

	for (size_t i = 0; i < config->num_resets; i++) {
		if (!device_is_ready(config->resets[i].dev)) {
			LOG_ERR_DEVICE_NOT_READY(config->resets[i].dev);
			return -ENODEV;
		}

		ret = reset_line_toggle_dt(&config->resets[i]);
		if (ret != 0) {
			LOG_ERR("Reset line %u failed: %d", config->resets[i].id, ret);
			return ret;
		}
	}
#else
	ARG_UNUSED(dev);
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(resets) */

	return 0;
}

static int sdhc_cdns_init(const struct device *dev)
{
	const struct sdhc_cdns_config *config = dev->config;
	struct sdhc_cdns_data *sd_data = dev->data;
	struct sdhc_standard_host_common_data *standard = &sd_data->standard;
	struct sdhc_host_caps *host_caps = &standard->props.host_caps;
	int ret;

	/*
	 * sdhc_standard_host_init() is not used: it reads the capabilities
	 * before the reset lines are released.
	 */
	DEVICE_MMIO_NAMED_MAP(dev, sdhc_base, K_MEM_CACHE_NONE);
	sdhc_common_dt_props_init(&standard->props, &config->standard.common);

	if (config->host_size != 0U) {
		device_map(&sd_data->host_base, config->host_phys, config->host_size,
			   K_MEM_CACHE_NONE);
	}

	if (!device_is_ready(config->clock_dev)) {
		LOG_ERR_DEVICE_NOT_READY(config->clock_dev);
		return -ENODEV;
	}

	ret = sdhc_cdns_supplies_init(dev);
	if (ret != 0) {
		return ret;
	}

	ret = sdhc_cdns_resets_toggle(dev);
	if (ret != 0) {
		return ret;
	}

	ret = sdhc_cdns_quirk_phy_init(dev);
	if (ret != 0) {
		LOG_ERR("Failed to initialize phy: %d", ret);
		return ret;
	}

	standard->adma2_table = sd_data->adma2_table;
	standard->adma2_table_size = sizeof(sd_data->adma2_table);
	standard->polling = config->irq_config_fn == NULL;

	ret = sdhc_standard_init(dev);
	if (ret != 0) {
		return ret;
	}

	/* The PHY is only configured up to SDR25, so SDR50/SDR104/DDR50 are not offered */
	host_caps->sdr50_support = 0U;
	host_caps->sdr104_support = 0U;
	host_caps->ddr50_support = 0U;

	if (host_caps->sd_base_clk == 0U) {
		ret = clock_control_get_rate(config->clock_dev, config->clock_id,
					     &standard->base_clock_hz);
		if (ret != 0) {
			LOG_ERR("Failed to get clock rate");
			return ret;
		}
	}

	if (config->irq_config_fn != NULL) {
		config->irq_config_fn();
	}

	return 0;
}

static DEVICE_API(sdhc, sdhc_cdns_api) = {
	.reset = sdhc_standard_reset,
	.request = sdhc_standard_request,
	.set_io = sdhc_cdns_set_io,
	.get_card_present = sdhc_cdns_get_card_present,
	.card_busy = sdhc_standard_card_busy,
	.get_host_props = sdhc_cdns_get_host_props,
	.enable_interrupt = sdhc_standard_enable_interrupt,
	.disable_interrupt = sdhc_standard_disable_interrupt,
};

/* clang-format off */
#define SDHC_CDNS_IRQ_CONFIG_DEFINE(n)                                                             \
	IF_ENABLED(DT_INST_NODE_HAS_PROP(n, interrupts),                                           \
		   (static void sdhc_cdns_irq_config_##n(void)                                     \
		    {                                                                              \
			    IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority),                 \
					sdhc_standard_isr, DEVICE_DT_INST_GET(n),                  \
					DT_INST_IRQ(n, flags));                                    \
			    irq_enable(DT_INST_IRQN(n));                                           \
		    }))

#define SDHC_CDNS_IRQ_CONFIG_INIT(n)                                                               \
	IF_ENABLED(DT_INST_NODE_HAS_PROP(n, interrupts),                                           \
		   (.irq_config_fn = sdhc_cdns_irq_config_##n,))

#define SDHC_CDNS_HOST_REG_INIT(n)                                                                 \
	IF_ENABLED(DT_INST_REG_HAS_NAME(n, host),                                                  \
		   (.host_phys = DT_INST_REG_ADDR_BY_NAME(n, host),                                \
		    .host_size = DT_INST_REG_SIZE_BY_NAME(n, host),))

#define SDHC_CDNS_CLOCK_INIT(n)                                                                    \
	.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                                        \
	IF_ENABLED(DT_INST_PHA_HAS_CELL_AT_IDX(n, clocks, 0, clkid),                               \
		(.clock_id = (clock_control_subsys_t)DT_INST_CLOCKS_CELL(n, clkid),))

#define SDHC_CDNS_RESET_SPEC(node_id, prop, idx) RESET_DT_SPEC_GET_BY_IDX(node_id, idx)

#define SDHC_CDNS_RESET_DEFINE(n)                                                                  \
	IF_ENABLED(DT_INST_NODE_HAS_PROP(n, resets),                                               \
		   (static const struct reset_dt_spec sdhc_cdns_resets##n[] = {                    \
			    DT_INST_FOREACH_PROP_ELEM_SEP(n, resets, SDHC_CDNS_RESET_SPEC, (,))};))

#define SDHC_CDNS_RESET_INIT(n)                                                                    \
	IF_ENABLED(DT_INST_NODE_HAS_PROP(n, resets),                                               \
		   (.resets = sdhc_cdns_resets##n, .num_resets = ARRAY_SIZE(sdhc_cdns_resets##n),))

#define SDHC_CDNS_INIT(n)                                                                          \
	SDHC_CDNS_IRQ_CONFIG_DEFINE(n)                                                             \
	SDHC_CDNS_RESET_DEFINE(n)                                                                  \
	static struct sdhc_cdns_data sdhc_cdns_data##n;                                            \
	static const struct sdhc_cdns_config sdhc_cdns_config_##n = {                              \
		.standard = SDHC_STANDARD_COMMON_CONFIG_DT_INST_INIT_REG(                          \
			n, NULL, DT_INST_REG_ADDR_BY_NAME(n, slot),                                \
			DT_INST_REG_SIZE_BY_NAME(n, slot)),                                        \
		SDHC_CDNS_HOST_REG_INIT(n)                                                         \
		SDHC_CDNS_CLOCK_INIT(n)                                                            \
		SDHC_CDNS_RESET_INIT(n)                                                            \
		SDHC_CDNS_IRQ_CONFIG_INIT(n)                                                       \
		.broken_cd = DT_INST_PROP(n, broken_cd),                                           \
		.quirks = SDHC_CDNS_QUIRK_GET(n),                                                  \
		.quirk_config = SDHC_CDNS_QUIRK_CONFIG_GET(n),                                     \
		.vqmmc = DEVICE_DT_GET_OR_NULL(DT_INST_PHANDLE(n, vqmmc_supply)),                  \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, sdhc_cdns_init, NULL, &sdhc_cdns_data##n, &sdhc_cdns_config_##n,  \
			      POST_KERNEL, CONFIG_SDHC_INIT_PRIORITY, &sdhc_cdns_api);

DT_INST_FOREACH_STATUS_OKAY(SDHC_CDNS_INIT)
/* clang-format on */
