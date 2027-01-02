/*
 * Copyright (c) 2026 Pavel Maloletkov.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT espressif_esp32_mspi

#include <hal/gpio_ll.h>
#include <hal/spi_hal.h>
#include <hal/spi_ll.h>
#include <esp_clk_tree.h>

#include <zephyr/kernel.h>
#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/pinctrl/pinctrl_esp32_common.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/interrupt_controller/intc_esp32.h>
#include <zephyr/drivers/mspi/mspi_esp32.h>
#include <zephyr/sys/util.h>
#include <zephyr/logging/log.h>
#include <soc.h>
#include <esp_memory_utils.h>

#ifdef SOC_GDMA_SUPPORTED
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/dma/dma_esp32.h>
#include <hal/gdma_channel.h>
#endif

#ifdef CONFIG_MSPI_ESP32_PSRAM_DMA
#include <esp_cache.h>
#endif

#include <soc/spi_periph.h>

#include "mspi_esp32.h"

LOG_MODULE_REGISTER(mspi_esp32, CONFIG_MSPI_LOG_LEVEL);

#define SPI_DMA_RX 0
#define SPI_DMA_TX 1

/* The command phase holds at most 16 bits and the address phase at most 32 bits. */
#define MSPI_ESP32_MAX_CMD_LEN  2U
#define MSPI_ESP32_MAX_ADDR_LEN 4U
/* The dummy phase counter is 8 bits wide and counts from one. */
#define MSPI_ESP32_MAX_DUMMY    256U
/* Above this rate the GPIO matrix adds too much delay; IO_MUX pins are needed. */
#define MSPI_ESP32_GPIO_MATRIX_MAX_FREQ MHZ(20)
/* 50 % of the 0 to 255 range the HAL takes */
#define MSPI_ESP32_DUTY_CYCLE_50        128
/* Highest clock rate the peripheral accepts from its source. */
#define MSPI_ESP32_PERIPH_SRC_FREQ_MAX MHZ(80)
/* Time given to an in-flight transaction to finish before the peripheral is reset. */
#define MSPI_ESP32_RESET_WAIT_US 1000U
/*
 * Longest data phase of one DMA transaction. Rounded down to a multiple of
 * 64 bytes so the pieces of a cache-line aligned PSRAM buffer stay aligned.
 */
#define MSPI_ESP32_DMA_PIECE_LEN ROUND_DOWN(CONFIG_MSPI_ESP32_DMA_MAX_BUFFER_SIZE, 64)
BUILD_ASSERT(MSPI_ESP32_DMA_PIECE_LEN >= SOC_SPI_MAXIMUM_BUFFER_SIZE,
	     "MSPI_ESP32_DMA_MAX_BUFFER_SIZE must hold at least one FIFO");

static int mspi_mode_to_esp32(enum mspi_cpp_mode mode)
{
	switch (mode) {
	case MSPI_CPP_MODE_0:
		return 0; /* CPOL=0, CPHA=0 */
	case MSPI_CPP_MODE_1:
		return 1; /* CPOL=0, CPHA=1 */
	case MSPI_CPP_MODE_2:
		return 2; /* CPOL=1, CPHA=0 */
	case MSPI_CPP_MODE_3:
		return 3; /* CPOL=1, CPHA=1 */
	default:
		LOG_ERR("Unsupported SPI mode %d", mode);
		return -ENOTSUP;
	}
}

static bool io_mode_supported(const struct mspi_esp32_config *config, enum mspi_io_mode io_mode)
{
	switch (io_mode) {
	case MSPI_IO_MODE_SINGLE:
	case MSPI_IO_MODE_DUAL_1_1_2:
	case MSPI_IO_MODE_DUAL_1_2_2:
		return true;
	case MSPI_IO_MODE_DUAL:
		/* Original ESP32 HAL only supports 1-line command phase. */
		return !IS_ENABLED(CONFIG_SOC_SERIES_ESP32);
	case MSPI_IO_MODE_QUAD:
		/* ESP32 lacks multi-line command; ESP32-S2 SPI3 lacks WP/HD lines. */
		return !IS_ENABLED(CONFIG_SOC_SERIES_ESP32) &&
		       !(IS_ENABLED(CONFIG_SOC_SERIES_ESP32S2) && config->peripheral_id != 0U);
	case MSPI_IO_MODE_QUAD_1_1_4:
	case MSPI_IO_MODE_QUAD_1_4_4:
		/* ESP32-S2 SPI3 has no WP/HD signals. */
		return !(IS_ENABLED(CONFIG_SOC_SERIES_ESP32S2) && config->peripheral_id != 0U);
#if SOC_SPI_SUPPORT_OCT
	case MSPI_IO_MODE_OCTAL:
	case MSPI_IO_MODE_OCTAL_1_1_8:
	case MSPI_IO_MODE_OCTAL_1_8_8:
		/* Only SPI2 (peripheral_id == 0) supports 8-line Octal mode. */
		return config->peripheral_id == 0U;
#endif
	default:
		return false;
	}
}

static spi_line_mode_t get_spi_line_mode(enum mspi_io_mode io_mode)
{
	spi_line_mode_t line_mode = {0};

	switch (io_mode) {
	case MSPI_IO_MODE_SINGLE:
		line_mode.cmd_lines = 1;
		line_mode.addr_lines = 1;
		line_mode.data_lines = 1;
		break;
	case MSPI_IO_MODE_DUAL:
		line_mode.cmd_lines = 2;
		line_mode.addr_lines = 2;
		line_mode.data_lines = 2;
		break;
	case MSPI_IO_MODE_DUAL_1_1_2:
		line_mode.cmd_lines = 1;
		line_mode.addr_lines = 1;
		line_mode.data_lines = 2;
		break;
	case MSPI_IO_MODE_DUAL_1_2_2:
		line_mode.cmd_lines = 1;
		line_mode.addr_lines = 2;
		line_mode.data_lines = 2;
		break;
	case MSPI_IO_MODE_QUAD:
		line_mode.cmd_lines = 4;
		line_mode.addr_lines = 4;
		line_mode.data_lines = 4;
		break;
	case MSPI_IO_MODE_QUAD_1_1_4:
		line_mode.cmd_lines = 1;
		line_mode.addr_lines = 1;
		line_mode.data_lines = 4;
		break;
	case MSPI_IO_MODE_QUAD_1_4_4:
		line_mode.cmd_lines = 1;
		line_mode.addr_lines = 4;
		line_mode.data_lines = 4;
		break;
	case MSPI_IO_MODE_OCTAL:
		line_mode.cmd_lines = 8;
		line_mode.addr_lines = 8;
		line_mode.data_lines = 8;
		break;
	case MSPI_IO_MODE_OCTAL_1_1_8:
		line_mode.cmd_lines = 1;
		line_mode.addr_lines = 1;
		line_mode.data_lines = 8;
		break;
	case MSPI_IO_MODE_OCTAL_1_8_8:
		line_mode.cmd_lines = 1;
		line_mode.addr_lines = 8;
		line_mode.data_lines = 8;
		break;
	default:
		line_mode.cmd_lines = 1;
		line_mode.addr_lines = 1;
		line_mode.data_lines = 1;
		break;
	}

	return line_mode;
}

/*
 * CE line driven by software: the ce-gpios entry selected by ce_num. NULL
 * means the hardware CS line is used. The GPIO flags from devicetree already
 * encode the polarity, so logical level 1 asserts the line.
 */
static const struct gpio_dt_spec *ce_gpio_get(const struct device *dev)
{
	const struct mspi_esp32_config *config = dev->config;
	const struct mspi_esp32_data *data = dev->data;

	if (config->mspi_config.num_ce_gpios == 0) {
		return NULL;
	}

	return &config->mspi_config.ce_group[data->mspi_dev_config.ce_num];
}

static int ce_set(const struct device *dev, bool active)
{
	const struct gpio_dt_spec *ce = ce_gpio_get(dev);

	if (ce == NULL) {
		return 0;
	}

	return gpio_pin_set_dt(ce, active ? 1 : 0);
}

#ifdef SPI_LL_SRC_PRE_DIV_MAX
/*
 * Pre-divider between the clock source and the peripheral: even, at least 2,
 * and such that the peripheral divider can still produce the target rate.
 */
