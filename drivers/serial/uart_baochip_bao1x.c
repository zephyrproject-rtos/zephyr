/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT baochip_bao1x_uart

#include <errno.h>
#include <stdbool.h>

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/irq.h>
#include <zephyr/linker/devicetree_regions.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

/* Transmit channel of the uDMA: buffer address, size and configuration */
#define UART_TX_SADDR 0x10
#define UART_TX_SIZE  0x14
#define UART_TX_CFG   0x18

/* The channel runs from the write of this bit until it has moved all bytes */
#define UART_CFG_EN BIT(4)

#define UART_STATUS         0x20
#define UART_STATUS_TX_BUSY BIT(0)

/*
 * Format, enables, and the divider of the clock in bits 31:16. With polling, received
 * bytes go to UART_DATA and not to the receive channel of the uDMA.
 */
#define UART_SETUP              0x24
#define UART_SETUP_PARITY       BIT(0)
#define UART_SETUP_BITS_SHIFT   1
#define UART_SETUP_BITS_MASK    (0x3U << UART_SETUP_BITS_SHIFT)
#define UART_SETUP_STOP_2       BIT(3)
#define UART_SETUP_POLLING      BIT(4)
#define UART_SETUP_TX_EN        BIT(8)
#define UART_SETUP_RX_EN        BIT(9)
#define UART_SETUP_DIV_SHIFT    16
#define UART_SETUP_DIV_MAX      0xffffU

/* Errors since the last read of the register */
#define UART_ERROR             0x28
#define UART_ERROR_RX_OVERFLOW BIT(0)
#define UART_ERROR_RX_PARITY   BIT(1)

/*
 * Interrupts for a received character and for an error. The first also sends received
 * bytes to UART_DATA, and only comes without polling.
 */
#define UART_IRQ_EN     0x2c
#define UART_IRQ_EN_RX  BIT(0)
#define UART_IRQ_EN_ERR BIT(1)

/* Whether UART_DATA holds a received byte, which a read of it takes */
#define UART_VALID       0x30
#define UART_VALID_READY BIT(0)
#define UART_DATA        0x34

#define UART_BUF_SIZE CONFIG_UART_BAOCHIP_BAO1X_TX_BUFFER_SIZE

/* Order of the interrupts in the devicetree */
#define UART_IRQ_TX      1
#define UART_IRQ_RX_CHAR 2
#define UART_IRQ_ERR     3

struct uart_bao1x_config {
	DEVICE_MMIO_ROM;
	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;
	const struct pinctrl_dev_config *pcfg;
	/* The transmit buffer, which is in the IFRAM as the uDMA reaches no other memory */
	uint8_t *buf;
	uint32_t current_speed;
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	void (*irq_config)(void);
	unsigned int irq_tx;
	unsigned int irq_rx_char;
	unsigned int irq_err;
#endif
};

struct uart_bao1x_data {
	DEVICE_MMIO_RAM;
	/* The buffer as the CPU reaches it */
	mm_reg_t buf;
	struct k_spinlock lock;
	struct uart_config uart_cfg;
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	uart_irq_callback_user_data_t callback;
	void *callback_data;
	bool tx_irq_enabled;
	bool rx_irq_enabled;
#endif
};

static bool uart_bao1x_tx_idle(const struct device *dev)
{
	return (sys_read32(DEVICE_MMIO_GET(dev) + UART_TX_CFG) & UART_CFG_EN) == 0U;
}

/* Send the first len bytes of the buffer. The lock is held and the channel is idle. */
static void uart_bao1x_tx_start(const struct device *dev, uint32_t len)
{
	const struct uart_bao1x_config *cfg = dev->config;
	mm_reg_t base = DEVICE_MMIO_GET(dev);

	barrier_dmem_fence_full();
	sys_write32((uint32_t)(uintptr_t)cfg->buf, base + UART_TX_SADDR);
	sys_write32(len, base + UART_TX_SIZE);
	sys_write32(UART_CFG_EN, base + UART_TX_CFG);
}

