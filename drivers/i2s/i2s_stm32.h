/*
 * Copyright (c) 2018 STMicroelectronics
 * Copyright (c) 2026 Mario Paja
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_I2S_I2S_STM32_H_
#define ZEPHYR_DRIVERS_I2S_I2S_STM32_H_

#ifdef CONFIG_STM32_HAL2
#define STM32_I2S_DATA_FORMAT_16_BIT  LL_I2S_DATA_FORMAT_16_BIT
#define STM32_I2S_DATA_FORMAT_24_BIT  LL_I2S_DATA_FORMAT_24_BIT
#define STM32_I2S_DATA_FORMAT_32_BIT  LL_I2S_DATA_FORMAT_32_BIT
#define STM32_I2S_CLOCK_POLARITY_HIGH LL_I2S_CLOCK_POLARITY_HIGH
#define STM32_I2S_CLOCK_POLARITY_LOW  LL_I2S_CLOCK_POLARITY_LOW
#define STM32_SPI_UDR_REGISTER_PATTERN LL_SPI_UNDERRUN_CONFIG_REGISTER_PATTERN
#else /* CONFIG_STM32_HAL2 */
#define STM32_I2S_DATA_FORMAT_16_BIT  LL_I2S_DATAFORMAT_16B
#define STM32_I2S_DATA_FORMAT_24_BIT  LL_I2S_DATAFORMAT_24B
#define STM32_I2S_DATA_FORMAT_32_BIT  LL_I2S_DATAFORMAT_32B
#define STM32_I2S_CLOCK_POLARITY_HIGH LL_I2S_POLARITY_HIGH
#define STM32_I2S_CLOCK_POLARITY_LOW  LL_I2S_POLARITY_LOW
#define STM32_SPI_UDR_REGISTER_PATTERN LL_SPI_UDR_CONFIG_REGISTER_PATTERN
#endif /* CONFIG_STM32_HAL2 */

struct queue_item {
	void *mem_block;
	size_t size;
};

/* Device constant configuration parameters */
struct i2s_stm32_cfg {
	SPI_TypeDef *i2s;
	const struct stm32_pclken *pclken;
	size_t pclk_len;
	const struct pinctrl_dev_config *pcfg;
	void (*irq_config)(const struct device *dev);
	bool master_clk_sel: 1;
	bool ioswp: 1;
	bool full_duplex: 1;
};

struct i2s_stm32_stream {
	int32_t state;
	struct k_msgq *msgq;

	const struct device *dev_dma;
	uint32_t dma_channel;
	struct dma_config dma_cfg;
	uint8_t priority;
	bool src_addr_increment;
	bool dst_addr_increment;
	uint8_t fifo_threshold;
	bool tx_stop_for_drain;

	struct i2s_config cfg;
	void *mem_block;
	bool last_block;
	bool master;
	/*
	 * Full duplex only: the direction uses the shared peripheral. It streams, waits for its
	 * start, or ends the transfer of a dropped block.
	 */
	bool fd_in_use;
	/* Full duplex only: started while the other direction runs, waits for its idle transfer */
	bool fd_start_pending;
	/* Full duplex only: dropped block whose transfer still runs, and its memory slab */
	void *fd_dropped_block;
	struct k_mem_slab *fd_dropped_slab;
	/* Full duplex only: bytes of the transfer in flight, bytes since the last frame start */
	uint32_t fd_xfer_bytes;
	uint32_t fd_frame_offset;
	int (*stream_start)(struct i2s_stm32_stream *stream, const struct device *dev);
	void (*stream_disable)(struct i2s_stm32_stream *stream, const struct device *dev);
};

/* Device run time data */
struct i2s_stm32_data {
	struct i2s_stm32_stream rx;
	struct i2s_stm32_stream tx;
	/* Both directions are configured with the same clock, format and role */
	bool fd_configured;
	/* Stop the RX when the TX drain is done (DRAIN on I2S_DIR_BOTH) */
	bool rx_stop_after_tx_drain;
	/* The first direction of a joint start is armed, the peripheral is not enabled yet */
	bool fd_joint_start;
	/* The peripheral runs in full duplex mode, shared by both streams */
	bool fd_active;
	/* Bytes in one frame, and in one idle transfer, see i2s_stm32_fd_idle_dma_start() */
	uint32_t fd_frame_bytes;
	uint32_t fd_idle_bytes;
	/* A drop on I2S_DIR_BOTH stops both directions at once */
	bool fd_drop_both;
	/* DMA source and target of an idle direction, see i2s_stm32_fd_idle_dma_start() */
	uint32_t tx_idle_word;
	uint32_t rx_idle_word;
};

static inline uint32_t ll_i2s_is_enabled(SPI_TypeDef *i2s)
{
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_i2s) && !defined(CONFIG_STM32_HAL2)
	return LL_SPI_IsEnabled(i2s);
#else
	return LL_I2S_IsEnabled(i2s);
#endif
}

/* checks that DMA Tx packet is fully transmitted over the I2S */
static inline uint32_t ll_i2s_dma_busy(SPI_TypeDef *i2s)
{
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_i2s)
	return LL_SPI_IsActiveFlag_TXC(i2s) == 0;
#else
	/* the I2S Tx empty and busy flags are needed */
	return (!LL_SPI_IsActiveFlag_TXE(i2s) || LL_SPI_IsActiveFlag_BSY(i2s));
#endif
}

#endif	/* ZEPHYR_DRIVERS_I2S_I2S_STM32_H_ */
