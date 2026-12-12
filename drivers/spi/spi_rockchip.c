/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT rockchip_rk3588_spi

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pinctrl.h>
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

#define PINCTRL_STATE_HIGH_SPEED PINCTRL_STATE_PRIV_START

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
#define RK_SPI_CR0_CSM_KEEP   (0U << 8U)
#define RK_SPI_CR0_SSD_ONE    BIT(10)
#define RK_SPI_CR0_FBM_LSB    BIT(12)
#define RK_SPI_CR0_BHT_8BIT   BIT(13)
#define RK_SPI_CR0_FRF_SPI    (0U << 16U)
#define RK_SPI_CR0_XFM_TR     (0U << 18U)
#define RK_SPI_CR0_XFM_TO     (1U << 18U)
#define RK_SPI_CR0_XFM_RO     (2U << 18U)
#define RK_SPI_CR0_OPM_MASTER    (0U << 20U)
#define RK_SPI_CR0_SOI_MASK(m)   ((uint32_t)(m) << 23U)
#define RK_SPI_CR0_RSD(n)        ((uint32_t)(n) << 14U)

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
#define RK_SPI_BUSY_WAIT_US        20U
#define RK_SPI_PIO_IRQ_OVERHEAD_US     20U

struct rk_spi_config {
	DEVICE_MMIO_ROM;
	const struct device *clk_dev;
	clock_control_subsys_t clk_id;
	const struct device *pclk_dev;
	clock_control_subsys_t pclk_id;
	struct reset_dt_spec reset;
	void (*irq_config_func)(const struct device *dev);
	uint8_t num_cs;
	uint8_t dt_native_cs_mask;
	uint8_t dt_native_cs_active_high_mask;
	uint32_t rx_sample_delay_ns;
	uint8_t overrun_char;
	const struct pinctrl_dev_config *pcfg;
};

/* Protected by lock. IDLE may still retain a bus lock or an asserted CS.
 * OWNED covers setup, polling and explicit release. Only IRQ may touch the
 * FIFOs in the ISR. IRQ completion and timeout compete to enter FINISHING.
 */
enum rk_spi_state {
	RK_SPI_IDLE,
	RK_SPI_OWNED,
	RK_SPI_IRQ,
	RK_SPI_FINISHING,
};

#ifdef CONFIG_SPI_ASYNC
struct rk_spi_async {
	K_KERNEL_STACK_MEMBER(stack, CONFIG_SPI_ROCKCHIP_ASYNC_STACK_SIZE);
	struct k_thread thread;
	struct k_sem start;
	k_timepoint_t deadline;
	bool acquired_lock;
};
#endif

