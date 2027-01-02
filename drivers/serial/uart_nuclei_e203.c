/*
 * Copyright (c) 2026 Chingbin Li <liqb365@163.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nuclei_e203_uart

#include <zephyr/kernel.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/sys/sys_io.h>

#define REG_MASK GENMASK(7, 0)

#define E203_REG_ADDR(dev, base, offset)	\
			((uintptr_t)((base) + ((offset) * reg_interval(dev))))

#define E203_UART_REG_BASE(dev) ((uintptr_t)DEVICE_MMIO_GET(dev))

#define UART_RBR_REG_OFFSET (0)

#define UART_DLL_REG_OFFSET (0)

#define UART_THR_REG_OFFSET (0)

#define UART_DLM_REG_OFFSET (1)

#define UART_IER_REG_OFFSET	(1)
#define UART_IER_ERPI_MASK BIT(2)
#define UART_IER_ETXEI_MASK BIT(1)
#define UART_IER_ERXTHI_MASK BIT(0)

#define UART_IIR_REG_OFFSET (2)
#define UART_IIR_IIR_MASK GENMASK(3, 0)
#define UART_IIR_IIR_NIP	(1)
#define UART_IIR_IIR_THRE	(4)
#define UART_IIR_IIR_RBRF	(8)
#define UART_IIR_IIR_PARITY_ERR	(12)

#define UART_FCR_REG_OFFSET (2)
#define UART_FCR_RX_TRG_LEVL_MASK GENMASK(7, 6)
#define UART_FCR_TXFIFO_CLR_MASK BIT(2)
#define UART_FCR_RXFIFO_CLR_MASK BIT(1)
#define UART_FCR_RX_TRG_LEVL_1B (0)

#define UART_LCR_REG_OFFSET (3)
#define UART_LCR_DLAB_MASK BIT(7)
#define UART_LCR_PS_MASK GENMASK(5, 4)
#define UART_LCR_PEN_MASK BIT(3)
#define UART_LCR_STB_MASK BIT(2)
#define UART_LCR_WLS_MASK GENMASK(1, 0)
#define UART_LCR_PS_ODD		(0)
#define UART_LCR_PS_EVEN	(1)
#define UART_LCR_PEN_VALID	(1)
#define UART_LCR_PEN_INVALID	(0)
#define UART_LCR_STB_1BIT	(0)
#define UART_LCR_STB_2BIT	(1)
#define UART_LCR_WLS_5BIT	(0)
#define UART_LCR_WLS_6BIT	(1)
#define UART_LCR_WLS_7BIT	(2)
#define UART_LCR_WLS_8BIT	(3)

#define UART_LSR_REG_OFFSET (5)
#define UART_LSR_TEMT_MASK BIT(6)
#define UART_LSR_THRE_MASK BIT(5)
#define UART_LSR_PE_MASK BIT(2)
#define UART_LSR_DR_MASK BIT(0)

#define UART_RBR(dev)	E203_REG_ADDR(dev, E203_UART_REG_BASE(dev), UART_RBR_REG_OFFSET)
#define UART_DLL(dev)	E203_REG_ADDR(dev, E203_UART_REG_BASE(dev), UART_DLL_REG_OFFSET)
#define UART_THR(dev)	E203_REG_ADDR(dev, E203_UART_REG_BASE(dev), UART_THR_REG_OFFSET)

#define UART_DLM(dev)	E203_REG_ADDR(dev, E203_UART_REG_BASE(dev), UART_DLM_REG_OFFSET)
#define UART_IER(dev)	E203_REG_ADDR(dev, E203_UART_REG_BASE(dev), UART_IER_REG_OFFSET)

#define UART_IIR(dev)	E203_REG_ADDR(dev, E203_UART_REG_BASE(dev), UART_IIR_REG_OFFSET)
#define UART_FCR(dev)	E203_REG_ADDR(dev, E203_UART_REG_BASE(dev), UART_FCR_REG_OFFSET)

#define UART_LCR(dev)	E203_REG_ADDR(dev, E203_UART_REG_BASE(dev), UART_LCR_REG_OFFSET)
#define UART_LSR(dev)	E203_REG_ADDR(dev, E203_UART_REG_BASE(dev), UART_LSR_REG_OFFSET)

#define UART_FIFO_DEPTH 16U

LOG_MODULE_REGISTER(e203_uart_driver, LOG_LEVEL_ERR);

struct e203_uart_config {
	DEVICE_MMIO_ROM;
	uint32_t sys_clk_freq;
	uint8_t reg_interval;
	const struct pinctrl_dev_config *pincfg;
#if defined(CONFIG_UART_INTERRUPT_DRIVEN)
	uart_irq_config_func_t	irq_config_func;
#endif
};

struct e203_uart_data {
	DEVICE_MMIO_RAM;
	struct uart_config uart_cfg;
	struct k_spinlock lock;
	uint8_t fifo_size;
#if defined(CONFIG_UART_INTERRUPT_DRIVEN)
	uint8_t iir_cache;
	uart_irq_callback_user_data_t cb;
	void *cb_data;
#endif
};

struct uart_lcr_config {
	uint8_t ps;
	uint8_t pen;
	uint8_t stb;
	uint8_t wls;
};

/**
 * @brief Byte stride between consecutive UART registers (from DT reg-shift).
 *
 * @param dev Device instance.
 * @return Byte stride between registers.
 */