static int uart_bao1x_poll_in(const struct device *dev, unsigned char *c)
{
	struct uart_bao1x_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	k_spinlock_key_t key;
	int ret = -1;

	key = k_spin_lock(&data->lock);

	if ((sys_read32(base + UART_VALID) & UART_VALID_READY) != 0U) {
		*c = (unsigned char)sys_read32(base + UART_DATA);
		ret = 0;
	}

	k_spin_unlock(&data->lock, key);

	return ret;
}

/* Wait for the channel to have moved its bytes and for the last of them to have gone */
static void uart_bao1x_tx_wait(const struct device *dev)
{
	mm_reg_t base = DEVICE_MMIO_GET(dev);

	while (!uart_bao1x_tx_idle(dev) ||
	       ((sys_read32(base + UART_STATUS) & UART_STATUS_TX_BUSY) != 0U)) {
	}
}

static void uart_bao1x_poll_out(const struct device *dev, unsigned char c)
{
	struct uart_bao1x_data *data = dev->data;
	k_spinlock_key_t key;

	key = k_spin_lock(&data->lock);

	/* The buffer may hold bytes that the interrupt driven API is sending */
	uart_bao1x_tx_wait(dev);

	sys_write8(c, data->buf);
	uart_bao1x_tx_start(dev, 1U);
	uart_bao1x_tx_wait(dev);

	k_spin_unlock(&data->lock, key);
}

static int uart_bao1x_err_check(const struct device *dev)
{
	uint32_t error = sys_read32(DEVICE_MMIO_GET(dev) + UART_ERROR);
	int ret = 0;

	if ((error & UART_ERROR_RX_OVERFLOW) != 0U) {
		ret |= UART_ERROR_OVERRUN;
	}

	if ((error & UART_ERROR_RX_PARITY) != 0U) {
		ret |= UART_ERROR_PARITY;
	}

	return ret;
}

static int uart_bao1x_set_config(const struct device *dev, const struct uart_config *uart_cfg)
{
	const struct uart_bao1x_config *cfg = dev->config;
	struct uart_bao1x_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t setup = UART_SETUP_RX_EN | UART_SETUP_TX_EN;
	k_spinlock_key_t key;
	uint32_t rate;
	uint32_t divider;
	int ret;

	if (uart_cfg->flow_ctrl != UART_CFG_FLOW_CTRL_NONE) {
		return -ENOTSUP;
	}

	/* The only parity is even */
	if ((uart_cfg->parity != UART_CFG_PARITY_EVEN) &&
	    (uart_cfg->parity != UART_CFG_PARITY_NONE)) {
		return -ENOTSUP;
	}

	if (uart_cfg->parity == UART_CFG_PARITY_EVEN) {
		setup |= UART_SETUP_PARITY;
	}

	if ((uart_cfg->stop_bits != UART_CFG_STOP_BITS_1) &&
	    (uart_cfg->stop_bits != UART_CFG_STOP_BITS_2)) {
		return -ENOTSUP;
	}

	if (uart_cfg->stop_bits == UART_CFG_STOP_BITS_2) {
		setup |= UART_SETUP_STOP_2;
	}

	/* Five to eight data bits */
	if (uart_cfg->data_bits > UART_CFG_DATA_BITS_8) {
		return -ENOTSUP;
	}
	setup |= ((uint32_t)uart_cfg->data_bits - UART_CFG_DATA_BITS_5) << UART_SETUP_BITS_SHIFT;

	ret = clock_control_get_rate(cfg->clock_dev, cfg->clock_subsys, &rate);
	if (ret != 0) {
		return ret;
	}

	if (uart_cfg->baudrate == 0U) {
		return -EINVAL;
	}

	/* A bit takes one period of the clock more than the divider in the register */
	divider = DIV_ROUND_CLOSEST(rate, uart_cfg->baudrate);
	if ((divider == 0U) || ((divider - 1U) > UART_SETUP_DIV_MAX)) {
		return -EINVAL;
	}
	setup |= (divider - 1U) << UART_SETUP_DIV_SHIFT;

	key = k_spin_lock(&data->lock);

	/* Whether received bytes are polled for stays as it is */
	setup |= sys_read32(base + UART_SETUP) & UART_SETUP_POLLING;
	sys_write32(setup, base + UART_SETUP);
	data->uart_cfg = *uart_cfg;

	k_spin_unlock(&data->lock, key);

	return 0;
}

