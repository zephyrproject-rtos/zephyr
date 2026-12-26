/*
 * Copyright (c) 2023 Stephen Boylan <stephen.boylan@beechwoods.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT raspberrypi_pico_spi_pio

#define LOG_LEVEL CONFIG_SPI_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(spi_pico_pio);

#include <zephyr/sys/util.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/drivers/pinctrl.h>
#include "../spi_context.h"

#include <zephyr/drivers/misc/pio_rpi_pico/pio_rpi_pico.h>

#include <hardware/pio.h>
#include "hardware/clocks.h"

#if defined(CONFIG_SPI_RPI_PICO_PIO_DMA)

#include <zephyr/drivers/dma.h>
#include <zephyr/spinlock.h>
#if defined(CONFIG_SOC_SERIES_RP2040)
#include <zephyr/dt-bindings/dma/rpi-pico-dma-rp2040.h>
#elif defined(CONFIG_SOC_SERIES_RP2350)
#include <zephyr/dt-bindings/dma/rpi-pico-dma-rp2350.h>
#endif

#include "hardware/dma.h"
#endif

#include "spi_rpi_pico_pio.h"

float spi_pico_pio_clock_divisor(const uint32_t clock_freq, int cycles,
					uint32_t spi_frequency)
{
	return (float)clock_freq / (float)(cycles * spi_frequency);
}

uint32_t spi_pico_pio_maximum_clock_frequency(const uint32_t clock_freq, int cycles)
{
	return clock_freq / cycles;
}

uint32_t spi_pico_pio_minimum_clock_frequency(const uint32_t clock_freq, int cycles)
{
	return clock_freq / (cycles * 65536);
}

#if defined(CONFIG_SPI_RPI_PICO_PIO_DMA)
void spi_pico_pio_dma_complete(const struct device *dev, int status)
{
	struct spi_pico_pio_data *data = dev->data;
	const struct spi_pico_pio_config *dev_cfg = dev->config;

	dma_stop(dev_cfg->dma_config.dev, dev_cfg->dma_config.tx_channel);
	dma_stop(dev_cfg->dma_config.dev, dev_cfg->dma_config.rx_channel);

	spi_context_complete(&data->spi_ctx, dev, status);
}

void spi_pico_pio_dma_callback(const struct device *dma_dev, void *arg, uint32_t channel,
				      int status)
{
	const struct device *dev = (const struct device *)arg;
	struct spi_pico_pio_data *data = dev->data;
	const struct spi_pico_pio_config *dev_cfg = dev->config;
	bool complete = false;
	k_spinlock_key_t key;
	int err = 0;

	if (status < 0) {
		key = k_spin_lock(&data->lock);

		LOG_ERR("dma:%p ch:%d callback gets error: %d", dma_dev, channel, status);
		spi_pico_pio_dma_complete(dev, status);

		k_spin_unlock(&data->lock, key);
		return;
	}

	if (dma_dev != dev_cfg->dma_config.dev) {
		/* rpi pico has only one dma controller so far
		 * so this branch will never run in theory.
		 */
		return;
	}

	key = k_spin_lock(&data->lock);

	size_t chunk_len = spi_context_max_continuous_chunk(&data->spi_ctx);

	if (channel == dev_cfg->dma_config.tx_channel) {
		data->tx_count += chunk_len;
		data->tx_callbacked = true;
	} else if (channel == dev_cfg->dma_config.rx_channel) {
		data->rx_count += chunk_len;
		data->rx_callbacked = true;
	}

	/* Check transfer finished.
	 * chunk_len is zero here means the transfer is already complete.
	 */
#if SPI_RPI_PICO_PIO_HALF_DUPLEX_ENABLED
	complete = spi_pico_pio_transfer_finished_3_wire(dev);
#else
	complete = spi_pico_pio_transfer_finished_4_wire(dev);
#endif
	if (complete) {
		spi_pico_pio_dma_complete(dev, err);
	}

	k_spin_unlock(&data->lock, key);
}
#endif

static int spi_pico_pio_configure(const struct spi_pico_pio_config *dev_cfg,
				  struct spi_pico_pio_data *data, const struct spi_config *spi_cfg)
{
	uint32_t rc = 0;
	uint32_t clock_freq;
	PIO pio = pio_rpi_pico_get_pio(dev_cfg->piodev);

