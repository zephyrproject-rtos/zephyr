/*
 * Copyright (c) 2020-2025 Espressif Systems (Shanghai) Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT espressif_esp32_spi

/* Include esp-idf headers first to avoid redefining BIT() macro */
#include <hal/spi_hal.h>
#include <hal/spi_ll.h>
#if defined(CONFIG_ESP32_SPI_TARGET) && SPI_LL_SLAVE_NEEDS_RESET_WORKAROUND
#include <esp_private/periph_ctrl.h>
#endif
#include <esp_attr.h>
#include <esp_clk_tree.h>
#include <zephyr/cache.h>
#include <zephyr/sys/byteorder.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(esp32_spi, CONFIG_SPI_LOG_LEVEL);

#include <soc.h>
#include <esp_memory_utils.h>
#include <zephyr/drivers/spi.h>
#include "spi_rtio.h"
#include <zephyr/drivers/interrupt_controller/intc_esp32.h>
#ifdef SOC_GDMA_SUPPORTED
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/dma/dma_esp32.h>
#endif
#include <zephyr/drivers/clock_control.h>
#include <zephyr/pm/policy.h>
#include <zephyr/spinlock.h>
#include "spi_context.h"
#include "spi_esp32_spim.h"

#if CONFIG_SOC_FAMILY_ESPRESSIF_PM_POWER_DOWN_PERIPHERAL_IN_LIGHT_SLEEP &&                         \
	SOC_SPI_SUPPORT_SLEEP_RETENTION
#define SPI_SLEEP_RETENTION_ENABLED 1
#else
#define SPI_SLEEP_RETENTION_ENABLED 0
#endif

#if SPI_SLEEP_RETENTION_ENABLED
#include <soc/spi_periph.h>
#include <esp_private/sleep_retention.h>
#endif

#if defined(CONFIG_SOC_SERIES_ESP32S2) && defined(CONFIG_ADC_ESP32_DMA) &&                         \
	DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(spi3)) && DT_PROP(DT_NODELABEL(spi3), dma_enabled)
#error "spi3 must not have dma-enabled if ADC_ESP32_DMA is enabled for ESP32-S2"
#endif

#define SPI_DMA_MAX_BUFFER_SIZE 4092

BUILD_ASSERT(((CONFIG_SPI_ESP32_DMA_BUF_SIZE % 4U) == 0U) &&
		     ((CONFIG_SPI_ESP32_DMA_BUF_SIZE == 0) || (CONFIG_SPI_ESP32_DMA_BUF_SIZE >= 8)),
	     "CONFIG_SPI_ESP32_DMA_BUF_SIZE must be 0, or a multiple of 4 of at least 8");

#if defined(CONFIG_DCACHE)
#define SPI_DMA_BUF_ALIGN MAX(CONFIG_DCACHE_LINE_SIZE, 4)
#else
#define SPI_DMA_BUF_ALIGN 4
#endif

/* RX bounce buffer offset, keeps TX and RX in separate cache lines */
#define SPI_DMA_BUF_RX_OFFSET ROUND_UP(CONFIG_SPI_ESP32_DMA_BUF_SIZE, SPI_DMA_BUF_ALIGN)

/* Transfers of 8n + 1 bits are not supported by the hardware, evaluated at runtime */
#define SPI_ESP32_NO_8N1_BITLEN (SPI_LL_TX_MINI_EXTRA_BITS > 1)

/* Received data that ends in a partial byte is not supported by the hardware */
#define SPI_ESP32_NO_PARTIAL_RX (SPI_LL_RX_MINI_EXTRA_BITS > 1)

#define SPI_DMA_RX 0
#define SPI_DMA_TX 1

/* Chunks this short on the wire end before their interrupt would be handled */
#define SPI_ESP32_CHUNK_POLL_US 32U

#if CONFIG_PM
static void spi_esp32_pm_policy_state_lock_get(const struct device *dev)
{
	struct spi_esp32_data *data = dev->data;
	unsigned int key = irq_lock();

	if (!data->pm_policy_state_on) {
		data->pm_policy_state_on = true;
		pm_policy_state_all_lock_get();
	}

	irq_unlock(key);
}

static void spi_esp32_pm_policy_state_lock_put(const struct device *dev)
{
	struct spi_esp32_data *data = dev->data;
	unsigned int key = irq_lock();

	if (data->pm_policy_state_on) {
		data->pm_policy_state_on = false;
		pm_policy_state_all_lock_put();
	}
	irq_unlock(key);
}
#endif

static bool spi_esp32_transfer_ongoing(struct spi_esp32_data *data)
{
	return spi_context_tx_on(&data->ctx) || spi_context_rx_on(&data->ctx);
}

static inline void spi_esp32_complete(const struct device *dev,
				      struct spi_esp32_data *data __maybe_unused,
				      spi_dev_t *spi, int status)
{
#ifdef CONFIG_SPI_ESP32_INTERRUPT
	spi_ll_disable_int(spi);
	spi_ll_clear_int_stat(spi);
#endif

	if (status != 0) {
		spi_ll_master_keep_cs(spi, 0);
		spi_ll_master_select_cs(spi, -1);
		spi_ll_apply_config(spi);
	}

	k_free(data->tx_alloc);
	data->tx_alloc = NULL;

	spi_context_cs_control(&data->ctx, false);

#ifdef CONFIG_SPI_ESP32_INTERRUPT
	spi_context_complete(&data->ctx, dev, status);
#endif
}

#ifdef SOC_GDMA_SUPPORTED
static int spi_esp32_gdma_config(const struct device *dev, uint8_t dir, uint8_t *buf, size_t len)
{
	const struct spi_esp32_config *cfg = dev->config;
	struct dma_config dma_cfg = {};
	struct dma_status dma_status = {};
	struct dma_block_config dma_blk = {};
	int err = 0;

	uint8_t dma_channel = (dir == SPI_DMA_RX) ? cfg->dma_rx_ch : cfg->dma_tx_ch;

	if (dma_channel == 0xFF) {
		LOG_ERR("DMA channel is not configured in device tree");
		return -EINVAL;
	}

	err = dma_get_status(cfg->dma_dev, dma_channel, &dma_status);
	if (err) {
		return -EINVAL;
	}

	if (dma_status.busy) {
		LOG_ERR("DMA channel %d is busy", dma_channel);
		return -EBUSY;
	}

	if (dir == SPI_DMA_RX) {
		dma_cfg.channel_direction = PERIPHERAL_TO_MEMORY;
		dma_blk.dest_address = (uint32_t)buf;
	} else {
		dma_cfg.channel_direction = MEMORY_TO_PERIPHERAL;
		dma_blk.source_address = (uint32_t)buf;
	}
	/* dma-host selects the SPI host (0 -> SPI2, 1 -> SPI3), while the GDMA
	 * expects the peripheral trigger id. Derive the trigger from the SPI2
	 * base so the correct peripheral is connected on SoCs where the SPI2
	 * trigger is not zero (e.g. ESP32-C5, ESP32-C61).
	 */
	dma_cfg.dma_slot = SOC_GDMA_TRIG_PERIPH_SPI2 + cfg->dma_host;
	dma_cfg.block_count = 1;
	dma_cfg.head_block = &dma_blk;
	dma_blk.block_size = len;

	err = dma_config(cfg->dma_dev, dma_channel, &dma_cfg);
	if (err) {
		LOG_ERR("Error configuring DMA (%d)", err);
	}

	return err;
}

static int spi_esp32_gdma_start(const struct device *dev, uint8_t dir)
{
	const struct spi_esp32_config *cfg = dev->config;
	uint8_t dma_channel = (dir == SPI_DMA_RX) ? cfg->dma_rx_ch : cfg->dma_tx_ch;

	return dma_start(cfg->dma_dev, dma_channel);
}
#else  /* !SOC_GDMA_SUPPORTED - ESP32/ESP32-S2 integrated SPI-DMA */

/* Setup DMA descriptor for ESP32/ESP32-S2 integrated DMA */
static void spi_esp32_dma_desc_setup(lldesc_t *desc, uint8_t *buf, size_t len, bool is_rx)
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

static void spi_esp32_dma_rx_start(const struct device *dev, uint8_t *buf, size_t len)
{
	const struct spi_esp32_config *cfg = dev->config;
	struct spi_esp32_data *data = dev->data;
	spi_dev_t *hw = cfg->spi;

	/* RX descriptor size must be a multiple of 4 bytes */
	spi_esp32_dma_desc_setup(&data->dma_desc_rx, buf, ROUND_UP(len, 4U), true);

	/* Reset DMA channel, prepare SPI HW for RX, then start DMA */
	spi_dma_ll_rx_reset((spi_dma_dev_t *)hw, 0);
	spi_hal_hw_prepare_rx(hw);
	spi_dma_ll_rx_start((spi_dma_dev_t *)hw, 0, &data->dma_desc_rx);
}

static void spi_esp32_dma_tx_start(const struct device *dev, uint8_t *buf, size_t len)
{
	const struct spi_esp32_config *cfg = dev->config;
	struct spi_esp32_data *data = dev->data;
	spi_dev_t *hw = cfg->spi;

	spi_esp32_dma_desc_setup(&data->dma_desc_tx, buf, len, false);

	/* Reset DMA channel, prepare SPI HW for TX, then start DMA */
	spi_dma_ll_tx_reset((spi_dma_dev_t *)hw, 0);
	spi_hal_hw_prepare_tx(hw);
	spi_dma_ll_tx_start((spi_dma_dev_t *)hw, 0, &data->dma_desc_tx);
}

#if defined(CONFIG_ESP32_SPI_TARGET) && SPI_LL_SLAVE_NEEDS_RESET_WORKAROUND
/*
 * On ESP32, early CS deassertion leaves the target RX DMA stuck until the
 * shared SPI-DMA module is reset. Defer the reset while the other host is busy.
 */
static struct k_spinlock spi_esp32_dma_lock;
static uint8_t spi_esp32_dma_busy_mask;
static bool spi_esp32_dma_reset_pending;

static int IRAM_ATTR spi_esp32_dma_busy(const struct device *dev)
{
	const struct spi_esp32_config *cfg = dev->config;

	while (true) {
		k_spinlock_key_t key = k_spin_lock(&spi_esp32_dma_lock);

		if (!spi_esp32_dma_reset_pending) {
			spi_esp32_dma_busy_mask |= (uint8_t)BIT(cfg->dma_host);
			k_spin_unlock(&spi_esp32_dma_lock, key);
			return 0;
		}

		k_spin_unlock(&spi_esp32_dma_lock, key);
		/* An ISR cannot wait for the other host's completion interrupt. */
		if (k_is_in_isr()) {
			return -EBUSY;
		}
		struct spi_esp32_data *data = dev->data;
		k_spinlock_key_t target_key = k_spin_lock(&data->target_lock);
		bool cancelled = data->target_state == SPI_ESP32_TARGET_PREPARING &&
				 data->target_release_pending;

		k_spin_unlock(&data->target_lock, target_key);
		if (cancelled) {
			return -ECANCELED;
		}
		k_usleep(1);
	}
}

