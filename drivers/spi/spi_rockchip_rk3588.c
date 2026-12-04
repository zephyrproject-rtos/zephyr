/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT rockchip_rk3588_spi

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#ifdef CONFIG_PINCTRL
#include <zephyr/drivers/pinctrl.h>
#endif
#include <zephyr/drivers/reset.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(spi_rockchip, CONFIG_SPI_LOG_LEVEL);

#include "spi_context.h"
#include "spi_rtio.h"

#ifdef CONFIG_PINCTRL
#define PINCTRL_STATE_HIGH_SPEED PINCTRL_STATE_PRIV_START
#endif

#define RK_SPI_CTRLR0  0x000U
#define RK_SPI_CTRLR1  0x004U
#define RK_SPI_ENR     0x008U
#define RK_SPI_SER     0x00cU
#define RK_SPI_BAUDR   0x010U
#define RK_SPI_TXFTLR  0x014U
#define RK_SPI_RXFTLR  0x018U
#define RK_SPI_TXFLR   0x01cU
#define RK_SPI_RXFLR   0x020U
#define RK_SPI_SR      0x024U
#define RK_SPI_IMR     0x02cU
#define RK_SPI_ISR     0x030U
#define RK_SPI_RISR    0x034U
#define RK_SPI_ICR     0x038U
#define RK_SPI_DMACR   0x03cU
#define RK_SPI_DMATDLR 0x040U
#define RK_SPI_DMARDLR 0x044U
#define RK_SPI_VERSION 0x048U
#define RK_SPI_TXDR    0x400U
#define RK_SPI_RXDR    0x800U

#define RK_SPI_CR0_DFS_4BIT   0U
#define RK_SPI_CR0_DFS_8BIT   1U
#define RK_SPI_CR0_DFS_16BIT  2U
#define RK_SPI_CR0_CPHA       BIT(6)
#define RK_SPI_CR0_CPOL       BIT(7)
#define RK_SPI_CR0_CSM(n)     ((uint32_t)(n) << 8U)
#define RK_SPI_CR0_SSD_ONE    BIT(10)
#define RK_SPI_CR0_FBM_LSB    BIT(12)
#define RK_SPI_CR0_BHT_8BIT   BIT(13)
#define RK_SPI_CR0_FRF_SPI    (0U << 16U)
#define RK_SPI_CR0_XFM_TR     (0U << 18U)
#define RK_SPI_CR0_XFM_TO     (1U << 18U)
#define RK_SPI_CR0_XFM_RO     (2U << 18U)
#define RK_SPI_CR0_OPM_MASTER (0U << 20U)
#define RK_SPI_CR0_SOI(n)     (BIT(n) << 23U)
#define RK_SPI_CR0_RSD(n)     ((uint32_t)(n) << 14U)

#define RK_SPI_CR0_RSD_MAX 3U

#define RK_SPI_BAUDR_MIN 2U
#define RK_SPI_BAUDR_MAX 65534U

#define RK_SPI_SR_BUSY BIT(0)

#define RK_SPI_INT_TF_OVERFLOW  BIT(1)
#define RK_SPI_INT_RF_UNDERFLOW BIT(2)
#define RK_SPI_INT_RF_OVERFLOW  BIT(3)
#define RK_SPI_INT_RF_FULL      BIT(4)
#define RK_SPI_INT_ERRORS                                                                          \
	(RK_SPI_INT_TF_OVERFLOW | RK_SPI_INT_RF_UNDERFLOW | RK_SPI_INT_RF_OVERFLOW)

#define RK_SPI_ICR_ALL 0x0fU

#define RK_SPI_INPUT_RATE_HZ           200000000U
#define RK_SPI_MAX_SCLK_OUT_HZ         50000000U
#define RK_SPI_HIGH_SPEED_THRESHOLD_HZ 24000000U
#define RK_SPI_MAX_XFER_FRAMES         0xffffU
#define RK_SPI_MAX_NATIVE_CS           2U
#define RK_SPI_FALLBACK_FIFO_LEN       32U
#define RK_SPI_WAIT_US                 100000U
#define RK_SPI_ISR_BUSY_WAIT_US        20U

