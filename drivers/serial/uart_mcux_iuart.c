/*
 * Copyright (c) 2019, Manivannan Sadhasivam <mani@kernel.org>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nxp_imx_iuart

#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/irq.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/device_mmio.h>
#include <errno.h>
#include <fsl_uart.h>
#include <zephyr/drivers/pinctrl.h>

struct mcux_iuart_config {
	DEVICE_MMIO_ROM;
	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;
	uint32_t baud_rate;
	/* initial parity, 0 for none, 1 for odd, 2 for even */
	uint8_t parity;
	const struct pinctrl_dev_config *pincfg;
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	void (*irq_config_func)(const struct device *dev);
#endif
};

struct mcux_iuart_data {
	DEVICE_MMIO_RAM;
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	uart_irq_callback_user_data_t callback;
	void *cb_data;
	struct k_spinlock lock;
#endif
};

static inline UART_Type *get_base(const struct device *dev)
{
	return (UART_Type *)DEVICE_MMIO_GET(dev);
}

static int mcux_iuart_poll_in(const struct device *dev, unsigned char *c)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	int ret = -1;

	if (UART_GetStatusFlag(get_base(dev), kUART_RxDataReadyFlag)) {
		*c = UART_ReadByte(get_base(dev));
		ret = 0;
	}

	return ret;
}

static void mcux_iuart_poll_out(const struct device *dev, unsigned char c)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	while (!(UART_GetStatusFlag(get_base(dev), kUART_TxReadyFlag))) {
	}

	UART_WriteByte(get_base(dev), c);
}

static int mcux_iuart_err_check(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	int err = 0;

	if (UART_GetStatusFlag(get_base(dev), kUART_RxOverrunFlag)) {
		err |= UART_ERROR_OVERRUN;
		UART_ClearStatusFlag(get_base(dev), kUART_RxOverrunFlag);
	}

	if (UART_GetStatusFlag(get_base(dev), kUART_ParityErrorFlag)) {
		err |= UART_ERROR_PARITY;
		UART_ClearStatusFlag(get_base(dev), kUART_ParityErrorFlag);
	}

	if (UART_GetStatusFlag(get_base(dev), kUART_FrameErrorFlag)) {
		err |= UART_ERROR_FRAMING;
		UART_ClearStatusFlag(get_base(dev), kUART_FrameErrorFlag);
	}

	return err;
}

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
#define MCUX_IUART_TX_IRQS (kUART_TxEmptyEnable | kUART_TxCompleteEnable)

static void mcux_iuart_irq_mask_update(const struct device *dev, uint32_t enable, uint32_t disable)
{
	struct mcux_iuart_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	if (disable != 0U) {
		UART_DisableInterrupts(get_base(dev), disable);
	}
	if (enable != 0U) {
		UART_EnableInterrupts(get_base(dev), enable);
	}

	k_spin_unlock(&data->lock, key);
}

static bool mcux_iuart_irq_active(UART_Type *base, uint32_t enable, uint32_t flag)
{
	return (UART_GetEnabledInterrupts(base) & enable) != 0U && UART_GetStatusFlag(base, flag);
}

static int mcux_iuart_fifo_fill(const struct device *dev,
				const uint8_t *tx_data,
				int len)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	int num_tx = 0U;

	while ((len - num_tx > 0) &&
	       !(get_base(dev)->UTS & UART_UTS_TXFULL_MASK)) {

		UART_WriteByte(get_base(dev), tx_data[num_tx++]);
	}

	if (num_tx > 0) {
		struct mcux_iuart_data *data = dev->data;
		k_spinlock_key_t key = k_spin_lock(&data->lock);

		if ((UART_GetEnabledInterrupts(get_base(dev)) & kUART_TxCompleteEnable) != 0U) {
			UART_DisableInterrupts(get_base(dev), kUART_TxCompleteEnable);
			UART_EnableInterrupts(get_base(dev), kUART_TxEmptyEnable);
		}

		k_spin_unlock(&data->lock, key);
	}

	return num_tx;
}

static int mcux_iuart_fifo_read(const struct device *dev, uint8_t *rx_data,
				const int len)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	int num_rx = 0U;

	while ((len - num_rx > 0) &&
	       (UART_GetStatusFlag(get_base(dev), kUART_RxDataReadyFlag))) {

		rx_data[num_rx++] = UART_ReadByte(get_base(dev));
	}

	return num_rx;
}

static void mcux_iuart_irq_tx_enable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	mcux_iuart_irq_mask_update(dev, kUART_TxEmptyEnable, kUART_TxCompleteEnable);
}