static void IRAM_ATTR spi_esp32_dma_idle(const struct device *dev, bool need_reset)
{
	const struct spi_esp32_config *cfg = dev->config;
	k_spinlock_key_t key = k_spin_lock(&spi_esp32_dma_lock);

	spi_esp32_dma_busy_mask &= (uint8_t)~BIT(cfg->dma_host);
	if (need_reset) {
		spi_esp32_dma_reset_pending = true;
	}

	if (spi_esp32_dma_reset_pending && (spi_esp32_dma_busy_mask == 0U)) {
		PERIPH_RCC_ATOMIC()
		{
			uint32_t chan_sel = DPORT_READ_PERI_REG(DPORT_SPI_DMA_CHAN_SEL_REG);

			DPORT_SET_PERI_REG_MASK(DPORT_PERIP_RST_EN_REG, DPORT_SPI_DMA_RST);
			DPORT_CLEAR_PERI_REG_MASK(DPORT_PERIP_RST_EN_REG, DPORT_SPI_DMA_RST);
			DPORT_WRITE_PERI_REG(DPORT_SPI_DMA_CHAN_SEL_REG, chan_sel);
		}
		spi_esp32_dma_reset_pending = false;
	}

	k_spin_unlock(&spi_esp32_dma_lock, key);
}
#endif /* CONFIG_ESP32_SPI_TARGET && SPI_LL_SLAVE_NEEDS_RESET_WORKAROUND */
#endif /* SOC_GDMA_SUPPORTED */

/* Set up one hardware transaction and start it on the wire */
static int IRAM_ATTR spi_esp32_transfer_bits_start(const struct device *dev, uint8_t *tx_buf,
						   uint8_t *rx_buf, size_t bit_len,
						   bool cs_keep_active)
{
	struct spi_esp32_data *data = dev->data;
	const struct spi_esp32_config *cfg = dev->config;
	spi_hal_context_t *hal = &data->hal;
	spi_hal_dev_config_t *hal_dev = &data->dev_config;
	spi_hal_trans_config_t *hal_trans = &data->trans_config;
	size_t len_bytes = DIV_ROUND_UP(bit_len, 8U);
	bool prepare_data = true;

	/* clean up and prepare SPI hal */
	for (size_t i = 0; i < ARRAY_SIZE(hal->hw->data_buf); ++i) {
#if defined(CONFIG_SOC_SERIES_ESP32C5) || defined(CONFIG_SOC_SERIES_ESP32C61) ||                   \
	defined(CONFIG_SOC_SERIES_ESP32C6) || defined(CONFIG_SOC_SERIES_ESP32H2) ||                \
	defined(CONFIG_SOC_SERIES_ESP32P4) || defined(CONFIG_SOC_SERIES_ESP32S31)
		hal->hw->data_buf[i].val = 0;
#else
		hal->hw->data_buf[i] = 0;
#endif
	}

	hal_trans->send_buffer = tx_buf;
	hal_trans->rcv_buffer = rx_buf;
	hal_trans->tx_bitlen = bit_len;
	hal_trans->rx_bitlen = bit_len;
	hal_trans->cs_keep_active = cs_keep_active;

	/* configure SPI */
	spi_hal_setup_trans(hal, hal_dev, hal_trans);

#if defined(SOC_GDMA_SUPPORTED)
	int err;

	if (cfg->dma_enabled && hal_trans->rcv_buffer) {
		sys_cache_data_flush_and_invd_range(hal_trans->rcv_buffer, len_bytes);
		err = spi_esp32_gdma_config(dev, SPI_DMA_RX, hal_trans->rcv_buffer, len_bytes);
		if (err) {
			return err;
		}
	}

	if (cfg->dma_enabled && hal_trans->send_buffer) {
		sys_cache_data_flush_range(hal_trans->send_buffer, len_bytes);
		err = spi_esp32_gdma_config(dev, SPI_DMA_TX, hal_trans->send_buffer, len_bytes);
		if (err) {
			return err;
		}
	}

	if (cfg->dma_enabled && hal_trans->rcv_buffer) {
		spi_ll_dma_rx_fifo_reset(hal->hw);
		spi_ll_infifo_full_clr(hal->hw);
		spi_ll_dma_rx_enable(hal->hw, 1);

		err = spi_esp32_gdma_start(dev, SPI_DMA_RX);
		if (err) {
			return err;
		}
	}

	if (cfg->dma_enabled && hal_trans->send_buffer) {
		spi_ll_dma_tx_fifo_reset(hal->hw);
		spi_ll_outfifo_empty_clr(hal->hw);
		spi_ll_dma_tx_enable(hal->hw, 1);

		err = spi_esp32_gdma_start(dev, SPI_DMA_TX);
		if (err) {
			if (hal_trans->rcv_buffer) {
				dma_stop(cfg->dma_dev, cfg->dma_rx_ch);
			}
			return err;
		}
	}

	if (cfg->dma_enabled) {
		/* Enable SDO/SDI data lines AFTER DMA is configured.
		 * For full-duplex RX-only DMA, the caller allocates a zero-filled TX buffer.
		 */
		spi_hal_enable_data_line(hal->hw, hal_trans->send_buffer != NULL,
					 hal_trans->rcv_buffer != NULL);
	}

	prepare_data = !cfg->dma_enabled;
#else /* !SOC_GDMA_SUPPORTED - ESP32/ESP32-S2 integrated SPI-DMA */
	/*
	 * For ESP32/ESP32-S2, DMA is integrated into the SPI peripheral.
	 * Use spi_dma_ll_* functions to control it.
	 */
#if defined(CONFIG_ESP32_SPI_TARGET) && SPI_LL_SLAVE_NEEDS_RESET_WORKAROUND
	if (cfg->dma_enabled) {
		int err = spi_esp32_dma_busy(dev);

		if (err != 0) {
			return err;
		}
	}
#endif
	if (cfg->dma_enabled && hal_trans->rcv_buffer) {
		spi_esp32_dma_rx_start(dev, hal_trans->rcv_buffer, len_bytes);
	}
#if defined(CONFIG_SOC_SERIES_ESP32)
	else if (cfg->dma_enabled && !hal_dev->half_duplex) {
		/* ESP32: RX DMA channel must be running for TX-only full-duplex
		 * transfers, otherwise DMA does not operate correctly.
		 */
		spi_ll_dma_rx_enable(hal->hw, 1);
		spi_dma_ll_rx_start((spi_dma_dev_t *)hal->hw, 0, NULL);
	}
#endif

	if (cfg->dma_enabled && hal_trans->send_buffer) {
		spi_esp32_dma_tx_start(dev, hal_trans->send_buffer, len_bytes);
	}

	if (cfg->dma_enabled) {
		spi_hal_enable_data_line(hal->hw, hal_trans->send_buffer != NULL,
					 hal_trans->rcv_buffer != NULL);
	}

	prepare_data = !cfg->dma_enabled;
#endif /* SOC_GDMA_SUPPORTED */

	if (prepare_data) {
		spi_hal_push_tx_buffer(hal, hal_trans);
		spi_hal_enable_data_line(hal->hw,
					 (hal_trans->send_buffer != NULL) ||
						 (!hal_dev->half_duplex &&
						  (hal_trans->rcv_buffer != NULL)),
					 hal_trans->rcv_buffer != NULL);
	}

	/* send data */
	spi_ll_master_select_cs(hal->hw, hal_dev->cs_pin_id);
	spi_hal_user_start(hal);

	return 0;
}

/* Complete the transaction the hardware reported done, reading rx_buf without DMA */
static void IRAM_ATTR spi_esp32_transfer_bits_end(const struct device *dev, uint8_t *rx_buf)
{
	struct spi_esp32_data *data = dev->data;
	const struct spi_esp32_config *cfg = dev->config;
	spi_hal_trans_config_t *hal_trans = &data->trans_config;

#if defined(SOC_GDMA_SUPPORTED)
	if (cfg->dma_enabled) {
		if (hal_trans->rcv_buffer) {
			dma_stop(cfg->dma_dev, cfg->dma_rx_ch);
			/* Invalidate cache for the RX buffer so the CPU reads fresh
			 * data the DMA just wrote to memory. No-op when CACHE_MANAGEMENT
			 * is disabled.
			 */
			sys_cache_data_invd_range(hal_trans->rcv_buffer,
						  DIV_ROUND_UP(hal_trans->rx_bitlen, 8U));
		}
		if (hal_trans->send_buffer) {
			dma_stop(cfg->dma_dev, cfg->dma_tx_ch);
		}
	}
#elif defined(CONFIG_ESP32_SPI_TARGET) && SPI_LL_SLAVE_NEEDS_RESET_WORKAROUND
	if (cfg->dma_enabled) {
		spi_esp32_dma_idle(dev, false);
	}
#endif

	if (!cfg->dma_enabled && (rx_buf != NULL)) {
		/* read data */
		spi_ll_read_buffer(data->hal.hw, rx_buf, hal_trans->rx_bitlen);
	}
}

static int IRAM_ATTR spi_esp32_transfer_bits(const struct device *dev, uint8_t *tx_buf,
					     uint8_t *rx_buf, size_t bit_len, bool cs_keep_active)
{
	struct spi_esp32_data *data = dev->data;
	int err;

	err = spi_esp32_transfer_bits_start(dev, tx_buf, rx_buf, bit_len, cs_keep_active);
	if (err != 0) {
		return err;
	}

	while (!spi_hal_usr_is_done(&data->hal)) {
		/* nop */
	}

	spi_esp32_transfer_bits_end(dev, rx_buf);

	return 0;
}

static ALWAYS_INLINE uint32_t spi_esp32_get_word(const uint8_t *src, uint8_t dfs)
{
	if (dfs == 1U) {
		return src[0];
	}

	return (dfs == 2U) ? sys_get_le16(src) : sys_get_le32(src);
}

static ALWAYS_INLINE void spi_esp32_put_word(uint8_t *dst, uint32_t word, uint8_t dfs)
{
	if (dfs == 1U) {
		dst[0] = (uint8_t)word;
	} else if (dfs == 2U) {
		sys_put_le16((uint16_t)word, dst);
	} else {
		sys_put_le32(word, dst);
	}
}