struct rk_spi_config {
	DEVICE_MMIO_ROM;
	const struct device *clk_dev;
	clock_control_subsys_t clk_id;
	const struct device *pclk_dev;
	clock_control_subsys_t pclk_id;
	struct reset_dt_spec reset;
	void (*irq_config_func)(const struct device *dev);
	uint8_t num_cs;
	uint8_t csm;
	uint8_t rx_sample_delay;
	uint8_t overrun_char;
#ifdef CONFIG_PINCTRL
	const struct pinctrl_dev_config *pcfg;
#endif
};

struct rk_spi_data {
	DEVICE_MMIO_RAM;
	struct spi_context ctx;
	struct k_spinlock lock;
#ifdef CONFIG_SPI_ASYNC
	const struct device *dev;
	struct k_work_delayable timeout_work;
#endif
	uint32_t input_rate;
	uint32_t speed_hz;
	uint32_t tx_left;
	uint32_t rx_left;
	uint32_t frames;
	uint8_t dfs;
	uint8_t fifo_len;
	bool transfer_active;
	bool native_cs_active;
	bool pinctrl_high_speed;
	uint16_t native_cs;
};

static void rk_spi_enable_chip(mm_reg_t base, bool enable)
{
	sys_write32(enable ? 1U : 0U, base + RK_SPI_ENR);
}

static void rk_spi_mask_irq(mm_reg_t base)
{
	sys_write32(0U, base + RK_SPI_IMR);
}

static void rk_spi_clear_irq(mm_reg_t base)
{
	sys_write32(RK_SPI_ICR_ALL, base + RK_SPI_ICR);
}

static int rk_spi_wait(mm_reg_t base, uint32_t mask, bool set, uint32_t timeout_us)
{
	for (uint32_t i = 0U; i < timeout_us; i++) {
		if (((sys_read32(base + RK_SPI_SR) & mask) != 0U) == set) {
			return 0;
		}
		k_busy_wait(1);
	}

	return -ETIMEDOUT;
}

static uint8_t rk_spi_fifo_len(mm_reg_t base)
{
	uint32_t txftlr;

	sys_write32(0xffffU, base + RK_SPI_TXFTLR);
	txftlr = sys_read32(base + RK_SPI_TXFTLR);
	sys_write32(0U, base + RK_SPI_TXFTLR);

	if (txftlr == 0U || txftlr == 0xffffU) {
		return RK_SPI_FALLBACK_FIFO_LEN;
	}

	return (uint8_t)(txftlr + 1U);
}

static uint32_t rk_spi_word_size(const struct spi_config *config)
{
	uint32_t word_size = SPI_WORD_SIZE_GET(config->operation);

	return word_size == 0U ? 8U : word_size;
}

static uint8_t rk_spi_dfs_bytes(uint32_t word_size)
{
	return word_size <= 8U ? 1U : 2U;
}

static size_t rk_spi_bufs_len(const struct spi_buf_set *set)
{
	size_t len = 0U;

	if (set != NULL) {
		for (size_t i = 0U; i < set->count; i++) {
			len += set->buffers[i].len;
		}
	}

	return len;
}

static int rk_spi_validate_bufs(const struct spi_buf_set *set, uint8_t dfs)
{
	if (set == NULL) {
		return 0;
	}

	for (size_t i = 0U; i < set->count; i++) {
		if ((set->buffers[i].len % dfs) != 0U) {
			return -EINVAL;
		}
	}

	return 0;
}

static int rk_spi_count_frames(const struct spi_buf_set *tx_bufs, const struct spi_buf_set *rx_bufs,
			       uint8_t dfs, uint32_t *frames)
{
	size_t tx_len = rk_spi_bufs_len(tx_bufs);
	size_t rx_len = rk_spi_bufs_len(rx_bufs);
	size_t len = MAX(tx_len, rx_len);

	if (rk_spi_validate_bufs(tx_bufs, dfs) != 0 || rk_spi_validate_bufs(rx_bufs, dfs) != 0) {
		return -EINVAL;
	}

	if (len == 0U) {
		*frames = 0U;
		return 0;
	}

	if ((len % dfs) != 0U) {
		return -EINVAL;
	}

	len /= dfs;
	if (len > RK_SPI_MAX_XFER_FRAMES) {
		return -EMSGSIZE;
	}

	*frames = (uint32_t)len;
	return 0;
}

