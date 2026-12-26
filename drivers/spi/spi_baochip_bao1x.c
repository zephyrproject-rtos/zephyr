/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT baochip_bao1x_spi

#include <errno.h>
#include <stdbool.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/linker/devicetree_regions.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/minmax.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(spi_bao1x, CONFIG_SPI_LOG_LEVEL);

#include "spi_context.h"
#include "spi_rtio.h"

/*
 * Receive, transmit and command channels of the uDMA: buffer address, size in bytes and
 * configuration. The size reads as the number of bytes that are left.
 */
#define SPIM_REG_RX_SADDR  0x00
#define SPIM_REG_RX_SIZE   0x04
#define SPIM_REG_RX_CFG    0x08
#define SPIM_REG_TX_SADDR  0x10
#define SPIM_REG_TX_SIZE   0x14
#define SPIM_REG_TX_CFG    0x18
#define SPIM_REG_CMD_SADDR 0x20
#define SPIM_REG_CMD_SIZE  0x24
#define SPIM_REG_CMD_CFG   0x28

/* Bytes of an item of a channel: one, two or four */
#define SPIM_CFG_DATASIZE(bytes) (((bytes) / 2U) << 1)
/* A channel runs from the write of this bit until it has moved all bytes */
#define SPIM_CFG_EN              BIT(4)
/* Stops a channel */
#define SPIM_CFG_CLR             BIT(6)

/* Commands of the controller, which the command channel feeds it as words of 32 bits */
#define SPIM_CMD_CFG       (0x0U << 28)
#define SPIM_CMD_SOT       (0x1U << 28)
#define SPIM_CMD_EOT       (0x9U << 28)
#define SPIM_CMD_FULL_DUPL (0xcU << 28)

/* CFG: the clock is that of the uDMA for a divider of 0, else divided by twice the divider */
#define SPIM_CMD_CFG_CLKDIV_MAX 0xffU
#define SPIM_CMD_CFG_CPHA       BIT(8)
#define SPIM_CMD_CFG_CPOL       BIT(9)

/* EOT: raise the event of the end of the transfer, and leave the chip select active */
#define SPIM_CMD_EOT_EVENT   BIT(0)
#define SPIM_CMD_EOT_KEEP_CS BIT(1)

/* FULL_DUPL: number of words less one, bits of a word less one, bit order */
#define SPIM_CMD_FULL_DUPL_WORDS(words)    ((words) - 1U)
#define SPIM_CMD_FULL_DUPL_WORD_SIZE(bits) (((bits) - 1U) << 16)
#define SPIM_CMD_FULL_DUPL_LSB_FIRST       BIT(26)

/* The longest list of commands: CFG, SOT, FULL_DUPL and EOT */
#define SPIM_CMD_COUNT 4U

/* Chip selects of the controller */
#define SPIM_CS_COUNT 4U

/* The uDMA stores the last word shortly after the end of the transfer */
#define SPIM_RX_SETTLE_US 100U

/* The chip select goes up shortly after the command channel has run out */
#define SPIM_RELEASE_US 1000U

BUILD_ASSERT((CONFIG_SPI_BAOCHIP_BAO1X_BUF_SIZE % 4) == 0,
	     "The buffers hold whole words of up to four bytes");

/* The buffers of a controller, which the uDMA only reaches in the IFRAM */
struct spi_bao1x_buf {
	uint32_t cmd[SPIM_CMD_COUNT];
	uint8_t tx[CONFIG_SPI_BAOCHIP_BAO1X_BUF_SIZE];
	uint8_t rx[CONFIG_SPI_BAOCHIP_BAO1X_BUF_SIZE];
};

struct spi_bao1x_config {
	DEVICE_MMIO_ROM;
	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;
	const struct pinctrl_dev_config *pcfg;
	/* The buffers as the uDMA reaches them */
	struct spi_bao1x_buf *buf;
	void (*irq_config)(void);
};

struct spi_bao1x_data {
	DEVICE_MMIO_RAM;
	struct spi_context ctx;
	/* The buffers as the CPU reaches them */
	mm_reg_t buf;
	uint32_t clock_rate;
	/* The CFG command of the current configuration */
	uint32_t cfg_cmd;
	/* Where the words of the piece that is under way go, if anywhere */
	uint8_t *rx_dst;
	/* Bytes of the piece that is under way, 0 for none */
	size_t chunk;
	/* Bytes of a word */
	uint8_t dfs;
	/* The next piece is the first of its transfer */
	bool first;
	/* A chip select of the controller is active */
	bool cs_active;
};