/* Words are moved in parts of at most 16 bits so the accumulators fit in 32 bits */
static void IRAM_ATTR spi_esp32_frames_to_bitstream(uint8_t *dst, const uint8_t *src, size_t frames,
						    uint8_t word_size, uint8_t dfs, bool lsb)
{
	uint32_t acc = 0U;
	uint8_t bits = 0U;

	if (!lsb && ((word_size % 8U) == 0U)) {
		for (size_t i = 0; i < (frames * dfs); i += dfs) {
			sys_memcpy_swap(&dst[i], &src[i], dfs);
		}
		return;
	}

	for (size_t i = 0; i < frames; i++) {
		uint32_t word = spi_esp32_get_word(&src[i * dfs], dfs);
		uint8_t left = word_size;

		while (left > 0U) {
			uint8_t n = MIN(left, 16U);

			left -= n;
			if (lsb) {
				acc |= ((word >> (word_size - left - n)) & BIT_MASK(n)) << bits;
			} else {
				acc = (acc << n) | ((word >> left) & BIT_MASK(n));
			}
			bits += n;

			while (bits >= 8U) {
				bits -= 8U;
				if (lsb) {
					*dst++ = (uint8_t)acc;
					acc >>= 8;
				} else {
					*dst++ = (uint8_t)(acc >> bits);
				}
			}
		}
	}

	if (bits > 0U) {
		*dst = lsb ? (uint8_t)acc : (uint8_t)(acc << (8U - bits));
	}
}

static void IRAM_ATTR spi_esp32_bitstream_to_frames(uint8_t *dst, const uint8_t *src, size_t frames,
						    uint8_t word_size, uint8_t dfs, bool lsb)
{
	uint32_t acc = 0U;
	uint8_t bits = 0U;

	if (!lsb && ((word_size % 8U) == 0U)) {
		for (size_t i = 0; i < (frames * dfs); i += dfs) {
			sys_memcpy_swap(&dst[i], &src[i], dfs);
		}
		return;
	}

	for (size_t i = 0; i < frames; i++) {
		uint32_t word = 0U;
		uint8_t left = word_size;

		while (left > 0U) {
			uint8_t n = MIN(left, 16U);

			left -= n;
			while (bits < n) {
				if (lsb) {
					acc |= (uint32_t)*src++ << bits;
				} else {
					acc = (acc << 8) | *src++;
				}
				bits += 8U;
			}
			bits -= n;

			if (lsb) {
				word |= (acc & BIT_MASK(n)) << (word_size - left - n);
				acc >>= n;
			} else {
				word |= ((acc >> bits) & BIT_MASK(n)) << left;
			}
		}

		spi_esp32_put_word(&dst[i * dfs], word, dfs);
	}
}

/* Start words that are not a multiple of 8 bits, or MSB first words wider than
 * 8 bits, on the wire as a contiguous bit stream. A single frame of 8n + 1 bits
 * is sent in two transactions before returning.
 */
static int IRAM_ATTR spi_esp32_transfer_bitstream_start(const struct device *dev, size_t frames,
							bool cs_keep_active)
{
	const struct spi_esp32_config *cfg = dev->config;
	struct spi_esp32_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	uint8_t word_size = data->word_size;
	bool lsb = (ctx->config->operation & SPI_TRANSFER_LSB) != 0U;
	size_t bit_len = frames * word_size;
	size_t buf_len = MAX(ROUND_UP(DIV_ROUND_UP(bit_len, 8U), 4U), 8U);
	uint8_t cpu_buf[SOC_SPI_MAXIMUM_BUFFER_SIZE] __aligned(4);
	uint8_t *tx = NULL;
	uint8_t *rx = NULL;
	bool need_tx =
		(ctx->tx_buf != NULL) || ((ctx->rx_buf != NULL) && !data->dev_config.half_duplex);
	int err;

	if (need_tx) {
		tx = cfg->dma_enabled ? cfg->dma_buf : cpu_buf;
		memset(tx, 0, buf_len);
	}
	if (ctx->rx_buf != NULL) {
		rx = cfg->dma_enabled ? &cfg->dma_buf[SPI_DMA_BUF_RX_OFFSET] : cpu_buf;
	}

	if (SPI_ESP32_NO_8N1_BITLEN && ((bit_len % 8U) == 1U)) {
		/* Single frame, sent as (word_size - 2) + 2 bits */
		uint8_t first = word_size - 2U;
		uint32_t word = 0U;

		if (ctx->tx_buf != NULL) {
			spi_esp32_frames_to_bitstream(tx, ctx->tx_buf, 1U, word_size, data->dfs,
						      lsb);
			memcpy(&word, ctx->tx_buf, data->dfs);
			word &= BIT_MASK(word_size);
			tx[4] = lsb ? (uint8_t)(word >> first)
				    : (uint8_t)((word & BIT_MASK(2U)) << 6);
		}

		err = spi_esp32_transfer_bits(dev, tx, rx, first, !spi_cs_is_gpio(ctx->config));
		if (err == 0) {
			err = spi_esp32_transfer_bits(dev, (tx != NULL) ? &tx[4] : NULL,
						      (rx != NULL) ? &rx[4] : NULL, 2U,
						      cs_keep_active);
		}

		if ((err == 0) && (rx != NULL)) {
			if (lsb) {
				word = (sys_get_le32(rx) & BIT_MASK(first)) |
				       ((uint32_t)(rx[4] & BIT_MASK(2U)) << first);
			} else {
				word = ((sys_get_be32(rx) >> (32U - first)) << 2) | (rx[4] >> 6);
			}
			memcpy(ctx->rx_buf, &word, data->dfs);
		}

		if (err == 0) {
			spi_context_update_tx(ctx, data->dfs, frames);
			spi_context_update_rx(ctx, data->dfs, frames);
		}

		return err;
	}

	if (ctx->tx_buf != NULL) {
		spi_esp32_frames_to_bitstream(tx, ctx->tx_buf, frames, word_size, data->dfs, lsb);
	}

	err = spi_esp32_transfer_bits_start(dev, tx, rx, bit_len, cs_keep_active);
	if (err != 0) {
		return err;
	}

	spi_context_update_tx(ctx, data->dfs, frames);

	data->chunk_packed = true;
	data->chunk_tx_temp = NULL;
	data->chunk_rx_temp = NULL;
	data->chunk_frames = frames;
	data->chunk_active = true;

	return 0;
}

/* Complete a bit stream chunk, converting what it received back to frames */
static void IRAM_ATTR spi_esp32_transfer_bitstream_finish(const struct device *dev)
{
	const struct spi_esp32_config *cfg = dev->config;
	struct spi_esp32_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	bool lsb = (ctx->config->operation & SPI_TRANSFER_LSB) != 0U;
	uint8_t cpu_buf[SOC_SPI_MAXIMUM_BUFFER_SIZE] __aligned(4);
	uint8_t *rx = NULL;

	if (ctx->rx_buf != NULL) {
		rx = cfg->dma_enabled ? &cfg->dma_buf[SPI_DMA_BUF_RX_OFFSET] : cpu_buf;
	}

	spi_esp32_transfer_bits_end(dev, rx);

	if (rx != NULL) {
		spi_esp32_bitstream_to_frames(ctx->rx_buf, rx, data->chunk_frames, data->word_size,
					      data->dfs, lsb);
	}
}

/* Whether the transmit data is sent from the DMA bounce buffers */
static inline bool spi_esp32_tx_bounce(const struct spi_esp32_config *cfg, const uint8_t *tx_buf)
{
	return (cfg->dma_buf != NULL) && (tx_buf != NULL) && !esp_ptr_dma_capable(tx_buf);
}

/* Without DMA bounce buffers, allocate one to send what the DMA cannot read */
static int spi_esp32_tx_alloc(const struct device *dev, const struct spi_buf_set *tx_bufs)
{
	const struct spi_esp32_config *cfg = dev->config;
	struct spi_esp32_data *data = dev->data;
	size_t len = 0;

	if (!cfg->dma_enabled || (cfg->dma_buf != NULL) || (tx_bufs == NULL)) {
		return 0;
	}

	for (size_t i = 0; i < tx_bufs->count; i++) {
		const struct spi_buf *buf = &tx_bufs->buffers[i];

		if ((buf->buf != NULL) && !esp_ptr_dma_capable(buf->buf)) {
			len = MAX(len, buf->len);
		}
	}

	if (len == 0) {
		return 0;
	}

	data->tx_alloc = k_malloc(MIN(len, SPI_DMA_MAX_BUFFER_SIZE));
	if (data->tx_alloc == NULL) {
		LOG_ERR("Error allocating temp buffer Tx");
		return -ENOMEM;
	}

	return 0;
}

/* Return a buffer the DMA can send the chunk from, copying it unless already there */
static uint8_t *IRAM_ATTR spi_esp32_tx_copy(const struct device *dev, const uint8_t *src,
					    size_t len)
{
	const struct spi_esp32_config *cfg = dev->config;
	struct spi_esp32_data *data = dev->data;
	uint8_t *buf;

	if (cfg->dma_buf == NULL) {
		if (data->tx_alloc != NULL) {
			memcpy(data->tx_alloc, src, len);
		}

		return data->tx_alloc;
	}

	/* The TX and RX bounce buffers are used in turn */
	buf = &cfg->dma_buf[data->tx_bounce_idx * SPI_DMA_BUF_RX_OFFSET];
	if ((data->tx_prefill_src != src) || (data->tx_prefill_len != len)) {
		memcpy(buf, src, len);
	}

	data->tx_prefill_src = NULL;
	data->tx_bounce_idx ^= 1U;

	return buf;
}

/* Copy the next chunk to the other bounce buffer while this one is sent */
static void IRAM_ATTR spi_esp32_tx_prefill(const struct device *dev)
{
	const struct spi_esp32_config *cfg = dev->config;
	struct spi_esp32_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	size_t len;

	/* The length of the next chunk is only known when nothing is received */
	if (!spi_esp32_tx_bounce(cfg, ctx->tx_buf) || (ctx->rx_buf != NULL)) {
		return;
	}

	len = MIN(spi_context_max_continuous_chunk(ctx),
		  CONFIG_SPI_ESP32_DMA_BUF_SIZE / data->dfs) *
	      data->dfs;
	if (len == 0) {
		return;
	}

	memcpy(&cfg->dma_buf[data->tx_bounce_idx * SPI_DMA_BUF_RX_OFFSET], ctx->tx_buf, len);
	data->tx_prefill_src = ctx->tx_buf;
	data->tx_prefill_len = len;
}