static uint32_t find_clock_src_pre_div(uint32_t src_freq, uint32_t target_freq)
{
	uint32_t min_div = (DIV_ROUND_UP(src_freq, MSPI_ESP32_PERIPH_SRC_FREQ_MAX) + 1) & ~0x01UL;
	uint32_t total_div = src_freq / target_freq;

	min_div = MAX(min_div, 2U);

	for (uint32_t pre_div = min_div; pre_div <= MIN(total_div, SPI_LL_SRC_PRE_DIV_MAX);
	     pre_div += 2) {
		if ((total_div % pre_div) == 0 &&
		    (total_div / pre_div) <= SPI_LL_PERIPH_CLK_DIV_MAX) {
			return pre_div;
		}
	}

	return min_div;
}

#endif /* SPI_LL_SRC_PRE_DIV_MAX */

static int update_timing_config(const struct mspi_esp32_config *config,
				struct mspi_esp32_data *data, spi_hal_timing_conf_t *timing_conf,
				uint32_t clock_frequency)
{
	uint32_t clk_src_hz = data->clock_source_hz;

	if (clock_frequency == 0 || clock_frequency > config->mspi_config.max_freq) {
		LOG_ERR("Requested freq %u out of range (max %u)", clock_frequency,
			config->mspi_config.max_freq);
		return -EINVAL;
	}

	if (!config->use_iomux && clock_frequency > MSPI_ESP32_GPIO_MATRIX_MAX_FREQ) {
		LOG_WRN("%u Hz through the GPIO matrix; set use-iomux for rates above %u Hz",
			clock_frequency, (uint32_t)MSPI_ESP32_GPIO_MATRIX_MAX_FREQ);
	}

	data->clock_frequency = clock_frequency;

#ifdef SPI_LL_SRC_PRE_DIV_MAX
	/* The timing is computed from the rate that enters the peripheral. */
	uint32_t pre_div = find_clock_src_pre_div(clk_src_hz, clock_frequency);

	clk_src_hz /= pre_div;
#endif

	spi_hal_timing_param_t tp = {
		.clk_src_hz = clk_src_hz,
		.half_duplex = data->dev_config.half_duplex,
		.no_compensate = data->dev_config.no_compensate,
		.expected_freq = clock_frequency,
		.duty_cycle = MSPI_ESP32_DUTY_CYCLE_50,
		.input_delay_ns = data->input_delay_ns,
		.use_gpio = !config->use_iomux,
	};

	LOG_DBG("timing: clk_src_hz=%u expected=%u duty=%u input_delay_ns=%u use_gpio=%d",
		tp.clk_src_hz, tp.expected_freq, tp.duty_cycle, tp.input_delay_ns, tp.use_gpio);

	esp_err_t err = spi_hal_cal_clock_conf(&tp, timing_conf);

	if (err != ESP_OK) {
		LOG_ERR("spi_hal_cal_clock_conf failed: %d", err);
		return -EINVAL;
	}

#ifdef SPI_LL_SRC_PRE_DIV_MAX
	timing_conf->source_pre_div = pre_div;
	timing_conf->source_real_freq = clk_src_hz;
#endif

	LOG_DBG("timing: dummy_bits=%d", timing_conf->timing_dummy);

	return 0;
}

#ifdef SOC_GDMA_SUPPORTED

static int mspi_gdma_config(const struct device *dev, uint8_t dir, uint8_t *buf, size_t len)
{
	const struct mspi_esp32_config *cfg = dev->config;
	struct mspi_esp32_data *data = dev->data;
	uint8_t dma_channel = (dir == SPI_DMA_RX) ? cfg->dma_rx_ch : cfg->dma_tx_ch;
	bool *configured =
		(dir == SPI_DMA_RX) ? &data->rx_dma_configured : &data->tx_dma_configured;
	struct dma_status status = {0};
	int err = 0;

	if (dma_channel == 0xFF) {
		LOG_ERR("DMA channel is not configured in device tree");
		return -EINVAL;
	}

	err = dma_get_status(cfg->dma_dev, dma_channel, &status);
	if (err != 0) {
		LOG_ERR("DMA status query failed (%d)", err);
		return err;
	}

	if (status.busy) {
		LOG_ERR("DMA channel %d is busy", dma_channel);
		return -EBUSY;
	}

	if (*configured) {
		/*
		 * Direction, slot and burst length of a channel never change
		 * once configured, so only rebind the descriptor chain to the
		 * new buffer instead of a full dma_config() per packet.
		 */
		uint32_t addr = (uint32_t)buf;

		err = dma_reload(cfg->dma_dev, dma_channel, (dir == SPI_DMA_RX) ? 0 : addr,
				 (dir == SPI_DMA_RX) ? addr : 0, len);
		if (err != 0) {
			LOG_ERR("Error reloading DMA (%d)", err);
		}

		return err;
	}

	struct dma_config dma_cfg = {};
	struct dma_block_config dma_blk = {};

	if (dir == SPI_DMA_RX) {
		dma_cfg.channel_direction = PERIPHERAL_TO_MEMORY;
		dma_blk.dest_address = (uint32_t)buf;
	} else {
		dma_cfg.channel_direction = MEMORY_TO_PERIPHERAL;
		dma_blk.source_address = (uint32_t)buf;
	}

	dma_cfg.dma_slot = SOC_GDMA_TRIG_PERIPH_SPI2 + cfg->dma_host;
	dma_cfg.block_count = 1;
	dma_cfg.head_block = &dma_blk;
	dma_blk.block_size = len;

	dma_cfg.source_data_size = 4; /* 32-bit words */
	dma_cfg.dest_data_size = 4;
	dma_cfg.source_burst_length = 4;
	dma_cfg.dest_burst_length = 4;

	LOG_DBG("gdma_config: dir=%d ch=%u buf=%p len=%u slot=%d", dir, dma_channel, buf, len,
		cfg->dma_host);

	err = dma_config(cfg->dma_dev, dma_channel, &dma_cfg);
	if (err != 0) {
		LOG_ERR("Error configuring DMA (%d)", err);
	} else {
		*configured = true;
	}

	return err;
}

static int mspi_gdma_start(const struct device *dev, uint8_t dir)
{
	const struct mspi_esp32_config *cfg = dev->config;
	uint8_t ch = (dir == SPI_DMA_RX) ? cfg->dma_rx_ch : cfg->dma_tx_ch;

	LOG_DBG("GDMA start: dir=%s ch=%u", dir == SPI_DMA_RX ? "RX" : "TX", ch);
	int ret = dma_start(cfg->dma_dev, ch);

	if (ret != 0) {
		LOG_ERR("GDMA start failed: ch=%u ret=%d", ch, ret);
	}

	return ret;
}

static void mspi_gdma_stop(const struct device *dev, uint8_t dir)
{
	const struct mspi_esp32_config *cfg = dev->config;
	uint8_t ch = (dir == SPI_DMA_RX) ? cfg->dma_rx_ch : cfg->dma_tx_ch;

	LOG_DBG("GDMA stop: dir=%s ch=%u", dir == SPI_DMA_RX ? "RX" : "TX", ch);
	dma_stop(cfg->dma_dev, ch);
}

#else /* !SOC_GDMA_SUPPORTED: integrated DMA on ESP32 / ESP32-S2 */

/* Setup DMA descriptor for ESP32/ESP32-S2 integrated DMA */
static void mspi_dma_desc_setup(lldesc_t *desc, uint8_t *buf, size_t len, bool is_rx)
{
	memset(desc, 0, sizeof(lldesc_t));
	desc->size = len;
	desc->length = is_rx ? 0 : len;
	desc->buf = buf;
	desc->owner = 1;
	desc->eof = 1;
	desc->sosf = 0;
	desc->offset = 0;
	desc->qe.stqe_next = NULL;
}

static void mspi_dma_rx_start(const struct device *dev, uint8_t *buf, size_t len)
{
	const struct mspi_esp32_config *cfg = dev->config;
	struct mspi_esp32_data *data = dev->data;

	mspi_dma_desc_setup(&data->dma_desc_rx, buf, len, true);
	spi_dma_ll_rx_reset((spi_dma_dev_t *)cfg->spi, 0);
	spi_hal_hw_prepare_rx(cfg->spi);
	spi_dma_ll_rx_start((spi_dma_dev_t *)cfg->spi, 0, &data->dma_desc_rx);
}

static void mspi_dma_tx_start(const struct device *dev, uint8_t *buf, size_t len)
{
	const struct mspi_esp32_config *cfg = dev->config;
	struct mspi_esp32_data *data = dev->data;

	mspi_dma_desc_setup(&data->dma_desc_tx, buf, len, false);
	spi_dma_ll_tx_reset((spi_dma_dev_t *)cfg->spi, 0);
	spi_hal_hw_prepare_tx(cfg->spi);
	spi_dma_ll_tx_start((spi_dma_dev_t *)cfg->spi, 0, &data->dma_desc_tx);
}

#endif /* SOC_GDMA_SUPPORTED */