static uint32_t rk_spi_read_tx(const struct device *dev)
{
	const struct rk_spi_config *cfg = dev->config;
	struct rk_spi_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	uint32_t value = (data->dfs == 1U)
				 ? (uint32_t)cfg->overrun_char
				 : (((uint32_t)cfg->overrun_char << 8U) | cfg->overrun_char);

	if (spi_context_tx_buf_on(ctx)) {
		if (data->dfs == 1U) {
			value = UNALIGNED_GET((const uint8_t *)ctx->tx_buf);
		} else {
			value = UNALIGNED_GET((const uint16_t *)ctx->tx_buf);
		}
	}

	spi_context_update_tx(ctx, data->dfs, 1U);
	return value;
}

static void rk_spi_write_rx(struct rk_spi_data *data, uint32_t value)
{
	struct spi_context *ctx = &data->ctx;

	if (spi_context_rx_buf_on(ctx)) {
		if (data->dfs == 1U) {
			UNALIGNED_PUT((uint8_t)value, (uint8_t *)ctx->rx_buf);
		} else {
			UNALIGNED_PUT((uint16_t)value, (uint16_t *)ctx->rx_buf);
		}
	}

	spi_context_update_rx(ctx, data->dfs, 1U);
}

static void rk_spi_writer(const struct device *dev)
{
	struct rk_spi_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t txflr = sys_read32(base + RK_SPI_TXFLR);
	uint32_t tx_free = (txflr < data->fifo_len) ? (data->fifo_len - txflr) : 0U;
	uint32_t words = MIN(data->tx_left, tx_free);

	data->tx_left -= words;

	while (words-- != 0U) {
		sys_write32(rk_spi_read_tx(dev), base + RK_SPI_TXDR);
	}
}

static void rk_spi_reader(const struct device *dev)
{
	struct rk_spi_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t words = MIN(sys_read32(base + RK_SPI_RXFLR), data->rx_left);
	uint32_t rx_left = data->rx_left - words;

	/*
	 * The RX threshold cannot be changed while the controller is enabled.
	 * Keep enough words in the FIFO so the final interrupt lands exactly
	 * when the remaining transfer length reaches the programmed threshold.
	 */
	if (rx_left != 0U) {
		uint32_t ftl = sys_read32(base + RK_SPI_RXFTLR) + 1U;

		if (rx_left < ftl) {
			rx_left = ftl;
			words = data->rx_left - rx_left;
		}
	}

	data->rx_left = rx_left;

	while (words-- != 0U) {
		rk_spi_write_rx(data, sys_read32(base + RK_SPI_RXDR));
	}
}

static void rk_spi_native_cs_control(const struct device *dev, bool on, bool force_off)
{
	struct rk_spi_data *data = dev->data;
	const struct spi_config *config = data->ctx.config;
	mm_reg_t base = DEVICE_MMIO_GET(dev);

	if (config == NULL || spi_cs_is_gpio(config)) {
		return;
	}

	if (on) {
		sys_write32(BIT(config->peripheral), base + RK_SPI_SER);
		data->native_cs_active = true;
		data->native_cs = config->peripheral;
		return;
	}

	if (!force_off && (config->operation & SPI_HOLD_ON_CS) != 0U) {
		return;
	}

	sys_write32(0U, base + RK_SPI_SER);
	data->native_cs_active = false;
}

static void rk_spi_cs_control(const struct device *dev, bool on, bool force_off)
{
	struct rk_spi_data *data = dev->data;

	if (data->ctx.config != NULL && spi_cs_is_gpio(data->ctx.config)) {
		if (force_off) {
			_spi_context_cs_control(&data->ctx, false, true);
		} else {
			spi_context_cs_control(&data->ctx, on);
		}
	} else {
		rk_spi_native_cs_control(dev, on, force_off);
	}
}

static void rk_spi_stop_hw(const struct device *dev, bool reset)
{
	const struct rk_spi_config *cfg = dev->config;
	mm_reg_t base = DEVICE_MMIO_GET(dev);

	rk_spi_enable_chip(base, false);
	rk_spi_mask_irq(base);
	rk_spi_clear_irq(base);
	sys_write32(0U, base + RK_SPI_DMACR);
	sys_write32(0U, base + RK_SPI_SER);

	if (reset) {
		(void)reset_line_toggle_dt(&cfg->reset);
	}
}

