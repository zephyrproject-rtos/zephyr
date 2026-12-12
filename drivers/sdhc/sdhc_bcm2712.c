/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-FileCopyrightText: Copyright 2026, Analog Devices Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT brcm_bcm2712_sdhci

#include <string.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/regulator.h>
#include <zephyr/irq.h>
#include <zephyr/logging/log.h>
#include <zephyr/sd/sd_spec.h>
#include <zephyr/sys/clock.h>

#include "sdhc_standard_core.h"

LOG_MODULE_REGISTER(sdhc_bcm2712, CONFIG_SDHC_LOG_LEVEL);

#define CFG_CTRL               0x00U
#define CFG_CARD_TEST_ENABLE   BIT(31)
#define CFG_CARD_TEST_LEVEL    BIT(30)
#define CFG_PIN_SELECT         0x44U
#define CFG_PIN_MASK           GENMASK(1, 0)
#define CFG_PIN_SD             BIT(1)
#define CFG_CQ_CAPABILITY      0x4cU
#define CFG_TIMER_MULTIPLIER   (3U << 12)
#define CFG_MAX_50MHZ_MODE     0x1acU
#define CFG_MAX_50MHZ_OVERRIDE BIT(31)
#define CFG_MAX_50MHZ_ENABLE   BIT(0)

/* Re-Tuning Request of the Present State register */
#define BCM2712_PRESENT_STATE_RETUNING BIT(3)
/* Re-Tuning Modes field of the Capabilities register */
#define BCM2712_RETUNING_MODE_1        0U
#define BCM2712_RETUNING_MODE_3        2U
#define BCM2712_RETUNING_MODE_RESERVED 3U
/* Data length limit of a read or write command in Re-Tuning Modes 1 and 2, in bytes */
#define BCM2712_RETUNING_MAX_DATA      (4U * 1024U * 1024U)
/* Settling time of the I/O supply, in milliseconds */
#define BCM2712_VQMMC_SETTLE_MS        5

#ifdef CONFIG_SDHC_BCM2712_DMA
#ifdef CONFIG_DCACHE_LINE_SIZE
#define BCM2712_DMA_ALIGNMENT MAX(8U, CONFIG_DCACHE_LINE_SIZE)
#else
#define BCM2712_DMA_ALIGNMENT 8U
#endif

/* The bounce buffer owns the complete cache lines touched by short requests. */
#define BCM2712_BOUNCE_SIZE ROUND_UP(CONFIG_SDHC_BCM2712_DMA_BUFFER_SIZE, BCM2712_DMA_ALIGNMENT)
/* One descriptor line per 64 KiB, in the larger 64-bit format */
#define BCM2712_ADMA2_TABLE_SIZE                                                                   \
	(DIV_ROUND_UP(BCM2712_BOUNCE_SIZE, SDHC_ADMA2_MAX_LENGTH_16BIT) *                          \
	 sizeof(struct sdhc_adma2_desc64))
#endif /* CONFIG_SDHC_BCM2712_DMA */

struct bcm2712_config {
	struct sdhc_standard_host_common_config host;
	uint32_t clock_rate;
	bool no_1_8_v;
	bool non_removable;
	const struct pinctrl_dev_config *pinctrl;
	void (*irq_config_func)(const struct device *dev);
	uintptr_t cfg_addr;
	size_t cfg_size;
	const struct device *vmmc;
	const struct device *vqmmc;
	struct gpio_dt_spec cd;
};

struct bcm2712_data {
	struct sdhc_standard_host_common_data host;
	/* Serializes the regulators, the bounce buffer and the re-tuning state. */
	struct k_mutex lock;
	mm_reg_t cfg_base;
	bool powered;
	bool uhs_enabled;
	/* The previous command was CMD55: an application command follows. */
	bool app_cmd;
	/* Voltage of the I/O supply, zero until it is set up after power on. */
	enum sd_voltage signal_voltage;
	/* Bus speed mode with the BCM2712 settings applied, zero if none. */
	enum sdhc_timing_mode timing;
	/* Time of the next tuning in the bus speed modes that require tuning. */
	k_timepoint_t retune_deadline;
#ifdef CONFIG_SDHC_BCM2712_DMA
	/*
	 * ADMA2 transfers data through this driver-owned storage only. It is part of the
	 * kernel image in the zephyr,sram window, which the SD host accesses at its CPU
	 * physical address and for which k_mem_phys_addr() is defined.
	 */
	uint8_t adma2_table[BCM2712_ADMA2_TABLE_SIZE] __aligned(BCM2712_DMA_ALIGNMENT);
	uint8_t bounce[BCM2712_BOUNCE_SIZE] __aligned(BCM2712_DMA_ALIGNMENT);
#endif
};