static void transfer_clear_fifo(spi_hal_context_t *hal)
{
	static const uint8_t zeros[SOC_SPI_MAXIMUM_BUFFER_SIZE];

	spi_ll_write_buffer(hal->hw, zeros, sizeof(zeros) * 8U);
}

static void transfer_setup_cmd_addr(const struct mspi_xfer *xfer,
				    const struct mspi_xfer_packet *packet,
				    spi_hal_trans_config_t *tc)
{
	if (xfer->cmd_length > 0) {
		tc->cmd = (uint16_t)packet->cmd;
		tc->cmd_bits = xfer->cmd_length << 3;
	}

	if (xfer->addr_length > 0) {
		tc->addr = packet->address;
		tc->addr_bits = xfer->addr_length << 3;
	}
}

/*
 * Can the DMA engine be pointed straight at this buffer?
 *
 * Internal DRAM always works. GDMA also reaches PSRAM on SoCs advertising
 * SOC_PSRAM_DMA_CAPABLE, but only for a cache-line aligned address and length:
 * the cache maintenance around the transfer rounds outwards, so a partial line
 * at either end would write back or discard data the CPU still owns.
 */
static bool dma_reachable(const void *buf, size_t len)
{
	if (esp_ptr_dma_capable(buf)) {
		return true;
	}

#ifdef CONFIG_MSPI_ESP32_PSRAM_DMA
	if (esp_ptr_dma_ext_capable(buf)) {
		size_t line = esp_cache_get_line_size_by_addr(buf);

		return line != 0 && IS_ALIGNED(buf, line) && IS_ALIGNED(len, line);
	}
#else
	ARG_UNUSED(len);
#endif

	return false;
}

/*
 * Wire a data phase of len bytes at buf into tc, allocating a bounce buffer
 * when the DMA cannot use the caller's buffer directly. PIO transfers use the
 * caller's buffer: the FIFO accessors copy byte-wise.
 *
 * Returns the bounce buffer (freed by the caller) or NULL. On error, ret is
 * set to a negative errno.
 */
static uint8_t *transfer_prepare_data(const struct device *dev, enum mspi_xfer_direction dir,
				      uint8_t *buf, size_t len, bool half_duplex, bool dma,
				      spi_hal_trans_config_t *tc, size_t *dma_buf_len, int *ret)
{
	const struct mspi_esp32_config *config = dev->config;
	/*
	 * Received data is made visible by invalidating cache lines, which
	 * rounds outwards: a buffer that does not fill its lines would lose
	 * the CPU data sharing them. Bounce buffers are therefore line aligned.
	 */
	size_t line = MAX(sys_cache_data_line_size_get(), 4U);
	uint32_t bit_len = len << 3;
	uint8_t *buffer = NULL;

	*ret = 0;
	*dma_buf_len = ROUND_UP(len, config->dma_buf_size_alignment);

	if (len == 0) {
		return NULL;
	}

	if (dir == MSPI_TX) {
		uint8_t *src = buf;

		if (dma && (!dma_reachable(src, len) || !IS_ALIGNED(src, 4) ||
			    (len % config->dma_buf_size_alignment) != 0)) {
			buffer = k_aligned_alloc(line, ROUND_UP(*dma_buf_len, line));
			if (buffer == NULL) {
				*ret = -ENOMEM;
				return NULL;
			}

			memcpy(buffer, src, len);
			src = buffer;
		}

		tc->send_buffer = src;
		tc->tx_bitlen = bit_len;
		tc->rx_bitlen = bit_len;

		return buffer;
	}

	uint8_t *dst = buf;
	bool need_bounce = dma && (!half_duplex || !dma_reachable(dst, len) ||
				   !IS_ALIGNED(dst, line) || !IS_ALIGNED(len, line));

	if (need_bounce) {
		*dma_buf_len = ROUND_UP(*dma_buf_len, line);
		buffer = k_aligned_alloc(line, *dma_buf_len);
		if (buffer == NULL) {
			*ret = -ENOMEM;
			return NULL;
		}

		memset(buffer, 0, *dma_buf_len);
		dst = buffer;
	}

	tc->rcv_buffer = dst;
	tc->rx_bitlen = bit_len;

	/*
	 * In full duplex the transaction is as long as the write phase, so the
	 * controller clocks MOSI while it reads: the DMA feeds it zeros from the
	 * zero-filled bounce buffer, the data registers hold zeros already. In
	 * half duplex the write phase is skipped entirely.
	 */
	if (!half_duplex) {
		tc->tx_bitlen = bit_len;
		if (dma) {
			tc->send_buffer = dst;
		}
	}

	return buffer;
}

#ifdef SOC_GDMA_SUPPORTED

static int transfer_start_gdma(const struct device *dev, spi_hal_context_t *hal,
			       spi_hal_trans_config_t *tc, size_t dma_buf_len)
{
	int res = 0;

	/*
	 * GDMA bypasses the CPU data cache. Buffers can live in cached PSRAM,
	 * so write back TX data before the transfer and drop stale RX lines.
	 */
	if (tc->rcv_buffer != NULL) {
		sys_cache_data_flush_and_invd_range(tc->rcv_buffer, dma_buf_len);
		res = mspi_gdma_config(dev, SPI_DMA_RX, tc->rcv_buffer, dma_buf_len);
		if (res != 0) {
			return res;
		}
	}

	if (tc->send_buffer != NULL) {
		sys_cache_data_flush_range(tc->send_buffer, dma_buf_len);
		res = mspi_gdma_config(dev, SPI_DMA_TX, tc->send_buffer, dma_buf_len);
		if (res != 0) {
			return res;
		}
	}

	/* The RX path must be running before TX starts. */
	if (tc->rcv_buffer != NULL) {
		spi_ll_dma_rx_fifo_reset(hal->hw);
		spi_ll_infifo_full_clr(hal->hw);
		spi_ll_dma_rx_enable(hal->hw, 1);

		res = mspi_gdma_start(dev, SPI_DMA_RX);
		if (res != 0) {
			return res;
		}
	}

	if (tc->send_buffer != NULL) {
		spi_ll_dma_tx_fifo_reset(hal->hw);
		spi_ll_outfifo_empty_clr(hal->hw);
		spi_ll_dma_tx_enable(hal->hw, 1);

		res = mspi_gdma_start(dev, SPI_DMA_TX);
		if (res != 0) {
			return res;
		}
	}

	/* Data lines are enabled only once the DMA is running. */
	spi_hal_enable_data_line(hal->hw, tc->send_buffer != NULL, tc->rcv_buffer != NULL);

	return 0;
}

#else /* !SOC_GDMA_SUPPORTED */

static int transfer_start_intdma(const struct device *dev, spi_hal_context_t *hal,
				 const spi_hal_dev_config_t *hal_dev, spi_hal_trans_config_t *tc,
				 size_t dma_buf_len)
{
	ARG_UNUSED(hal_dev);

	if (tc->rcv_buffer != NULL) {
		mspi_dma_rx_start(dev, tc->rcv_buffer, dma_buf_len);
	} else if (IS_ENABLED(CONFIG_SOC_SERIES_ESP32) && !hal_dev->half_duplex) {
		/*
		 * ESP32 errata: RX DMA channel must be running for
		 * TX-only full-duplex transfers.
		 */
		spi_ll_dma_rx_enable(hal->hw, 1);
		spi_dma_ll_rx_start((spi_dma_dev_t *)hal->hw, 0, NULL);
	} else {
		/* Half-duplex transmit: no receive path to start. */
	}

	if (tc->send_buffer != NULL) {
		mspi_dma_tx_start(dev, (uint8_t *)tc->send_buffer, dma_buf_len);
	}

	spi_hal_enable_data_line(hal->hw, tc->send_buffer != NULL, tc->rcv_buffer != NULL);

	return 0;
}

#endif /* SOC_GDMA_SUPPORTED */

/* Stop the DMA channels of a packet and make the received data visible. */
static void transfer_stop_dma(const struct device *dev, const spi_hal_trans_config_t *tc,
			      size_t dma_buf_len)
{
#ifdef SOC_GDMA_SUPPORTED
	if (tc->rcv_buffer != NULL) {
		mspi_gdma_stop(dev, SPI_DMA_RX);
		sys_cache_data_invd_range(tc->rcv_buffer, dma_buf_len);
	}

	if (tc->send_buffer != NULL) {
		mspi_gdma_stop(dev, SPI_DMA_TX);
	}
#else
	ARG_UNUSED(dev);
	ARG_UNUSED(tc);
	ARG_UNUSED(dma_buf_len);
#endif
}