static inline uint8_t reg_interval(const struct device *dev)
{
	const struct e203_uart_config *config = (const struct e203_uart_config *)dev->config;

	return config->reg_interval;
}

/**
 * @brief Read one byte if LSR.DR is set.
 *
 * @param dev Device instance.
 * @param c Output byte read.
 * @return 0 on success, -1 if no data available.
 */
static int e203_read_char(const struct device *dev, unsigned char *c)
{
	if ((sys_read32(UART_LSR(dev)) & UART_LSR_DR_MASK) != 0) {
		*c = sys_read32(UART_RBR(dev)) & REG_MASK;
		return 0;
	}

	return -1;
}

/**
 * @brief Poll in one byte.
 *
 * Avoid reading single characters only.
 *
 * @param dev Device instance.
 * @param c Output byte read.
 * @return 0 on success, -1 if no data available.
 */
static int uart_e203_poll_in(const struct device *dev, unsigned char *c)
{
	struct e203_uart_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	int ret = e203_read_char(dev, c);

	k_spin_unlock(&data->lock, key);

	return ret;
}

/**
 * @brief Poll out one byte.
 *
 * Busy-waits on THRE with the lock held, matching uart_ns16550. Assumes
 * clock and pinmux are configured so THRE will eventually be set.
 *
 * @param dev Device instance.
 * @param c Byte to send.
 */
static void uart_e203_poll_out(const struct device *dev, unsigned char c)
{
	struct e203_uart_data *data = dev->data;

	k_spinlock_key_t key = k_spin_lock(&data->lock);

	/* THRE: This bit is set when TX FIFO is empty. */
	while ((sys_read32(UART_LSR(dev)) & UART_LSR_THRE_MASK) == 0) {
		arch_spin_relax();
	}

	/* Set the character to be transmitted next. */
	sys_write32(c, UART_THR(dev));

	k_spin_unlock(&data->lock, key);
}

/**
 * @brief Check parity error (best-effort).
 *
 * LSR error bits may be consumed by LSR reads in poll_in/poll_out, so an
 * error can be missed. No lock is taken.
 *
 * @param dev Device instance.
 * @return UART_ERROR_* bitmask.
 */
static int uart_e203_err_check(const struct device *dev)
{
	uint32_t lsr = sys_read32(UART_LSR(dev));
	int err = 0;

	if (lsr & UART_LSR_PE_MASK) {
		err |= UART_ERROR_PARITY;
	}

	return err;
}