/* Stop hardware while holding data->lock; caller runs post-stop actions after unlock. */
static bool rk_spi_stop_active_locked(const struct device *dev, int status)
{
	struct rk_spi_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);

	if (!data->transfer_active) {
		return false;
	}

	data->transfer_active = false;
	rk_spi_mask_irq(base);

	if (status == 0) {
		uint32_t wait_us = k_is_in_isr() ? RK_SPI_ISR_BUSY_WAIT_US : RK_SPI_WAIT_US;

		(void)rk_spi_wait(base, RK_SPI_SR_BUSY, false, wait_us);
	}

	rk_spi_enable_chip(base, false);
	rk_spi_clear_irq(base);
	sys_write32(0U, base + RK_SPI_DMACR);

	return true;
}

static void rk_spi_complete_transfer(const struct device *dev, int status)
{
	const struct rk_spi_config *cfg = dev->config;
	struct rk_spi_data *data = dev->data;

#ifdef CONFIG_SPI_ASYNC
	if (status != -ETIMEDOUT) {
		(void)k_work_cancel_delayable(&data->timeout_work);
	}
#endif

	rk_spi_cs_control(dev, false, status != 0);

	if (status != 0) {
		(void)reset_line_toggle_dt(&cfg->reset);
	}

	spi_context_complete(&data->ctx, dev, status);
}

#ifdef CONFIG_SPI_ASYNC
static void rk_spi_timeout_work(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct rk_spi_data *data = CONTAINER_OF(dwork, struct rk_spi_data, timeout_work);
	const struct device *dev = data->dev;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	bool stopped = rk_spi_stop_active_locked(dev, -ETIMEDOUT);

	k_spin_unlock(&data->lock, key);

	if (stopped) {
		LOG_ERR("SPI transfer timeout");
		rk_spi_complete_transfer(dev, -ETIMEDOUT);
	}
}
#endif

static void rk_spi_isr(const struct device *dev)
{
	struct rk_spi_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	uint32_t pending;
	bool done = false;
	int status = 0;

	if (!data->transfer_active) {
		rk_spi_mask_irq(base);
		rk_spi_clear_irq(base);
		k_spin_unlock(&data->lock, key);
		return;
	}

	pending = sys_read32(base + RK_SPI_ISR);
	if ((pending & RK_SPI_INT_ERRORS) != 0U) {
		LOG_ERR("SPI interrupt error 0x%08x", pending);
		status = -EIO;
		done = rk_spi_stop_active_locked(dev, status);
		k_spin_unlock(&data->lock, key);
		if (done) {
			rk_spi_complete_transfer(dev, status);
		}
		return;
	}

	if (data->tx_left != 0U) {
		rk_spi_writer(dev);
	}

	rk_spi_reader(dev);

	if (data->rx_left == 0U) {
		done = rk_spi_stop_active_locked(dev, 0);
	} else {
		rk_spi_clear_irq(base);
	}

	k_spin_unlock(&data->lock, key);

	if (done) {
		rk_spi_complete_transfer(dev, 0);
	}
}

static uint32_t rk_spi_timeout_ms(struct rk_spi_data *data)
{
	uint64_t timeout_ms;

	if (data->speed_hz == 0U) {
		return CONFIG_SPI_COMPLETION_TIMEOUT_TOLERANCE;
	}

	timeout_ms = (uint64_t)data->ctx.max_count * (uint64_t)data->dfs * 8ULL * 1000ULL;
	timeout_ms = DIV_ROUND_UP(timeout_ms, data->speed_hz);
	timeout_ms += CONFIG_SPI_COMPLETION_TIMEOUT_TOLERANCE;

	return (uint32_t)MIN(timeout_ms, (uint64_t)UINT32_MAX);
}

#ifdef CONFIG_PINCTRL
static int rk_spi_select_pinctrl(const struct device *dev, uint32_t speed_hz)
{
	const struct rk_spi_config *cfg = dev->config;
	struct rk_spi_data *data = dev->data;
	bool high_speed = speed_hz > RK_SPI_HIGH_SPEED_THRESHOLD_HZ;
	int ret;

	if (high_speed == data->pinctrl_high_speed) {
		return 0;
	}

	if (high_speed) {
		ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_HIGH_SPEED);
		if (ret == 0 || ret == -ENOENT) {
			data->pinctrl_high_speed = ret == 0;
			return 0;
		}

		return ret;
	}

	ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret == 0) {
		data->pinctrl_high_speed = false;
	}
	return ret;
}
#else
static int rk_spi_select_pinctrl(const struct device *dev, uint32_t speed_hz)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(speed_hz);
	return 0;
}
#endif