/* Set up one chunk and start it on the wire */
static int IRAM_ATTR spi_esp32_transfer_start(const struct device *dev)
{
	struct spi_esp32_data *data = dev->data;
	const struct spi_esp32_config *cfg = dev->config;
	struct spi_context *ctx = &data->ctx;
	spi_hal_dev_config_t *hal_dev = &data->dev_config;
	bool lsb = (ctx->config->operation & SPI_TRANSFER_LSB) != 0U;
	bool packed = ((data->word_size % 8U) != 0U) || ((data->dfs > 1U) && !lsb);
	bool bounce = packed || spi_esp32_tx_bounce(cfg, ctx->tx_buf);
	size_t dma_max_sz = bounce ? CONFIG_SPI_ESP32_DMA_BUF_SIZE : SPI_DMA_MAX_BUFFER_SIZE;
	size_t max_buf_sz = cfg->dma_enabled ? dma_max_sz : SOC_SPI_MAXIMUM_BUFFER_SIZE;
	size_t max_frames = packed ? (max_buf_sz * 8U) / data->word_size : max_buf_sz / data->dfs;
	size_t chunk = spi_context_max_continuous_chunk(&data->ctx);
	size_t transfer_len_frames = MIN(chunk, max_frames);
	size_t transfer_len_bytes;
	size_t bit_len;
	uint8_t *rx_temp = NULL;
	uint8_t *tx_temp = NULL;
	uint8_t *tx = (uint8_t *)ctx->tx_buf;
	size_t dma_len_rx = MIN(ctx->rx_len * data->dfs, SPI_DMA_MAX_BUFFER_SIZE);
	int err = 0;

	if (packed && cfg->dma_enabled && (CONFIG_SPI_ESP32_DMA_BUF_SIZE == 0)) {
		LOG_ERR("DMA bounce buffers are disabled");
		return -ENOTSUP;
	}

	if (SPI_ESP32_NO_8N1_BITLEN && packed && (transfer_len_frames > 1U) &&
	    (((transfer_len_frames * data->word_size) % 8U) == 1U)) {
		transfer_len_frames--;
	}

	if (packed && hal_dev->half_duplex && (ctx->tx_buf != NULL) && (ctx->rx_buf != NULL) &&
	    ((transfer_len_frames < chunk) ||
	     (SPI_ESP32_NO_8N1_BITLEN && (((transfer_len_frames * data->word_size) % 8U) == 1U)))) {
		LOG_ERR("Half-duplex TX and RX do not fit in one transaction");
		return -ENOTSUP;
	}

	transfer_len_bytes = transfer_len_frames * data->dfs;
	bit_len = transfer_len_bytes << 3;

	/* bit_len needs to be at least one byte long */
	bit_len = !bit_len ? 8 : bit_len;

	/* Use the remaining length, not the buffer count, so trailing
	 * zero-length buffers do not keep CS asserted.
	 */
	size_t tx_remaining =
		(ctx->tx_len > transfer_len_frames) ? (ctx->tx_len - transfer_len_frames) : 0;
	size_t rx_remaining =
		(ctx->rx_len > transfer_len_frames) ? (ctx->rx_len - transfer_len_frames) : 0;

	for (size_t i = 1; i < ctx->tx_count; i++) {
		tx_remaining += ctx->current_tx[i].len;
	}
	for (size_t i = 1; i < ctx->rx_count; i++) {
		rx_remaining += ctx->current_rx[i].len;
	}

	bool cs_keep_active =
		!spi_cs_is_gpio(ctx->config) && (tx_remaining > 0 || rx_remaining > 0);

	if (packed && (transfer_len_frames > 0U)) {
		return spi_esp32_transfer_bitstream_start(dev, transfer_len_frames, cs_keep_active);
	}

	if (cfg->dma_enabled) {
		if (ctx->tx_buf && !esp_ptr_dma_capable((uint32_t *)&ctx->tx_buf[0])) {
			tx = spi_esp32_tx_copy(dev, ctx->tx_buf, transfer_len_bytes);
			if (tx == NULL) {
				LOG_ERR("No buffer to send Tx from");
				return -ENOMEM;
			}
		} else if (!ctx->tx_buf && ctx->rx_buf && !hal_dev->half_duplex) {
			/* Full-duplex RX-only transfer: allocate zero-filled TX buffer.
			 * In loopback configurations (GPIO matrix or external wire),
			 * SDO must actively output zeros so SDI receives zeros.
			 */
			tx_temp = k_calloc(dma_len_rx, sizeof(uint8_t));
			if (!tx_temp) {
				LOG_ERR("Error allocating zero buffer for RX-only");
				return -ENOMEM;
			}
		}
		if (ctx->rx_buf && (!esp_ptr_dma_capable((uint32_t *)&ctx->rx_buf[0]) ||
				    ((int)&ctx->rx_buf[0] % 4 != 0) || (dma_len_rx % 4 != 0))) {
			/* The rx buffer need to be length of
			 * multiples of 32 bits to avoid heap
			 * corruption.
			 */
			LOG_DBG("Rx buffer not DMA capable");
			rx_temp = k_calloc(((dma_len_rx << 3) + 31) / 8, sizeof(uint8_t));
			if (!rx_temp) {
				LOG_ERR("Error allocating temp buffer Rx");
				err = -ENOMEM;
				goto free;
			}
		}
	}

	err = spi_esp32_transfer_bits_start(dev, (tx_temp != NULL) ? tx_temp : tx,
					    (rx_temp != NULL) ? rx_temp : ctx->rx_buf, bit_len,
					    cs_keep_active);
	if (err != 0) {
		goto free;
	}

	spi_context_update_tx(&data->ctx, data->dfs, transfer_len_frames);
	spi_esp32_tx_prefill(dev);

	data->chunk_packed = false;
	data->chunk_tx_temp = tx_temp;
	data->chunk_rx_temp = rx_temp;
	data->chunk_frames = transfer_len_frames;
	data->chunk_active = true;

	return 0;

free:
	k_free(tx_temp);
	k_free(rx_temp);

	return err;
}

/* Complete the chunk the hardware reported done */
static void IRAM_ATTR spi_esp32_transfer_finish(const struct device *dev)
{
	struct spi_esp32_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	uint8_t *rx_temp = data->chunk_rx_temp;

	if (data->chunk_packed) {
		spi_esp32_transfer_bitstream_finish(dev);
	} else {
		spi_esp32_transfer_bits_end(dev, data->trans_config.rcv_buffer);

		if (rx_temp != NULL) {
			memcpy(&ctx->rx_buf[0], rx_temp, data->chunk_frames * data->dfs);
		}
	}

	spi_context_update_rx(ctx, data->dfs, data->chunk_frames);

	k_free(data->chunk_tx_temp);
	k_free(rx_temp);
	data->chunk_active = false;
}

/* Send one chunk and wait for it on the wire */
static int IRAM_ATTR __maybe_unused spi_esp32_transfer(const struct device *dev)
{
	struct spi_esp32_data *data = dev->data;
	int err;

	err = spi_esp32_transfer_start(dev);
	if ((err != 0) || !data->chunk_active) {
		return err;
	}

	while (!spi_hal_usr_is_done(&data->hal)) {
		/* nop */
	}

	spi_esp32_transfer_finish(dev);

	return 0;
}

#ifdef CONFIG_ESP32_SPI_TARGET
static inline uint8_t *spi_esp32_target_tx_buf(const struct device *dev)
{
	const struct spi_esp32_config *cfg = dev->config;
	struct spi_esp32_data *data = dev->data;

	if (data->target_hal.use_dma && (cfg->dma_buf != NULL) &&
	    (CONFIG_SPI_ESP32_DMA_BUF_SIZE > SOC_SPI_MAXIMUM_BUFFER_SIZE)) {
		return cfg->dma_buf;
	}

	return data->target_tx_buf;
}

static inline uint8_t *spi_esp32_target_rx_buf(const struct device *dev)
{
	const struct spi_esp32_config *cfg = dev->config;
	struct spi_esp32_data *data = dev->data;

	if (data->target_hal.use_dma && (cfg->dma_buf != NULL) &&
	    (CONFIG_SPI_ESP32_DMA_BUF_SIZE > SOC_SPI_MAXIMUM_BUFFER_SIZE)) {
		return cfg->dma_buf + SPI_DMA_BUF_RX_OFFSET;
	}

	return data->target_rx_buf;
}

static inline size_t spi_esp32_target_buf_size(const struct device *dev)
{
	const struct spi_esp32_config *cfg = dev->config;
	struct spi_esp32_data *data = dev->data;

	if (data->target_hal.use_dma && (cfg->dma_buf != NULL) &&
	    (CONFIG_SPI_ESP32_DMA_BUF_SIZE > SOC_SPI_MAXIMUM_BUFFER_SIZE)) {
		return CONFIG_SPI_ESP32_DMA_BUF_SIZE;
	}

	return SOC_SPI_MAXIMUM_BUFFER_SIZE;
}

static void IRAM_ATTR spi_esp32_target_dma_stop(const struct device *dev)
{
	const struct spi_esp32_config *cfg = dev->config;

#if defined(SOC_GDMA_SUPPORTED)
	dma_stop(cfg->dma_dev, cfg->dma_rx_ch);
	dma_stop(cfg->dma_dev, cfg->dma_tx_ch);
#else
	spi_dev_t *hw = cfg->spi;

	hw->dma_in_link.stop = 1;
	hw->dma_out_link.stop = 1;
	spi_dma_ll_rx_reset((spi_dma_dev_t *)hw, 0);
	spi_dma_ll_tx_reset((spi_dma_dev_t *)hw, 0);
#endif
}

/*
 * A controller clocks the whole frame within one chip-select assertion, so the
 * scattered transfer buffers are coalesced into a single contiguous staging
 * buffer (either the 64-byte FIFO buffer or the per-instance DMA buffer).
 */