#ifdef CONFIG_UART_USE_RUNTIME_CONFIGURE
static int uart_bao1x_configure(const struct device *dev, const struct uart_config *uart_cfg)
{
	return uart_bao1x_set_config(dev, uart_cfg);
}

static int uart_bao1x_config_get(const struct device *dev, struct uart_config *uart_cfg)
{
	struct uart_bao1x_data *data = dev->data;

	*uart_cfg = data->uart_cfg;

	return 0;
}
#endif /* CONFIG_UART_USE_RUNTIME_CONFIGURE */

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
static int uart_bao1x_fifo_fill(const struct device *dev, const uint8_t *tx_data, int len)
{
	struct uart_bao1x_data *data = dev->data;
	k_spinlock_key_t key;
	int num = 0;

	if (len <= 0) {
		return 0;
	}

	key = k_spin_lock(&data->lock);

	/* The uDMA sends what the buffer takes, and the buffer is free again after that */
	if (uart_bao1x_tx_idle(dev)) {
		num = MIN(len, UART_BUF_SIZE);
		for (int i = 0; i < num; i++) {
			sys_write8(tx_data[i], data->buf + i);
		}
		uart_bao1x_tx_start(dev, (uint32_t)num);
	}

	k_spin_unlock(&data->lock, key);

	return num;
}

static int uart_bao1x_fifo_read(const struct device *dev, uint8_t *rx_data, const int size)
{
	struct uart_bao1x_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	k_spinlock_key_t key;
	int num = 0;

	key = k_spin_lock(&data->lock);

	while ((num < size) && ((sys_read32(base + UART_VALID) & UART_VALID_READY) != 0U)) {
		rx_data[num] = (uint8_t)sys_read32(base + UART_DATA);
		num++;
	}

	k_spin_unlock(&data->lock, key);

	return num;
}

static int uart_bao1x_irq_tx_ready(const struct device *dev)
{
	struct uart_bao1x_data *data = dev->data;

	return (data->tx_irq_enabled && uart_bao1x_tx_idle(dev)) ? 1 : 0;
}

static int uart_bao1x_irq_tx_complete(const struct device *dev)
{
	return (uart_bao1x_tx_idle(dev) &&
		((sys_read32(DEVICE_MMIO_GET(dev) + UART_STATUS) & UART_STATUS_TX_BUSY) == 0U))
		       ? 1
		       : 0;
}

static int uart_bao1x_irq_rx_ready(const struct device *dev)
{
	struct uart_bao1x_data *data = dev->data;

	return (data->rx_irq_enabled &&
		((sys_read32(DEVICE_MMIO_GET(dev) + UART_VALID) & UART_VALID_READY) != 0U))
		       ? 1
		       : 0;
}

static int uart_bao1x_irq_is_pending(const struct device *dev)
{
	return ((uart_bao1x_irq_tx_ready(dev) != 0) || (uart_bao1x_irq_rx_ready(dev) != 0)) ? 1
											     : 0;
}

static void uart_bao1x_irq_update(const struct device *dev)
{
	/* Nothing is cached: the status functions read the registers */
	ARG_UNUSED(dev);
}

static void uart_bao1x_isr(const struct device *dev)
{
	struct uart_bao1x_data *data = dev->data;

	if (data->callback != NULL) {
		data->callback(dev, data->callback_data);
	}
}

static void uart_bao1x_irq_tx_enable(const struct device *dev)
{
	const struct uart_bao1x_config *cfg = dev->config;
	struct uart_bao1x_data *data = dev->data;
	unsigned int key;

	data->tx_irq_enabled = true;
	irq_enable(cfg->irq_tx);

	/*
	 * The interrupt is a pulse at the end of a transfer, and with none under way
	 * there is none to come, so the callback gets its first call from here.
	 */
	key = irq_lock();
	if (uart_bao1x_tx_idle(dev)) {
		uart_bao1x_isr(dev);
	}
	irq_unlock(key);
}

static void uart_bao1x_irq_tx_disable(const struct device *dev)
{
	const struct uart_bao1x_config *cfg = dev->config;
	struct uart_bao1x_data *data = dev->data;

	irq_disable(cfg->irq_tx);
	data->tx_irq_enabled = false;
}