#ifdef CONFIG_UART_INTERRUPT_DRIVEN

/**
 * @brief Fill TX FIFO with data.
 *
 * @param dev Device instance.
 * @param tx_data Data to send.
 * @param size Number of bytes to send.
 * @return Number of bytes written to the FIFO.
 */
static int uart_e203_fifo_fill(const struct device *dev, const uint8_t *tx_data, int size)
{
	struct e203_uart_data *data = dev->data;
	int i;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	for (i = 0; (i < size) && (i < data->fifo_size); i++) {
		sys_write32(tx_data[i], UART_THR(dev));
	}

	k_spin_unlock(&data->lock, key);

	return i;
}

/**
 * @brief Read data from RX FIFO.
 *
 * @param dev Device instance.
 * @param rx_data Buffer to store received bytes.
 * @param size Maximum number of bytes to read.
 * @return Number of bytes read.
 */
static int uart_e203_fifo_read(const struct device *dev, uint8_t *rx_data, const int size)
{
	struct e203_uart_data *data = dev->data;
	int i;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	for (i = 0; (i < size) && (e203_read_char(dev, &rx_data[i]) != -1); i++) {
		/* empty: read until no more data */
	}

	k_spin_unlock(&data->lock, key);

	return i;
}

/**
 * @brief Enable TX interrupt.
 *
 * @param dev Device instance.
 */
static void uart_e203_irq_tx_enable(const struct device *dev)
{
	struct e203_uart_data *data = dev->data;

	k_spinlock_key_t key = k_spin_lock(&data->lock);

	sys_write32(sys_read32(UART_IER(dev)) | UART_IER_ETXEI_MASK, UART_IER(dev));

	k_spin_unlock(&data->lock, key);
}

/**
 * @brief Disable TX interrupt.
 *
 * @param dev Device instance.
 */
static void uart_e203_irq_tx_disable(const struct device *dev)
{
	struct e203_uart_data *data = dev->data;

	k_spinlock_key_t key = k_spin_lock(&data->lock);

	sys_write32(sys_read32(UART_IER(dev)) & ~UART_IER_ETXEI_MASK, UART_IER(dev));

	k_spin_unlock(&data->lock, key);
}

/**
 * @brief Check if TX interrupt is ready.
 *
 * @param dev Device instance.
 * @return 1 if TX FIFO empty interrupt is pending, 0 otherwise.
 */
static int uart_e203_irq_tx_ready(const struct device *dev)
{
	struct e203_uart_data *data = dev->data;

	k_spinlock_key_t key = k_spin_lock(&data->lock);

	int ret = (data->iir_cache == UART_IIR_IIR_THRE) ? 1 : 0;

	k_spin_unlock(&data->lock, key);

	return ret;
}

/**
 * @brief Check if TX is complete.
 *
 * @param dev Device instance.
 * @return 1 if both TEMT and THRE are set, 0 otherwise.
 */
static int uart_e203_irq_tx_complete(const struct device *dev)
{
	struct e203_uart_data *data = dev->data;

	k_spinlock_key_t key = k_spin_lock(&data->lock);

	int ret = ((sys_read32(UART_LSR(dev)) & (UART_LSR_TEMT_MASK | UART_LSR_THRE_MASK))
				== (UART_LSR_TEMT_MASK | UART_LSR_THRE_MASK)) ? 1 : 0;

	k_spin_unlock(&data->lock, key);

	return ret;
}

/**
 * @brief Enable RX interrupt.
 *
 * @param dev Device instance.
 */
static void uart_e203_irq_rx_enable(const struct device *dev)
{
	struct e203_uart_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	sys_write32(sys_read32(UART_IER(dev)) | UART_IER_ERXTHI_MASK, UART_IER(dev));

	k_spin_unlock(&data->lock, key);
}

/**
 * @brief Disable RX interrupt.
 *
 * @param dev Device instance.
 */