#ifdef CONFIG_MSPI_ESP32_INTERRUPT

static void mspi_esp32_isr(void *arg)
{
	const struct device *dev = (const struct device *)arg;
	const struct mspi_esp32_config *config = dev->config;
	struct mspi_esp32_data *data = dev->data;

	spi_ll_disable_int(config->spi);
	spi_ll_clear_int_stat(config->spi);

	k_sem_give(&data->xfer_sem);
}

#endif /* CONFIG_MSPI_ESP32_INTERRUPT */

/*
 * Start the HW transaction configured by spi_hal_setup_trans() and block
 * until it completes or timeout_ms elapses.
 *
 * With CONFIG_MSPI_ESP32_INTERRUPT the caller blocks on a semaphore given by
 * the "transaction done" interrupt. Without it the hardware is polled with a
 * deadline so a stuck peripheral cannot hang the caller.
 */
static int transfer_start_and_wait(const struct device *dev, uint32_t timeout_ms)
{
	struct mspi_esp32_data *data = dev->data;
	spi_hal_context_t *hal = &data->hal;

#ifdef CONFIG_MSPI_ESP32_INTERRUPT
	const struct mspi_esp32_config *config = dev->config;

	k_sem_reset(&data->xfer_sem);
	spi_ll_clear_int_stat(config->spi);
	spi_ll_enable_int(config->spi);

	spi_hal_user_start(hal);

	if (k_sem_take(&data->xfer_sem, K_MSEC(timeout_ms)) != 0) {
		spi_ll_disable_int(config->spi);
		spi_ll_clear_int_stat(config->spi);
		LOG_ERR("Transfer timed out after %u ms", timeout_ms);
		return -ETIMEDOUT;
	}
#else
	int64_t deadline = k_uptime_get() + timeout_ms;

	spi_hal_user_start(hal);

	while (!spi_hal_usr_is_done(hal)) {
		if (k_uptime_get() > deadline) {
			LOG_ERR("Transfer timed out after %u ms", timeout_ms);
			return -ETIMEDOUT;
		}
	}
#endif

	return 0;
}

/*
 * Bring the controller back to a known state after a transaction failed to
 * complete. The device-level registers are reprogrammed by the next transfer.
 */
static void transfer_reset(const struct device *dev)
{
	const struct mspi_esp32_config *config = dev->config;
	struct mspi_esp32_data *data = dev->data;
	uint32_t waited_us = 0;

	/*
	 * Give a transaction that is still clocking a moment to finish, so that
	 * the bus is left in a clean state. One that is stuck cannot be aborted:
	 * the peripheral is reset, which also ends it.
	 */
	while (!spi_hal_usr_is_done(&data->hal) && waited_us < MSPI_ESP32_RESET_WAIT_US) {
		k_busy_wait(10);
		waited_us += 10;
	}

	unsigned int key = irq_lock();

	spi_ll_reset_register(config->peripheral_id + 1);
	spi_hal_init(&data->hal, config->peripheral_id + 1);
	spi_ll_enable_clock(config->peripheral_id + 1, true);
	spi_ll_set_clk_source(config->spi, config->clock_source);
	irq_unlock(key);

	spi_ll_disable_int(config->spi);
	spi_ll_clear_int_stat(config->spi);

#ifndef SOC_GDMA_SUPPORTED
	/* spi_hal_init() clears the integrated DMA selection made by init_dma(). */
	data->hal.dma_enabled = config->dma_enabled;
#endif

	data->dev_hw_dirty = true;
	data->tx_dma_configured = false;
	data->rx_dma_configured = false;
}

/*
 * One hardware transaction: the command, address and dummy phases when first
 * is set, then len bytes of data at offset into the packet buffer. CS stays
 * asserted afterwards when keep_cs is set.
 */
static int transfer_piece(const struct device *dev, const struct mspi_xfer *xfer,
				    const struct mspi_xfer_packet *packet, size_t offset,
				    size_t len, bool dma, bool first, bool keep_cs)
{
	struct mspi_esp32_data *data = dev->data;
	const struct mspi_esp32_config *config = dev->config;
	spi_hal_context_t *hal = &data->hal;
	const spi_hal_dev_config_t *hal_dev = &data->dev_config;
	const uint32_t timeout_ms = xfer->timeout != 0 ? xfer->timeout : config->transfer_timeout;
	uint8_t *buf = (len > 0) ? packet->data_buf + offset : NULL;
	spi_hal_trans_config_t tc = {0};
	uint8_t *tmp = NULL;
	size_t dma_buf_len = 0;
	int timing_dummy = 0;
	int res = 0;

	tc.line_mode = data->trans_config.line_mode;
	tc.cs_keep_active = keep_cs;

	if (first) {
		/*
		 * Dummy cycles come from the transfer. The HAL adds the timing
		 * compensation cycles itself for half-duplex reads.
		 */
		tc.dummy_bits = (packet->dir == MSPI_RX) ? xfer->rx_dummy : xfer->tx_dummy;
		if ((packet->dir == MSPI_RX) && hal_dev->half_duplex && !hal_dev->no_compensate) {
			timing_dummy = hal_dev->timing_conf.timing_dummy;
		}

		if ((tc.dummy_bits + timing_dummy) > MSPI_ESP32_MAX_DUMMY) {
			LOG_ERR("Dummy cycles %d with %d of compensation exceed %u", tc.dummy_bits,
				timing_dummy, MSPI_ESP32_MAX_DUMMY);
			return -EINVAL;
		}

		transfer_setup_cmd_addr(xfer, packet, &tc);
	}

	transfer_clear_fifo(hal);

	tmp = transfer_prepare_data(dev, packet->dir, buf, len, hal_dev->half_duplex, dma, &tc,
				    &dma_buf_len, &res);
	if (res != 0) {
		goto cleanup;
	}

	spi_hal_setup_trans(hal, hal_dev, &tc);

	if (dma) {
#ifdef SOC_GDMA_SUPPORTED
		res = transfer_start_gdma(dev, hal, &tc, dma_buf_len);
#else
		res = transfer_start_intdma(dev, hal, hal_dev, &tc, dma_buf_len);
#endif
		if (res != 0) {
			transfer_stop_dma(dev, &tc, dma_buf_len);
			goto cleanup;
		}
	} else {
		/*
		 * A previous DMA transaction leaves the DMA path enabled and the
		 * HAL never clears it, so the controller would still take its data
		 * from the DMA instead of the data registers.
		 */
		spi_ll_dma_tx_enable(hal->hw, 0);
		spi_ll_dma_rx_enable(hal->hw, 0);
		spi_ll_cpu_tx_fifo_reset(hal->hw);
		spi_ll_cpu_rx_fifo_reset(hal->hw);

		spi_hal_push_tx_buffer(hal, &tc);
		spi_hal_enable_data_line(hal->hw, tc.send_buffer != NULL, tc.rcv_buffer != NULL);
	}

	res = transfer_start_and_wait(dev, timeout_ms);

	if (dma) {
		transfer_stop_dma(dev, &tc, dma_buf_len);
	}

	if (res != 0) {
		transfer_reset(dev);
		goto cleanup;
	}

	if (!dma) {
		spi_hal_fetch_result(hal);
	}

	if (tmp != NULL && packet->dir == MSPI_RX) {
		memcpy(buf, tmp, len);
	}

cleanup:
	k_free(tmp);
	return res;
}

/*
 * Run one packet. A data phase longer than one hardware transaction is split
 * into pieces with CS held between them; the command, address and dummy
 * phases go out with the first piece only.
 *
 * With DMA enabled in devicetree every data phase goes through the DMA, as
 * the controller is never switched between its DMA and data register paths.
 * Without it the data registers are used and xfer_mode MSPI_DMA is refused.
 */
static int transfer(const struct device *dev, const struct mspi_xfer *xfer,
			      size_t packet_index)
{
	const struct mspi_esp32_config *config = dev->config;
	const struct mspi_xfer_packet *packet = &xfer->packets[packet_index];
	bool last_packet = (packet_index == xfer->num_packet - 1);
	bool dma = config->dma_enabled;
	size_t max_len = dma ? MSPI_ESP32_DMA_PIECE_LEN : SOC_SPI_MAXIMUM_BUFFER_SIZE;
	size_t offset = 0;
	int res;

	if (packet->num_bytes > 0 && packet->data_buf == NULL) {
		LOG_ERR("Packet %zu: no data buffer", packet_index);
		return -EINVAL;
	}

	do {
		size_t len = MIN(packet->num_bytes - offset, max_len);
		bool last_piece = (offset + len == packet->num_bytes);
		bool keep_cs = xfer->hold_ce || !last_packet || !last_piece;

		res = transfer_piece(dev, xfer, packet, offset, len, dma, offset == 0, keep_cs);
		if (res != 0) {
			return res;
		}

		offset += len;
	} while (offset < packet->num_bytes);

	LOG_DBG("%s[%zu]: %u bytes done", __func__, packet_index, packet->num_bytes);

	return 0;
}