	/* Checked first: getting the clock rate is costly and this runs on every transfer */
	if (spi_context_configured(&data->spi_ctx, spi_cfg)) {
		return 0;
	}

	rc = clock_control_on(dev_cfg->clk_dev, dev_cfg->clk_id);
	if (rc < 0) {
		LOG_ERR("Failed to enable the clock");
		return rc;
	}

	rc = clock_control_get_rate(dev_cfg->clk_dev, dev_cfg->clk_id, &clock_freq);
	if (rc < 0) {
		LOG_ERR("Failed to get clock frequency");
		return rc;
	}

	if (spi_cfg->operation & SPI_OP_MODE_PERIPHERAL) {
		LOG_ERR("Peripheral mode not supported");
		return -ENOTSUP;
	}

#if defined(CONFIG_SPI_EXTENDED_MODES)
	if (spi_cfg->operation & (SPI_LINES_DUAL | SPI_LINES_QUAD | SPI_LINES_OCTAL)) {
		LOG_ERR("Unsupported configuration");
		return -ENOTSUP;
	}
#endif /* CONFIG_SPI_EXTENDED_MODES */

	data->bits = SPI_WORD_SIZE_GET(spi_cfg->operation);

	if ((data->bits != 8) && (data->bits != 16) && (data->bits != 32)) {
		LOG_ERR("Only 8, 16, and 32 bit word sizes are supported");
		return -ENOTSUP;
	}

	data->dfs = ((data->bits - 1) / 8) + 1;

	if (spi_cfg->operation & SPI_CS_ACTIVE_HIGH) {
		gpio_set_outover(data->spi_ctx.config->cs.gpio.pin, GPIO_OVERRIDE_INVERT);
	}
	if (SPI_MODE_GET(spi_cfg->operation) & SPI_MODE_LOOP) {
		LOG_ERR("Loopback not supported");
		return -ENOTSUP;
	}

#if SPI_RPI_PICO_PIO_HALF_DUPLEX_ENABLED
	if ((spi_cfg->operation & SPI_HALF_DUPLEX) == 0) {
		if (dev_cfg->sio_gpio.port) {
			LOG_ERR("SPI_HALF_DUPLEX operation needed for sio-gpios");
			return -EINVAL;
		}
	}
#else
	if (spi_cfg->operation & SPI_HALF_DUPLEX) {
		LOG_ERR("No sio-gpios defined, half-duplex not enabled");
		return -EINVAL;
	}
#endif /* SPI_RPI_PICO_PIO_HALF_DUPLEX_ENABLED */

	if (data->pio_tx_program) {
		pio_remove_program(pio, data->pio_tx_program, data->pio_tx_offset);
		data->pio_tx_program = NULL;
		data->pio_tx_offset = PIO_MAX_OFFSET;
	}

	if (data->pio_rx_program) {
		pio_remove_program(pio, data->pio_rx_program, data->pio_rx_offset);
		data->pio_rx_program = NULL;
		data->pio_rx_offset = PIO_MAX_OFFSET;
	}

	if (data->pio_sm == (size_t) -1) {
		rc = pio_rpi_pico_allocate_sm(dev_cfg->piodev, &data->pio_sm);
		if (rc < 0) {
			return rc;
		}
	}

	if (dev_cfg->sio_gpio.port) {
#if SPI_RPI_PICO_PIO_HALF_DUPLEX_ENABLED
		rc = spi_pico_pio_config_3_wire(dev_cfg, data, spi_cfg, clock_freq);
		if (rc != 0) {
			return rc;
		}
#else
		LOG_ERR("SIO pin requires half-duplex support");
		return -EINVAL;
#endif /* SPI_RPI_PICO_PIO_HALF_DUPLEX_ENABLED */
	} else {
		rc = spi_pico_pio_config_4_wire(dev_cfg, data, spi_cfg, clock_freq);
		if (rc != 0) {
			return rc;
		}
	}

	data->spi_ctx.config = spi_cfg;

	return 0;
}