static void bcm2712_prepare(const struct device *dev)
{
	const struct bcm2712_config *config = dev->config;
	struct bcm2712_data *data = dev->data;
	uint32_t value;

	if (data->uhs_enabled) {
		/* Linux sdhci_brcmstb_cfginit_2712(): use the delay-line PHY above HS. */
		value = sys_read32(data->cfg_base + CFG_MAX_50MHZ_MODE);
		value &= ~CFG_MAX_50MHZ_ENABLE;
		value |= CFG_MAX_50MHZ_OVERRIDE;
		sys_write32(value, data->cfg_base + CFG_MAX_50MHZ_MODE);
	}

	value = sys_read32(data->cfg_base + CFG_PIN_SELECT);
	sys_write32((value & ~CFG_PIN_MASK) | CFG_PIN_SD, data->cfg_base + CFG_PIN_SELECT);
	/* Card detection is polled through the board's GPIO. */
	value = sys_read32(data->cfg_base + CFG_CTRL);
	value &= ~CFG_CARD_TEST_LEVEL;
	value |= CFG_CARD_TEST_ENABLE;
	sys_write32(value, data->cfg_base + CFG_CTRL);
	sys_write32(CFG_TIMER_MULTIPLIER | MAX(config->clock_rate / 1000000U, 1U),
		    data->cfg_base + CFG_CQ_CAPABILITY);
}

static int set_regulator_voltage(const struct device *regulator, int32_t voltage)
{
	int32_t current_voltage;
	int ret;

	ret = regulator_set_voltage(regulator, voltage, voltage);
	if (ret != -ENOSYS) {
		return ret;
	}

	ret = regulator_get_voltage(regulator, &current_voltage);
	if (ret != 0) {
		return ret;
	}

	return current_voltage == voltage ? 0 : -ENOTSUP;
}

/*
 * Run the Signal Voltage Switch Procedure of the core around the change of the vqmmc
 * regulator, which supplies the I/O voltage instead of 1.8V Signaling Enable.
 */
static int bcm2712_signal_voltage_set(const struct device *dev, enum sd_voltage voltage)
{
	const struct bcm2712_config *config = dev->config;
	struct bcm2712_data *host = dev->data;
	bool v18 = voltage == SD_VOL_1_8_V;
	uint16_t clk = sdhc_standard_read16(dev, SDHC_REG_CLOCK_CTRL);
	bool switched;
	int ret;

	if ((voltage != SD_VOL_3_3_V) && !(v18 && host->uhs_enabled)) {
		return -ENOTSUP;
	}

	if (config->vqmmc == NULL) {
		/* Fixed 3.3 V signalling */
		host->signal_voltage = voltage;
		return 0;
	}

	ret = sdhc_standard_sd_clock_stop(dev);
	if (ret != 0) {
		return ret;
	}

	ret = set_regulator_voltage(config->vqmmc, v18 ? 1800000 : 3300000);
	if (ret == 0) {
		switched = ((sdhc_standard_read16(dev, SDHC_REG_HOST_CTRL2) &
			     SDHC_HOST_CTRL2_V18) != 0U) != v18;
		ret = sdhc_standard_signal_voltage_set(dev, voltage);
		/* The core waits for the supply only when it changes 1.8V Signaling Enable. */
		if ((ret == 0) && !switched) {
			k_msleep(BCM2712_VQMMC_SETTLE_MS);
		}
	}

	if ((clk & SDHC_CLOCK_CONTROL_CARD) != 0U) {
		sdhc_standard_sd_clock_supply(dev);
	}

	if (ret == 0) {
		host->signal_voltage = voltage;
	}

	return ret;
}

