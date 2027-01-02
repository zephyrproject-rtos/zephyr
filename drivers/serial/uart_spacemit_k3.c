/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-FileCopyrightText: Copyright (c) 2026 Xukai Wang
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT spacemit_k3_uart

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/irq.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#if defined(CONFIG_UART_INTERRUPT_DRIVEN) && defined(CONFIG_SOC_SPACEMIT_K3)
BUILD_ASSERT(IS_ENABLED(CONFIG_SPACEMIT_K3_AIA), "K3 UART interrupts require the K3 AIA backend");
#endif

#if defined(CONFIG_UART_INTERRUPT_DRIVEN) && defined(CONFIG_SPACEMIT_K3_AIA)
BUILD_ASSERT(CONFIG_INTC_INIT_PRIORITY < CONFIG_SERIAL_INIT_PRIORITY,
	     "K3 AIA must be initialized before UART");
#endif

#define UART_RBR 0U
#define UART_THR 0U
#define UART_DLL 0U
#define UART_IER 1U
#define UART_DLM 1U
#define UART_IIR 2U
#define UART_FCR 2U
#define UART_LCR 3U
#define UART_MCR 4U
#define UART_LSR 5U

#define IER_RX       BIT(0)
#define IER_TX       BIT(1)
#define IER_LINE     BIT(2)
#define IER_RTOIE    BIT(4)
#define IER_UUE      BIT(6)
#define IIR_NONE     BIT(0)
#define IIR_ID_MASK  0x0eU
#define IIR_TX       0x02U
#define IIR_RX       0x04U
#define IIR_TIMEOUT  0x0cU
#define FCR_ENABLE   BIT(0)
#define FCR_CLEAR_RX BIT(1)
#define FCR_CLEAR_TX BIT(2)
#define LCR_8N1      0x03U
#define LCR_DLAB     BIT(7)
#define MCR_OUT2     BIT(3)
#define LSR_DR       BIT(0)
#define LSR_OE       BIT(1)
#define LSR_PE       BIT(2)
#define LSR_FE       BIT(3)
#define LSR_BI       BIT(4)
#define LSR_THRE     BIT(5)
#define LSR_TEMT     BIT(6)

struct k3_uart_config {
	DEVICE_MMIO_ROM;
	uint32_t clock_hz;
	uint32_t baud;
	uint8_t reg_shift;
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	void (*irq_config)(const struct device *dev);
#endif
};

struct k3_uart_data {
	DEVICE_MMIO_RAM;
	struct k_spinlock lock;
	uint32_t saved_lsr_errors;
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	uint32_t ier;
	uint32_t iir;
	uart_irq_callback_user_data_t callback;
	void *callback_data;
#endif
};

static uint32_t k3_read(const struct device *dev, uint32_t reg)
{
	const struct k3_uart_config *cfg = dev->config;

	return sys_read32(DEVICE_MMIO_GET(dev) + (reg << cfg->reg_shift));
}

static void k3_write(const struct device *dev, uint32_t reg, uint32_t val)
{
	const struct k3_uart_config *cfg = dev->config;

	sys_write32(val, DEVICE_MMIO_GET(dev) + (reg << cfg->reg_shift));
}

/* Caller holds data->lock. Reading LSR may acknowledge receive errors. */
static uint32_t k3_read_lsr(const struct device *dev)
{
	struct k3_uart_data *data = dev->data;
	uint32_t lsr = k3_read(dev, UART_LSR);

	data->saved_lsr_errors |= lsr & (LSR_OE | LSR_PE | LSR_FE | LSR_BI);
	return lsr;
}

static int k3_poll_in(const struct device *dev, unsigned char *c)
{
	struct k3_uart_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	int ret = -1;

	if (k3_read_lsr(dev) & LSR_DR) {
		*c = (unsigned char)k3_read(dev, UART_RBR);
		ret = 0;
	}
	k_spin_unlock(&data->lock, key);
	return ret;
}

static void k3_poll_out(const struct device *dev, unsigned char c)
{
	struct k3_uart_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	while (!(k3_read_lsr(dev) & LSR_THRE)) {
	}
	k3_write(dev, UART_THR, c);
	k_spin_unlock(&data->lock, key);
}