static int spi_pico_pio_transceive(const struct device *dev,
				const struct spi_config *spi_cfg,
				const struct spi_buf_set *tx_bufs,
				const struct spi_buf_set *rx_bufs)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);
	const struct spi_pico_pio_config *dev_cfg = dev->config;
	struct spi_pico_pio_data *data = dev->data;
	struct spi_context *spi_ctx = &data->spi_ctx;
	PIO pio = pio_rpi_pico_get_pio(dev_cfg->piodev);
	int rc = 0;

	spi_context_lock(spi_ctx, false, NULL, NULL, spi_cfg);

	rc = spi_pico_pio_configure(dev_cfg, data, spi_cfg);
	if (rc < 0) {
		goto error;
	}

	spi_context_buffers_setup(spi_ctx, tx_bufs, rx_bufs, data->dfs);
	spi_context_cs_control(spi_ctx, true);

	do {
		data->tx_count = 0;
		data->rx_count = 0;
		pio_sm_clear_fifos(pio, data->pio_sm);
		if (dev_cfg->sio_gpio.port == NULL) {
			if (spi_pico_pio_transceive_4_wire(dev) < 0) {
				goto error;
			}
		} else {
			if (spi_pico_pio_transceive_3_wire(dev) < 0) {
				goto error;
			}
		}
	} while (spi_pico_pio_transfer_ongoing(data));

error:
	spi_context_cs_control(spi_ctx, false);
	spi_context_release(spi_ctx, rc);

	return rc;
}

int spi_pico_pio_release(const struct device *dev, const struct spi_config *spi_cfg)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct spi_pico_pio_data *data = dev->data;

	spi_context_unlock_unconditionally(&data->spi_ctx);

	return 0;
}

static DEVICE_API(spi, spi_pico_pio_api) = {
	.transceive = spi_pico_pio_transceive,
	.release = spi_pico_pio_release,
};

static int config_gpio(const struct gpio_dt_spec *gpio, const char *tag, int mode)
{
	int rc = 0;

	if (!device_is_ready(gpio->port)) {
		LOG_ERR("GPIO port for %s pin is not ready", tag);
		return -ENODEV;
	}

	rc = gpio_pin_configure_dt(gpio, mode);
	if (rc < 0) {
		LOG_ERR("Couldn't configure %s pin; (%d)", tag, rc);
		return rc;
	}

	return 0;
}

int spi_pico_pio_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct spi_pico_pio_config *dev_cfg = dev->config;
	struct spi_pico_pio_data *data = dev->data;
	int rc;

	rc = pinctrl_apply_state(dev_cfg->pin_cfg, PINCTRL_STATE_DEFAULT);
	if (rc) {
		LOG_ERR("Failed to apply pinctrl state");
		return rc;
	}

	rc = config_gpio(&dev_cfg->clk_gpio, "clk", GPIO_OUTPUT_ACTIVE);
	if (rc < 0) {
		return rc;
	}

	if (dev_cfg->sdo_gpio.port != NULL) {
		rc = config_gpio(&dev_cfg->sdo_gpio, "sdo", GPIO_OUTPUT);
		if (rc < 0) {
			return rc;
		}
	}

	if (dev_cfg->sdi_gpio.port != NULL) {
		rc = config_gpio(&dev_cfg->sdi_gpio, "sdi", GPIO_INPUT);
		if (rc < 0) {
			return rc;
		}
	}

	rc = spi_context_cs_configure_all(&data->spi_ctx);
	if (rc < 0) {
		LOG_ERR("Failed to configure CS pins: %d", rc);
		return rc;
	}

	spi_context_unlock_unconditionally(&data->spi_ctx);

	return 0;
}

#define DMAS_ENABLED(inst)                                                           \
	COND_CODE_1(CONFIG_SPI_RPI_PICO_PIO_DMA, (DT_INST_DMAS_HAS_NAME(inst, tx) && \
	 DT_INST_DMAS_HAS_NAME(inst, rx)), (false))

#define DMA_INITIALIZER(inst)                                                                    \
	{                                                                                        \
		.dev = (DMAS_ENABLED(inst) ? DEVICE_DT_GET(DT_INST_DMAS_CTLR_BY_NAME(inst, tx))  \
					   : 0),                                                 \
		.tx_channel =                                                                    \
			(DMAS_ENABLED(inst) ? DT_INST_DMAS_CELL_BY_NAME(inst, tx, channel) : 0), \
		.rx_channel =                                                                    \
			(DMAS_ENABLED(inst) ? DT_INST_DMAS_CELL_BY_NAME(inst, rx, channel) : 0), \
	}