static int bcm2712_power_on(const struct device *dev)
{
	const struct bcm2712_config *config = dev->config;
	struct bcm2712_data *host = dev->data;
	int ret;

	/* The card is powered with 3.3 V on its I/O lines. */
	if (config->vqmmc != NULL) {
		ret = set_regulator_voltage(config->vqmmc, 3300000);
		if (ret != 0) {
			return ret;
		}
	}

	ret = regulator_enable(config->vmmc);
	if (ret != 0) {
		return ret;
	}

	host->powered = true;
	host->signal_voltage = 0;

	return 0;
}

/*
 * Apply a bus speed mode with the core, which leaves the SD clock stopped, and then the
 * BCM2712 values of the fields that the specification ignores in that mode.
 */
static int bcm2712_timing_set(const struct device *dev, const struct sdhc_io *ios)
{
	struct bcm2712_data *host = dev->data;
	struct sdhc_io staged = *ios;
	uint16_t control;
	int ret;

	host->timing = 0;
	host->retune_deadline = sys_timepoint_calc(K_FOREVER);

	staged.clock = 0;
	ret = sdhc_standard_set_io(dev, &staged);
	if (ret != 0) {
		return ret;
	}

	switch (ios->timing) {
	case SDHC_TIMING_HS:
		/* BCM2712 also uses SDR25 for 3.3 V HS. */
		control = sdhc_standard_read16(dev, SDHC_REG_HOST_CTRL2);
		control &= ~SDHC_HOST_CTRL2_UHS_MASK;
		control |= SDHC_HOST_CTRL2_UHS_SDR25;
		sdhc_standard_write16(dev, SDHC_REG_HOST_CTRL2, control);
		break;
	case SDHC_TIMING_SDR25:
	case SDHC_TIMING_SDR50:
	case SDHC_TIMING_SDR104:
		/* High Speed Enable is set in every mode above SDR12. */
		sdhc_standard_write8(dev, SDHC_REG_HOST_CTRL1,
				     sdhc_standard_read8(dev, SDHC_REG_HOST_CTRL1) |
					     SDHC_HOST_CTRL1_HIGH_SPEED);
		break;
	default:
		break;
	}

	host->timing = ios->timing;

	return 0;
}

static int bcm2712_set_io(const struct device *dev, struct sdhc_io *ios)
{
	const struct bcm2712_config *config = dev->config;
	struct bcm2712_data *host = dev->data;
	int ret = 0;

	(void)k_mutex_lock(&host->lock, K_FOREVER);

	if ((ios->power_mode == SDHC_POWER_ON) && !host->powered) {
		ret = bcm2712_power_on(dev);
	}

	if ((ret == 0) && host->powered && (ios->power_mode != SDHC_POWER_OFF) &&
	    (ios->signal_voltage != 0) && (ios->signal_voltage != host->signal_voltage)) {
		ret = bcm2712_signal_voltage_set(dev, ios->signal_voltage);
	}

	if ((ret == 0) && (ios->timing != 0) && (ios->timing != host->timing)) {
		ret = bcm2712_timing_set(dev, ios);
	}

	if (ret == 0) {
		ret = sdhc_standard_set_io(dev, ios);
	}

	if ((ret == 0) && (ios->power_mode == SDHC_POWER_OFF) && host->powered) {
		ret = regulator_disable(config->vmmc);
		host->powered = ret != 0;
	}

	k_mutex_unlock(&host->lock);

	return ret;
}

static int bcm2712_card_present(const struct device *dev)
{
	const struct bcm2712_config *config = dev->config;
	int ret;

	if (config->non_removable || config->cd.port == NULL) {
		return 1;
	}

	ret = gpio_pin_get_dt(&config->cd);

	if (ret < 0) {
		LOG_ERR("Card detection failed: %d", ret);
		return ret;
	}

	return ret > 0 ? 1 : 0;
}

static bool bcm2712_tuning_required(const struct bcm2712_data *host)
{
	return (host->timing == SDHC_TIMING_SDR104) ||
	       ((host->timing == SDHC_TIMING_SDR50) &&
		(host->host.props.host_caps.sdr50_needs_tuning != 0U));
}