static int IRAM_ATTR spi_esp32_target_arm(const struct device *dev)
{
	const struct spi_esp32_config *cfg = dev->config;
	struct spi_esp32_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	spi_slave_hal_context_t *hal = &data->target_hal;
	uint8_t *tx_buf = spi_esp32_target_tx_buf(dev);
	uint8_t *rx_buf = spi_esp32_target_rx_buf(dev);
	size_t max_frames = spi_esp32_target_buf_size(dev) / data->dfs;
	bool msb = (ctx->config->operation & SPI_TRANSFER_LSB) == 0U;
	size_t off = 0;
	size_t frames = 0;
	int err = 0;
	k_spinlock_key_t key;

	data->target_rx_seg_cnt = 0;

	while (frames < max_frames && (spi_context_tx_on(ctx) || spi_context_rx_on(ctx))) {
		size_t chunk = spi_context_max_continuous_chunk(ctx);

		/* Stop gathering rather than clock data that could not be
		 * scattered back: a receive buffer that does not fit in the
		 * segment table would be silently dropped.
		 */
		if (ctx->rx_buf && data->target_rx_seg_cnt >= CONFIG_SPI_ESP32_TARGET_MAX_BUFS) {
			LOG_WRN("Target rx segments exceed %d; truncating transfer",
				CONFIG_SPI_ESP32_TARGET_MAX_BUFS);
			break;
		}

		chunk = MIN(chunk, max_frames - frames);

		if ((ctx->tx_buf != NULL) && msb && (data->dfs > 1U)) {
			spi_esp32_frames_to_bitstream(&tx_buf[off], ctx->tx_buf, chunk,
						      data->word_size, data->dfs, false);
		} else if (ctx->tx_buf != NULL) {
			memcpy(&tx_buf[off], ctx->tx_buf, chunk * data->dfs);
		} else {
			memset(&tx_buf[off], 0, chunk * data->dfs);
		}

		if (ctx->rx_buf) {
			data->target_rx_seg[data->target_rx_seg_cnt].buf = ctx->rx_buf;
			data->target_rx_seg[data->target_rx_seg_cnt].off = off;
			data->target_rx_seg[data->target_rx_seg_cnt].len = chunk * data->dfs;
			data->target_rx_seg_cnt++;
		}

		off += chunk * data->dfs;
		frames += chunk;

		spi_context_update_tx(ctx, data->dfs, chunk);
		spi_context_update_rx(ctx, data->dfs, chunk);
	}

	data->target_frames = frames;

	hal->tx_buffer = tx_buf;
	hal->rx_buffer = rx_buf;
	hal->bitlen = (frames * data->dfs) << 3;

	size_t len = frames * data->dfs;

#ifdef SOC_GDMA_SUPPORTED
	if (hal->use_dma) {
		size_t dma_rx_len = ROUND_UP(len, 4U);

		sys_cache_data_flush_and_invd_range(rx_buf, dma_rx_len);
		err = spi_esp32_gdma_config(dev, SPI_DMA_RX, rx_buf, dma_rx_len);
		if (err != 0) {
			return err;
		}

		sys_cache_data_flush_range(tx_buf, len);
		err = spi_esp32_gdma_config(dev, SPI_DMA_TX, tx_buf, len);
		if (err != 0) {
			return err;
		}
	}
#else
	spi_esp32_dma_desc_setup(&data->dma_desc_tx, tx_buf, len, false);
	spi_esp32_dma_desc_setup(&data->dma_desc_rx, rx_buf, ROUND_UP(len, 4U), true);
#if SPI_LL_SLAVE_NEEDS_RESET_WORKAROUND
	err = spi_esp32_dma_busy(dev);
	if (err != 0) {
		return err;
	}
#endif
#endif

	key = k_spin_lock(&data->target_lock);
	if (data->target_release_pending) {
#if SPI_LL_SLAVE_NEEDS_RESET_WORKAROUND
		spi_esp32_dma_idle(dev, false);
#endif
		err = -ECANCELED;
		goto out;
	}

	spi_slave_hal_hw_reset(hal);
#ifdef SOC_GDMA_SUPPORTED
	if (hal->use_dma) {
		spi_slave_hal_hw_prepare_rx(hal->hw);
		err = spi_esp32_gdma_start(dev, SPI_DMA_RX);
		if (err != 0) {
			goto out;
		}

		spi_slave_hal_hw_prepare_tx(hal->hw);
		err = spi_esp32_gdma_start(dev, SPI_DMA_TX);
		if (err != 0) {
			dma_stop(cfg->dma_dev, cfg->dma_rx_ch);
			goto out;
		}
	} else {
		spi_slave_hal_push_tx_buffer(hal);
		/* Reset the TX FIFO after the push so it reloads from the registers. */
		spi_slave_hal_hw_fifo_reset(hal, true, false);
	}
#else
	spi_dma_ll_tx_reset((spi_dma_dev_t *)hal->hw, 0);
	spi_dma_ll_rx_reset((spi_dma_dev_t *)hal->hw, 0);
	spi_slave_hal_hw_prepare_tx(hal->hw);
	spi_slave_hal_hw_prepare_rx(hal->hw);
	spi_dma_ll_tx_start((spi_dma_dev_t *)hal->hw, 0, &data->dma_desc_tx);
	spi_dma_ll_rx_start((spi_dma_dev_t *)hal->hw, 0, &data->dma_desc_rx);
#endif
	spi_slave_hal_set_trans_bitlen(hal);
	spi_slave_hal_enable_data_line(hal);
	spi_slave_hal_user_start(hal);
	data->target_state = SPI_ESP32_TARGET_ARMED;
	spi_ll_enable_int(cfg->spi);

out:
	k_spin_unlock(&data->target_lock, key);
	return err;
}

/* Scatter the received data back into the original spi_context RX buffers.
 * Returns true if the external controller terminated the transaction before
 * clocking all armed frames.
 */
static bool IRAM_ATTR spi_esp32_target_transfer(const struct device *dev)
{
	struct spi_esp32_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	spi_slave_hal_context_t *hal = &data->target_hal;
	uint8_t *rx_buf = spi_esp32_target_rx_buf(dev);
	bool msb = (ctx->config->operation & SPI_TRANSFER_LSB) == 0U;
	bool dma_aborted = false;
	size_t actual_frames;
	size_t actual_bytes;
	size_t rcv_frames = 0;

	spi_slave_hal_store_result(hal);

	if (hal->use_dma) {
#if SPI_LL_SLAVE_NEEDS_RESET_WORKAROUND
		dma_aborted = spi_slave_hal_dma_need_reset(hal);
#endif
		spi_esp32_target_dma_stop(dev);
#if SPI_LL_SLAVE_NEEDS_RESET_WORKAROUND
		spi_esp32_dma_idle(dev, dma_aborted);
#endif
		sys_cache_data_invd_range(rx_buf, ROUND_UP(data->target_frames * data->dfs, 4U));
	}

	actual_frames = (spi_slave_hal_get_rcv_bitlen(hal) / 8U) / data->dfs;
	actual_bytes = MIN(actual_frames, data->target_frames) * data->dfs;

	for (size_t i = 0; i < data->target_rx_seg_cnt; i++) {
		size_t seg_off = data->target_rx_seg[i].off;

		if (seg_off >= actual_bytes) {
			break;
		}

		size_t seg_bytes = MIN(data->target_rx_seg[i].len, actual_bytes - seg_off);
		size_t seg_frames = seg_bytes / data->dfs;

		if (seg_frames == 0U) {
			break;
		}

		seg_bytes = seg_frames * data->dfs;
		uint8_t *src = &rx_buf[seg_off];

		if (msb && (data->dfs > 1U)) {
			spi_esp32_bitstream_to_frames(data->target_rx_seg[i].buf, src, seg_frames,
						      data->word_size, data->dfs, false);
		} else {
			memcpy(data->target_rx_seg[i].buf, src, seg_bytes);
		}
		rcv_frames += seg_frames;
	}

	/* Arming counted all armed frames; report only those actually stored. */
	ctx->recv_frames -= data->target_frames;
	ctx->recv_frames += rcv_frames;

	return (actual_frames < data->target_frames) || dma_aborted;
}

static void IRAM_ATTR spi_esp32_target_complete(const struct device *dev, int status)
{
	struct spi_esp32_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	k_spinlock_key_t key;

#if CONFIG_PM
	spi_esp32_pm_policy_state_lock_put(dev);
#endif
	key = k_spin_lock(&data->target_lock);
#ifdef CONFIG_SPI_ASYNC
	if (ctx->asynchronous) {
		spi_callback_t callback = ctx->callback;
		void *userdata = ctx->callback_data;

		if (status == 0) {
			status = ctx->recv_frames;
		}
		data->target_state = SPI_ESP32_TARGET_IDLE;
		if (data->target_release_pending || !(ctx->config->operation & SPI_LOCK_ON)) {
			spi_context_unlock_unconditionally(ctx);
		}
		k_spin_unlock(&data->target_lock, key);
		if (callback != NULL) {
			callback(dev, status, userdata);
		}
		return;
	}
#endif
	/* The synchronous waiter releases ownership after consuming the status. */
	spi_context_complete(ctx, dev, status);
	k_spin_unlock(&data->target_lock, key);
}
#endif /* CONFIG_ESP32_SPI_TARGET */

#ifdef CONFIG_SPI_ESP32_INTERRUPT
static bool IRAM_ATTR spi_esp32_chunk_is_short(const struct spi_esp32_data *data)
{
	return ((uint64_t)data->trans_config.tx_bitlen * USEC_PER_SEC) <=
	       ((uint64_t)SPI_ESP32_CHUNK_POLL_US * data->ctx.config->frequency);
}

static void IRAM_ATTR spi_esp32_isr(void *arg)
{
	const struct device *dev = (const struct device *)arg;
	const struct spi_esp32_config *cfg = dev->config;
	struct spi_esp32_data *data = dev->data;
	int ret = 0;

#ifdef CONFIG_ESP32_SPI_TARGET
	k_spinlock_key_t key = k_spin_lock(&data->target_lock);

	if (data->target_mode) {
		if (data->target_state != SPI_ESP32_TARGET_ARMED) {
			spi_ll_disable_int(cfg->spi);
			spi_ll_clear_int_stat(cfg->spi);
			k_spin_unlock(&data->target_lock, key);
			return;
		}

		bool short_xfer = spi_esp32_target_transfer(dev);

		if (!short_xfer && spi_esp32_transfer_ongoing(data)) {
			data->target_state = SPI_ESP32_TARGET_PREPARING;
			k_spin_unlock(&data->target_lock, key);
			ret = spi_esp32_target_arm(dev);
			if (ret == 0) {
				return;
			}
			key = k_spin_lock(&data->target_lock);
			if (data->target_release_pending) {
				ret = -ECANCELED;
			}
		} else {
			ret = 0;
		}

		spi_ll_disable_int(cfg->spi);
		spi_ll_clear_int_stat(cfg->spi);
		data->target_state = SPI_ESP32_TARGET_COMPLETING;
		k_spin_unlock(&data->target_lock, key);
		spi_esp32_target_complete(dev, ret);
		return;
	}
	k_spin_unlock(&data->target_lock, key);
#endif /* CONFIG_ESP32_SPI_TARGET */

	/*
	 * One chunk per interrupt: finish the chunk that raised it, if any, and
	 * start the next, so that no thread waits for the wire time. A short
	 * chunk is waited for here instead.
	 */
	spi_ll_clear_int_stat(cfg->spi);

	if (data->chunk_active) {
		spi_esp32_transfer_finish(dev);
	}

	while ((ret == 0) && spi_esp32_transfer_ongoing(data)) {
		ret = spi_esp32_transfer_start(dev);
		if ((ret != 0) || !data->chunk_active) {
			continue;
		}

		if (!spi_esp32_chunk_is_short(data)) {
			return;
		}

		while (!spi_hal_usr_is_done(&data->hal)) {
			/* nop */
		}

		spi_esp32_transfer_finish(dev);
	}

	spi_esp32_complete(dev, data, cfg->spi, ret);

#if CONFIG_PM
	spi_esp32_pm_policy_state_lock_put(dev);
#endif
}
#endif