#define SPI_PICO_PIO_SDO_SPEC(inst)                                                            \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, sdo_gpios),                                    \
		    (GPIO_DT_SPEC_INST_GET(inst, sdo_gpios)),                                  \
		    (GPIO_DT_SPEC_INST_GET_OR(inst, mosi_gpios, {0})))

#define SPI_PICO_PIO_SDI_SPEC(inst)                                                            \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, sdi_gpios),                                    \
		    (GPIO_DT_SPEC_INST_GET(inst, sdi_gpios)),                                  \
		    (GPIO_DT_SPEC_INST_GET_OR(inst, miso_gpios, {0})))

#define SPI_PICO_PIO_HAS_SDO(inst)                                                             \
	(DT_INST_NODE_HAS_PROP(inst, sdo_gpios) || DT_INST_NODE_HAS_PROP(inst, mosi_gpios))

#define SPI_PICO_PIO_HAS_SDI(inst)                                                             \
	(DT_INST_NODE_HAS_PROP(inst, sdi_gpios) || DT_INST_NODE_HAS_PROP(inst, miso_gpios))

#define SPI_PICO_PIO_INIT(inst)                                                                \
	PINCTRL_DT_INST_DEFINE(inst);                                                          \
	static const struct spi_pico_pio_config spi_pico_pio_config_##inst = {                 \
		.piodev = DEVICE_DT_GET(DT_INST_PARENT(inst)),                                 \
		.pin_cfg = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),                               \
		.clk_gpio = GPIO_DT_SPEC_INST_GET(inst, clk_gpios),                            \
		.sdo_gpio = SPI_PICO_PIO_SDO_SPEC(inst),                                       \
		.sdi_gpio = SPI_PICO_PIO_SDI_SPEC(inst),                                       \
		.sio_gpio = GPIO_DT_SPEC_INST_GET_OR(inst, sio_gpios, {0}),                    \
		.clk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(inst)),                           \
		.clk_id = (clock_control_subsys_t)DT_INST_PHA_BY_IDX(inst, clocks, 0, clk_id), \
		IF_ENABLED(CONFIG_SPI_RPI_PICO_PIO_DMA,                                        \
			(.dma_config = DMA_INITIALIZER(inst),)                                 \
		)                                                                              \
	};                                                                                     \
	static struct spi_pico_pio_data spi_pico_pio_data_##inst = {                           \
		.pio_sm = (size_t) -1,                                                         \
		.pio_tx_offset = PIO_MAX_OFFSET,                                               \
		.pio_rx_offset = PIO_MAX_OFFSET,                                               \
		SPI_CONTEXT_INIT_LOCK(spi_pico_pio_data_##inst, spi_ctx),                      \
		SPI_CONTEXT_INIT_SYNC(spi_pico_pio_data_##inst, spi_ctx),                      \
		SPI_CONTEXT_CS_GPIOS_INITIALIZE(DT_DRV_INST(inst), spi_ctx)                    \
	};                                                                                     \
	SPI_DEVICE_DT_INST_DEFINE(inst, spi_pico_pio_init, NULL, &spi_pico_pio_data_##inst,    \
				&spi_pico_pio_config_##inst, POST_KERNEL,                      \
				CONFIG_SPI_INIT_PRIORITY, &spi_pico_pio_api);                  \
	BUILD_ASSERT(DT_INST_NODE_HAS_PROP(inst, clk_gpios), "Missing clock GPIO");            \
	BUILD_ASSERT(((SPI_PICO_PIO_HAS_SDO(inst) ||                                           \
			SPI_PICO_PIO_HAS_SDI(inst)) &&                                         \
			(!DT_INST_NODE_HAS_PROP(inst, sio_gpios))) ||                          \
				(DT_INST_NODE_HAS_PROP(inst, sio_gpios) &&                     \
				!(SPI_PICO_PIO_HAS_SDO(inst) ||                                \
				SPI_PICO_PIO_HAS_SDI(inst))),                                  \
			"Invalid GPIO Configuration");

DT_INST_FOREACH_STATUS_OKAY(SPI_PICO_PIO_INIT)