static int rk_spi_configure(const struct device *dev, const struct spi_config *config,
			    const struct spi_buf_set *tx_bufs, const struct spi_buf_set *rx_bufs,
			    bool irq_mode, uint32_t *out_frames)
{
	const struct rk_spi_config *cfg = dev->config;
	struct rk_spi_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t word_size = rk_spi_word_size(config);
	uint32_t frames;
	uint32_t cr0 = RK_SPI_CR0_FRF_SPI | RK_SPI_CR0_BHT_8BIT | RK_SPI_CR0_SSD_ONE |
		       RK_SPI_CR0_OPM_MASTER | RK_SPI_CR0_RSD(cfg->rx_sample_delay);
	uint32_t clk_div;
	uint32_t target_hz;
	bool has_tx = rk_spi_bufs_len(tx_bufs) != 0U;
	bool has_rx = rk_spi_bufs_len(rx_bufs) != 0U;
	uint8_t dfs;
	int ret;

	if ((config->operation & SPI_OP_MODE_PERIPHERAL) != 0U ||
	    (config->operation & SPI_HALF_DUPLEX) != 0U ||
	    (config->operation & SPI_MODE_LOOP) != 0U || config->frequency == 0U) {
		return -ENOTSUP;
	}

	if ((config->operation & SPI_LINES_MASK) != SPI_LINES_SINGLE) {
		return -ENOTSUP;
	}

	if (word_size != 4U && word_size != 8U && word_size != 16U) {
		return -ENOTSUP;
	}

	if (!spi_cs_is_gpio(config) && config->peripheral >= cfg->num_cs) {
		return -EINVAL;
	}

	dfs = rk_spi_dfs_bytes(word_size);
	ret = rk_spi_count_frames(tx_bufs, rx_bufs, dfs, &frames);
	if (ret != 0) {
		return ret;
	}

	*out_frames = frames;
	if (frames == 0U) {
		data->ctx.config = config;
		data->dfs = dfs;
		data->frames = 0U;
		return 0;
	}

	if (word_size == 4U) {
		cr0 |= RK_SPI_CR0_DFS_4BIT;
	} else if (word_size == 8U) {
		cr0 |= RK_SPI_CR0_DFS_8BIT;
	} else {
		cr0 |= RK_SPI_CR0_DFS_16BIT;
	}

	cr0 |= RK_SPI_CR0_CSM(cfg->csm);

	if ((config->operation & SPI_MODE_CPHA) != 0U) {
		cr0 |= RK_SPI_CR0_CPHA;
	}
	if ((config->operation & SPI_MODE_CPOL) != 0U) {
		cr0 |= RK_SPI_CR0_CPOL;
	}
	if ((config->operation & SPI_TRANSFER_LSB) != 0U) {
		cr0 |= RK_SPI_CR0_FBM_LSB;
	}
	if ((config->operation & SPI_CS_ACTIVE_HIGH) != 0U && !spi_cs_is_gpio(config)) {
		cr0 |= RK_SPI_CR0_SOI(config->peripheral);
	}

	if (has_tx && has_rx) {
		cr0 |= RK_SPI_CR0_XFM_TR;
	} else if (has_rx) {
		cr0 |= RK_SPI_CR0_XFM_RO;
	} else {
		/*
		 * The controller has no TX-complete interrupt, only RX-full.
		 * In IRQ mode use transmit-and-receive and discard RX frames.
		 */
		cr0 |= irq_mode ? RK_SPI_CR0_XFM_TR : RK_SPI_CR0_XFM_TO;
	}

	target_hz = MIN(config->frequency, RK_SPI_MAX_SCLK_OUT_HZ);
	clk_div = 2U * DIV_ROUND_UP(data->input_rate, 2U * target_hz);
	clk_div = CLAMP(clk_div, RK_SPI_BAUDR_MIN, RK_SPI_BAUDR_MAX);

	ret = rk_spi_select_pinctrl(dev, target_hz);
	if (ret != 0) {
		return ret;
	}

	data->ctx.config = config;
	data->dfs = dfs;
	data->frames = frames;
	data->speed_hz = data->input_rate / clk_div;
	data->tx_left = has_tx ? frames : 0U;
	data->rx_left = (has_rx || (has_tx && irq_mode)) ? frames : 0U;

	rk_spi_enable_chip(base, false);
	rk_spi_mask_irq(base);
	rk_spi_clear_irq(base);
	sys_write32(0U, base + RK_SPI_DMACR);
	sys_write32(cr0, base + RK_SPI_CTRLR0);
	sys_write32(frames - 1U, base + RK_SPI_CTRLR1);
	sys_write32(clk_div, base + RK_SPI_BAUDR);

	if (frames < data->fifo_len) {
		sys_write32(frames - 1U, base + RK_SPI_RXFTLR);
	} else {
		sys_write32(data->fifo_len / 2U - 1U, base + RK_SPI_RXFTLR);
	}
	sys_write32(data->fifo_len / 2U - 1U, base + RK_SPI_DMATDLR);
	sys_write32(0U, base + RK_SPI_DMARDLR);

	LOG_DBG("freq req=%u actual=%u bpw=%u frames=%u div=%u irq=%d", config->frequency,
		data->speed_hz, word_size, frames, clk_div, irq_mode);

	return 0;
}