static void uart_bao1x_irq_rx_enable(const struct device *dev)
{
	const struct uart_bao1x_config *cfg = dev->config;
	struct uart_bao1x_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	k_spinlock_key_t key;
	unsigned int irq_key;

	key = k_spin_lock(&data->lock);

	/* Received bytes go to UART_DATA with either bit, so none is lost in between */
	sys_write32(sys_read32(base + UART_IRQ_EN) | UART_IRQ_EN_RX, base + UART_IRQ_EN);
	sys_write32(sys_read32(base + UART_SETUP) & ~UART_SETUP_POLLING, base + UART_SETUP);
	data->rx_irq_enabled = true;

	k_spin_unlock(&data->lock, key);

	irq_enable(cfg->irq_rx_char);

	/* The interrupt is a pulse for a byte that arrives, not for one that waits */
	irq_key = irq_lock();
	if (uart_bao1x_irq_rx_ready(dev) != 0) {
		uart_bao1x_isr(dev);
	}
	irq_unlock(irq_key);
}

static void uart_bao1x_irq_rx_disable(const struct device *dev)
{
	const struct uart_bao1x_config *cfg = dev->config;
	struct uart_bao1x_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	k_spinlock_key_t key;

	irq_disable(cfg->irq_rx_char);

	key = k_spin_lock(&data->lock);

	sys_write32(sys_read32(base + UART_SETUP) | UART_SETUP_POLLING, base + UART_SETUP);
	sys_write32(sys_read32(base + UART_IRQ_EN) & ~UART_IRQ_EN_RX, base + UART_IRQ_EN);
	data->rx_irq_enabled = false;

	k_spin_unlock(&data->lock, key);
}

static void uart_bao1x_irq_err_enable(const struct device *dev)
{
	const struct uart_bao1x_config *cfg = dev->config;
	struct uart_bao1x_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	sys_write32(sys_read32(base + UART_IRQ_EN) | UART_IRQ_EN_ERR, base + UART_IRQ_EN);
	k_spin_unlock(&data->lock, key);

	irq_enable(cfg->irq_err);
}

static void uart_bao1x_irq_err_disable(const struct device *dev)
{
	const struct uart_bao1x_config *cfg = dev->config;
	struct uart_bao1x_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	k_spinlock_key_t key;

	irq_disable(cfg->irq_err);

	key = k_spin_lock(&data->lock);
	sys_write32(sys_read32(base + UART_IRQ_EN) & ~UART_IRQ_EN_ERR, base + UART_IRQ_EN);
	k_spin_unlock(&data->lock, key);
}

static void uart_bao1x_irq_callback_set(const struct device *dev,
					uart_irq_callback_user_data_t cb, void *user_data)
{
	struct uart_bao1x_data *data = dev->data;

	data->callback = cb;
	data->callback_data = user_data;
}
#endif /* CONFIG_UART_INTERRUPT_DRIVEN */

static DEVICE_API(uart, uart_bao1x_api) = {
	.poll_in = uart_bao1x_poll_in,
	.poll_out = uart_bao1x_poll_out,
	.err_check = uart_bao1x_err_check,
#ifdef CONFIG_UART_USE_RUNTIME_CONFIGURE
	.configure = uart_bao1x_configure,
	.config_get = uart_bao1x_config_get,
#endif
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	.fifo_fill = uart_bao1x_fifo_fill,
	.fifo_read = uart_bao1x_fifo_read,
	.irq_tx_enable = uart_bao1x_irq_tx_enable,
	.irq_tx_disable = uart_bao1x_irq_tx_disable,
	.irq_tx_ready = uart_bao1x_irq_tx_ready,
	.irq_tx_complete = uart_bao1x_irq_tx_complete,
	.irq_rx_enable = uart_bao1x_irq_rx_enable,
	.irq_rx_disable = uart_bao1x_irq_rx_disable,
	.irq_rx_ready = uart_bao1x_irq_rx_ready,
	.irq_err_enable = uart_bao1x_irq_err_enable,
	.irq_err_disable = uart_bao1x_irq_err_disable,
	.irq_is_pending = uart_bao1x_irq_is_pending,
	.irq_update = uart_bao1x_irq_update,
	.irq_callback_set = uart_bao1x_irq_callback_set,
#endif
};