static int spi_esp32_init_dma(const struct device *dev)
{
	const struct spi_esp32_config *cfg = dev->config;
	struct spi_esp32_data *data = dev->data;

#ifdef SOC_GDMA_SUPPORTED
	if (cfg->dma_dev) {
		if (!device_is_ready(cfg->dma_dev)) {
			LOG_ERR("DMA device is not ready");
			return -ENODEV;
		}
	}
	/* For GDMA platforms, DMA is handled by the GDMA driver, not SPI HAL */
	data->hal.dma_enabled = false;
#else
	if (clock_control_on(cfg->clock_dev, (clock_control_subsys_t)cfg->dma_clk_src)) {
		LOG_ERR("Could not enable DMA clock");
		return -EIO;
	}
	data->hal.dma_enabled = true;
#endif /* SOC_GDMA_SUPPORTED */

#ifdef CONFIG_SOC_SERIES_ESP32
	/* Connect SPI and DMA */
	DPORT_SET_PERI_REG_BITS(DPORT_SPI_DMA_CHAN_SEL_REG, 3, cfg->dma_host + 1,
				((cfg->dma_host + 1) * 2));
#endif /* CONFIG_SOC_SERIES_ESP32 */

	return 0;
}

#if SPI_SLEEP_RETENTION_ENABLED
static esp_err_t spi_esp32_create_sleep_retention_cb(void *arg)
{
	const struct device *dev = arg;
	const struct spi_esp32_config *cfg = dev->config;
	unsigned int idx = cfg->dma_host;

	return sleep_retention_entries_create(
		spi_reg_retention_info[idx].entry_array, spi_reg_retention_info[idx].array_size,
		REGDMA_LINK_PRI_GPSPI, spi_reg_retention_info[idx].module_id);
}

static void spi_esp32_sleep_retention_init(const struct device *dev)
{
	const struct spi_esp32_config *cfg = dev->config;
	unsigned int idx = cfg->dma_host;

	sleep_retention_module_t module = spi_reg_retention_info[idx].module_id;
	sleep_retention_module_init_param_t init_param = {
		.cbs = {.create = {.handle = spi_esp32_create_sleep_retention_cb,
				   .arg = (void *)dev}},
		.attribute = SLEEP_RETENTION_MODULE_ATTR_ATTACH,
		.depends = RETENTION_MODULE_BITMAP_INIT(CLOCK_SYSTEM)};

	esp_err_t err = sleep_retention_module_init(module, &init_param);

	if (err == ESP_OK) {
		err = sleep_retention_module_allocate(module);
	}
	if (err == ESP_OK) {
		err = sleep_retention_module_attach(module);
	}
	if (err != ESP_OK) {
		LOG_WRN("SPI sleep retention init failed (%d)", err);
	}
}
#endif /* SPI_SLEEP_RETENTION_ENABLED */

static int spi_esp32_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	int err;
	const struct spi_esp32_config *cfg = dev->config;
	struct spi_esp32_data *data = dev->data;

	if (!cfg->clock_dev) {
		return -EINVAL;
	}

	if (!device_is_ready(cfg->clock_dev)) {
		LOG_ERR("clock control device not ready");
		return -ENODEV;
	}

	/* Enables SPI peripheral */
	err = clock_control_on(cfg->clock_dev, cfg->clock_subsys);
	if (err < 0) {
		LOG_ERR("Error enabling SPI clock");
		return err;
	}

	/* Initialize SPI HAL */
	spi_hal_init(&data->hal, cfg->dma_host + 1);

#ifdef CONFIG_ESP32_SPI_TARGET
	data->target_hal.hw = cfg->spi;
#endif

	/* Enable internal SPI clock - new HAL requires explicit call */
	spi_ll_enable_clock(cfg->dma_host + 1, true);

	spi_ll_set_clk_source(cfg->spi, cfg->clock_source);

	if (cfg->dma_enabled) {
		err = spi_esp32_init_dma(dev);
		if (err) {
			LOG_ERR("Error initializing SPI DMA");
			return err;
		}
	}

#ifdef CONFIG_SPI_ESP32_INTERRUPT
	spi_ll_disable_int(cfg->spi);
	spi_ll_clear_int_stat(cfg->spi);

	err = esp_intr_alloc(cfg->irq_source,
			ESP_PRIO_TO_FLAGS(cfg->irq_priority) |
			ESP_INT_FLAGS_CHECK(cfg->irq_flags) | ESP_INTR_FLAG_IRAM,
			(intr_handler_t)spi_esp32_isr,
			(void *)dev,
			NULL);

	if (err != 0) {
		LOG_ERR("could not allocate interrupt (err %d)", err);
		return err;
	}
#endif

	err = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if (err < 0) {
		LOG_ERR("Failed to configure SPI pins");
		return err;
	}

	err = spi_context_cs_configure_all(&data->ctx);
	if (err < 0) {
		return err;
	}

	err = esp_clk_tree_src_get_freq_hz(
		cfg->clock_source, ESP_CLK_TREE_SRC_FREQ_PRECISION_APPROX, &data->clock_source_hz);
	if (err) {
		LOG_ERR("Could not get clock source frequency (%d)", err);
		return err;
	}

	spi_context_unlock_unconditionally(&data->ctx);

#if SPI_SLEEP_RETENTION_ENABLED
	spi_esp32_sleep_retention_init(dev);
#endif

	return 0;
}

static inline uint8_t spi_esp32_get_line_mode(spi_operation_t operation)
{
	if (IS_ENABLED(CONFIG_SPI_EXTENDED_MODES)) {
		switch (operation & SPI_LINES_MASK) {
		case SPI_LINES_SINGLE:
			return 1;
		case SPI_LINES_DUAL:
			return 2;
		case SPI_LINES_OCTAL:
			return 8;
		case SPI_LINES_QUAD:
			return 4;
		default:
			break;
		}
	}

	return 1;
}

#ifdef SPI_LL_SRC_PRE_DIV_MAX

/* Peripheral hardware limitation for the clock rate entering the peripheral */
#define SPI_ESP32_PERIPH_SRC_FREQ_MAX (80 * 1000 * 1000)

static uint32_t spi_esp32_find_clock_src_pre_div(uint32_t src_freq, uint32_t target_freq)
{
	/* Pre-division must be even and at least 2 */
	uint32_t min_div = (DIV_ROUND_UP(src_freq, SPI_ESP32_PERIPH_SRC_FREQ_MAX) + 1) & (~0x01UL);

	min_div = min_div < 2 ? 2 : min_div;

	if (target_freq == 0) {
		return min_div;
	}

	uint32_t total_div = src_freq / target_freq;

	for (uint32_t pre_div = min_div; pre_div <= MIN(total_div, SPI_LL_SRC_PRE_DIV_MAX);
	     pre_div += 2) {
		if ((total_div % pre_div) || (total_div / pre_div) > SPI_LL_PERIPH_CLK_DIV_MAX) {
			continue;
		}
		return pre_div;
	}
	return min_div;
}

#endif /* SPI_LL_SRC_PRE_DIV_MAX */