struct rk_spi_data {
	DEVICE_MMIO_RAM;
	struct spi_context ctx;
	struct k_spinlock lock;
	enum rk_spi_state state;
	const struct spi_config *lock_owner;
	const struct spi_config *cs_owner;
#ifdef CONFIG_GPIO
	const struct device *held_gpio_port;
	gpio_pin_t held_gpio_pin;
#endif
#ifdef CONFIG_SPI_ASYNC
	struct rk_spi_async *async;
#endif
	uint32_t input_rate;
	uint32_t speed_hz;
	uint32_t tx_left;
	uint32_t rx_left;
	uint32_t frames;
	uint8_t dfs;
	uint8_t fifo_len;
	uint8_t rx_sample_delay;
	uint8_t native_cs_used_mask;
	uint8_t native_cs_active_high_mask;
	uint8_t gpio_cs_ser_mask;
	bool native_cs_active;
	bool gpio_cs_active;
	bool pinctrl_high_speed;
	bool pinctrl_no_high_speed;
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

static int rk_spi_count_frames(const struct spi_buf_set *set, uint8_t dfs, uint32_t *frames)
{
	*frames = 0U;
	if (set == NULL) {
		return 0;
	}

	for (size_t i = 0U; i < set->count; i++) {
		size_t len = set->buffers[i].len;

		if (len % dfs != 0U) {
			return -EINVAL;
		}
		if (len / dfs > RK_SPI_MAX_XFER_FRAMES - *frames) {
			return -EMSGSIZE;
		}
		*frames += len / dfs;
	}

	return 0;
}

static uint32_t rk_spi_read_tx(const struct device *dev)
{
	const struct rk_spi_config *cfg = dev->config;
	struct rk_spi_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	uint32_t value = 0U;

	if (spi_context_tx_buf_on(ctx)) {
		if (data->dfs == 1U) {
			value = UNALIGNED_GET((const uint8_t *)ctx->tx_buf);
		} else {
			value = UNALIGNED_GET((const uint16_t *)ctx->tx_buf);
		}
	} else if (!spi_context_tx_on(ctx)) {
		value = (data->dfs == 1U)
				? (uint32_t)cfg->overrun_char
				: (((uint32_t)cfg->overrun_char << 8U) | cfg->overrun_char);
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

	/*
	 * When RX is active, keep total in-flight frames (rx_left - tx_left)
	 * strictly below the RX FIFO depth (fifo_len - 1). On RK3588 SPI
	 * hardware, filling the 64th RX FIFO entry asserts RF_OVERFLOW even
	 * when no extra frame was transmitted, so capping in-flight frames at
	 * fifo_len - 1 prevents RF_OVERFLOW at any SCLK rate or IRQ latency.
	 */
	if (data->rx_left != 0U) {
		uint32_t max_in_flight = data->fifo_len - 1U;
		uint32_t in_flight =
			(data->rx_left > data->tx_left) ? (data->rx_left - data->tx_left) : 0U;
		uint32_t rx_room =
			(in_flight < max_in_flight) ? (max_in_flight - in_flight) : 0U;

		words = MIN(words, rx_room);
	}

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

static bool rk_spi_cs_conflicts(const struct rk_spi_data *data, const struct spi_config *config)
{
	/* A second phase (e.g. RK806 read) may use another config on the same line. */
	if (data->native_cs_active) {
		bool active_high = (data->native_cs_active_high_mask & BIT(data->native_cs)) != 0U;

		return spi_cs_is_gpio(config) || data->native_cs != config->peripheral ||
		       active_high != ((config->operation & SPI_CS_ACTIVE_HIGH) != 0U);
	}

#ifdef CONFIG_GPIO
	if (data->gpio_cs_active) {
		return !spi_cs_is_gpio(config) || data->held_gpio_port != config->cs.gpio.port ||
		       data->held_gpio_pin != config->cs.gpio.pin;
	}
#endif

	return false;
}

static int rk_spi_native_cs_control(const struct device *dev, const struct spi_config *config,
				    bool on, bool force_off)
{
	struct rk_spi_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);

	if (config == NULL || spi_cs_is_gpio(config)) {
		return 0;
	}

	if (on) {
		sys_write32(BIT(config->peripheral), base + RK_SPI_SER);
		data->cs_owner = config;
		data->native_cs_active = true;
		data->native_cs = config->peripheral;
		return 0;
	}

	if (!force_off && (config->operation & SPI_HOLD_ON_CS) != 0U) {
		return 0;
	}

	sys_write32(0U, base + RK_SPI_SER);
	data->cs_owner = NULL;
	data->native_cs_active = false;
	return 0;
}

static int rk_spi_cs_control(const struct device *dev, const struct spi_config *config, bool on,
			     bool force_off)
{
	if (config == NULL) {
		return 0;
	}

	if (spi_cs_is_gpio(config)) {
#ifdef CONFIG_GPIO
		struct rk_spi_data *data = dev->data;
		mm_reg_t base = DEVICE_MMIO_GET(dev);
		int ret;

		/*
		 * RK3588 SPI master hardware gates SCLK generation on SER, so
		 * an unused native chip-select bit must be set during active
		 * transfers even when a GPIO chip select is used.
		 */
		if (on) {
			ret = gpio_pin_set_dt(&config->cs.gpio, 1);
			if (ret != 0) {
				return ret;
			}
			if (config->cs.delay != 0U) {
				k_busy_wait(config->cs.delay);
			}
			sys_write32(data->gpio_cs_ser_mask, base + RK_SPI_SER);
			data->cs_owner = config;
			data->gpio_cs_active = true;
			data->held_gpio_port = config->cs.gpio.port;
			data->held_gpio_pin = config->cs.gpio.pin;
			return 0;
		}

		sys_write32(0U, base + RK_SPI_SER);
		if (!force_off && (config->operation & SPI_HOLD_ON_CS) != 0U) {
			return 0;
		}

		if (config->cs.delay != 0U) {
			k_busy_wait(config->cs.delay);
		}
		ret = gpio_pin_set_dt(&config->cs.gpio, 0);
		if (ret == 0) {
			data->cs_owner = NULL;
			data->gpio_cs_active = false;
		}
		return ret;
#else
		return -ENOTSUP;
#endif
	}

	return rk_spi_native_cs_control(dev, config, on, force_off);
}

static void rk_spi_reset_hw(const struct device *dev)
{
	const struct rk_spi_config *cfg = dev->config;
	struct rk_spi_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	int ret;

	ret = reset_line_toggle_dt(&cfg->reset);
	if (ret != 0) {
		LOG_ERR("Failed to reset SPI controller: %d", ret);
	}
	if (data->native_cs_active_high_mask != 0U) {
		sys_write32(RK_SPI_CR0_SOI_MASK(data->native_cs_active_high_mask),
			    base + RK_SPI_CTRLR0);
	}
}

static void rk_spi_stop_hw(const struct device *dev, bool reset)
{
	mm_reg_t base = DEVICE_MMIO_GET(dev);

	rk_spi_enable_chip(base, false);
	rk_spi_mask_irq(base);
	rk_spi_clear_irq(base);
	sys_write32(0U, base + RK_SPI_DMACR);
	sys_write32(0U, base + RK_SPI_SER);

	if (reset) {
		rk_spi_reset_hw(dev);
	}
}

static int rk_spi_finish_hw_wait_busy(const struct device *dev)
{
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	int ret = rk_spi_wait(base, RK_SPI_SR_BUSY, false, RK_SPI_BUSY_WAIT_US);

	if (ret != 0) {
		k_timepoint_t end = sys_timepoint_calc(K_USEC(RK_SPI_WAIT_US));

		ret = 0;
		while ((sys_read32(base + RK_SPI_SR) & RK_SPI_SR_BUSY) != 0U) {
			if (sys_timepoint_expired(end)) {
				ret = -ETIMEDOUT;
				break;
			}
			if (IS_ENABLED(CONFIG_MULTITHREADING) && k_can_yield()) {
				k_usleep(10);
			} else {
				k_busy_wait(1);
			}
		}
	}

	rk_spi_enable_chip(base, false);
	rk_spi_clear_irq(base);
	sys_write32(0U, base + RK_SPI_DMACR);

	if (ret != 0) {
		LOG_ERR("SPI controller remained busy at transfer end");
	}

	return ret;
}

/* Stop hardware immediately on error/timeout while holding data->lock. */
static bool rk_spi_abort_active_locked(const struct device *dev)
{
	struct rk_spi_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);

	if (data->state != RK_SPI_IRQ) {
		return false;
	}

	data->state = RK_SPI_FINISHING;
	rk_spi_mask_irq(base);
	rk_spi_enable_chip(base, false);
	rk_spi_clear_irq(base);
	sys_write32(0U, base + RK_SPI_DMACR);

	return true;
}

static void rk_spi_finish_ownership(struct rk_spi_data *data, bool unlock)
{
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	data->state = RK_SPI_IDLE;
#ifdef CONFIG_SPI_ASYNC
	data->ctx.callback = NULL;
	data->ctx.callback_data = NULL;
#endif
	if (unlock) {
		data->lock_owner = NULL;
		data->ctx.config = NULL;
	}
	k_spin_unlock(&data->lock, key);

#ifdef CONFIG_MULTITHREADING
	if (unlock) {
		k_sem_give(&data->ctx.lock);
	}
#endif
}

/* An error on a continuation must not drop a lock retained by an earlier call. */
static void rk_spi_release_ownership(const struct device *dev, const struct spi_config *config,
				     bool acquired_lock, int status)
{
	bool unlock = status < 0 ? acquired_lock : (config->operation & SPI_LOCK_ON) == 0U;

	rk_spi_finish_ownership(dev->data, unlock);
}

#ifdef CONFIG_SPI_ASYNC
static void rk_spi_complete_async(const struct device *dev, int status)
{
	struct rk_spi_data *data = dev->data;
	spi_callback_t cb = data->ctx.callback;
	void *userdata = data->ctx.callback_data;

	/* Releasing ownership can immediately start another transfer on a different CPU. */
	rk_spi_release_ownership(dev, data->ctx.config, data->async->acquired_lock, status);
	if (cb != NULL) {
		cb(dev, status, userdata);
	}
}
#endif

static void rk_spi_signal_complete(struct rk_spi_data *data, int status)
{
	data->ctx.sync_status = status;
#ifdef CONFIG_MULTITHREADING
	k_sem_give(&data->ctx.sync);
#else
	atomic_set(&data->ctx.ready, 1);
#endif
}

static void rk_spi_isr(const struct device *dev)
{
	struct rk_spi_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	uint32_t pending;
	int status = 0;

	if (data->state != RK_SPI_IRQ) {
		k_spin_unlock(&data->lock, key);
		return;
	}

	pending = sys_read32(base + RK_SPI_ISR);
	if ((pending & RK_SPI_INT_ERRORS) != 0U) {
		status = -EIO;
		(void)rk_spi_abort_active_locked(dev);
	} else {
		rk_spi_reader(dev);
		if (data->tx_left != 0U) {
			rk_spi_writer(dev);
		}
		if (data->rx_left != 0U) {
			rk_spi_clear_irq(base);
			k_spin_unlock(&data->lock, key);
			return;
		}

		data->state = RK_SPI_FINISHING;
		rk_spi_mask_irq(base);
		rk_spi_clear_irq(base);
	}

	/* Publish the result before a racing timeout can observe an inactive transfer. */
	rk_spi_signal_complete(data, status);
	k_spin_unlock(&data->lock, key);
}

static uint32_t rk_spi_timeout_ms(struct rk_spi_data *data)
{
	uint64_t bits;
	uint64_t irqs;
	uint64_t pio_ms;
	uint64_t timeout_ms;
	uint32_t chunk;

	if (data->speed_hz == 0U || data->ctx.config == NULL) {
		return CONFIG_SPI_COMPLETION_TIMEOUT_TOLERANCE;
	}

	bits = (uint64_t)data->frames * rk_spi_word_size(data->ctx.config);
	timeout_ms = DIV_ROUND_UP(bits * MSEC_PER_SEC, data->speed_hz);

	chunk = MAX((uint32_t)data->fifo_len / 2U, 1U);
	irqs = DIV_ROUND_UP((uint64_t)data->frames, chunk);
	pio_ms = DIV_ROUND_UP(irqs * RK_SPI_PIO_IRQ_OVERHEAD_US, USEC_PER_MSEC);

	timeout_ms += pio_ms + CONFIG_SPI_COMPLETION_TIMEOUT_TOLERANCE;

	return (uint32_t)MIN(timeout_ms, (uint64_t)UINT32_MAX);
}

static int rk_spi_wait_for_completion(const struct device *dev, k_timepoint_t deadline)
{
	struct rk_spi_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	k_spinlock_key_t key;
	int status;

#ifdef CONFIG_MULTITHREADING
	if (k_sem_take(&ctx->sync, sys_timepoint_timeout(deadline)) == 0) {
		return ctx->sync_status;
	}
#else
	do {
		if (atomic_cas(&ctx->ready, 1, 0)) {
			return ctx->sync_status;
		}
		k_busy_wait(1);
	} while (!sys_timepoint_expired(deadline));
#endif

	/* If the ISR won, its signal is already posted and the next start clears it. */
	key = k_spin_lock(&data->lock);
	status = rk_spi_abort_active_locked(dev) ? -ETIMEDOUT : ctx->sync_status;
	k_spin_unlock(&data->lock, key);
	return status;
}

static int rk_spi_finish_transfer(const struct device *dev, int status)
{
	struct rk_spi_data *data = dev->data;
	int cs_ret;

	if (status != 0) {
		rk_spi_stop_hw(dev, true);
	}
	cs_ret = rk_spi_cs_control(dev, data->ctx.config, false, status != 0);

	return status != 0 ? status : cs_ret;
}

static int rk_spi_finish_irq_transfer(const struct device *dev, k_timepoint_t deadline)
{
	int status = rk_spi_wait_for_completion(dev, deadline);

	if (status == 0) {
		status = rk_spi_finish_hw_wait_busy(dev);
	}

	return rk_spi_finish_transfer(dev, status);
}

#ifdef CONFIG_SPI_ASYNC
/* Each controller has one outstanding request. Wait independently of the system
 * workqueue, which may itself be blocked waiting for this bus.
 */
static void rk_spi_async_thread(void *arg, void *unused1, void *unused2)
{
	const struct device *dev = arg;
	struct rk_spi_data *data = dev->data;
	int status;

	ARG_UNUSED(unused1);
	ARG_UNUSED(unused2);

	while (true) {
		k_sem_take(&data->async->start, K_FOREVER);
		status = rk_spi_finish_irq_transfer(dev, data->async->deadline);
		rk_spi_complete_async(dev, status);
	}
}
#endif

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
		if (data->pinctrl_no_high_speed) {
			return 0;
		}
		ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_HIGH_SPEED);
		if (ret == 0) {
			data->pinctrl_high_speed = true;
			return 0;
		}
		if (ret == -ENOENT) {
			data->pinctrl_no_high_speed = true;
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

struct rk_spi_transfer {
	uint32_t cr0;
	uint32_t clk_div;
	uint32_t speed_hz;
	uint32_t frames;
	uint8_t dfs;
	uint8_t gpio_ser_mask;
	uint8_t soi_mask;
	bool rx_only;
	bool receive;
};

static int rk_spi_prepare_cs(const struct device *dev, const struct spi_config *config,
			     struct rk_spi_transfer *xfer)
{
	const struct rk_spi_config *cfg = dev->config;
	const struct rk_spi_data *data = dev->data;

	xfer->soi_mask = data->native_cs_active_high_mask;
	if (spi_cs_is_gpio(config)) {
#ifdef CONFIG_GPIO
		uint8_t avail =
			(uint8_t)(BIT_MASK(RK_SPI_MAX_NATIVE_CS) & ~data->native_cs_used_mask);

		if (!gpio_is_ready_dt(&config->cs.gpio)) {
			return -ENODEV;
		}
		if (avail == 0U) {
			return -ENOTSUP;
		}

		/* Prefer the matching SER bit, otherwise use the first free one. */
		if (config->peripheral < RK_SPI_MAX_NATIVE_CS &&
		    (avail & BIT(config->peripheral)) != 0U) {
			xfer->gpio_ser_mask = (uint8_t)BIT(config->peripheral);
		} else {
			xfer->gpio_ser_mask = (uint8_t)BIT(find_lsb_set(avail) - 1U);
		}
		return 0;
#else
		return -ENOTSUP;
#endif
	}

	if (config->peripheral >= cfg->num_cs) {
		return -EINVAL;
	}
	/* Native CS has one SCLK cycle of setup and no programmable hold delay. */
	if (config->cs.hold_ns != 0U ||
	    (uint64_t)config->cs.setup_ns * xfer->speed_hz > (uint64_t)NSEC_PER_SEC) {
		return -ENOTSUP;
	}

	if ((config->operation & SPI_CS_ACTIVE_HIGH) != 0U) {
		xfer->soi_mask |= (uint8_t)BIT(config->peripheral);
	} else {
		xfer->soi_mask &= (uint8_t)~BIT(config->peripheral);
	}

	return 0;
}

static int rk_spi_prepare_format(const struct rk_spi_data *data, const struct spi_config *config,
				 struct rk_spi_transfer *xfer)
{
	uint32_t word_size = rk_spi_word_size(config);
	uint32_t target_hz;
	uint32_t clk_div;
	uint32_t cr0 = RK_SPI_CR0_FRF_SPI | RK_SPI_CR0_BHT_8BIT | RK_SPI_CR0_CSM_KEEP |
		       RK_SPI_CR0_SSD_ONE | RK_SPI_CR0_OPM_MASTER |
		       RK_SPI_CR0_RSD(data->rx_sample_delay);

	if ((config->operation & SPI_OP_MODE_PERIPHERAL) != 0U ||
	    (config->operation & SPI_HALF_DUPLEX) != 0U ||
	    (config->operation & SPI_MODE_LOOP) != 0U ||
	    (config->operation & SPI_FRAME_FORMAT_TI) != 0U || config->frequency == 0U ||
	    config->word_delay != 0U) {
		return -ENOTSUP;
	}

	if ((config->operation & SPI_LINES_MASK) != SPI_LINES_SINGLE) {
		return -ENOTSUP;
	}

	switch (word_size) {
	case 4U:
		cr0 |= RK_SPI_CR0_DFS_4BIT;
		break;
	case 8U:
		cr0 |= RK_SPI_CR0_DFS_8BIT;
		break;
	case 16U:
		cr0 |= RK_SPI_CR0_DFS_16BIT;
		break;
	default:
		return -ENOTSUP;
	}

	if ((config->operation & SPI_MODE_CPHA) != 0U) {
		cr0 |= RK_SPI_CR0_CPHA;
	}
	if ((config->operation & SPI_MODE_CPOL) != 0U) {
		cr0 |= RK_SPI_CR0_CPOL;
	}
	if ((config->operation & SPI_TRANSFER_LSB) != 0U) {
		cr0 |= RK_SPI_CR0_FBM_LSB;
	}

	target_hz = MIN(config->frequency, RK_SPI_MAX_SCLK_OUT_HZ);
	clk_div = 2U * DIV_ROUND_UP(data->input_rate, 2U * target_hz);
	if (clk_div > RK_SPI_BAUDR_MAX) {
		return -EINVAL;
	}

	xfer->clk_div = MAX(clk_div, RK_SPI_BAUDR_MIN);
	xfer->speed_hz = data->input_rate / xfer->clk_div;
	xfer->dfs = rk_spi_dfs_bytes(word_size);
	xfer->cr0 = cr0;
	return 0;
}

/* Validate the whole request before changing pinctrl, controller or shared state. */
static int rk_spi_prepare_transfer(const struct device *dev, const struct spi_config *config,
				    const struct spi_buf_set *tx_bufs,
				    const struct spi_buf_set *rx_bufs, bool irq_mode,
				    struct rk_spi_transfer *xfer)
{
	const struct rk_spi_config *cfg = dev->config;
	uint32_t tx_frames;
	uint32_t rx_frames;
	int ret;

	ret = rk_spi_prepare_format(dev->data, config, xfer);
	if (ret != 0) {
		return ret;
	}
	ret = rk_spi_prepare_cs(dev, config, xfer);
	if (ret != 0) {
		return ret;
	}
	ret = rk_spi_count_frames(tx_bufs, xfer->dfs, &tx_frames);
	if (ret != 0) {
		return ret;
	}
	ret = rk_spi_count_frames(rx_bufs, xfer->dfs, &rx_frames);
	if (ret != 0) {
		return ret;
	}

	xfer->frames = MAX(tx_frames, rx_frames);
	xfer->rx_only = tx_frames == 0U && rx_frames != 0U && cfg->overrun_char == 0U;
	xfer->receive = rx_frames != 0U || irq_mode;
	xfer->cr0 |= RK_SPI_CR0_SOI_MASK(xfer->soi_mask);
	if (xfer->rx_only) {
		/* Leave MOSI undriven when reading a shared data line (e.g. RK806). */
		xfer->cr0 |= RK_SPI_CR0_XFM_RO;
	} else if (xfer->receive) {
		/* TX-only IRQ transfers also use RX-full to count completed frames. */
		xfer->cr0 |= RK_SPI_CR0_XFM_TR;
	} else {
		xfer->cr0 |= RK_SPI_CR0_XFM_TO;
	}
	return 0;
}

static int rk_spi_apply_config(const struct device *dev, const struct spi_config *config,
			       const struct rk_spi_transfer *xfer)
{
	struct rk_spi_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t frames = xfer->frames;
	int ret;

	ret = rk_spi_select_pinctrl(dev, xfer->speed_hz);
	if (ret != 0) {
		return ret;
	}

	if (spi_cs_is_gpio(config)) {
		data->gpio_cs_ser_mask = xfer->gpio_ser_mask;
	} else {
		data->native_cs_used_mask |= (uint8_t)BIT(config->peripheral);
		data->native_cs_active_high_mask = xfer->soi_mask;
	}
	data->ctx.config = config;
	data->dfs = xfer->dfs;
	data->frames = frames;
	data->speed_hz = xfer->speed_hz;
	data->tx_left = xfer->rx_only ? 0U : frames;
	data->rx_left = xfer->receive ? frames : 0U;

	rk_spi_enable_chip(base, false);
	rk_spi_mask_irq(base);
	rk_spi_clear_irq(base);
	sys_write32(0U, base + RK_SPI_DMACR);
	sys_write32(xfer->cr0, base + RK_SPI_CTRLR0);
	sys_write32(frames - 1U, base + RK_SPI_CTRLR1);
	sys_write32(xfer->clk_div, base + RK_SPI_BAUDR);

	if (frames < data->fifo_len) {
		sys_write32(frames - 1U, base + RK_SPI_RXFTLR);
	} else {
		sys_write32(data->fifo_len / 2U - 1U, base + RK_SPI_RXFTLR);
	}
	sys_write32(data->fifo_len / 2U - 1U, base + RK_SPI_DMATDLR);
	sys_write32(0U, base + RK_SPI_DMARDLR);

	LOG_DBG("freq req=%u actual=%u bpw=%u frames=%u div=%u", config->frequency,
		data->speed_hz, rk_spi_word_size(config), frames, xfer->clk_div);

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
		if ((sys_read32(base + RK_SPI_RISR) & RK_SPI_INT_ERRORS) != 0U) {
			ret = -EIO;
			break;
		}
		if (data->rx_left != 0U) {
			rk_spi_reader(dev);
		}
		if (data->tx_left != 0U) {
			rk_spi_writer(dev);
		}
		if (sys_timepoint_expired(timeout)) {
			ret = -ETIMEDOUT;
			break;
		}
		k_busy_wait(1);
	}

	while (ret == 0 && (sys_read32(base + RK_SPI_SR) & RK_SPI_SR_BUSY) != 0U) {
		if (sys_timepoint_expired(timeout)) {
			ret = -ETIMEDOUT;
			break;
		}
		k_busy_wait(1);
	}

	if (ret == 0 && (sys_read32(base + RK_SPI_RISR) & RK_SPI_INT_ERRORS) != 0U) {
		ret = -EIO;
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

	key = k_spin_lock(&data->lock);
	rk_spi_clear_irq(base);
	data->state = RK_SPI_IRQ;
	rk_spi_enable_chip(base, true);

	if (data->tx_left != 0U) {
		rk_spi_writer(dev);
	}

	sys_write32(RK_SPI_INT_RF_FULL | RK_SPI_INT_ERRORS, base + RK_SPI_IMR);
	k_spin_unlock(&data->lock, key);
}

static bool rk_spi_can_use_irq(void)
{
	if (IS_ENABLED(CONFIG_MULTITHREADING)) {
		return k_can_yield();
	}

	return !(k_is_pre_kernel() || k_is_in_isr() || !arch_cpu_irqs_are_enabled());
}

/* ctx.lock serializes bus users. Track ownership separately for nonblocking
 * polling, LOCK_ON continuations and HOLD_ON_CS without LOCK_ON.
 */
static int rk_spi_acquire(const struct device *dev, const struct spi_config *config,
			  bool no_wait, bool *acquired_lock)
{
	struct rk_spi_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	bool already_owner = data->lock_owner == config &&
			     (config->operation & SPI_LOCK_ON) != 0U;

	if (already_owner) {
		if (data->state != RK_SPI_IDLE) {
			k_spin_unlock(&data->lock, key);
			return -EBUSY;
		}
		data->state = RK_SPI_OWNED;
		k_spin_unlock(&data->lock, key);
		*acquired_lock = false;
		return 0;
	}

#ifdef CONFIG_MULTITHREADING
	k_spin_unlock(&data->lock, key);

#ifdef CONFIG_SPI_ASYNC
	/* A callback must not wait for another transfer that needs this thread. */
	if (k_current_get() == &data->async->thread) {
		no_wait = true;
	}
#endif
	if (k_sem_take(&data->ctx.lock, no_wait ? K_NO_WAIT : K_FOREVER) != 0) {
		return -EBUSY;
	}

	key = k_spin_lock(&data->lock);
#else
	ARG_UNUSED(no_wait);

	if (data->lock_owner != NULL) {
		k_spin_unlock(&data->lock, key);
		return -EBUSY;
	}
#endif
	data->lock_owner = config;
	data->state = RK_SPI_OWNED;
	k_spin_unlock(&data->lock, key);

	*acquired_lock = true;
	return 0;
}

static int rk_spi_transceive_common(const struct device *dev, const struct spi_config *config,
				    const struct spi_buf_set *tx_bufs,
				    const struct spi_buf_set *rx_bufs, bool asynchronous,
				    spi_callback_t callback, void *userdata)
{
	struct rk_spi_data *data = dev->data;
	bool poll_mode = !rk_spi_can_use_irq();
	bool acquired_lock = false;
	struct rk_spi_transfer xfer = {0};
	k_timepoint_t deadline;
	int ret;

#ifdef CONFIG_SPI_ASYNC
	if (poll_mode && asynchronous) {
		return -ENOTSUP;
	}
#else
	ARG_UNUSED(asynchronous);
	ARG_UNUSED(callback);
	ARG_UNUSED(userdata);
#endif

	ret = rk_spi_acquire(dev, config, poll_mode, &acquired_lock);
	if (ret != 0) {
		return ret;
	}

#ifdef CONFIG_SPI_ASYNC
	data->ctx.callback = callback;
	data->ctx.callback_data = userdata;
	data->async->acquired_lock = acquired_lock;
#endif

	if (rk_spi_cs_conflicts(data, config)) {
		ret = -EBUSY;
		goto out_release;
	}

	ret = rk_spi_prepare_transfer(dev, config, tx_bufs, rx_bufs, !poll_mode, &xfer);
	if (ret != 0) {
		goto out_release;
	}

	/* Zero-length transfers are valid no-ops in the Zephyr SPI API. */
	if (xfer.frames == 0U) {
		data->ctx.config = config;
#ifdef CONFIG_SPI_ASYNC
		if (asynchronous) {
			rk_spi_complete_async(dev, 0);
			return 0;
		}
#endif
		goto out_release;
	}

	ret = rk_spi_apply_config(dev, config, &xfer);
	if (ret != 0) {
		goto out_release;
	}
	spi_context_buffers_setup(&data->ctx, tx_bufs, rx_bufs, data->dfs);
	ret = rk_spi_cs_control(dev, config, true, false);
	if (ret != 0) {
		goto out_release;
	}

	if (poll_mode) {
		ret = rk_spi_poll_transfer(dev);
		ret = rk_spi_finish_transfer(dev, ret);
		goto out_release;
	}

	deadline = sys_timepoint_calc(K_MSEC(rk_spi_timeout_ms(data)));
	rk_spi_start_irq_transfer(dev);
#ifdef CONFIG_SPI_ASYNC
	if (asynchronous) {
		data->async->deadline = deadline;
		k_sem_give(&data->async->start);
		return 0;
	}
#endif
	ret = rk_spi_finish_irq_transfer(dev, deadline);

out_release:
	rk_spi_release_ownership(dev, config, acquired_lock, ret);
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
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	bool acquired_lock;
	int ret = 0;

	/* CS state is private to the transfer until its owner returns to IDLE. */
	if (data->lock_owner != NULL && data->lock_owner != config) {
		k_spin_unlock(&data->lock, key);
		return -EINVAL;
	}
	if (data->state != RK_SPI_IDLE) {
		k_spin_unlock(&data->lock, key);
		return -EBUSY;
	}

	if (data->lock_owner == config) {
		data->state = RK_SPI_OWNED;
		acquired_lock = false;
		k_spin_unlock(&data->lock, key);
	} else {
		k_spin_unlock(&data->lock, key);

		/* HOLD_ON_CS alone leaves the bus free. Claim it before inspecting CS. */
		ret = rk_spi_acquire(dev, config, true, &acquired_lock);
		if (ret != 0) {
			return ret;
		}
	}

	if (data->cs_owner == config) {
		if (rk_spi_cs_conflicts(data, config)) {
			ret = -EINVAL;
		} else {
			ret = rk_spi_cs_control(dev, config, false, true);
		}
	} else if (acquired_lock) {
		ret = -EINVAL;
	}

	rk_spi_finish_ownership(data, ret == 0 || acquired_lock);
	return ret;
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
#ifdef CONFIG_SPI_ASYNC
	struct rk_spi_async *async = data->async;
#endif
	mm_reg_t base;
	int ret;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);
	base = DEVICE_MMIO_GET(dev);

	if (!device_is_ready(cfg->clk_dev) || !device_is_ready(cfg->pclk_dev) ||
	    !device_is_ready(cfg->reset.dev)) {
		return -ENODEV;
	}

	ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		LOG_ERR("Failed to apply pinctrl state: %d", ret);
		return ret;
	}
	data->pinctrl_high_speed = false;
	data->pinctrl_no_high_speed = false;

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

	data->rx_sample_delay = (uint8_t)MIN(
		((uint64_t)cfg->rx_sample_delay_ns * data->input_rate) / NSEC_PER_SEC,
		(uint64_t)RK_SPI_CR0_RSD_MAX);

	ret = reset_line_toggle_dt(&cfg->reset);
	if (ret < 0) {
		return ret;
	}

	ret = spi_context_cs_configure_all(&data->ctx);
	if (ret < 0) {
		return ret;
	}
	spi_context_unlock_unconditionally(&data->ctx);

	data->fifo_len = rk_spi_fifo_len(base);
	data->native_cs_used_mask = cfg->dt_native_cs_mask;
	data->native_cs_active_high_mask = cfg->dt_native_cs_active_high_mask;
	data->gpio_cs_ser_mask = 0U;
	data->lock_owner = NULL;
	data->state = RK_SPI_IDLE;
	data->native_cs_active = false;
	data->gpio_cs_active = false;