static int update_transfer_config(const struct device *dev)
{
	const struct mspi_esp32_config *config = dev->config;
	struct mspi_esp32_data *data = dev->data;
	spi_hal_context_t *hal = &data->hal;
	spi_hal_dev_config_t *hal_dev = &data->dev_config;

	ARG_UNUSED(config);

	/*
	 * Snapshot the device-level fields that every packet inherits.
	 * Packet-level fields (cmd, addr, buffers) are set in transfer().
	 */
	data->trans_config.line_mode = get_spi_line_mode(data->mspi_dev_config.io_mode);

	LOG_DBG("%s: mode=%d cs_pin_id=%d positive_cs=%d half_duplex=%d io_mode=%d "
		"lines(cmd=%u addr=%u data=%u)",
		__func__, hal_dev->mode, hal_dev->cs_pin_id, hal_dev->positive_cs,
		hal_dev->half_duplex, data->mspi_dev_config.io_mode,
		data->trans_config.line_mode.cmd_lines, data->trans_config.line_mode.addr_lines,
		data->trans_config.line_mode.data_lines);

	/*
	 * The device-level registers only depend on CPP, CE, endianness and
	 * frequency, so skip the reprogramming unless one of those changed.
	 */
	if (!data->dev_hw_dirty) {
		return 0;
	}

	if (data->clock_frequency == 0) {
		LOG_ERR("No usable frequency configured for the device");
		return -EINVAL;
	}

	spi_hal_setup_device(hal, hal_dev);

#ifdef SPI_LL_SRC_PRE_DIV_MAX
	/*
	 * The pre-divider the timing was computed with. The HAL does not program
	 * it; the two dividers of the hardware share the work as in ESP-IDF.
	 */
	{
		unsigned int key = irq_lock();

		spi_ll_clk_source_pre_div(hal->hw, hal_dev->timing_conf.source_pre_div / 2, 2);
		irq_unlock(key);
	}
#endif

	/* Idle polarity of the data lines, not available on the original ESP32. */
#ifndef CONFIG_SOC_SERIES_ESP32
	{
		spi_dev_t *hw = hal->hw;
		int pol = config->line_idle_low ? 0 : 1;

		hw->ctrl.d_pol = pol;
		hw->ctrl.q_pol = pol;
#ifndef CONFIG_SOC_SERIES_ESP32S2
		hw->ctrl.hold_pol = pol;
		hw->ctrl.wp_pol = pol;
#endif
	}
#endif

	/*
	 * On ESP32-S3 and ESP32-Cx, software-driven CS can leave CLK out of
	 * phase after a mode-3 reconfiguration. Send one zero byte with CS
	 * deasserted to re-align before the real transaction. ESP32 and
	 * ESP32-S2 manage this in hardware.
	 */
#if !defined(CONFIG_SOC_SERIES_ESP32) && !defined(CONFIG_SOC_SERIES_ESP32S2)
	if (config->mspi_config.num_ce_gpios > 0 && hal_dev->mode == 3) {
		uint8_t dummy_byte = 0x00;
		struct mspi_xfer_packet dummy_pkt = {
			.dir = MSPI_TX,
			.data_buf = &dummy_byte,
			.num_bytes = sizeof(dummy_byte),
		};
		struct mspi_xfer dummy_xfer = {
			.xfer_mode = MSPI_PIO,
			.packets = &dummy_pkt,
			.num_packet = 1,
			.timeout = config->transfer_timeout,
		};
		int ret;

		/* The byte goes out with CE deasserted: it is not for the device. */
		if (data->cs_active) {
			ret = ce_set(dev, false);
			if (ret != 0) {
				LOG_ERR("Failed to deassert CE: %d", ret);
				return ret;
			}

			data->cs_active = false;
		}

		ret = transfer(dev, &dummy_xfer, 0);
		if (ret != 0) {
			LOG_ERR("Clock realignment failed: %d", ret);
			return ret;
		}
	}
#endif

	data->dev_hw_dirty = false;

	return 0;
}

static int dev_config_validate(const struct device *dev, const enum mspi_dev_cfg_mask mask,
			       const struct mspi_dev_cfg *cfg)
{
	const struct mspi_esp32_config *config = dev->config;

	if ((mask & MSPI_DEVICE_CONFIG_DATA_RATE) != 0 && cfg->data_rate != MSPI_DATA_RATE_SINGLE) {
		LOG_ERR("Only single data rate is supported");
		return -ENOTSUP;
	}

	if ((mask & MSPI_DEVICE_CONFIG_DQS) != 0 && cfg->dqs_enable) {
		LOG_ERR("DQS is not supported");
		return -ENOTSUP;
	}

	if ((mask & MSPI_DEVICE_CONFIG_ENDIAN) != 0 && cfg->endian != MSPI_XFER_LITTLE_ENDIAN) {
		LOG_ERR("Only little endian transfers are supported");
		return -ENOTSUP;
	}

	if ((mask & MSPI_DEVICE_CONFIG_MEM_BOUND) != 0 && cfg->mem_boundary != 0) {
		LOG_ERR("Memory boundary breaks are not supported");
		return -ENOTSUP;
	}

	if ((mask & MSPI_DEVICE_CONFIG_BREAK_TIME) != 0 && cfg->time_to_break != 0) {
		LOG_ERR("Time based breaks are not supported");
		return -ENOTSUP;
	}

	if ((mask & MSPI_DEVICE_CONFIG_IO_MODE) != 0 && !io_mode_supported(config, cfg->io_mode)) {
		LOG_ERR("Unsupported I/O mode %d", cfg->io_mode);
		return -ENOTSUP;
	}

	if ((mask & MSPI_DEVICE_CONFIG_CPP) != 0 && mspi_mode_to_esp32(cfg->cpp) < 0) {
		return -ENOTSUP;
	}

	if ((mask & MSPI_DEVICE_CONFIG_CE_NUM) != 0) {
		uint8_t max_ce = (uint8_t)SPI_LL_PERIPH_CS_NUM(config->peripheral_id + 1U);

		if (config->mspi_config.num_ce_gpios > 0) {
			max_ce = (uint8_t)config->mspi_config.num_ce_gpios;
		}

		if (cfg->ce_num >= max_ce) {
			LOG_ERR("CE %u out of range (%u lines)", cfg->ce_num, max_ce);
			return -EINVAL;
		}
	}

	if ((mask & MSPI_DEVICE_CONFIG_RX_DUMMY) != 0 && cfg->rx_dummy > MSPI_ESP32_MAX_DUMMY) {
		LOG_ERR("RX dummy cycles %u exceed %u", cfg->rx_dummy, MSPI_ESP32_MAX_DUMMY);
		return -EINVAL;
	}

	if ((mask & MSPI_DEVICE_CONFIG_TX_DUMMY) != 0 && cfg->tx_dummy > MSPI_ESP32_MAX_DUMMY) {
		LOG_ERR("TX dummy cycles %u exceed %u", cfg->tx_dummy, MSPI_ESP32_MAX_DUMMY);
		return -EINVAL;
	}

	if ((mask & MSPI_DEVICE_CONFIG_CMD_LEN) != 0 && cfg->cmd_length > MSPI_ESP32_MAX_CMD_LEN) {
		LOG_ERR("Command length %u exceeds %u bytes", cfg->cmd_length,
			MSPI_ESP32_MAX_CMD_LEN);
		return -EINVAL;
	}

	if ((mask & MSPI_DEVICE_CONFIG_ADDR_LEN) != 0 &&
	    cfg->addr_length > MSPI_ESP32_MAX_ADDR_LEN) {
		LOG_ERR("Address length %u exceeds %u bytes", cfg->addr_length,
			MSPI_ESP32_MAX_ADDR_LEN);
		return -EINVAL;
	}

	return 0;
}