static int k3_err_check(const struct device *dev)
{
	struct k3_uart_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	uint32_t lsr;
	int err = 0;

	(void)k3_read_lsr(dev);
	lsr = data->saved_lsr_errors;
	data->saved_lsr_errors = 0;
	k_spin_unlock(&data->lock, key);

	if (lsr & LSR_OE) {
		err |= UART_ERROR_OVERRUN;
	}
	if (lsr & LSR_PE) {
		err |= UART_ERROR_PARITY;
	}
	if (lsr & LSR_FE) {
		err |= UART_ERROR_FRAMING;
	}
	if (lsr & LSR_BI) {
		err |= UART_BREAK;
	}
	return err;
}

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
static void k3_irq_mask(const struct device *dev, uint32_t mask, bool enable)
{
	struct k3_uart_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	if (enable) {
		data->ier |= mask;
	} else {
		data->ier &= ~mask;
	}
	/* The IER shadow tracks interrupt enables only. */
	k3_write(dev, UART_IER, data->ier | IER_UUE);
	k_spin_unlock(&data->lock, key);
}

static void k3_tx_enable(const struct device *dev)
{
	k3_irq_mask(dev, IER_TX, true);
}

static void k3_tx_disable(const struct device *dev)
{
	k3_irq_mask(dev, IER_TX, false);
}

static void k3_rx_enable(const struct device *dev)
{
	k3_irq_mask(dev, IER_RX | IER_RTOIE, true);
}

static void k3_rx_disable(const struct device *dev)
{
	k3_irq_mask(dev, IER_RX | IER_RTOIE, false);
}

static void k3_err_enable(const struct device *dev)
{
	k3_irq_mask(dev, IER_LINE, true);
}

static void k3_err_disable(const struct device *dev)
{
	k3_irq_mask(dev, IER_LINE, false);
}

static int k3_fifo_fill(const struct device *dev, const uint8_t *buf, int len)
{
	struct k3_uart_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	int count = 0;

	if (len > 0 && (k3_read_lsr(dev) & LSR_THRE)) {
		k3_write(dev, UART_THR, buf[0]);
		count = 1;
	}
	k_spin_unlock(&data->lock, key);
	return count;
}

static int k3_fifo_read(const struct device *dev, uint8_t *buf, const int len)
{
	struct k3_uart_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	int count = 0;

	while (count < len && (k3_read_lsr(dev) & LSR_DR)) {
		buf[count++] = (uint8_t)k3_read(dev, UART_RBR);
	}
	k_spin_unlock(&data->lock, key);
	return count;
}

static void k3_irq_update(const struct device *dev)
{
	struct k3_uart_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	data->iir = k3_read(dev, UART_IIR);
	k_spin_unlock(&data->lock, key);
}

static int k3_tx_ready(const struct device *dev)
{
	struct k3_uart_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	int ready = (data->ier & IER_TX) && !(data->iir & IIR_NONE) &&
		    (data->iir & IIR_ID_MASK) == IIR_TX && (k3_read_lsr(dev) & LSR_THRE);

	k_spin_unlock(&data->lock, key);
	return ready;
}

static int k3_tx_complete(const struct device *dev)
{
	struct k3_uart_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	uint32_t lsr = k3_read_lsr(dev);

	k_spin_unlock(&data->lock, key);
	return (lsr & (LSR_THRE | LSR_TEMT)) == (LSR_THRE | LSR_TEMT);
}

static int k3_rx_ready(const struct device *dev)
{
	struct k3_uart_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	uint32_t id = data->iir & IIR_ID_MASK;
	int ready = (data->ier & IER_RX) && !(data->iir & IIR_NONE) &&
		    (id == IIR_RX || id == IIR_TIMEOUT) && (k3_read_lsr(dev) & LSR_DR);

	k_spin_unlock(&data->lock, key);
	return ready;
}

static int k3_irq_pending(const struct device *dev)
{
	struct k3_uart_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	int pending = !(data->iir & IIR_NONE);

	k_spin_unlock(&data->lock, key);
	return pending;
}

static void k3_callback_set(const struct device *dev, uart_irq_callback_user_data_t cb,
			    void *user_data)
{
	struct k3_uart_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	data->callback = cb;
	data->callback_data = user_data;
	k_spin_unlock(&data->lock, key);
}