#ifdef CONFIG_SPI_ASYNC
	k_sem_init(&async->start, 0, 1);
	k_thread_create(&async->thread, async->stack, K_KERNEL_STACK_SIZEOF(async->stack),
			rk_spi_async_thread, (void *)dev, NULL, NULL,
			CONFIG_SYSTEM_WORKQUEUE_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&async->thread, dev->name);
#endif

	rk_spi_stop_hw(dev, false);
	if (data->native_cs_active_high_mask != 0U) {
		sys_write32(RK_SPI_CR0_SOI_MASK(data->native_cs_active_high_mask),
			    base + RK_SPI_CTRLR0);
	}
	cfg->irq_config_func(dev);

	LOG_DBG("SPI input %u Hz, controller version 0x%08x, FIFO %u words", data->input_rate,
		sys_read32(base + RK_SPI_VERSION), data->fifo_len);

	return 0;
}

#define RK_SPI_CHILD_NATIVE_CS_BIT(child)                                                          \
	COND_CODE_1(DT_SPI_DEV_HAS_CS_GPIOS(child), (0U),                                          \
		    (COND_CODE_1(DT_NODE_HAS_PROP(child, reg),                                     \
				 ((DT_REG_ADDR_RAW(child) < RK_SPI_MAX_NATIVE_CS)                  \
					  ? BIT(DT_REG_ADDR_RAW(child))                            \
					  : 0U),                                                   \
				 (0U))))