static int bcm2712_execute_tuning(const struct device *dev)
{
	struct bcm2712_data *host = dev->data;
	const struct sdhc_host_caps *caps = &host->host.props.host_caps;
	k_timeout_t period = K_FOREVER;
	int ret = 0;

	(void)k_mutex_lock(&host->lock, K_FOREVER);

	if (bcm2712_tuning_required(host)) {
		ret = sdhc_standard_execute_tuning(dev);

		if (ret != 0) {
			/* Tuning stays due until it succeeds. */
			period = K_NO_WAIT;
		} else if ((caps->retuning_mode == BCM2712_RETUNING_MODE_1) &&
			   (caps->retune_timer_count != 0U)) {
			/* Modes 2 and 3 use the Re-Tuning Request instead of the timer. */
			period = K_SECONDS(BIT(caps->retune_timer_count - 1U));
		} else {
			/* No re-tuning timer */
		}

		host->retune_deadline = sys_timepoint_calc(period);
	}

	k_mutex_unlock(&host->lock);

	return ret;
}

/*
 * Send a request with the core. Data that fits the bounce buffer is passed in it, which
 * lets the core use ADMA2.
 */
static int bcm2712_bounce_request(const struct device *dev, struct sdhc_command *cmd,
				  struct sdhc_data *data)
{
#ifdef CONFIG_SDHC_BCM2712_DMA
	struct bcm2712_data *host = dev->data;
	size_t len = (data != NULL) ? ((size_t)data->blocks * data->block_size) : 0U;
	bool bounce = (host->host.props.host_caps.adma_2_support != 0U) && (len != 0U) &&
		      (len <= sizeof(host->bounce));

#ifdef CONFIG_SDHC_SCATTER_GATHER_TRANSFER
	bounce = bounce && !data->is_sg_data;
#endif

	if (bounce) {
		struct sdhc_data bounced = *data;
		bool write = (cmd->opcode == SD_WRITE_SINGLE_BLOCK) ||
			     (cmd->opcode == SD_WRITE_MULTIPLE_BLOCK) ||
			     ((cmd->opcode == SDIO_RW_EXTENDED) &&
			      ((cmd->arg & BIT(SDIO_CMD_ARG_RW_SHIFT)) != 0U));
		int ret;

		bounced.data = host->bounce;
		if (write) {
			memcpy(host->bounce, data->data, len);
		}

		/* The core has a descriptor table for the bounce buffer only. */
		host->host.adma2_table_size = sizeof(host->adma2_table);
		ret = sdhc_standard_request(dev, cmd, &bounced);
		host->host.adma2_table_size = 0U;

		if ((ret == 0) && !write) {
			memcpy(data->data, host->bounce, len);
		}
		data->bytes_xfered = bounced.bytes_xfered;

		return ret;
	}
#endif /* CONFIG_SDHC_BCM2712_DMA */

	/* Without a descriptor table the core uses the Buffer Data Port. */
	return sdhc_standard_request(dev, cmd, data);
}

static int bcm2712_request(const struct device *dev, struct sdhc_command *cmd,
			   struct sdhc_data *data)
{
	struct bcm2712_data *host = dev->data;
	int ret = 0;

	(void)k_mutex_lock(&host->lock, K_FOREVER);

	if (bcm2712_tuning_required(host)) {
		if ((data != NULL) &&
		    (host->host.props.host_caps.retuning_mode < BCM2712_RETUNING_MODE_3) &&
		    (((uint64_t)data->blocks * data->block_size) > BCM2712_RETUNING_MAX_DATA)) {
			/* Re-tuning cannot be inserted into a longer transfer. */
			ret = -EINVAL;
		} else if (!host->app_cmd && ((data != NULL) || (cmd->opcode == SD_APP_CMD)) &&
			   (sys_timepoint_expired(host->retune_deadline) ||
			    ((sdhc_standard_read32(dev, SDHC_REG_PRESENT_STATE) &
			      BCM2712_PRESENT_STATE_RETUNING) != 0U))) {
			/* CMD19 must not split CMD55 from its following application command. */
			ret = bcm2712_execute_tuning(dev);
		} else {
			/* No re-tuning before this command */
		}
	}

	if (ret == 0) {
		ret = bcm2712_bounce_request(dev, cmd, data);
	}

	host->app_cmd = (ret == 0) && (cmd->opcode == SD_APP_CMD) &&
			((cmd->response[0] & SD_R1_APP_CMD) != 0U);

	k_mutex_unlock(&host->lock);

	return ret;
}

static int bcm2712_enable_interrupt(const struct device *dev, sdhc_interrupt_cb_t callback,
				    int sources, void *user_data)
{
	/* The card is detected through the board's GPIO, not by the controller. */
	if ((sources & ~SDHC_INT_SDIO) != 0) {
		return -EINVAL;
	}

	return sdhc_standard_enable_interrupt(dev, callback, sources, user_data);
}