static int rk_spi_poll_transfer(const struct device *dev)
{
	struct rk_spi_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	k_timepoint_t timeout = sys_timepoint_calc(K_MSEC(rk_spi_timeout_ms(data)));
	int ret = 0;

	rk_spi_enable_chip(base, true);

	while (data->tx_left != 0U || data->rx_left != 0U) {
		if (data->tx_left != 0U) {
			rk_spi_writer(dev);
		}
		if (data->rx_left != 0U) {
			rk_spi_reader(dev);
		}
		if (sys_timepoint_expired(timeout)) {
			ret = -ETIMEDOUT;
			break;
		}
		k_busy_wait(1);
	}

	if (ret == 0) {
		ret = rk_spi_wait(base, RK_SPI_SR_BUSY, false, RK_SPI_WAIT_US);
	}

	rk_spi_enable_chip(base, false);
	return ret;
}

static void rk_spi_start_irq_transfer(const struct device *dev)
{
	struct rk_spi_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	k_spinlock_key_t key;

	spi_context_clear_completion(&data->ctx);

#ifdef CONFIG_SPI_ASYNC
	if (data->ctx.asynchronous) {
		k_work_schedule(&data->timeout_work, K_MSEC(rk_spi_timeout_ms(data)));
	}
#endif

	key = k_spin_lock(&data->lock);
	rk_spi_clear_irq(base);
	data->transfer_active = true;
	rk_spi_enable_chip(base, true);

	if (data->tx_left != 0U) {
		rk_spi_writer(dev);
	}

	sys_write32(RK_SPI_INT_RF_FULL | RK_SPI_INT_ERRORS, base + RK_SPI_IMR);
	k_spin_unlock(&data->lock, key);
}