static int dev_config_apply(const struct device *dev, const enum mspi_dev_cfg_mask mask,
			    const struct mspi_dev_cfg *cfg)
{
	const struct mspi_esp32_config *config = dev->config;
	struct mspi_esp32_data *data = dev->data;
	struct mspi_dev_cfg *cur = &data->mspi_dev_config;

	if ((mask & MSPI_DEVICE_CONFIG_IO_MODE) != 0) {
		cur->io_mode = cfg->io_mode;
	}

	if ((mask & MSPI_DEVICE_CONFIG_DATA_RATE) != 0) {
		cur->data_rate = cfg->data_rate;
	}

	if ((mask & MSPI_DEVICE_CONFIG_CPP) != 0) {
		cur->cpp = cfg->cpp;
		data->dev_config.mode = mspi_mode_to_esp32(cfg->cpp);
		data->dev_hw_dirty = true;
	}

	if ((mask & MSPI_DEVICE_CONFIG_ENDIAN) != 0) {
		/* Bytes go out MSB first, as for MSPI_XFER_LITTLE_ENDIAN elsewhere. */
		cur->endian = cfg->endian;
	}

	if ((mask & (MSPI_DEVICE_CONFIG_CE_NUM | MSPI_DEVICE_CONFIG_CE_POL)) != 0 &&
	    data->cs_active) {
		/* The line held so far is released before CE changes. */
		(void)ce_set(dev, false);
		data->cs_active = false;
	}

	if ((mask & MSPI_DEVICE_CONFIG_CE_NUM) != 0) {
		cur->ce_num = cfg->ce_num;
		/* A GPIO CE group disables the hardware CS (cs_pin_id = -1). */
		data->dev_config.cs_pin_id =
			(config->mspi_config.num_ce_gpios > 0) ? -1 : (int)cfg->ce_num;
		data->dev_hw_dirty = true;
	}

	if ((mask & MSPI_DEVICE_CONFIG_CE_POL) != 0) {
		cur->ce_polarity = cfg->ce_polarity;
		data->dev_config.positive_cs = (cfg->ce_polarity == MSPI_CE_ACTIVE_HIGH);
		data->dev_hw_dirty = true;
	}

	if ((mask & MSPI_DEVICE_CONFIG_FREQUENCY) != 0) {
		int ret = update_timing_config(config, data, &data->dev_config.timing_conf,
					       cfg->freq);

		if (ret != 0) {
			return ret;
		}

		cur->freq = cfg->freq;
		data->dev_hw_dirty = true;
	}

	if ((mask & MSPI_DEVICE_CONFIG_DQS) != 0) {
		cur->dqs_enable = cfg->dqs_enable;
	}

	if ((mask & MSPI_DEVICE_CONFIG_RX_DUMMY) != 0) {
		cur->rx_dummy = cfg->rx_dummy;
	}

	if ((mask & MSPI_DEVICE_CONFIG_TX_DUMMY) != 0) {
		cur->tx_dummy = cfg->tx_dummy;
	}

	if ((mask & MSPI_DEVICE_CONFIG_READ_CMD) != 0) {
		cur->read_cmd = cfg->read_cmd;
	}

	if ((mask & MSPI_DEVICE_CONFIG_WRITE_CMD) != 0) {
		cur->write_cmd = cfg->write_cmd;
	}

	if ((mask & MSPI_DEVICE_CONFIG_CMD_LEN) != 0) {
		cur->cmd_length = cfg->cmd_length;
	}

	if ((mask & MSPI_DEVICE_CONFIG_ADDR_LEN) != 0) {
		cur->addr_length = cfg->addr_length;
	}

	if ((mask & MSPI_DEVICE_CONFIG_MEM_BOUND) != 0) {
		cur->mem_boundary = cfg->mem_boundary;
	}

	if ((mask & MSPI_DEVICE_CONFIG_BREAK_TIME) != 0) {
		cur->time_to_break = cfg->time_to_break;
	}

	return 0;
}

static int mspi_esp32_dev_config(const struct device *dev, const struct mspi_dev_id *dev_id,
				 const enum mspi_dev_cfg_mask param_mask,
				 const struct mspi_dev_cfg *cfg)
{
	const struct mspi_esp32_config *config = dev->config;
	struct mspi_esp32_data *data = dev->data;
	int ret;

	if (dev_id != data->dev_id) {
		ret = k_sem_take(&data->cfg_lock, K_MSEC(CONFIG_MSPI_COMPLETION_TIMEOUT_TOLERANCE));
		if (ret != 0) {
			LOG_ERR("Controller is owned by another device");
			return -EBUSY;
		}

		data->dev_id = dev_id;
		data->input_delay_ns = 0;
		if (data->cs_active) {
			(void)ce_set(dev, false);
			data->cs_active = false;
		}
	}

	if (param_mask == MSPI_DEVICE_CONFIG_NONE && !config->mspi_config.sw_multi_periph) {
		return 0;
	}

	ret = dev_config_validate(dev, param_mask, cfg);
	if (ret == 0) {
		(void)k_sem_take(&data->ctx_lock, K_FOREVER);
		ret = dev_config_apply(dev, param_mask, cfg);
		k_sem_give(&data->ctx_lock);
	}

	if (ret != 0) {
		data->dev_id = NULL;
		k_sem_give(&data->cfg_lock);
	}

	return ret;
}

static int mspi_esp32_get_channel_status(const struct device *dev, uint8_t ch)
{
	struct mspi_esp32_data *data = dev->data;

	ARG_UNUSED(ch);

	(void)k_sem_take(&data->ctx_lock, K_FOREVER);

	data->dev_id = NULL;

	k_sem_give(&data->cfg_lock);
	k_sem_give(&data->ctx_lock);

	return 0;
}

static int xfer_validate(const struct device *dev, const struct mspi_xfer *xfer)
{
	const struct mspi_esp32_config *config = dev->config;

	if (xfer == NULL || xfer->num_packet == 0 || xfer->packets == NULL) {
		LOG_ERR("Invalid transfer parameters");
		return -EINVAL;
	}

	if (xfer->xfer_mode != MSPI_PIO && xfer->xfer_mode != MSPI_DMA) {
		LOG_ERR("Unknown transfer mode %d", xfer->xfer_mode);
		return -EINVAL;
	}

	if (xfer->xfer_mode == MSPI_DMA && !config->dma_enabled) {
		LOG_ERR("DMA transfers need dma-enabled in devicetree");
		return -ENOTSUP;
	}

	if (xfer->cmd_length > MSPI_ESP32_MAX_CMD_LEN ||
	    xfer->addr_length > MSPI_ESP32_MAX_ADDR_LEN) {
		LOG_ERR("Command (%u) or address (%u) length too long", xfer->cmd_length,
			xfer->addr_length);
		return -EINVAL;
	}

	if (xfer->rx_dummy > MSPI_ESP32_MAX_DUMMY || xfer->tx_dummy > MSPI_ESP32_MAX_DUMMY) {
		LOG_ERR("Dummy cycles exceed %u", MSPI_ESP32_MAX_DUMMY);
		return -EINVAL;
	}

	return 0;
}

/* Run every packet of a transfer with CE asserted around them. */
static int run_xfer(const struct device *dev, const struct mspi_xfer *xfer)
{
	struct mspi_esp32_data *data = dev->data;
	int ret;

	ret = update_transfer_config(dev);
	if (ret != 0) {
		LOG_ERR("Failed to configure SPI device: %d", ret);
		return ret;
	}

	if (!data->cs_active) {
		ret = ce_set(dev, true);
		if (ret != 0) {
			LOG_ERR("Failed to assert CE: %d", ret);
			return ret;
		}

		data->cs_active = true;
	}

	for (uint32_t i = 0; i < xfer->num_packet; i++) {
		ret = transfer(dev, xfer, i);
		if (ret != 0) {
			LOG_ERR("Packet %u failed: %d", i, ret);
			break;
		}
	}

	if (!xfer->hold_ce || ret != 0) {
		int ce_ret = ce_set(dev, false);

		data->cs_active = false;

		if (ce_ret != 0) {
			LOG_ERR("Failed to deassert CE: %d", ce_ret);
			if (ret == 0) {
				ret = ce_ret;
			}
		}
	}

	return ret;
}

static int mspi_esp32_transceive(const struct device *dev, const struct mspi_dev_id *dev_id,
				 const struct mspi_xfer *xfer)
{
	struct mspi_esp32_data *data = dev->data;
	int ret;

	ret = xfer_validate(dev, xfer);
	if (ret != 0) {
		return ret;
	}

	if (xfer->async) {
		LOG_ERR("Async mode not supported");
		return -ENOTSUP;
	}

	(void)k_sem_take(&data->ctx_lock, K_FOREVER);
	if (dev_id != data->dev_id) {
		k_sem_give(&data->ctx_lock);
		LOG_ERR("Controller is not configured for this device");
		return -ESTALE;
	}

	ret = run_xfer(dev, xfer);
	k_sem_give(&data->ctx_lock);

	return ret;
}