static int bcm2712_setup(const struct device *dev)
{
	const struct bcm2712_config *config = dev->config;
	struct bcm2712_data *data = dev->data;
	struct sdhc_host_props *props = &data->host.props;
	struct sdhc_host_caps *caps = &props->host_caps;
	bool sdr50;
	bool sdr104;
	int ret;

	if (config->cfg_size < CFG_CQ_CAPABILITY + sizeof(uint32_t) || config->clock_rate == 0U ||
	    config->host.common.min_bus_freq < 400000U ||
	    config->host.common.max_bus_freq > SD_CLOCK_208MHZ ||
	    config->host.common.min_bus_freq > config->host.common.max_bus_freq ||
	    (config->host.common.bus_width != 1U && config->host.common.bus_width != 4U)) {
		return -EINVAL;
	}

	sdhc_standard_host_init(dev);
	k_mutex_init(&data->lock);

	/* The SD clock divider is fed by the devicetree clock, not by the capability value. */
	data->host.base_clock_hz = config->clock_rate;
	data->host.polling = config->irq_config_func == NULL;
#ifdef CONFIG_SDHC_BCM2712_DMA
	/* The table size is set by the requests that use the bounce buffer. */
	data->host.adma2_table = data->adma2_table;
#endif

	ret = sdhc_standard_init(dev);
	if (ret != 0) {
		return ret;
	}

	if (caps->vol_330_support == 0U) {
		return -ENOTSUP;
	}

	sdr50 = caps->sdr50_support != 0U;
	sdr104 = caps->sdr104_support != 0U;
	data->uhs_enabled = config->vqmmc != NULL && (sdr50 || sdr104) && !config->no_1_8_v &&
			    config->host.common.bus_width == 4U && caps->vol_180_support != 0U &&
			    caps->retuning_mode != BCM2712_RETUNING_MODE_RESERVED &&
			    regulator_is_supported_voltage(config->vqmmc, 1800000, 1800000) &&
			    regulator_is_supported_voltage(config->vqmmc, 3300000, 3300000);

	if (data->uhs_enabled && config->cfg_size < CFG_MAX_50MHZ_MODE + sizeof(uint32_t)) {
		return -EINVAL;
	}

	/* The vendor configuration is programmed after Software Reset For All. */
	bcm2712_prepare(dev);

	props->f_max = MIN(props->f_max, config->clock_rate);
	props->f_max =
		MIN(props->f_max, data->uhs_enabled ? (sdr104 ? SD_CLOCK_208MHZ : SD_CLOCK_100MHZ)
						    : SD_CLOCK_50MHZ);

	/* HS requires both the hardware capability and a board clock above default speed. */
	if (caps->high_spd_support == 0U || config->host.common.max_bus_freq <= SD_CLOCK_25MHZ) {
		caps->high_spd_support = 0U;
		props->f_max = MIN(props->f_max, SD_CLOCK_25MHZ);
	}

	/* Hide unimplemented modes while retaining clock, block and slot properties. */
	if (data->host.adma2_table == NULL) {
		caps->adma_2_support = 0U;
	}
	if (caps->adma_2_support == 0U) {
		caps->address_64_bit_support_v3 = 0U;
	}
	caps->bus_8_bit_support = 0U;
	caps->sdma_support = 0U;
	caps->suspend_res_support = 0U;
	caps->vol_300_support = 0U;
	caps->sdio_async_interrupt_support = 0U;
	caps->sdr50_support = data->uhs_enabled && sdr50 ? 1U : 0U;
	caps->sdr104_support = data->uhs_enabled && sdr104 ? 1U : 0U;
	caps->ddr50_support = 0U;
	caps->drv_type_a_support = 0U;
	caps->drv_type_c_support = 0U;
	caps->drv_type_d_support = 0U;
	if (!data->uhs_enabled) {
		caps->retune_timer_count = 0U;
		caps->sdr50_needs_tuning = 0U;
		caps->retuning_mode = 0U;
	}
	props->hs200_support = false;
	props->hs400_support = false;
	props->hs400_enhanced_strobe_support = false;

	if (config->irq_config_func != NULL) {
		config->irq_config_func(dev);
	}

	return 0;
}