static void uart_e203_irq_rx_disable(const struct device *dev)
{
	struct e203_uart_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	sys_write32(sys_read32(UART_IER(dev)) & ~UART_IER_ERXTHI_MASK, UART_IER(dev));

	k_spin_unlock(&data->lock, key);
}

/**
 * @brief Check if RX interrupt is ready.
 *
 * @param dev Device instance.
 * @return 1 if RX watermark interrupt is pending, 0 otherwise.
 */
static int uart_e203_irq_rx_ready(const struct device *dev)
{
	struct e203_uart_data *data = dev->data;

	k_spinlock_key_t key = k_spin_lock(&data->lock);

	int ret = (data->iir_cache == UART_IIR_IIR_RBRF) ? 1 : 0;

	k_spin_unlock(&data->lock, key);

	return ret;
}

/**
 * @brief Enable error interrupt.
 *
 * @param dev Device instance.
 */
static void uart_e203_irq_err_enable(const struct device *dev)
{
	struct e203_uart_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	sys_write32(sys_read32(UART_IER(dev)) | UART_IER_ERPI_MASK, UART_IER(dev));

	k_spin_unlock(&data->lock, key);
}

/**
 * @brief Disable error interrupt.
 *
 * @param dev Device instance.
 */
static void uart_e203_irq_err_disable(const struct device *dev)
{
	struct e203_uart_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	sys_write32(sys_read32(UART_IER(dev)) & ~UART_IER_ERPI_MASK, UART_IER(dev));

	k_spin_unlock(&data->lock, key);
}

/**
 * @brief Check if any interrupt is pending.
 *
 * E203 IIR encodes 1/4/8/12 as complete values, so any value other than
 * UART_IIR_IIR_NIP means an interrupt is pending.
 *
 * @param dev Device instance.
 * @return 1 if an interrupt is pending, 0 otherwise.
 */
static int uart_e203_irq_is_pending(const struct device *dev)
{
	struct e203_uart_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	int ret = (data->iir_cache != UART_IIR_IIR_NIP) ? 1 : 0;

	k_spin_unlock(&data->lock, key);

	return ret;
}

/**
 * @brief Cache IIR for later irq_*_ready()/is_pending() calls.
 *
 * @param dev Device instance.
 * @return Always 1.
 */
static void uart_e203_irq_update(const struct device *dev)
{
	struct e203_uart_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	data->iir_cache = sys_read32(UART_IIR(dev)) & UART_IIR_IIR_MASK;

	k_spin_unlock(&data->lock, key);
}

/**
 * @brief Set the IRQ callback.
 *
 * @param dev Device instance.
 * @param cb Callback function.
 * @param cb_data User data passed to the callback.
 */
static void uart_e203_irq_callback_set(const struct device *dev,
				       uart_irq_callback_user_data_t cb,
				       void *cb_data)
{
	struct e203_uart_data * const dev_data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&dev_data->lock);

	dev_data->cb = cb;
	dev_data->cb_data = cb_data;

	k_spin_unlock(&dev_data->lock, key);
}

#endif /* CONFIG_UART_INTERRUPT_DRIVEN */

static DEVICE_API(uart, e203_uart_driver_api) = {
	.poll_in = uart_e203_poll_in,
	.poll_out = uart_e203_poll_out,
	.err_check = uart_e203_err_check,

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	.fifo_fill = uart_e203_fifo_fill,
	.fifo_read = uart_e203_fifo_read,

	.irq_tx_enable = uart_e203_irq_tx_enable,
	.irq_tx_disable = uart_e203_irq_tx_disable,
	.irq_tx_ready = uart_e203_irq_tx_ready,
	.irq_tx_complete = uart_e203_irq_tx_complete,

	.irq_rx_enable = uart_e203_irq_rx_enable,
	.irq_rx_disable = uart_e203_irq_rx_disable,
	.irq_rx_ready = uart_e203_irq_rx_ready,

	.irq_err_enable = uart_e203_irq_err_enable,
	.irq_err_disable = uart_e203_irq_err_disable,
	.irq_is_pending = uart_e203_irq_is_pending,

	.irq_update = uart_e203_irq_update,
	.irq_callback_set = uart_e203_irq_callback_set,
#endif
};

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
/**
 * @brief UART interrupt handler.
 *
 * With a callback, it handles uart_irq_update() and draining. Without one,
 * clear the pending source here by reading IIR (clears TX), RBR (clears RX)
 * or LSR (clears parity error), to avoid an interrupt storm.
 *
 * @param dev Device instance.
 */