static int init_dma(const struct device *dev)
{
	const struct mspi_esp32_config *config = dev->config;
	struct mspi_esp32_data *data = dev->data;

#ifdef SOC_GDMA_SUPPORTED
	/*
	 * GDMA is driven by the Zephyr DMA driver. hal.dma_enabled selects the
	 * legacy integrated-DMA path inside the HAL and stays false here.
	 */
	if (!device_is_ready(config->dma_dev)) {
		LOG_ERR("DMA device not ready");
		return -ENODEV;
	}

	LOG_DBG("%s: GDMA tx_ch=%u rx_ch=%u slot=%d", __func__, config->dma_tx_ch,
		config->dma_rx_ch, config->dma_host);

	data->hal.dma_enabled = false;
	data->tx_dma_configured = false;
	data->rx_dma_configured = false;

#else /* !SOC_GDMA_SUPPORTED: integrated DMA (ESP32, ESP32-S2) */

	if (clock_control_on(config->clock_dev, (clock_control_subsys_t)config->dma_clk_src) != 0) {
		LOG_ERR("Could not enable DMA clock");
		return -EIO;
	}

	data->hal.dma_enabled = true;

#ifdef CONFIG_SOC_SERIES_ESP32
	/* Wire the SPI peripheral to its DMA channel */
	DPORT_SET_PERI_REG_BITS(DPORT_SPI_DMA_CHAN_SEL_REG, 3, config->dma_host + 1,
				(config->dma_host + 1) * 2);
#endif

#endif /* SOC_GDMA_SUPPORTED */

	return 0;
}

static int ce_configure(const struct device *dev)
{
	const struct mspi_esp32_config *config = dev->config;
	const struct mspi_cfg *mspi_config = &config->mspi_config;

	for (uint32_t i = 0; i < mspi_config->num_ce_gpios; ++i) {
		const struct gpio_dt_spec *ce = mspi_config->ce_group + i;
		int ret;

		if (!device_is_ready(ce->port)) {
			LOG_ERR("CE GPIO %s pin %d not ready", ce->port->name, ce->pin);
			return -ENODEV;
		}

		ret = gpio_pin_configure_dt(ce, GPIO_OUTPUT_INACTIVE);
		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}

static int mspi_esp32_iomux_configure(const struct mspi_esp32_config *config)
{
	const spi_signal_conn_t *sig = &spi_periph_signal[config->peripheral_id + 1U];
	const struct pinctrl_state *state = NULL;
	int ret;

	if (sig->func < 0) {
		LOG_ERR("IO_MUX is not supported on SPI%u", config->peripheral_id + 2U);
		return -ENOTSUP;
	}

	ret = pinctrl_lookup_state(config->pcfg, PINCTRL_STATE_DEFAULT, &state);
	if (ret != 0) {
		LOG_ERR("Failed to look up default pinctrl state: %d", ret);
		return ret;
	}

	for (uint8_t i = 0U; i < state->pin_cnt; i++) {
		uint32_t pin_mux = state->pins[i].pinmux;
		uint32_t pin_num = ESP32_PIN_NUM(pin_mux);
		uint32_t sig_in = ESP32_PIN_SIGI(pin_mux);
		uint32_t sig_out = ESP32_PIN_SIGO(pin_mux);
		uint8_t iomux_pin = UINT8_MAX;

		if (sig_out == sig->spiclk_out) {
			iomux_pin = sig->spiclk_iomux_pin;
		} else if (sig_out == sig->spid_out || sig_in == sig->spid_in) {
			iomux_pin = sig->spid_iomux_pin;
		} else if (sig_out == sig->spiq_out || sig_in == sig->spiq_in) {
			iomux_pin = sig->spiq_iomux_pin;
		} else if (sig_out == sig->spiwp_out || sig_in == sig->spiwp_in) {
			iomux_pin = sig->spiwp_iomux_pin;
		} else if (sig_out == sig->spihd_out || sig_in == sig->spihd_in) {
			iomux_pin = sig->spihd_iomux_pin;
		} else if (sig_out == sig->spics_out[0]) {
			iomux_pin = sig->spics0_iomux_pin;
		} else {
			/* IO4 to IO7 and the other CS lines have no IO_MUX pin */
			iomux_pin = UINT8_MAX;
		}

		if (iomux_pin == UINT8_MAX) {
			/* The signal stays on the GPIO matrix, as pinctrl left it */
			continue;
		}

		if (pin_num != iomux_pin) {
			LOG_ERR("GPIO%u is not the IO_MUX pin of its SPI%u signal (GPIO%u)",
				pin_num, config->peripheral_id + 2U, iomux_pin);
			return -EINVAL;
		}

		gpio_ll_func_sel(&GPIO, pin_num, sig->func);
		if (sig_in != ESP_SIG_INVAL) {
			/* pinctrl routed the input through the GPIO matrix */
			gpio_ll_set_input_signal_from(&GPIO, sig_in, false);
		}
	}

	return 0;
}

/* Called with ctx_lock held */
static int mspi_esp32_config_locked(const struct mspi_dt_spec *spec)
{
	const struct device *dev = spec->bus;
	struct mspi_esp32_data *data = dev->data;
	const struct mspi_esp32_config *config = dev->config;
	int ret;

	if (spec->config.op_mode != MSPI_OP_MODE_CONTROLLER) {
		LOG_ERR("Only controller mode is supported");
		return -ENOTSUP;
	}

	if (spec->config.max_freq > config->mspi_config.max_freq) {
		LOG_ERR("Requested max_freq %u exceeds clock-frequency %u", spec->config.max_freq,
			config->mspi_config.max_freq);
		return -EINVAL;
	}

	if (spec->config.dqs_support) {
		LOG_ERR("DQS is not supported");
		return -ENOTSUP;
	}

	/* Force the next transceive() to reprogram device-level registers. */
	data->dev_hw_dirty = true;
	data->dev_config.half_duplex = (spec->config.duplex == MSPI_HALF_DUPLEX);

	ret = pinctrl_apply_state(config->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret != 0) {
		LOG_ERR("Failed to configure pins: %d", ret);
		return ret;
	}

	if (config->use_iomux) {
		ret = mspi_esp32_iomux_configure(config);
		if (ret != 0) {
			return ret;
		}
	}

	if (!device_is_ready(config->clock_dev)) {
		LOG_ERR("Clock device not ready");
		return -ENODEV;
	}

	ret = clock_control_on(config->clock_dev, config->clock_subsys);
	if (ret < 0) {
		LOG_ERR("Failed to enable SPI clock: %d", ret);
		return ret;
	}

	unsigned int key = irq_lock();

	spi_hal_init(&data->hal, config->peripheral_id + 1);
	spi_ll_enable_clock(config->peripheral_id + 1, true);
	spi_ll_set_clk_source(config->spi, config->clock_source);
	irq_unlock(key);

	ret = esp_clk_tree_src_get_freq_hz(config->clock_source,
					   ESP_CLK_TREE_SRC_FREQ_PRECISION_APPROX,
					   &data->clock_source_hz);
	if (ret != ESP_OK) {
		LOG_ERR("Failed to get clock source frequency: %d", ret);
		return -EINVAL;
	}

	LOG_DBG("mspi_config: clock_source_hz=%u", data->clock_source_hz);

	/*
	 * Start from the highest rate of the controller. The HAL refuses rates the
	 * pins or the duplex mode cannot carry, which only means that a device has
	 * to set its own frequency before it transfers.
	 */
	data->mspi_dev_config.freq = spec->config.max_freq;
	ret = update_timing_config(config, data, &data->dev_config.timing_conf,
				   data->mspi_dev_config.freq);
	if (ret != 0) {
		LOG_WRN("%u Hz not usable as is, devices must set a lower frequency",
			data->mspi_dev_config.freq);
		data->clock_frequency = 0;
		data->mspi_dev_config.freq = 0;
	}

	if (config->dma_enabled) {
		ret = init_dma(dev);
		if (ret != 0) {
			LOG_ERR("DMA init failed: %d", ret);
			return ret;
		}
	}

	ret = ce_configure(dev);
	if (ret < 0) {
		LOG_ERR("Failed to configure CE GPIOs: %d", ret);
		return ret;
	}

	LOG_INF("ESP32 MSPI (peripheral %u) configured at %u Hz", config->peripheral_id,
		spec->config.max_freq);

	return 0;
}

static int mspi_esp32_config(const struct mspi_dt_spec *spec)
{
	struct mspi_esp32_data *data = spec->bus->data;
	int ret;

	/* The HAL and the pins are set up again, which no transfer may overlap */
	(void)k_sem_take(&data->ctx_lock, K_FOREVER);
	ret = mspi_esp32_config_locked(spec);
	k_sem_give(&data->ctx_lock);

	return ret;
}

static int mspi_esp32_init(const struct device *dev)
{
	struct mspi_esp32_data *data = dev->data;
	const struct mspi_esp32_config *config = dev->config;
	int ret;

	k_sem_init(&data->cfg_lock, 1, 1);
	k_sem_init(&data->ctx_lock, 1, 1);
	k_sem_init(&data->xfer_sem, 0, 1);

	memset(&data->dev_config, 0, sizeof(data->dev_config));
	memset(&data->trans_config, 0, sizeof(data->trans_config));

	data->dev_config.cs_setup = 0;
	data->dev_config.cs_hold = 0;
	data->dev_config.tx_lsbfirst = false;
	data->dev_config.rx_lsbfirst = false;
	data->dev_config.no_compensate = false;

	/* GPIO-driven CE disables the hardware CS, otherwise CS0 is the default. */
	data->dev_config.cs_pin_id = (config->mspi_config.num_ce_gpios > 0) ? -1 : 0;

	data->clock_frequency = config->mspi_config.max_freq;
	data->mspi_dev_config.endian = MSPI_XFER_LITTLE_ENDIAN;

	const struct mspi_dt_spec spec = {
		.bus = dev,
		.config = config->mspi_config,
	};

	ret = mspi_esp32_config(&spec);
	if (ret != 0) {
		LOG_ERR("MSPI config failed: %d", ret);
		return ret;
	}

#ifdef CONFIG_MSPI_ESP32_INTERRUPT
	if (config->irq_source < 0) {
		LOG_ERR("Interrupt mode needs an interrupts property");
		return -EINVAL;
	}

	spi_ll_disable_int(config->spi);
	spi_ll_clear_int_stat(config->spi);

	ret = esp_intr_alloc(config->irq_source,
			     ESP_PRIO_TO_FLAGS(config->irq_priority) |
				     ESP_INT_FLAGS_CHECK(config->irq_flags),
			     (intr_handler_t)mspi_esp32_isr, (void *)dev, NULL);
	if (ret != 0) {
		LOG_ERR("Could not allocate MSPI interrupt: %d", ret);
		return ret;
	}
#endif

	LOG_INF("ESP32 MSPI driver initialised (peripheral %u)", config->peripheral_id);

	return 0;
}

#if defined(CONFIG_MSPI_TIMING)
static int mspi_esp32_timing_config(const struct device *dev, const struct mspi_dev_id *dev_id,
				    const uint32_t param_mask, void *cfg)
{
	const struct mspi_esp32_config *config = dev->config;
	struct mspi_esp32_data *data = dev->data;
	const struct mspi_esp32_timing_cfg *timing = cfg;
	int ret = 0;

	if (param_mask == MSPI_TIMING_PARAM_DUMMY) {
		return 0;
	}

	if ((param_mask & MSPI_ESP32_TIMING_PARAM_INPUT_DELAY) == 0 || timing == NULL) {
		return -ENOTSUP;
	}

	(void)k_sem_take(&data->ctx_lock, K_FOREVER);
	if (dev_id != data->dev_id) {
		k_sem_give(&data->ctx_lock);
		LOG_ERR("Controller is not configured for this device");
		return -ESTALE;
	}

	data->input_delay_ns = timing->input_delay_ns;
	if (data->clock_frequency != 0) {
		ret = update_timing_config(config, data, &data->dev_config.timing_conf,
					   data->clock_frequency);
		data->dev_hw_dirty = true;
	}

	k_sem_give(&data->ctx_lock);

	return ret;
}
#endif /* CONFIG_MSPI_TIMING */

static DEVICE_API(mspi, mspi_esp32_api) = {
	.config = mspi_esp32_config,
	.dev_config = mspi_esp32_dev_config,
	.get_channel_status = mspi_esp32_get_channel_status,
	.transceive = mspi_esp32_transceive,
#if defined(CONFIG_MSPI_TIMING)
	.timing_config = mspi_esp32_timing_config,
#endif
};

#ifdef SOC_GDMA_SUPPORTED
#define MSPI_DMA_BUF_SIZE_ALIGNMENT(inst)                                                          \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, dmas),                                             \
		    (DT_PROP_OR(DT_INST_DMAS_CTLR_BY_NAME(inst, tx), dma_buf_size_alignment, 4)),  \
		    (4))