static int IRAM_ATTR spi_esp32_configure(const struct device *dev,
					 const struct spi_config *spi_cfg)
{
	const struct spi_esp32_config *cfg = dev->config;
	struct spi_esp32_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	spi_hal_context_t *hal = &data->hal;
	spi_hal_dev_config_t *hal_dev = &data->dev_config;

	if (spi_context_configured(ctx, spi_cfg)) {
		return 0;
	}

	ctx->config = NULL;

	if (spi_cfg->operation & SPI_HALF_DUPLEX) {
		LOG_ERR("Half-duplex not supported");
		return -ENOTSUP;
	}

	if (spi_cfg->operation & SPI_MODE_LOOP) {
		LOG_ERR("Loopback mode is not supported");
		return -ENOTSUP;
	}

	if (spi_cfg->operation & SPI_OP_MODE_PERIPHERAL) {
#ifdef CONFIG_ESP32_SPI_TARGET
		spi_slave_hal_context_t *shal = &data->target_hal;

		if (spi_cfg->operation & SPI_CS_ACTIVE_HIGH) {
			LOG_ERR("Active-high CS not supported in target mode");
			return -ENOTSUP;
		}

		if (spi_cfg->operation & SPI_FRAME_FORMAT_TI) {
			LOG_ERR("TI frame format not supported in target mode");
			return -ENOTSUP;
		}

		if (spi_esp32_get_line_mode(spi_cfg->operation) != 1) {
			LOG_ERR("Extended line modes not supported in target mode");
			return -ENOTSUP;
		}

		shal->mode = 0;
		if (SPI_MODE_GET(spi_cfg->operation) & SPI_MODE_CPHA) {
			shal->mode = BIT(0);
		}
		if (SPI_MODE_GET(spi_cfg->operation) & SPI_MODE_CPOL) {
			shal->mode |= BIT(1);
		}
		shal->tx_lsbfirst = (spi_cfg->operation & SPI_TRANSFER_LSB) ? 1 : 0;
		shal->rx_lsbfirst = (spi_cfg->operation & SPI_TRANSFER_LSB) ? 1 : 0;
#ifdef SOC_GDMA_SUPPORTED
		shal->use_dma = cfg->dma_enabled && (cfg->dma_buf != NULL) &&
				(CONFIG_SPI_ESP32_DMA_BUF_SIZE > SOC_SPI_MAXIMUM_BUFFER_SIZE);
#else
		/* CPU/FIFO peripheral mode drops the final received byte on these
		 * socs, so the target is driven via the integrated SPI-DMA.
		 */
		if (!cfg->dma_enabled) {
			LOG_ERR("Target mode on this soc requires dma-enabled");
			return -EINVAL;
		}
		shal->use_dma = true;
		shal->dmadesc_tx = (spi_dma_desc_t *)&data->dma_desc_tx;
		shal->dmadesc_rx = (spi_dma_desc_t *)&data->dma_desc_rx;
		shal->dmadesc_n = 1;
#endif

		/* spi_slave_hal_init force-enables a trans-done interrupt; mask
		 * it until the device is armed in transceive().
		 */
		unsigned int key = irq_lock();
		k_spinlock_key_t target_key = k_spin_lock(&data->target_lock);

		data->target_mode = true;
		spi_slave_hal_init(shal, &(spi_slave_hal_config_t){.host_id = cfg->dma_host + 1});
		spi_slave_hal_setup_device(shal);
		spi_ll_disable_int(cfg->spi);
		spi_ll_clear_int_stat(cfg->spi);

		k_spin_unlock(&data->target_lock, target_key);
		irq_unlock(key);
		ctx->config = spi_cfg;
		return 0;
#else
		LOG_ERR("Target mode requires CONFIG_ESP32_SPI_TARGET");
		return -ENOTSUP;
#endif /* CONFIG_ESP32_SPI_TARGET */
	}

#ifdef CONFIG_ESP32_SPI_TARGET
	if (data->target_mode) {
		unsigned int key = irq_lock();
		k_spinlock_key_t target_key = k_spin_lock(&data->target_lock);

		data->target_mode = false;
		spi_ll_reset_register(cfg->dma_host + 1);
		spi_hal_init(hal, cfg->dma_host + 1);
		spi_ll_enable_clock(cfg->dma_host + 1, true);
		spi_ll_set_clk_source(cfg->spi, cfg->clock_source);
#ifndef SOC_GDMA_SUPPORTED
		hal->dma_enabled = cfg->dma_enabled;
#endif
		spi_ll_disable_int(cfg->spi);
		spi_ll_clear_int_stat(cfg->spi);

		k_spin_unlock(&data->target_lock, target_key);
		irq_unlock(key);
	}
#endif /* CONFIG_ESP32_SPI_TARGET */

	/*
	 * CS handling:
	 * - When using GPIO CS (cs-gpios property), the spi_context manages
	 *   chip select via GPIO. Hardware CS must be disabled by setting
	 *   cs_pin_id outside valid range (0-2). Any value > 2 disables all
	 *   hardware CS lines per documentation.
	 * - When using hardware CS (directly via pinctrl), the peripheral
	 *   number maps to the hardware CS pin (CS0, CS1, CS2).
	 */
	if (spi_cs_is_gpio(spi_cfg)) {
		hal_dev->cs_pin_id = -1;
	} else {
		hal_dev->cs_pin_id = spi_cfg->peripheral;
	}

	uint32_t clk_src_hz = data->clock_source_hz;

#ifdef SPI_LL_SRC_PRE_DIV_MAX
	uint32_t pre_div = spi_esp32_find_clock_src_pre_div(clk_src_hz, spi_cfg->frequency);

	/* The timing configuration below is computed from the rate that
	 * enters the peripheral, after the pre-divider
	 */
	clk_src_hz /= pre_div;
#endif

	/* input parameters to calculate timing configuration */
	spi_hal_timing_param_t timing_param = {
		.half_duplex = hal_dev->half_duplex,
		.no_compensate = hal_dev->no_compensate,
		.expected_freq = spi_cfg->frequency,
		.duty_cycle = cfg->duty_cycle == 0 ? 128 : cfg->duty_cycle,
		.input_delay_ns = cfg->input_delay_ns,
		.use_gpio = !cfg->use_iomux,
		.clk_src_hz = clk_src_hz,
	};

	if (spi_hal_cal_clock_conf(&timing_param, &hal_dev->timing_conf) != ESP_OK) {
		LOG_ERR("Frequency %u Hz not supported in full-duplex mode, set half-duplex or "
			"dummy-comp in devicetree or lower the frequency",
			spi_cfg->frequency);
		return -ENOTSUP;
	}

#ifdef SPI_LL_SRC_PRE_DIV_MAX
	hal_dev->timing_conf.source_pre_div = pre_div;
	hal_dev->timing_conf.source_real_freq = clk_src_hz;
#endif

	hal_dev->tx_lsbfirst = spi_cfg->operation & SPI_TRANSFER_LSB ? 1 : 0;
	hal_dev->rx_lsbfirst = spi_cfg->operation & SPI_TRANSFER_LSB ? 1 : 0;

	data->trans_config.line_mode.data_lines = spi_esp32_get_line_mode(spi_cfg->operation);

	/* multiline for command and address not supported */
	data->trans_config.line_mode.addr_lines = 1;
	data->trans_config.line_mode.cmd_lines = 1;

	/* SPI mode */
	hal_dev->mode = 0;
	if (SPI_MODE_GET(spi_cfg->operation) & SPI_MODE_CPHA) {
		hal_dev->mode = BIT(0);
	}
	if (SPI_MODE_GET(spi_cfg->operation) & SPI_MODE_CPOL) {
		hal_dev->mode |= BIT(1);
	}

	/* Chip select setup and hold times */
	/* GPIO CS have their own delay parameter*/
	if (!spi_cs_is_gpio(spi_cfg)) {
		hal_dev->cs_hold = cfg->cs_hold;
		hal_dev->cs_setup = cfg->cs_setup;
	}

	spi_hal_setup_device(hal, hal_dev);

#ifdef SPI_LL_SRC_PRE_DIV_MAX
	/* The pre-divider fields share a clkrst register with the other
	 * SPI host, so the read-modify-write must not be preempted
	 */
	unsigned int key = irq_lock();

	/* Program the pre-divider; hs_div times mst_div is the total pre-division */
	spi_ll_clk_source_pre_div(hal->hw, pre_div / 2, 2);

	irq_unlock(key);
#endif

	/* Workaround to handle default state of SDI and SDO lines */
#ifndef CONFIG_SOC_SERIES_ESP32
	spi_dev_t *hw = hal->hw;

	if (cfg->line_idle_low) {
		hw->ctrl.d_pol = 0;
		hw->ctrl.q_pol = 0;
	} else {
		hw->ctrl.d_pol = 1;
		hw->ctrl.q_pol = 1;
	}
#endif

	ctx->config = spi_cfg;

	/* Workaround: dummy transaction needed to sync CLK and software
	 * controlled CS when CPOL is set. Not needed on ESP32/ESP32-S2.
	 */
#if !defined(CONFIG_SOC_SERIES_ESP32) && !defined(CONFIG_SOC_SERIES_ESP32S2) &&                    \
	!defined(DT_SPI_CTX_HAS_NO_CS_GPIOS)
	if (spi_cs_is_gpio(spi_cfg) && (SPI_MODE_GET(spi_cfg->operation) & SPI_MODE_CPOL)) {
		spi_esp32_transfer(dev);
	}
#endif

	return 0;
}

static inline void spi_esp32_set_frame_size(struct spi_esp32_data *data,
					    const struct spi_config *spi_cfg)
{
	uint8_t word_size = SPI_WORD_SIZE_GET(spi_cfg->operation);

	if ((word_size == 0U) || (word_size > 32U)) {
		LOG_WRN("Unsupported word size, 8 bits will be used");
		word_size = 8U;
	}

	data->word_size = word_size;
	data->dfs = DIV_ROUND_UP(word_size, 8U);

	if ((data->dfs == 3U) && ((word_size % 8U) != 0U)) {
		data->dfs = 4U;
	}
}

static int transceive(const struct device *dev,
		      const struct spi_config *spi_cfg,
		      const struct spi_buf_set *tx_bufs,
		      const struct spi_buf_set *rx_bufs, bool asynchronous,
		      spi_callback_t cb,
		      void *userdata)
{
	const struct spi_esp32_config *cfg = dev->config;
	struct spi_esp32_data *data = dev->data;
	int ret = 0;

#ifndef CONFIG_SPI_ESP32_INTERRUPT
	if (asynchronous) {
		return -ENOTSUP;
	}
#endif

	spi_context_lock(&data->ctx, asynchronous, cb, userdata, spi_cfg);
#ifdef CONFIG_ESP32_SPI_TARGET
	if (spi_cfg->operation & SPI_OP_MODE_PERIPHERAL) {
		k_spinlock_key_t key = k_spin_lock(&data->target_lock);

		data->target_state = SPI_ESP32_TARGET_PREPARING;
		data->target_release_pending = false;
		k_spin_unlock(&data->target_lock, key);
	}
#endif

	spi_esp32_set_frame_size(data, spi_cfg);

	spi_context_buffers_setup(&data->ctx, NULL, NULL, data->dfs);

#if CONFIG_PM
	spi_esp32_pm_policy_state_lock_get(dev);
#endif

	if ((data->word_size % 8U) != 0U) {
		bool rx_data = false;

		for (size_t i = 0; (rx_bufs != NULL) && (i < rx_bufs->count); i++) {
			if ((rx_bufs->buffers[i].buf != NULL) &&
			    (rx_bufs->buffers[i].len >= data->dfs)) {
				rx_data = true;
				break;
			}
		}

		if ((spi_cfg->operation & SPI_OP_MODE_PERIPHERAL) != 0U) {
			LOG_ERR("Target mode supports only word sizes multiple of 8 bits");
			ret = -ENOTSUP;
		} else if ((spi_cfg->operation & SPI_LINES_MASK) != SPI_LINES_SINGLE) {
			LOG_ERR("Word sizes not multiple of 8 bits need a single data line");
			ret = -ENOTSUP;
		} else if (SPI_ESP32_NO_8N1_BITLEN && (data->word_size == 1U)) {
			LOG_ERR("1-bit word size not supported");
			ret = -ENOTSUP;
		} else if (IS_ENABLED(CONFIG_SOC_SERIES_ESP32) && cfg->dma_enabled) {
			LOG_ERR("Word sizes not multiple of 8 bits not supported with DMA");
			ret = -ENOTSUP;
		} else if (SPI_ESP32_NO_PARTIAL_RX && rx_data) {
			LOG_ERR("RX supports only word sizes multiple of 8 bits");
			ret = -ENOTSUP;
		}

		if (ret != 0) {
			goto done;
		}
	}

	ret = spi_esp32_configure(dev, spi_cfg);
	if (ret) {
		goto done;
	}

	spi_context_buffers_setup(&data->ctx, tx_bufs, rx_bufs, data->dfs);

	if (data->ctx.tx_buf == NULL && data->ctx.rx_buf == NULL) {
		if (asynchronous) {
#ifdef CONFIG_ESP32_SPI_TARGET
			if (data->target_mode) {
				k_spinlock_key_t key = k_spin_lock(&data->target_lock);

				data->target_state = SPI_ESP32_TARGET_COMPLETING;
				k_spin_unlock(&data->target_lock, key);
				spi_esp32_target_complete(dev, 0);
				return 0;
			}
#endif
			spi_context_complete(&data->ctx, dev, 0);
		}
		goto done;
	}

#ifdef CONFIG_ESP32_SPI_TARGET
	if (data->target_mode) {
		ret = spi_esp32_target_arm(dev);
		if (ret != 0) {
			goto done;
		}

		if (asynchronous) {
			/* Delivered via the callback. Cannot use
			 * spi_context_wait_for_completion(): arming advanced
			 * recv_frames, which it would return instead of 0.
			 */
			return 0;
		}

		ret = spi_context_wait_for_completion(&data->ctx);

		k_spinlock_key_t key = k_spin_lock(&data->target_lock);

		data->target_state = SPI_ESP32_TARGET_IDLE;
		if (data->target_release_pending) {
			spi_context_unlock_unconditionally(&data->ctx);
		} else {
			spi_context_release(&data->ctx, ret);
		}
		k_spin_unlock(&data->target_lock, key);
		return ret;
	}
#endif /* CONFIG_ESP32_SPI_TARGET */

	ret = spi_esp32_tx_alloc(dev, tx_bufs);
	if (ret != 0) {
		goto done;
	}

	/* A prefill belongs to the transfer it was made for */
	data->tx_prefill_src = NULL;

	spi_context_cs_control(&data->ctx, true);

#ifdef CONFIG_SPI_ESP32_INTERRUPT
	/* Set before unmasking: a done status left latched, by the CPOL dummy
	 * transfer for instance, must not raise a second interrupt
	 */
	spi_ll_set_int_stat(cfg->spi);
	spi_ll_enable_int(cfg->spi);

	if (!asynchronous) {
		ret = spi_context_wait_for_completion(&data->ctx);
		if (ret == -ETIMEDOUT) {
			/* A late ISR completion must not signal the context of
			 * the next transfer
			 */
			spi_ll_disable_int(cfg->spi);
			if (data->chunk_active) {
				/* Let the chunk on the wire end before releasing its buffers */
				uint32_t wait_us =
					(uint64_t)data->trans_config.tx_bitlen * USEC_PER_SEC /
						data->ctx.config->frequency +
					CONFIG_SPI_COMPLETION_TIMEOUT_TOLERANCE * USEC_PER_MSEC;

				if (!WAIT_FOR(spi_hal_usr_is_done(&data->hal), wait_us,
					      k_busy_wait(1))) {
					LOG_ERR("Chunk did not end");
				}
				spi_esp32_transfer_finish(dev);
			}
			k_free(data->tx_alloc);
			data->tx_alloc = NULL;
			spi_ll_clear_int_stat(cfg->spi);
			spi_context_clear_completion(&data->ctx);
			spi_context_cs_control(&data->ctx, false);
#ifdef CONFIG_PM
			spi_esp32_pm_policy_state_lock_put(dev);
#endif
		}
	}

	spi_context_release(&data->ctx, ret);
	return ret;
#else

	do {
		ret = spi_esp32_transfer(dev);
	} while (ret == 0 && spi_esp32_transfer_ongoing(data));

	spi_esp32_complete(dev, data, cfg->spi, ret);

#endif  /* CONFIG_SPI_ESP32_INTERRUPT */

done:
#ifdef CONFIG_ESP32_SPI_TARGET
	if (spi_cfg->operation & SPI_OP_MODE_PERIPHERAL) {
		k_spinlock_key_t key = k_spin_lock(&data->target_lock);

		data->target_state = SPI_ESP32_TARGET_COMPLETING;
		k_spin_unlock(&data->target_lock, key);
#if CONFIG_PM
		spi_esp32_pm_policy_state_lock_put(dev);
#endif
		key = k_spin_lock(&data->target_lock);
		data->target_state = SPI_ESP32_TARGET_IDLE;
		if (data->target_release_pending) {
			ret = -ECANCELED;
			spi_context_unlock_unconditionally(&data->ctx);
		} else {
			spi_context_release(&data->ctx, ret);
		}
		k_spin_unlock(&data->target_lock, key);
		return ret;
	}
#endif
#if CONFIG_PM
	spi_esp32_pm_policy_state_lock_put(dev);
#endif

	spi_context_release(&data->ctx, ret);

	return ret;
}