static void e203_uart_isr(const struct device *dev)
{
	struct e203_uart_data * const dev_data = dev->data;
	unsigned char dummy;

	if (dev_data->cb) {
		dev_data->cb(dev, dev_data->cb_data);
		return;
	}

	uint32_t iir = sys_read32(UART_IIR(dev)) & UART_IIR_IIR_MASK;

	if (iir == UART_IIR_IIR_RBRF) {
		(void)e203_read_char(dev, &dummy);
	} else if (iir == UART_IIR_IIR_PARITY_ERR) {
		(void)sys_read32(UART_LSR(dev));
	}
}
#endif

/**
 * @brief Initialize the E203 UART.
 *
 * Applies pinctrl, configures baudrate and LCR, resets FIFOs, sets FIFO
 * depth and disables all interrupts. Registers the IRQ handler when
 * CONFIG_UART_INTERRUPT_DRIVEN is enabled.
 *
 * @param dev Device instance.
 * @return 0 on success, negative errno on failure.
 */
static int e203_uart_init(const struct device *dev)
{
	const struct e203_uart_config *config = (const struct e203_uart_config *)dev->config;
	struct e203_uart_data *data = dev->data;
	int ret = 0;
	uint8_t chr;
	uint32_t baudrate_div;
	struct uart_lcr_config uart_cfg;

	if (data->uart_cfg.baudrate == 0U) {
		return -EINVAL;
	}

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	data->iir_cache = 0U;
#endif

	/* Apply pinctrl configuration. */
	ret = pinctrl_apply_state(config->pincfg, PINCTRL_STATE_DEFAULT);
	if (ret) {
		LOG_ERR("Failed to apply pinctrl state: %d", ret);
		return ret;
	}

	/* Allow access to UART_DLM, UART_DLL registers. */
	sys_write32(UART_LCR_DLAB_MASK, UART_LCR(dev));

	/* Set UART baudrate. */
	baudrate_div = config->sys_clk_freq / data->uart_cfg.baudrate - 1;
	sys_write32((baudrate_div >> 8) & REG_MASK, UART_DLM(dev));
	sys_write32(baudrate_div & REG_MASK, UART_DLL(dev));

	/* Set RX FIFO trigger level to 1 byte,
	 * reset TX FIFO and RX FIFO.
	 */
	sys_write32(FIELD_PREP(UART_FCR_RX_TRG_LEVL_MASK, UART_FCR_RX_TRG_LEVL_1B) |
		    UART_FCR_TXFIFO_CLR_MASK |
		    UART_FCR_RXFIFO_CLR_MASK,
		    UART_FCR(dev));

	switch (data->uart_cfg.parity) {
	case UART_CFG_PARITY_NONE:
		uart_cfg.ps = UART_LCR_PS_ODD;
		uart_cfg.pen = UART_LCR_PEN_INVALID;
		break;
	case UART_CFG_PARITY_EVEN:
		uart_cfg.ps = UART_LCR_PS_EVEN;
		uart_cfg.pen = UART_LCR_PEN_VALID;
		break;
	default:
		ret = -ENOTSUP;
		return ret;
	}

	switch (data->uart_cfg.stop_bits) {
	case UART_CFG_STOP_BITS_1:
		uart_cfg.stb = UART_LCR_STB_1BIT;
		break;
	case UART_CFG_STOP_BITS_2:
		uart_cfg.stb = UART_LCR_STB_2BIT;
		break;
	default:
		ret = -ENOTSUP;
		return ret;
	}

	switch (data->uart_cfg.data_bits) {
	case UART_CFG_DATA_BITS_5:
		uart_cfg.wls = UART_LCR_WLS_5BIT;
		break;
	case UART_CFG_DATA_BITS_6:
		uart_cfg.wls = UART_LCR_WLS_6BIT;
		break;
	case UART_CFG_DATA_BITS_7:
		uart_cfg.wls = UART_LCR_WLS_7BIT;
		break;
	case UART_CFG_DATA_BITS_8:
		uart_cfg.wls = UART_LCR_WLS_8BIT;
		break;
	default:
		ret = -ENOTSUP;
		return ret;
	}

	/* Configure LCR: parity / stop bits / data bits. */
	sys_write32(FIELD_PREP(UART_LCR_PS_MASK, uart_cfg.ps) |
		    FIELD_PREP(UART_LCR_PEN_MASK, uart_cfg.pen) |
		    FIELD_PREP(UART_LCR_STB_MASK, uart_cfg.stb) |
		    FIELD_PREP(UART_LCR_WLS_MASK, uart_cfg.wls),
		    UART_LCR(dev));

	/* Disable all UART interrupts. */
	sys_write32(0U, UART_IER(dev));

	/* E203 UART FIFO depth is 16 bytes. */
	data->fifo_size = UART_FIFO_DEPTH;

	/* Clear the port. */
	(void)e203_read_char(dev, &chr);

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	config->irq_config_func(dev);
#endif

	return 0;
}