static void mcux_iuart_irq_tx_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	mcux_iuart_irq_mask_update(dev, 0U, MCUX_IUART_TX_IRQS);
}

static int mcux_iuart_irq_tx_complete(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct mcux_iuart_data *data = dev->data;
	UART_Type *base = get_base(dev);
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	bool complete = UART_GetStatusFlag(base, kUART_TxCompleteFlag);

	/*
	 * TXFE and TXDC are level interrupts. While the caller waits for the last character to
	 * shift out of an empty FIFO, interrupt on TXDC instead of TXFE so the ISR is not
	 * re-entered.
	 */
	if (!complete && mcux_iuart_irq_active(base, kUART_TxEmptyEnable, kUART_TxEmptyFlag)) {
		UART_DisableInterrupts(base, kUART_TxEmptyEnable);
		UART_EnableInterrupts(base, kUART_TxCompleteEnable);
	}

	k_spin_unlock(&data->lock, key);

	return complete;
}

static int mcux_iuart_irq_tx_ready(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	uint32_t mask = MCUX_IUART_TX_IRQS;

	return (UART_GetEnabledInterrupts(get_base(dev)) & mask) &&
	       UART_GetStatusFlag(get_base(dev), kUART_TxEmptyFlag);
}

static void mcux_iuart_irq_rx_enable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	uint32_t mask = kUART_RxDataReadyEnable;

	mcux_iuart_irq_mask_update(dev, mask, 0U);
}

static void mcux_iuart_irq_rx_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	uint32_t mask = kUART_RxDataReadyEnable;

	mcux_iuart_irq_mask_update(dev, 0U, mask);
}

static int mcux_iuart_irq_rx_full(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	return (UART_GetStatusFlag(get_base(dev), kUART_RxDataReadyFlag)) != 0U;
}

static int mcux_iuart_irq_rx_pending(const struct device *dev)
{
	uint32_t mask = kUART_RxDataReadyEnable;

	return (UART_GetEnabledInterrupts(get_base(dev)) & mask)
		&& mcux_iuart_irq_rx_full(dev);
}

static void mcux_iuart_irq_err_enable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	uint32_t mask = kUART_RxOverrunEnable | kUART_ParityErrorEnable |
			kUART_FrameErrorEnable;

	mcux_iuart_irq_mask_update(dev, mask, 0U);
}

static void mcux_iuart_irq_err_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	uint32_t mask = kUART_RxOverrunEnable | kUART_ParityErrorEnable |
			kUART_FrameErrorEnable;

	mcux_iuart_irq_mask_update(dev, 0U, mask);
}

static int mcux_iuart_irq_is_pending(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	UART_Type *base = get_base(dev);

	return mcux_iuart_irq_active(base, kUART_TxEmptyEnable, kUART_TxEmptyFlag) ||
	       mcux_iuart_irq_active(base, kUART_TxCompleteEnable, kUART_TxCompleteFlag) ||
	       mcux_iuart_irq_rx_pending(dev);
}

static void mcux_iuart_irq_callback_set(const struct device *dev,
					uart_irq_callback_user_data_t cb,
					void *cb_data)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct mcux_iuart_data *data = dev->data;

	data->callback = cb;
	data->cb_data = cb_data;
}

static void mcux_iuart_isr(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct mcux_iuart_data *data = dev->data;

	if (data->callback) {
		data->callback(dev, data->cb_data);
	}
}
#endif /* CONFIG_UART_INTERRUPT_DRIVEN */

static int mcux_iuart_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct mcux_iuart_config *config = dev->config;
	uart_config_t uart_config;
	uint32_t clock_freq;
	int err;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	if (!device_is_ready(config->clock_dev)) {
		return -ENODEV;
	}

	if (clock_control_get_rate(config->clock_dev, config->clock_subsys,
				   &clock_freq)) {
		return -EINVAL;
	}

	UART_GetDefaultConfig(&uart_config);
	uart_config.enableTx = true;
	uart_config.enableRx = true;
	uart_config.baudRate_Bps = config->baud_rate;

	clock_control_on(config->clock_dev, config->clock_subsys);
	switch (config->parity) {
	case UART_CFG_PARITY_NONE:
		uart_config.parityMode = kUART_ParityDisabled;
		break;
	case UART_CFG_PARITY_EVEN:
		uart_config.parityMode = kUART_ParityEven;
		break;
	case UART_CFG_PARITY_ODD:
		uart_config.parityMode = kUART_ParityOdd;
		break;
	default:
		return -ENOTSUP;
	}

	UART_Init(get_base(dev), &uart_config, clock_freq);

	err = pinctrl_apply_state(config->pincfg, PINCTRL_STATE_DEFAULT);
	if (err) {
		clock_control_off(config->clock_dev, config->clock_subsys);
		return err;
	}

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	config->irq_config_func(dev);
#endif

	return 0;
}