static const DEVICE_API(sdhc, bcm2712_api) = {
	.reset = sdhc_standard_reset,
	.enable_interrupt = bcm2712_enable_interrupt,
	.disable_interrupt = sdhc_standard_disable_interrupt,
	.request = bcm2712_request,
	.set_io = bcm2712_set_io,
	.get_card_present = bcm2712_card_present,
	.card_busy = sdhc_standard_card_busy,
	.get_host_props = sdhc_standard_get_host_props,
	.execute_tuning = bcm2712_execute_tuning,
};

static int bcm2712_init(const struct device *dev)
{
	const struct bcm2712_config *config = dev->config;
	struct bcm2712_data *data = dev->data;
	int ret;

	if (!device_is_ready(config->vmmc) ||
	    (config->vqmmc != NULL && !device_is_ready(config->vqmmc)) ||
	    (!config->non_removable && config->cd.port != NULL && !gpio_is_ready_dt(&config->cd))) {
		return -ENODEV;
	}

	/* Apply explicit pin states for both removable and non-removable hosts. */
	if (config->pinctrl != NULL) {
		ret = pinctrl_apply_state(config->pinctrl, PINCTRL_STATE_DEFAULT);

		if (ret != 0) {
			return ret;
		}
	}

	if (!config->non_removable && config->cd.port == NULL) {
		LOG_WRN("No card detection configured, assuming card is present");
	} else if (!config->non_removable) {
		ret = gpio_pin_configure_dt(&config->cd, GPIO_INPUT);

		if (ret != 0) {
			return ret;
		}
	}

	device_map(&data->cfg_base, config->cfg_addr, config->cfg_size, K_MEM_CACHE_NONE);

	return bcm2712_setup(dev);
}

#define BCM2712_IRQ_CONFIG(n)                                                                      \
	static void bcm2712_irq_config_##n(const struct device *dev)                               \
	{                                                                                          \
		ARG_UNUSED(dev);                                                                   \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), sdhc_standard_isr,          \
			    DEVICE_DT_INST_GET(n), DT_INST_IRQ(n, flags));                         \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}

/* clang-format off */
#define BCM2712_DEFINE(n)                                                                      \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(n, pinctrl_0), (PINCTRL_DT_INST_DEFINE(n);), ())     \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(n, interrupts), (BCM2712_IRQ_CONFIG(n)), ())         \
	static struct bcm2712_data bcm2712_data_##n;                                           \
	static const struct bcm2712_config bcm2712_config_##n = {                              \
		.host = SDHC_STANDARD_COMMON_CONFIG_DT_INST_INIT(n, NULL),                     \
		.irq_config_func = COND_CODE_1(DT_INST_NODE_HAS_PROP(n, interrupts),           \
					     (bcm2712_irq_config_##n), (NULL)),                \
		.no_1_8_v = DT_INST_PROP(n, no_1_8_v),                                         \
		.non_removable = DT_INST_PROP(n, non_removable),                               \
		.pinctrl = COND_CODE_1(DT_INST_NODE_HAS_PROP(n, pinctrl_0),                    \
				      (PINCTRL_DT_INST_DEV_CONFIG_GET(n)), (NULL)),            \
		.clock_rate = DT_INST_PROP_BY_PHANDLE(n, clocks, clock_frequency),             \
		.cfg_addr = DT_INST_REG_ADDR_BY_NAME(n, cfg),                                  \
		.cfg_size = DT_INST_REG_SIZE_BY_NAME(n, cfg),                                  \
		.vmmc = DEVICE_DT_GET(DT_INST_PHANDLE(n, vmmc_supply)),                        \
		.vqmmc = DEVICE_DT_GET_OR_NULL(DT_INST_PHANDLE(n, vqmmc_supply)),              \
		.cd = GPIO_DT_SPEC_INST_GET_OR(n, cd_gpios, {0}),                              \
	};                                                                                     \
	DEVICE_DT_INST_DEFINE(n, bcm2712_init, NULL, &bcm2712_data_##n, &bcm2712_config_##n,   \
			      POST_KERNEL, CONFIG_SDHC_INIT_PRIORITY, &bcm2712_api);
/* clang-format on */

DT_INST_FOREACH_STATUS_OKAY(BCM2712_DEFINE)