static int rk_spi_transceive_common(const struct device *dev, const struct spi_config *config,
				    const struct spi_buf_set *tx_bufs,
				    const struct spi_buf_set *rx_bufs, bool asynchronous,
				    spi_callback_t callback, void *userdata)
{
	struct rk_spi_data *data = dev->data;
	bool poll_mode = !k_can_yield();
	uint32_t frames = 0U;
	int ret;

	spi_context_lock(&data->ctx, asynchronous, callback, userdata, config);

	if (data->native_cs_active && !spi_cs_is_gpio(config) &&
	    data->native_cs != config->peripheral) {
		ret = -EBUSY;
		goto out_release;
	}

#ifdef CONFIG_SPI_ASYNC
	if (poll_mode && asynchronous) {
		ret = -ENOTSUP;
		goto out_release;
	}
#endif

	ret = rk_spi_configure(dev, config, tx_bufs, rx_bufs, !poll_mode, &frames);
	if (ret != 0) {
		goto out_release;
	}

	/* Zero-length transfers are valid no-ops in the Zephyr SPI API. */
	if (frames == 0U) {
		if (asynchronous) {
			spi_context_complete(&data->ctx, dev, 0);
			return 0;
		}
		goto out_release;
	}

	spi_context_buffers_setup(&data->ctx, tx_bufs, rx_bufs, data->dfs);
	rk_spi_cs_control(dev, true, false);

	if (poll_mode) {
		ret = rk_spi_poll_transfer(dev);
		rk_spi_cs_control(dev, false, ret != 0);
		if (ret != 0) {
			rk_spi_stop_hw(dev, true);
		}
		goto out_release;
	}

	rk_spi_start_irq_transfer(dev);

	if (asynchronous) {
		/* ISR or timeout_work owns completion and lock release. */
		return 0;
	}

	ret = spi_context_wait_for_completion(&data->ctx);
	if (ret == -ETIMEDOUT) {
		k_spinlock_key_t key = k_spin_lock(&data->lock);
		bool stopped = rk_spi_stop_active_locked(dev, -ETIMEDOUT);

		k_spin_unlock(&data->lock, key);
		if (stopped) {
			const struct rk_spi_config *cfg = dev->config;

			LOG_ERR("SPI transfer timed out");
			rk_spi_cs_control(dev, false, true);
			(void)reset_line_toggle_dt(&cfg->reset);
		}
		spi_context_clear_completion(&data->ctx);
	}

out_release:
	spi_context_release(&data->ctx, ret);
	return ret;
}

static int rk_spi_transceive(const struct device *dev, const struct spi_config *config,
			     const struct spi_buf_set *tx_bufs, const struct spi_buf_set *rx_bufs)
{
	return rk_spi_transceive_common(dev, config, tx_bufs, rx_bufs, false, NULL, NULL);
}

#ifdef CONFIG_SPI_ASYNC
static int rk_spi_transceive_async(const struct device *dev, const struct spi_config *config,
				   const struct spi_buf_set *tx_bufs,
				   const struct spi_buf_set *rx_bufs, spi_callback_t callback,
				   void *userdata)
{
	return rk_spi_transceive_common(dev, config, tx_bufs, rx_bufs, true, callback, userdata);
}
#endif

static int rk_spi_release(const struct device *dev, const struct spi_config *config)
{
	struct rk_spi_data *data = dev->data;
	k_spinlock_key_t key;

	if (config != NULL && data->native_cs_active && data->native_cs != config->peripheral) {
		return 0;
	}

	key = k_spin_lock(&data->lock);
	data->transfer_active = false;
	rk_spi_stop_hw(dev, false);
	k_spin_unlock(&data->lock, key);
	rk_spi_cs_control(dev, false, true);
	spi_context_unlock_unconditionally(&data->ctx);

	return 0;
}

static DEVICE_API(spi, rk_spi_api) = {
	.transceive = rk_spi_transceive,
	.release = rk_spi_release,
#ifdef CONFIG_SPI_ASYNC
	.transceive_async = rk_spi_transceive_async,
#endif
#ifdef CONFIG_SPI_RTIO
	.iodev_submit = spi_rtio_iodev_default_submit,
#endif
};

static int rk_spi_init(const struct device *dev)
{
	const struct rk_spi_config *cfg = dev->config;
	struct rk_spi_data *data = dev->data;
	mm_reg_t base;
	int ret;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);
	base = DEVICE_MMIO_GET(dev);

	if (!device_is_ready(cfg->clk_dev) || !device_is_ready(cfg->pclk_dev) ||
	    !device_is_ready(cfg->reset.dev)) {
		return -ENODEV;
	}

#ifdef CONFIG_PINCTRL
	ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0 && ret != -ENOENT) {
		LOG_ERR("Failed to apply pinctrl state: %d", ret);
		return ret;
	}
	data->pinctrl_high_speed = false;
#endif

	ret = clock_control_on(cfg->pclk_dev, cfg->pclk_id);
	if (ret < 0) {
		return ret;
	}

	ret = clock_control_on(cfg->clk_dev, cfg->clk_id);
	if (ret < 0) {
		return ret;
	}

	ret = clock_control_set_rate(cfg->clk_dev, cfg->clk_id,
				     (clock_control_subsys_rate_t)(uintptr_t)RK_SPI_INPUT_RATE_HZ);
	if (ret < 0) {
		return ret;
	}

	ret = clock_control_get_rate(cfg->clk_dev, cfg->clk_id, &data->input_rate);
	if (ret < 0 || data->input_rate == 0U) {
		return ret < 0 ? ret : -EINVAL;
	}

	ret = reset_line_toggle_dt(&cfg->reset);
	if (ret < 0) {
		return ret;
	}

	ret = spi_context_cs_configure_all(&data->ctx);
	if (ret < 0) {
		return ret;
	}
	spi_context_unlock_unconditionally(&data->ctx);