static int spi_bao1x_configure(const struct device *dev, const struct spi_config *config)
{
	struct spi_bao1x_data *data = dev->data;
	uint32_t word_size = SPI_WORD_SIZE_GET(config->operation);
	uint32_t divider;

	if (spi_context_configured(&data->ctx, config)) {
		return 0;
	}

	if (SPI_OP_MODE_GET(config->operation) != SPI_OP_MODE_CONTROLLER) {
		return -ENOTSUP;
	}

	if ((config->operation & (SPI_HALF_DUPLEX | SPI_MODE_LOOP)) != 0U) {
		return -ENOTSUP;
	}

	if (IS_ENABLED(CONFIG_SPI_EXTENDED_MODES) &&
	    ((config->operation & SPI_LINES_MASK) != SPI_LINES_SINGLE)) {
		return -ENOTSUP;
	}

	if ((word_size != 8U) && (word_size != 16U) && (word_size != 32U)) {
		return -ENOTSUP;
	}

	if (!spi_cs_is_gpio(config)) {
		/* The chip selects of the controller are active low */
		if ((config->operation & SPI_CS_ACTIVE_HIGH) != 0U) {
			return -ENOTSUP;
		}

		if (config->peripheral >= SPIM_CS_COUNT) {
			return -EINVAL;
		}
	}

	if (config->frequency == 0U) {
		return -EINVAL;
	}

	if (config->frequency >= data->clock_rate) {
		divider = 0U;
	} else {
		divider = DIV_ROUND_UP(data->clock_rate, 2U * config->frequency);
	}

	if (divider > SPIM_CMD_CFG_CLKDIV_MAX) {
		LOG_ERR("%u Hz is too slow for a clock of %u Hz", config->frequency,
			data->clock_rate);
		return -EINVAL;
	}

	data->cfg_cmd = SPIM_CMD_CFG | divider;
	if ((config->operation & SPI_MODE_CPOL) != 0U) {
		data->cfg_cmd |= SPIM_CMD_CFG_CPOL;
	}
	if ((config->operation & SPI_MODE_CPHA) != 0U) {
		data->cfg_cmd |= SPIM_CMD_CFG_CPHA;
	}

	data->dfs = (uint8_t)(word_size / 8U);
	data->ctx.config = config;

	return 0;
}

/* Run the commands in the buffer */
static void spi_bao1x_run(const struct device *dev, uint32_t count)
{
	const struct spi_bao1x_config *cfg = dev->config;
	mm_reg_t base = DEVICE_MMIO_GET(dev);

	barrier_dmem_fence_full();

	sys_write32((uint32_t)(uintptr_t)cfg->buf->cmd, base + SPIM_REG_CMD_SADDR);
	sys_write32(count * sizeof(uint32_t), base + SPIM_REG_CMD_SIZE);
	sys_write32(SPIM_CFG_DATASIZE(sizeof(uint32_t)) | SPIM_CFG_EN, base + SPIM_REG_CMD_CFG);
}

/*
 * Start the next piece of the transfer: as many words as the current buffers of the
 * transfer and the buffers in the IFRAM hold. Every piece ends with the event of the end
 * of the transfer, and all but the last leave the chip select active.
 */
static void spi_bao1x_start(const struct device *dev)
{
	const struct spi_bao1x_config *cfg = dev->config;
	struct spi_bao1x_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	struct spi_bao1x_buf *buf = (struct spi_bao1x_buf *)data->buf;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	bool native_cs = !spi_cs_is_gpio(ctx->config);
	size_t words = min(spi_context_max_continuous_chunk(ctx),
			   (size_t)CONFIG_SPI_BAOCHIP_BAO1X_BUF_SIZE / data->dfs);
	size_t len = words * data->dfs;
	uint32_t eot = SPIM_CMD_EOT | SPIM_CMD_EOT_EVENT;
	uint32_t count = 0U;

	if (spi_context_tx_buf_on(ctx)) {
		memcpy(buf->tx, ctx->tx_buf, len);
	} else {
		memset(buf->tx, 0, len);
	}

	data->rx_dst = spi_context_rx_buf_on(ctx) ? ctx->rx_buf : NULL;
	data->chunk = len;

	spi_context_update_tx(ctx, data->dfs, words);
	spi_context_update_rx(ctx, data->dfs, words);

	if (data->first) {
		data->first = false;
		buf->cmd[count++] = data->cfg_cmd;
		if (native_cs && !data->cs_active) {
			buf->cmd[count++] = SPIM_CMD_SOT | ctx->config->peripheral;
		}
	}

	buf->cmd[count] = SPIM_CMD_FULL_DUPL | SPIM_CMD_FULL_DUPL_WORDS(words) |
			  SPIM_CMD_FULL_DUPL_WORD_SIZE(SPI_WORD_SIZE_GET(ctx->config->operation));
	if ((ctx->config->operation & SPI_TRANSFER_LSB) != 0U) {
		buf->cmd[count] |= SPIM_CMD_FULL_DUPL_LSB_FIRST;
	}
	count++;

	if (spi_context_tx_on(ctx) || spi_context_rx_on(ctx) ||
	    ((ctx->config->operation & SPI_HOLD_ON_CS) != 0U)) {
		eot |= SPIM_CMD_EOT_KEEP_CS;
		data->cs_active = native_cs;
	} else {
		data->cs_active = false;
	}
	buf->cmd[count++] = eot;

	sys_write32((uint32_t)(uintptr_t)cfg->buf->rx, base + SPIM_REG_RX_SADDR);
	sys_write32(len, base + SPIM_REG_RX_SIZE);
	sys_write32(SPIM_CFG_DATASIZE(data->dfs) | SPIM_CFG_EN, base + SPIM_REG_RX_CFG);

	sys_write32((uint32_t)(uintptr_t)cfg->buf->tx, base + SPIM_REG_TX_SADDR);
	sys_write32(len, base + SPIM_REG_TX_SIZE);
	sys_write32(SPIM_CFG_DATASIZE(data->dfs) | SPIM_CFG_EN, base + SPIM_REG_TX_CFG);

	spi_bao1x_run(dev, count);
}