static int uart_bao1x_init(const struct device *dev)
{
	const struct uart_bao1x_config *cfg = dev->config;
	struct uart_bao1x_data *data = dev->data;
	mm_reg_t base;
	int ret;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);
	device_map(&data->buf, (uintptr_t)cfg->buf, UART_BUF_SIZE, K_MEM_CACHE_NONE);
	base = DEVICE_MMIO_GET(dev);

	if (!device_is_ready(cfg->clock_dev)) {
		return -ENODEV;
	}

	ret = clock_control_on(cfg->clock_dev, cfg->clock_subsys);
	if (ret == 0) {
		ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	}
	if (ret != 0) {
		return ret;
	}

	/* Received bytes are polled for until the interrupt for them is enabled */
	sys_write32(0U, base + UART_IRQ_EN);
	sys_write32(UART_SETUP_POLLING, base + UART_SETUP);

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	cfg->irq_config();
#endif

	data->uart_cfg.baudrate = cfg->current_speed;
	data->uart_cfg.parity = UART_CFG_PARITY_NONE;
	data->uart_cfg.stop_bits = UART_CFG_STOP_BITS_1;
	data->uart_cfg.data_bits = UART_CFG_DATA_BITS_8;
	data->uart_cfg.flow_ctrl = UART_CFG_FLOW_CTRL_NONE;

	return uart_bao1x_set_config(dev, &data->uart_cfg);
}

#define UART_BAO1X_IRQ_CONNECT(n, idx)                                                             \
	IRQ_CONNECT(DT_INST_IRQN_BY_IDX(n, idx), 0, uart_bao1x_isr, DEVICE_DT_INST_GET(n), 0)

#define UART_BAO1X_IRQ_CONFIG(n)                                                                   \
	static void uart_bao1x_irq_config_##n(void)                                                \
	{                                                                                          \
		UART_BAO1X_IRQ_CONNECT(n, UART_IRQ_TX);                                            \
		UART_BAO1X_IRQ_CONNECT(n, UART_IRQ_RX_CHAR);                                       \
		UART_BAO1X_IRQ_CONNECT(n, UART_IRQ_ERR);                                           \
	}

#define UART_BAO1X_INIT(n)                                                                         \
	PINCTRL_DT_INST_DEFINE(n);                                                                 \
	IF_ENABLED(CONFIG_UART_INTERRUPT_DRIVEN, (UART_BAO1X_IRQ_CONFIG(n)))                       \
	static uint8_t uart_bao1x_buf_##n[UART_BUF_SIZE] Z_GENERIC_SECTION(                        \
		LINKER_DT_NODE_REGION_NAME(DT_INST_PHANDLE(n, memory_regions)));                   \
	static const struct uart_bao1x_config uart_bao1x_config_##n = {                           \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                                \
		.clock_subsys = (clock_control_subsys_t)DT_INST_CLOCKS_CELL(n, bit),               \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),                                         \
		.buf = uart_bao1x_buf_##n,                                                         \
		.current_speed = DT_INST_PROP(n, current_speed),                                   \
		IF_ENABLED(CONFIG_UART_INTERRUPT_DRIVEN,                                           \
			   (.irq_config = uart_bao1x_irq_config_##n,                               \
			    .irq_tx = DT_INST_IRQN_BY_IDX(n, UART_IRQ_TX),                         \
			    .irq_rx_char = DT_INST_IRQN_BY_IDX(n, UART_IRQ_RX_CHAR),               \
			    .irq_err = DT_INST_IRQN_BY_IDX(n, UART_IRQ_ERR),))                     \
	};                                                                                         \
	static struct uart_bao1x_data uart_bao1x_data_##n;                                         \
	DEVICE_DT_INST_DEFINE(n, uart_bao1x_init, NULL, &uart_bao1x_data_##n,                      \
			      &uart_bao1x_config_##n, PRE_KERNEL_1, CONFIG_SERIAL_INIT_PRIORITY,   \
			      &uart_bao1x_api);

DT_INST_FOREACH_STATUS_OKAY(UART_BAO1X_INIT)