static DEVICE_API(uart, mcux_iuart_driver_api) = {
	.poll_in = mcux_iuart_poll_in,
	.poll_out = mcux_iuart_poll_out,
	.err_check = mcux_iuart_err_check,
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	.fifo_fill = mcux_iuart_fifo_fill,
	.fifo_read = mcux_iuart_fifo_read,
	.irq_tx_enable = mcux_iuart_irq_tx_enable,
	.irq_tx_disable = mcux_iuart_irq_tx_disable,
	.irq_tx_complete = mcux_iuart_irq_tx_complete,
	.irq_tx_ready = mcux_iuart_irq_tx_ready,
	.irq_rx_enable = mcux_iuart_irq_rx_enable,
	.irq_rx_disable = mcux_iuart_irq_rx_disable,
	.irq_rx_ready = mcux_iuart_irq_rx_full,
	.irq_err_enable = mcux_iuart_irq_err_enable,
	.irq_err_disable = mcux_iuart_irq_err_disable,
	.irq_is_pending = mcux_iuart_irq_is_pending,
	.irq_callback_set = mcux_iuart_irq_callback_set,
#endif
};

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
#define MCUX_IUART_IRQ_INIT(n, i)					\
	do {								\
		IRQ_CONNECT(DT_INST_IRQ_BY_IDX(n, i, irq),		\
			    DT_INST_IRQ_BY_IDX(n, i, priority),		\
			    mcux_iuart_isr, DEVICE_DT_INST_GET(n), 0);	\
									\
		irq_enable(DT_INST_IRQ_BY_IDX(n, i, irq));		\
	} while (false)
#define IUART_MCUX_CONFIG_FUNC(n)					\
	static void mcux_iuart_config_func_##n(const struct device *dev) \
	{								\
		MCUX_IUART_IRQ_INIT(n, 0);				\
									\
		IF_ENABLED(DT_INST_IRQ_HAS_IDX(n, 1),			\
			   (MCUX_IUART_IRQ_INIT(n, 1);))		\
	}
#define IUART_MCUX_IRQ_CFG_FUNC_INIT(n)				\
	.irq_config_func = mcux_iuart_config_func_##n
#define IUART_MCUX_INIT_CFG(n)						\
	IUART_MCUX_DECLARE_CFG(n, IUART_MCUX_IRQ_CFG_FUNC_INIT(n))
#else
#define IUART_MCUX_CONFIG_FUNC(n)
#define IUART_MCUX_IRQ_CFG_FUNC_INIT
#define IUART_MCUX_INIT_CFG(n)						\
	IUART_MCUX_DECLARE_CFG(n, IUART_MCUX_IRQ_CFG_FUNC_INIT)
#endif

#define IUART_MCUX_DECLARE_CFG(n, IRQ_FUNC_INIT)			\
static const struct mcux_iuart_config mcux_iuart_##n##_config = {	\
	DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),				\
	.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),		\
	.clock_subsys = (clock_control_subsys_t)DT_INST_CLOCKS_CELL(n, name),\
	.baud_rate = DT_INST_PROP(n, current_speed),			\
	.parity = DT_INST_ENUM_IDX(n, parity),				\
	.pincfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),			\
	IRQ_FUNC_INIT							\
}

#define IUART_MCUX_INIT(n)						\
									\
	static struct mcux_iuart_data mcux_iuart_##n##_data;		\
									\
	static const struct mcux_iuart_config mcux_iuart_##n##_config;\
									\
	DEVICE_DT_INST_DEFINE(n,					\
			    mcux_iuart_init,				\
			    NULL,					\
			    &mcux_iuart_##n##_data,			\
			    &mcux_iuart_##n##_config,			\
			    PRE_KERNEL_1,				\
			    CONFIG_SERIAL_INIT_PRIORITY,		\
			    &mcux_iuart_driver_api);			\
									\
	PINCTRL_DT_INST_DEFINE(n);					\
									\
	IUART_MCUX_CONFIG_FUNC(n)					\
									\
	IUART_MCUX_INIT_CFG(n);

DT_INST_FOREACH_STATUS_OKAY(IUART_MCUX_INIT)