/* The end of a piece of the transfer */
static void spi_bao1x_isr(const struct device *dev)
{
	struct spi_bao1x_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	const struct spi_bao1x_buf *buf = (const struct spi_bao1x_buf *)data->buf;
	mm_reg_t base = DEVICE_MMIO_GET(dev);

	if (data->chunk == 0U) {
		return;
	}

	if (!WAIT_FOR(sys_read32(base + SPIM_REG_RX_SIZE) == 0U, SPIM_RX_SETTLE_US,
		      k_busy_wait(1))) {
		LOG_ERR("%s: the receive channel is still running", dev->name);
	}

	barrier_dmem_fence_full();

	if (data->rx_dst != NULL) {
		memcpy(data->rx_dst, buf->rx, data->chunk);
	}
	data->chunk = 0U;

	if (spi_context_tx_on(ctx) || spi_context_rx_on(ctx)) {
		spi_bao1x_start(dev);
	} else {
		spi_context_cs_control(ctx, false);
		spi_context_complete(ctx, dev, 0);
	}
}

/* Give up a transfer whose end did not come */
static void spi_bao1x_abort(const struct device *dev)
{
	struct spi_bao1x_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	unsigned int key = irq_lock();

	data->chunk = 0U;
	sys_write32(SPIM_CFG_CLR, base + SPIM_REG_CMD_CFG);
	sys_write32(SPIM_CFG_CLR, base + SPIM_REG_TX_CFG);
	sys_write32(SPIM_CFG_CLR, base + SPIM_REG_RX_CFG);
	irq_unlock(key);

	spi_context_cs_control(&data->ctx, false);
	spi_context_clear_completion(&data->ctx);
}

static int spi_bao1x_transceive_any(const struct device *dev, const struct spi_config *config,
				    const struct spi_buf_set *tx_bufs,
				    const struct spi_buf_set *rx_bufs, bool asynchronous,
				    spi_callback_t cb, void *userdata)
{
	struct spi_bao1x_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	int ret;

	spi_context_lock(ctx, asynchronous, cb, userdata, config);

	ret = spi_bao1x_configure(dev, config);
	if (ret == 0) {
		spi_context_buffers_setup(ctx, tx_bufs, rx_bufs, data->dfs);

		if (spi_context_tx_on(ctx) || spi_context_rx_on(ctx)) {
			data->first = true;
			spi_context_cs_control(ctx, true);
			spi_bao1x_start(dev);
		} else {
			spi_context_complete(ctx, dev, 0);
		}

		ret = spi_context_wait_for_completion(ctx);
		if (ret == -ETIMEDOUT) {
			spi_bao1x_abort(dev);
		}
	}

	spi_context_release(ctx, ret);

	return ret;
}

static int spi_bao1x_transceive(const struct device *dev, const struct spi_config *config,
				const struct spi_buf_set *tx_bufs,
				const struct spi_buf_set *rx_bufs)
{
	return spi_bao1x_transceive_any(dev, config, tx_bufs, rx_bufs, false, NULL, NULL);
}