#define MSPI_DMA_CFG(inst)                                                                         \
	.dma_dev = ESP32_DT_INST_DMA_CTLR(inst, tx),                                               \
	.dma_tx_ch = ESP32_DT_INST_DMA_CELL(inst, tx, channel),                                    \
	.dma_rx_ch = ESP32_DT_INST_DMA_CELL(inst, rx, channel),                                    \
	.dma_buf_size_alignment = MSPI_DMA_BUF_SIZE_ALIGNMENT(inst),
#else
#define MSPI_DMA_CFG(inst)                                                                         \
	.dma_clk_src = DT_INST_PROP_OR(inst, dma_clk, 0), .dma_buf_size_alignment = 4,
#endif

#define MSPI_IRQ_CFG(inst)                                                                         \
	COND_CODE_1(DT_INST_IRQ_HAS_IDX(inst, 0),                                                  \
		    (.irq_source = DT_INST_IRQ_BY_IDX(inst, 0, irq),                               \
		     .irq_priority = DT_INST_IRQ_BY_IDX(inst, 0, priority),                        \
		     .irq_flags = DT_INST_IRQ_BY_IDX(inst, 0, flags),),                            \
		    (.irq_source = -1,))

#define MSPI_CONTROLLER_CONFIG(inst)                                                               \
	{                                                                                          \
		.channel_num = DT_INST_PROP(inst, peripheral_id),                                  \
		.op_mode = MSPI_OP_MODE_CONTROLLER,                                                \
		.duplex = DT_ENUM_IDX_OR(DT_DRV_INST(inst), duplex, MSPI_HALF_DUPLEX),             \
		.max_freq = DT_INST_PROP(inst, clock_frequency),                                   \
		.dqs_support = false,                                                              \
		.num_periph = DT_INST_CHILD_NUM(inst),                                             \
		.sw_multi_periph = DT_INST_PROP_OR(inst, software_multiperipheral, false),         \
		.re_init = false,                                                                  \
		.ce_group = (struct gpio_dt_spec *)ce_gpios##inst,                                 \
		.num_ce_gpios = ARRAY_SIZE(ce_gpios##inst),                                        \
	}

#define ESP32_MSPI_INIT(inst)                                                                      \
	PINCTRL_DT_INST_DEFINE(inst);                                                              \
                                                                                                   \
	static struct gpio_dt_spec ce_gpios##inst[] = MSPI_CE_GPIOS_DT_SPEC_INST_GET(inst);        \
                                                                                                   \
	static struct mspi_esp32_data mspi_esp32_data_##inst = {                                   \
		.hal =                                                                             \
			{                                                                          \
				.hw = (spi_dev_t *)DT_INST_REG_ADDR(inst),                         \
			},                                                                         \
	};                                                                                         \
                                                                                                   \
	static const struct mspi_esp32_config mspi_esp32_cfg_##inst = {                            \
		.spi = (spi_dev_t *)DT_INST_REG_ADDR(inst),                                        \
		.peripheral_id = DT_INST_PROP(inst, peripheral_id),                                \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),                                      \
		.mspi_config = MSPI_CONTROLLER_CONFIG(inst),                                       \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(inst)),                             \
		.clock_subsys = (clock_control_subsys_t)DT_INST_CLOCKS_CELL(inst, offset),         \
		.clock_source = SPI_CLK_SRC_DEFAULT,                                               \
		.dma_enabled = DT_INST_PROP_OR(inst, dma_enabled, false),                          \
		.dma_host = DT_INST_PROP_OR(inst, dma_host, DT_INST_PROP(inst, peripheral_id)),    \
		MSPI_DMA_CFG(inst)                                                                 \
		MSPI_IRQ_CFG(inst)                                                                 \
		.line_idle_low = DT_INST_PROP_OR(inst, line_idle_low, false),                      \
		.use_iomux = DT_INST_PROP_OR(inst, use_iomux, false),                              \
		.transfer_timeout = DT_INST_PROP(inst, transfer_timeout_ms),                       \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, mspi_esp32_init, NULL, &mspi_esp32_data_##inst,                \
			      &mspi_esp32_cfg_##inst, POST_KERNEL, CONFIG_MSPI_INIT_PRIORITY,      \
			      &mspi_esp32_api);

DT_INST_FOREACH_STATUS_OKAY(ESP32_MSPI_INIT)