#define RK_SPI_CHILD_NATIVE_CS_OR(child) | RK_SPI_CHILD_NATIVE_CS_BIT(child)

#define RK_SPI_CHILD_NATIVE_CS_HIGH_BIT(child)                                                     \
	COND_CODE_1(DT_PROP_OR(child, spi_cs_high, 0), (RK_SPI_CHILD_NATIVE_CS_BIT(child)), (0U))

#define RK_SPI_CHILD_NATIVE_CS_HIGH_OR(child) | RK_SPI_CHILD_NATIVE_CS_HIGH_BIT(child)

#define RK_SPI_INIT(n)                                                                             \
	BUILD_ASSERT(DT_INST_PROP_OR(n, num_cs, 2) <= RK_SPI_MAX_NATIVE_CS,                        \
		     "RK3588 SPI supports at most 2 native chip selects");                         \
	PINCTRL_DT_INST_DEFINE(n);                                                                 \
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
		.dt_native_cs_mask = (uint8_t)(0U DT_INST_FOREACH_CHILD_STATUS_OKAY(               \
			n, RK_SPI_CHILD_NATIVE_CS_OR)),                                            \
		.dt_native_cs_active_high_mask = (uint8_t)(0U DT_INST_FOREACH_CHILD_STATUS_OKAY(   \
			n, RK_SPI_CHILD_NATIVE_CS_HIGH_OR)),                                       \
		.rx_sample_delay_ns = DT_INST_PROP_OR(n, rx_sample_delay_ns, 0),                   \
		.overrun_char = DT_INST_PROP_OR(n, overrun_character, 0),                          \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),                                         \
	};                                                                                         \
	IF_ENABLED(CONFIG_SPI_ASYNC, (static struct rk_spi_async rk_spi_async_##n;))               \
	static struct rk_spi_data rk_spi_data_##n = {                                              \
		IF_ENABLED(CONFIG_MULTITHREADING, (                                                \
			SPI_CONTEXT_INIT_LOCK(rk_spi_data_##n, ctx),                               \
			SPI_CONTEXT_INIT_SYNC(rk_spi_data_##n, ctx),                               \
		))                                                                                 \
		SPI_CONTEXT_CS_GPIOS_INITIALIZE(DT_DRV_INST(n), ctx)                               \
		IF_ENABLED(CONFIG_SPI_ASYNC, (.async = &rk_spi_async_##n,))                        \
	};                                                                                         \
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