#ifdef CONFIG_SPI_ASYNC
static int spi_bao1x_transceive_async(const struct device *dev, const struct spi_config *config,
				      const struct spi_buf_set *tx_bufs,
				      const struct spi_buf_set *rx_bufs, spi_callback_t cb,
				      void *userdata)
{
	return spi_bao1x_transceive_any(dev, config, tx_bufs, rx_bufs, true, cb, userdata);
}
#endif /* CONFIG_SPI_ASYNC */

static int spi_bao1x_release(const struct device *dev, const struct spi_config *config)
{
	struct spi_bao1x_data *data = dev->data;
	struct spi_bao1x_buf *buf = (struct spi_bao1x_buf *)data->buf;
	mm_reg_t base = DEVICE_MMIO_GET(dev);

	ARG_UNUSED(config);

	if (data->chunk != 0U) {
		return -EBUSY;
	}

	/* A transfer with SPI_HOLD_ON_CS left the chip select of the controller active */
	if (data->cs_active) {
		buf->cmd[0] = SPIM_CMD_EOT;
		spi_bao1x_run(dev, 1U);
		data->cs_active = false;

		if (!WAIT_FOR((sys_read32(base + SPIM_REG_CMD_CFG) & SPIM_CFG_EN) == 0U,
			      SPIM_RELEASE_US, k_busy_wait(1))) {
			return -ETIMEDOUT;
		}
	}

	spi_context_unlock_unconditionally(&data->ctx);

	return 0;
}

static DEVICE_API(spi, spi_bao1x_api) = {
	.transceive = spi_bao1x_transceive,
#ifdef CONFIG_SPI_ASYNC
	.transceive_async = spi_bao1x_transceive_async,
#endif
#ifdef CONFIG_SPI_RTIO
	.iodev_submit = spi_rtio_iodev_default_submit,
#endif
	.release = spi_bao1x_release,
};

static int spi_bao1x_init(const struct device *dev)
{
	const struct spi_bao1x_config *cfg = dev->config;
	struct spi_bao1x_data *data = dev->data;
	int ret;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);
	device_map(&data->buf, (uintptr_t)cfg->buf, sizeof(struct spi_bao1x_buf),
		   K_MEM_CACHE_NONE);

	if (!device_is_ready(cfg->clock_dev)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->clock_dev);
		return -ENODEV;
	}

	ret = clock_control_on(cfg->clock_dev, cfg->clock_subsys);
	if (ret == 0) {
		ret = clock_control_get_rate(cfg->clock_dev, cfg->clock_subsys,
					     &data->clock_rate);
	}
	if (ret == 0) {
		ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	}
	if (ret == 0) {
		ret = spi_context_cs_configure_all(&data->ctx);
	}
	if (ret != 0) {
		return ret;
	}

	cfg->irq_config();

	spi_context_unlock_unconditionally(&data->ctx);

	return 0;
}

#define SPI_BAO1X_INIT(n)                                                                          \
	PINCTRL_DT_INST_DEFINE(n);                                                                 \
	static struct spi_bao1x_buf spi_bao1x_buf_##n Z_GENERIC_SECTION(                           \
		LINKER_DT_NODE_REGION_NAME(DT_INST_PHANDLE(n, memory_regions)));                   \
	static void spi_bao1x_irq_config_##n(void)                                                 \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN_BY_NAME(n, eot), 0, spi_bao1x_isr, DEVICE_DT_INST_GET(n), \
			    0);                                                                    \
		irq_enable(DT_INST_IRQN_BY_NAME(n, eot));                                          \
	}                                                                                          \
	static const struct spi_bao1x_config spi_bao1x_config_##n = {                             \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                                \
		.clock_subsys = (clock_control_subsys_t)DT_INST_CLOCKS_CELL(n, bit),               \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),                                         \
		.buf = &spi_bao1x_buf_##n,                                                         \
		.irq_config = spi_bao1x_irq_config_##n,                                            \
	};                                                                                         \
	static struct spi_bao1x_data spi_bao1x_data_##n = {                                        \
		SPI_CONTEXT_INIT_LOCK(spi_bao1x_data_##n, ctx),                                    \
		SPI_CONTEXT_INIT_SYNC(spi_bao1x_data_##n, ctx),                                    \
		SPI_CONTEXT_CS_GPIOS_INITIALIZE(DT_DRV_INST(n), ctx)                               \
	};                                                                                         \
	SPI_DEVICE_DT_INST_DEFINE(n, spi_bao1x_init, NULL, &spi_bao1x_data_##n,                    \
				  &spi_bao1x_config_##n, POST_KERNEL, CONFIG_SPI_INIT_PRIORITY,    \
				  &spi_bao1x_api);

DT_INST_FOREACH_STATUS_OKAY(SPI_BAO1X_INIT)