static int spi_esp32_transceive(const struct device *dev,
				const struct spi_config *spi_cfg,
				const struct spi_buf_set *tx_bufs,
				const struct spi_buf_set *rx_bufs)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	return transceive(dev, spi_cfg, tx_bufs, rx_bufs, false, NULL, NULL);
}

#ifdef CONFIG_SPI_ASYNC
static int spi_esp32_transceive_async(const struct device *dev,
				      const struct spi_config *spi_cfg,
				      const struct spi_buf_set *tx_bufs,
				      const struct spi_buf_set *rx_bufs,
				      spi_callback_t cb,
				      void *userdata)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	return transceive(dev, spi_cfg, tx_bufs, rx_bufs, true, cb, userdata);
}
#endif /* CONFIG_SPI_ASYNC */

static int spi_esp32_release(const struct device *dev,
			     const struct spi_config *config)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct spi_esp32_data *data = dev->data;

#ifdef CONFIG_ESP32_SPI_TARGET
	k_spinlock_key_t key = k_spin_lock(&data->target_lock);

	if (data->target_state == SPI_ESP32_TARGET_PREPARING ||
	    data->target_state == SPI_ESP32_TARGET_COMPLETING) {
		data->target_release_pending = true;
		k_spin_unlock(&data->target_lock, key);
		return 0;
	}
	if (data->target_state == SPI_ESP32_TARGET_ARMED) {
		const struct spi_esp32_config *cfg = dev->config;
		spi_slave_hal_context_t *hal = &data->target_hal;

		data->target_release_pending = true;
		spi_ll_disable_int(cfg->spi);
		spi_ll_clear_int_stat(cfg->spi);
		if (hal->use_dma) {
			spi_esp32_target_dma_stop(dev);
#if SPI_LL_SLAVE_NEEDS_RESET_WORKAROUND
			spi_esp32_dma_idle(dev, true);
#endif
		}
		spi_slave_hal_hw_reset(hal);
		data->target_state = SPI_ESP32_TARGET_COMPLETING;
		k_spin_unlock(&data->target_lock, key);
		spi_esp32_target_complete(dev, -ECANCELED);
		return 0;
	}
	spi_context_unlock_unconditionally(&data->ctx);
	k_spin_unlock(&data->target_lock, key);
#else
	spi_context_unlock_unconditionally(&data->ctx);
#endif /* CONFIG_ESP32_SPI_TARGET */

	return 0;
}

static DEVICE_API(spi, spi_api) = {
	.transceive = spi_esp32_transceive,
#ifdef CONFIG_SPI_ASYNC
	.transceive_async = spi_esp32_transceive_async,
#endif
#ifdef CONFIG_SPI_RTIO
	.iodev_submit = spi_rtio_iodev_default_submit,
#endif
	.release = spi_esp32_release
};

#ifdef CONFIG_SOC_SERIES_ESP32
#define GET_AS_CS(idx) .as_cs = DT_INST_PROP(idx, clk_as_cs),
#else
#define GET_AS_CS(idx)
#endif

#if defined(SOC_GDMA_SUPPORTED)
#define SPI_DMA_CFG(idx)					\
	.dma_dev = ESP32_DT_INST_DMA_CTLR(idx, tx),		\
	.dma_tx_ch = ESP32_DT_INST_DMA_CELL(idx, tx, channel),	\
	.dma_rx_ch = ESP32_DT_INST_DMA_CELL(idx, rx, channel)
#else
#define SPI_DMA_CFG(idx)					\
	.dma_clk_src = DT_INST_PROP(idx, dma_clk)
#endif /* defined(SOC_GDMA_SUPPORTED) */

#if CONFIG_SPI_ESP32_DMA_BUF_SIZE > 0
#define SPI_DMA_BUF_DEFINE(idx)                                                                    \
	IF_ENABLED(DT_INST_PROP(idx, dma_enabled),                                                 \
		   (static uint8_t spi_dma_buf_##idx[2U * SPI_DMA_BUF_RX_OFFSET]                   \
			    __aligned(SPI_DMA_BUF_ALIGN);))

#define SPI_DMA_BUF(idx) COND_CODE_1(DT_INST_PROP(idx, dma_enabled), (spi_dma_buf_##idx), (NULL))
#else
#define SPI_DMA_BUF_DEFINE(idx)
#define SPI_DMA_BUF(idx) NULL
#endif

#define ESP32_SPI_INIT(idx)                                                                        \
	PINCTRL_DT_INST_DEFINE(idx);                                                               \
	SPI_DMA_BUF_DEFINE(idx)                                                                    \
                                                                                                   \
	static struct spi_esp32_data spi_data_##idx = {                                            \
		.hal = {.hw = (spi_dev_t *)DT_INST_REG_ADDR(idx)},                                 \
		.dev_config = {.half_duplex = DT_INST_PROP(idx, half_duplex),                      \
			       .positive_cs = DT_INST_PROP(idx, positive_cs),                      \
			       .no_compensate = DT_INST_PROP(idx, dummy_comp),                     \
			       .sio = DT_INST_PROP(idx, sio),                                      \
			       GET_AS_CS(idx)},                                                    \
		SPI_CONTEXT_INIT_LOCK(spi_data_##idx, ctx),                                        \
		SPI_CONTEXT_INIT_SYNC(spi_data_##idx, ctx),                                        \
		SPI_CONTEXT_CS_GPIOS_INITIALIZE(DT_DRV_INST(idx), ctx)};                           \
                                                                                                   \
	static const struct spi_esp32_config spi_config_##idx = {                                  \
		.spi = (spi_dev_t *)DT_INST_REG_ADDR(idx),                                         \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(idx)),                              \
		.duty_cycle = 0,                                                                   \
		.input_delay_ns = 0,                                                               \
		.irq_source = DT_INST_IRQ_BY_IDX(idx, 0, irq),                                     \
		.irq_priority = DT_INST_IRQ_BY_IDX(idx, 0, priority),                              \
		.irq_flags = DT_INST_IRQ_BY_IDX(idx, 0, flags),                                    \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(idx),                                       \
		.clock_subsys = (clock_control_subsys_t)DT_INST_CLOCKS_CELL(idx, offset),          \
		.use_iomux = DT_INST_PROP(idx, use_iomux),                                         \
		.dma_enabled = DT_INST_PROP(idx, dma_enabled),                                     \
		.dma_host = DT_INST_PROP(idx, dma_host),                                           \
		.dma_buf = SPI_DMA_BUF(idx),                                                       \
		SPI_DMA_CFG(idx),                                                                  \
		.cs_setup = DT_INST_PROP_OR(idx, cs_setup_time, 0),                                \
		.cs_hold = DT_INST_PROP_OR(idx, cs_hold_time, 0),                                  \
		.line_idle_low = DT_INST_PROP(idx, line_idle_low),                                 \
		.clock_source = SPI_CLK_SRC_DEFAULT,                                               \
	};                                                                                         \
                                                                                                   \
	SPI_DEVICE_DT_INST_DEFINE(idx, spi_esp32_init, NULL, &spi_data_##idx, &spi_config_##idx,   \
				  POST_KERNEL, CONFIG_SPI_INIT_PRIORITY, &spi_api);

DT_INST_FOREACH_STATUS_OKAY(ESP32_SPI_INIT)