static void k3_isr(const void *arg)
{
	const struct device *dev = arg;
	struct k3_uart_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	uart_irq_callback_user_data_t cb = data->callback;
	void *user_data = data->callback_data;

	k_spin_unlock(&data->lock, key);
	if (cb != NULL) {
		cb(dev, user_data);
	}
}
#endif

static int k3_uart_init(const struct device *dev)
{
	const struct k3_uart_config *cfg = dev->config;
	uint64_t divisor = 0;

	if (cfg->baud == 0U) {
		return -EINVAL;
	}
	if (cfg->clock_hz != 0U) {
		divisor = ((uint64_t)cfg->clock_hz + 8ULL * cfg->baud) / (16ULL * cfg->baud);
		if (divisor == 0U || divisor > 0xffffU) {
			return -EINVAL;
		}
	}

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);
	k3_write(dev, UART_LCR, LCR_8N1);
	k3_write(dev, UART_IER, IER_UUE);

	/* Preserve the firmware divisor when the input frequency is unspecified. */
	if (cfg->clock_hz != 0U) {
		k3_write(dev, UART_LCR, LCR_8N1 | LCR_DLAB);
		k3_write(dev, UART_DLL, divisor & 0xffU);
		k3_write(dev, UART_DLM, (divisor >> 8) & 0xffU);
		k3_write(dev, UART_LCR, LCR_8N1);
	}
	k3_write(dev, UART_MCR, MCR_OUT2);
	/* Trigger RX at one byte, common to XScale and the QEMU 16550 model. */
	k3_write(dev, UART_FCR, FCR_ENABLE | FCR_CLEAR_RX | FCR_CLEAR_TX);
	k3_write(dev, UART_IER, IER_UUE);
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	struct k3_uart_data *data = dev->data;

	data->iir = IIR_NONE;
	cfg->irq_config(dev);
#endif
	return 0;
}

static DEVICE_API(uart, k3_uart_api) = {
	.poll_in = k3_poll_in,
	.poll_out = k3_poll_out,
	.err_check = k3_err_check,
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	.fifo_fill = k3_fifo_fill,
	.fifo_read = k3_fifo_read,
	.irq_tx_enable = k3_tx_enable,
	.irq_tx_disable = k3_tx_disable,
	.irq_tx_ready = k3_tx_ready,
	.irq_tx_complete = k3_tx_complete,
	.irq_rx_enable = k3_rx_enable,
	.irq_rx_disable = k3_rx_disable,
	.irq_rx_ready = k3_rx_ready,
	.irq_err_enable = k3_err_enable,
	.irq_err_disable = k3_err_disable,
	.irq_is_pending = k3_irq_pending,
	.irq_update = k3_irq_update,
	.irq_callback_set = k3_callback_set,
#endif
};

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
#define K3_UART_IRQ(n)                                                                             \
	static void k3_irq_config_##n(const struct device *dev)                                    \
	{                                                                                          \
		ARG_UNUSED(dev);                                                                   \
		IRQ_CONNECT(DT_INST_IRQN(n), 0, k3_isr, DEVICE_DT_INST_GET(n),                     \
			    DT_INST_IRQ(n, flags));                                                \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}
#define K3_UART_IRQ_CFG(n) .irq_config = k3_irq_config_##n,
#else
#define K3_UART_IRQ(n)
#define K3_UART_IRQ_CFG(n)
#endif

#define K3_UART_DEFINE(n)                                                                          \
	K3_UART_IRQ(n)                                                                             \
	static const struct k3_uart_config k3_cfg_##n = {                                          \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
		.clock_hz = DT_INST_PROP_OR(n, clock_frequency, 0),                                \
		.baud = DT_INST_PROP(n, current_speed), .reg_shift = DT_INST_PROP(n, reg_shift),   \
		K3_UART_IRQ_CFG(n)};                                                               \
	static struct k3_uart_data k3_data_##n;                                                    \
	DEVICE_DT_INST_DEFINE(n, k3_uart_init, NULL, &k3_data_##n, &k3_cfg_##n, PRE_KERNEL_1,      \
			      CONFIG_SERIAL_INIT_PRIORITY, &k3_uart_api);

DT_INST_FOREACH_STATUS_OKAY(K3_UART_DEFINE)