#define UART_E203_IRQ_CONFIG(n)								\
	static void uart_e203_irq_config_func##n(const struct device *dev)		\
	{										\
		ARG_UNUSED(dev);							\
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority),			\
			    e203_uart_isr, DEVICE_DT_INST_GET(n),			\
			    0);								\
		irq_enable(DT_INST_IRQN(n));						\
	}

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
#define DEV_CONFIG_IRQ_FUNC_INIT(n)				\
	.irq_config_func = uart_e203_irq_config_func##n,
#define UART_E203_IRQ_FUNC_DEFINE(n)				\
	UART_E203_IRQ_CONFIG(n)
#else
#define DEV_CONFIG_IRQ_FUNC_INIT(n)
#define UART_E203_IRQ_FUNC_DEFINE(n)
#endif

#define E203_UART_INIT(n)								\
											\
	PINCTRL_DT_INST_DEFINE(n);							\
											\
	UART_E203_IRQ_FUNC_DEFINE(n)							\
											\
	static const struct e203_uart_config e203_uart_##n##_cfg = {			\
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),					\
		.sys_clk_freq = DT_INST_PROP(n, clock_frequency),			\
		.reg_interval = (1 << DT_INST_PROP(n, reg_shift)),			\
		DEV_CONFIG_IRQ_FUNC_INIT(n)						\
		.pincfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),				\
	};										\
											\
	static struct e203_uart_data e203_uart_##n##_data = {				\
		.uart_cfg.baudrate = DT_INST_PROP_OR(n, current_speed, 0),		\
		.uart_cfg.parity = UART_CFG_PARITY_NONE,				\
		.uart_cfg.stop_bits = UART_CFG_STOP_BITS_1,				\
		.uart_cfg.data_bits = UART_CFG_DATA_BITS_8,				\
		.uart_cfg.flow_ctrl = UART_CFG_FLOW_CTRL_NONE,			\
	};										\
											\
	DEVICE_DT_INST_DEFINE(n,							\
				&e203_uart_init,					\
				NULL,							\
				&e203_uart_##n##_data,					\
				&e203_uart_##n##_cfg,					\
				PRE_KERNEL_1,						\
				CONFIG_SERIAL_INIT_PRIORITY,				\
				&e203_uart_driver_api);

DT_INST_FOREACH_STATUS_OKAY(E203_UART_INIT)