#ifdef CONFIG_SPI_ASYNC
	data->dev = dev;
	k_work_init_delayable(&data->timeout_work, rk_spi_timeout_work);
#endif
	data->fifo_len = rk_spi_fifo_len(base);
	data->transfer_active = false;
	data->native_cs_active = false;

	rk_spi_stop_hw(dev, false);
	cfg->irq_config_func(dev);

	LOG_DBG("SPI input %u Hz, controller version 0x%08x, FIFO %u words", data->input_rate,
		sys_read32(base + RK_SPI_VERSION), data->fifo_len);

	return 0;
}

#ifdef CONFIG_PINCTRL
#define RK_SPI_PINCTRL_DEFINE(n) PINCTRL_DT_INST_DEFINE(n)
#define RK_SPI_PCFG(n)           .pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),
#else
#define RK_SPI_PINCTRL_DEFINE(n)
#define RK_SPI_PCFG(n)
#endif

#define RK_SPI_INIT(n)                                                                             \
	BUILD_ASSERT(DT_INST_PROP_OR(n, num_cs, 2) <= RK_SPI_MAX_NATIVE_CS,                        \
		     "RK3588 SPI supports at most 2 native chip selects");                         \
	RK_SPI_PINCTRL_DEFINE(n);                                                                  \
	static void rk_spi_irq_config_##n(const struct device *dev);                               \
	static const struct rk_spi_config rk_spi_cfg_##n = {                                       \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
		.clk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR_BY_NAME(n, spiclk)),                  \
		.clk_id = (clock_control_subsys_t)UINT_TO_POINTER(                                 \
			DT_INST_CLOCKS_CELL_BY_NAME(n, spiclk, clkid)),                            \
		.pclk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR_BY_NAME(n, apb_pclk)),               \
		.pclk_id = (clock_control_subsys_t)UINT_TO_POINTER(                                \
			DT_INST_CLOCKS_CELL_BY_NAME(n, apb_pclk, clkid)),                          \
		.reset = RESET_DT_SPEC_INST_GET(n),                                                \
		.irq_config_func = rk_spi_irq_config_##n,                                          \
		.num_cs = DT_INST_PROP_OR(n, num_cs, 2),                                           \
		.csm = MIN(DT_INST_PROP_OR(n, rockchip_csm, 0), 2),                                \
		.rx_sample_delay = (uint8_t)MIN(                                                   \
			((uint64_t)DT_INST_PROP_OR(n, rx_sample_delay_ns, 0) *                     \
			 RK_SPI_INPUT_RATE_HZ) /                                                   \
				1000000000ULL,                                                     \
			(uint64_t)RK_SPI_CR0_RSD_MAX),                                             \
		.overrun_char = DT_INST_PROP_OR(n, overrun_character, 0),                          \
		RK_SPI_PCFG(n)};                                                                   \
	static struct rk_spi_data rk_spi_data_##n = {                                              \
		SPI_CONTEXT_INIT_LOCK(rk_spi_data_##n, ctx),                                       \
		SPI_CONTEXT_INIT_SYNC(rk_spi_data_##n, ctx),                                       \
		SPI_CONTEXT_CS_GPIOS_INITIALIZE(DT_DRV_INST(n), ctx)};                             \
	SPI_DEVICE_DT_INST_DEFINE(n, rk_spi_init, NULL, &rk_spi_data_##n, &rk_spi_cfg_##n,         \
				  POST_KERNEL, CONFIG_SPI_INIT_PRIORITY, &rk_spi_api);             \
	static void rk_spi_irq_config_##n(const struct device *dev)                                \
	{                                                                                          \
		ARG_UNUSED(dev);                                                                   \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), rk_spi_isr,                 \
			    DEVICE_DT_INST_GET(n), DT_INST_IRQ(n, flags));                         \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}

DT_INST_FOREACH_STATUS_OKAY(RK_SPI_INIT)
