/*
 * Copyright 2017,2021,2023-2026 NXP
 * Copyright (c) 2020 Softube
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * With device runtime PM enabled, uart_poll_out() acquires its own reference
 * before accessing the UART and releases it after transmission completes.
 *
 * For polling RX, the caller must acquire a reference with a successful
 * pm_device_runtime_get() before calling uart_poll_in(). Hold the reference
 * for the entire RX session, then release it with pm_device_runtime_put().
 */

#define DT_DRV_COMPAT nxp_lpuart

#define LPUART_ASYNC_ENABLE \
	IS_ENABLED(CONFIG_UART_ASYNC_API) && IS_ENABLED(CONFIG_UART_NXP_LPUART_ASYNC_API_SUPPORT)

#include <errno.h>
#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/policy.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/drivers/pinctrl.h>
#if LPUART_ASYNC_ENABLE
#include <zephyr/drivers/dma.h>
#endif
#include <zephyr/logging/log.h>
#include <zephyr/sys/util_macro.h>

#include <zephyr/sys/device_mmio.h>
#include <fsl_lpuart.h>
#if CONFIG_NXP_LP_FLEXCOMM
#include <zephyr/drivers/mfd/nxp_lp_flexcomm.h>
#endif

LOG_MODULE_REGISTER(uart_mcux_lpuart, LOG_LEVEL_ERR);

#define PINCTRL_STATE_FLOWCONTROL PINCTRL_STATE_PRIV_START

/* Helper macros */
#if defined(FSL_FEATURE_LPUART_HAS_MODEM_SUPPORT) && \
	FSL_FEATURE_LPUART_HAS_MODEM_SUPPORT
#define LPUART_HAS_MODEM 1
#endif

#if defined(FSL_FEATURE_LPUART_HAS_MCR) && FSL_FEATURE_LPUART_HAS_MCR
#define LPUART_HAS_MCR 1
#endif

#if defined(CONFIG_PM) && defined(CONFIG_PM_DEVICE) && defined(CONFIG_PM_POLICY_DEVICE_CONSTRAINTS)
#define LPUART_HAS_PM_DEVICE_CONSTRAINTS 1
#endif

#if LPUART_ASYNC_ENABLE && defined(CONFIG_UART_INTERRUPT_DRIVEN)
/* there are already going to be build errors, but at least this message will
 * be the first error from this driver making the reason clear
 */
BUILD_ASSERT(IS_ENABLED(CONFIG_UART_EXCLUSIVE_API_CALLBACKS), ""
		"LPUART must use exclusive api callbacks");
#endif

#if LPUART_ASYNC_ENABLE
struct lpuart_dma_config {
	const struct device *dma_dev;
	const uint32_t dma_channel;
	struct dma_config dma_cfg;
};
#endif /* LPUART_ASYNC_ENABLE */

struct mcux_lpuart_config {
	DEVICE_MMIO_ROM;
	const struct device *clock_dev;
	const struct pinctrl_dev_config *pincfg;
	clock_control_subsys_t clock_subsys;
	/* "source" clocks entry for clock-root programming, or NULL if absent. */
	clock_control_subsys_t clock_cfg;
	uint32_t baud_rate;
	uint8_t flow_ctrl;
	uint8_t parity;
#ifdef LPUART_HAS_PM_DEVICE_CONSTRAINTS
	bool pm_device_constraints;
#endif
	bool rs485_de_active_low;
	bool loopback_en;
	bool single_wire;
	bool tx_invert;
	bool rx_invert;
#ifdef CONFIG_UART_MCUX_LPUART_ISR_SUPPORT
	void (*irq_config_func)(const struct device *dev);
#endif
#if LPUART_ASYNC_ENABLE
	const struct lpuart_dma_config rx_dma_config;
	const struct lpuart_dma_config tx_dma_config;
	/*
	 * When using asynchronous UART API, some DMA controllers (e.g. nxp,4ch-dma)
	 * do not support live reload while the channel is busy.
	 */
	bool rx_dma_live_reload;
#endif /* LPUART_ASYNC_ENABLE */
};

#if LPUART_ASYNC_ENABLE
struct mcux_lpuart_rx_dma_params {
	struct dma_block_config active_dma_block;
	uint8_t *buf;
	size_t buf_len;
	size_t offset;
	size_t counter;
	struct k_timer timeout_timer;
	size_t timeout_us;
};

struct mcux_lpuart_tx_dma_params {
	struct dma_block_config active_dma_block;
	const uint8_t *buf;
	size_t buf_len;
	struct k_work_delayable timeout_work;
	size_t timeout_us;
	/* TX DMA is done; waiting for the frame to leave the shift register. */
	bool wait_tx_complete;
};

struct mcux_lpuart_async_data {
	const struct device *uart_dev;
	struct mcux_lpuart_tx_dma_params tx_dma_params;
	struct mcux_lpuart_rx_dma_params rx_dma_params;
	uint8_t *next_rx_buffer;
	size_t next_rx_buffer_len;
	uart_callback_t user_callback;
	void *user_data;
	/* RX line errors the ISR cleared from STAT, reported by uart_err_check().
	 * Dropped together with the STAT error flags when reception is enabled
	 * or the LPUART is reinitialized.
	 */
	uint32_t rx_errors;
#ifdef CONFIG_PM_DEVICE
	bool rx_active;
#endif
};
#endif

#if defined(CONFIG_UART_EXCLUSIVE_API_CALLBACKS)
enum mcux_lpuart_api {
	LPUART_NONE,
	LPUART_IRQ_DRIVEN,
	LPUART_ASYNC
};
#endif

struct mcux_lpuart_data {
	DEVICE_MMIO_RAM;
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	uart_irq_callback_user_data_t callback;
	void *cb_data;
#endif
#ifdef CONFIG_PM
	bool pm_state_lock_on;
	bool tx_drain_pending;
	bool tx_int_stream_on;
#ifdef CONFIG_PM_DEVICE
	bool rx_irq_stream_on;
#endif
#endif /* CONFIG_PM */
#ifdef CONFIG_PM_DEVICE
	/* Interrupts enabled before suspend, restored on resume (the peripheral
	 * may lose all state if its power domain is collapsed in low power).
	 */
	uint32_t pm_saved_int;
	uint32_t pm_saved_enable;
	bool pm_active;
#if defined(CONFIG_UART_LINE_CTRL) && defined(LPUART_HAS_MODEM)
	uint32_t pm_saved_rts;
#endif
#if defined(CONFIG_UART_LINE_CTRL) && defined(LPUART_HAS_MCR)
	uint32_t pm_saved_dtr;
#endif
#ifdef CONFIG_UART_LINE_CTRL
	bool pm_restore_lines;
#endif
#endif
#if LPUART_ASYNC_ENABLE
	struct mcux_lpuart_async_data async;
#endif
	struct uart_config uart_config;
#if defined(CONFIG_UART_EXCLUSIVE_API_CALLBACKS)
	enum mcux_lpuart_api api_type;
#endif
};

static inline LPUART_Type *get_base(const struct device *dev)
{
	return (LPUART_Type *)DEVICE_MMIO_GET(dev);
}

static inline bool mcux_lpuart_pm_active(const struct device *dev)
{
#ifdef CONFIG_PM_DEVICE
	const struct mcux_lpuart_data *data = dev->data;

	return data->pm_active;
#else
	ARG_UNUSED(dev);
	return true;
#endif
}

static inline bool mcux_lpuart_require_active(const struct device *dev)
{
	bool active = mcux_lpuart_pm_active(dev);

	__ASSERT(active, "LPUART is not active");
	return active;
}

static inline void mcux_lpuart_pm_constraints_get(const struct device *dev)
{
#ifdef LPUART_HAS_PM_DEVICE_CONSTRAINTS
	const struct mcux_lpuart_config *config = dev->config;

	if (config->pm_device_constraints) {
		pm_policy_device_power_lock_get(dev);
		return;
	}
#else
	ARG_UNUSED(dev);
#endif

#ifdef CONFIG_PM
	pm_policy_state_lock_get(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
	pm_policy_state_lock_get(PM_STATE_STANDBY, PM_ALL_SUBSTATES);
#endif
}

static inline void mcux_lpuart_pm_constraints_put(const struct device *dev)
{
#ifdef LPUART_HAS_PM_DEVICE_CONSTRAINTS
	const struct mcux_lpuart_config *config = dev->config;

	if (config->pm_device_constraints) {
		pm_policy_device_power_lock_put(dev);
		return;
	}
#else
	ARG_UNUSED(dev);
#endif

#ifdef CONFIG_PM
	pm_policy_state_lock_put(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
	pm_policy_state_lock_put(PM_STATE_STANDBY, PM_ALL_SUBSTATES);
#endif
}

#ifdef CONFIG_PM
#if defined(CONFIG_UART_INTERRUPT_DRIVEN) || (defined(CONFIG_PM_DEVICE) && LPUART_ASYNC_ENABLE)
static void mcux_lpuart_pm_policy_state_lock_get(const struct device *dev)
{
	struct mcux_lpuart_data *data = dev->data;

	if (!data->pm_state_lock_on) {
		data->pm_state_lock_on = true;
		mcux_lpuart_pm_constraints_get(dev);
	}
}

static void mcux_lpuart_pm_policy_state_lock_put(const struct device *dev)
{
	struct mcux_lpuart_data *data = dev->data;

#ifdef CONFIG_PM_DEVICE
	if (data->tx_drain_pending || data->tx_int_stream_on || data->rx_irq_stream_on) {
		return;
	}
#if LPUART_ASYNC_ENABLE
	if (data->async.rx_active || data->async.tx_dma_params.buf != NULL) {
		return;
	}
#endif
#endif
	if (data->pm_state_lock_on) {
		data->pm_state_lock_on = false;
		mcux_lpuart_pm_constraints_put(dev);
	}
}

#ifdef CONFIG_PM_DEVICE
static void mcux_lpuart_pm_tx_drain(const struct device *dev)
{
	struct mcux_lpuart_data *data = dev->data;
	LPUART_Type *base = get_base(dev);

	if ((base->STAT & LPUART_STAT_TC_MASK) == 0U) {
		data->tx_drain_pending = true;
		LPUART_EnableInterrupts(base, kLPUART_TransmissionCompleteInterruptEnable);
	}
}
#endif
#endif /* CONFIG_UART_INTERRUPT_DRIVEN || (CONFIG_PM_DEVICE && LPUART_ASYNC_ENABLE) */
#endif /* CONFIG_PM */

static int mcux_lpuart_poll_in(const struct device *dev, unsigned char *c)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (!mcux_lpuart_pm_active(dev)) {
		return -1;
	}

	uint32_t flags = LPUART_GetStatusFlags(get_base(dev));
	int ret = -1;

	if (flags & kLPUART_RxDataRegFullFlag) {
		*c = LPUART_ReadByte(get_base(dev));
		ret = 0;
	}

	return ret;
}

static void mcux_lpuart_poll_out(const struct device *dev, unsigned char c)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct mcux_lpuart_config *config = dev->config;
	unsigned int key;
	int ret = pm_device_runtime_get(dev);

	if (ret < 0) {
		LOG_ERR_PM_DEVICE_RUNTIME_GET(dev, ret);
		return;
	}

	if (!mcux_lpuart_require_active(dev)) {
		goto runtime_put;
	}

	/* Each polled write holds its own constraint until the transmission completes. */
	mcux_lpuart_pm_constraints_get(dev);

	/*
	 * Wait for the transmitter with interrupts enabled, then lock interrupts
	 * and check again, as another context may have written in between.
	 */
	while (true) {
		while (!(LPUART_GetStatusFlags(get_base(dev)) & LPUART_STAT_TDRE_MASK)) {
		}

		key = irq_lock();

		if (LPUART_GetStatusFlags(get_base(dev)) & LPUART_STAT_TDRE_MASK) {
			break;
		}

		irq_unlock(key);
	}

	/* Switch TXD pin to output */
	if (config->single_wire) {
		get_base(dev)->CTRL |= LPUART_CTRL_TXDIR(true);
	}

	LPUART_WriteByte(get_base(dev), c);

	/* Switch Pin back to RX direction */
	if (config->single_wire) {
		while (!(get_base(dev)->STAT & LPUART_STAT_TC(1))) {
			/* Wait for shift register to finish with TC bit */
		}
		/* Switch to input/RX mode */
		get_base(dev)->CTRL &= ~(LPUART_CTRL_TXDIR(true));
	}

	irq_unlock(key);

	if (!config->single_wire) {
		while ((get_base(dev)->STAT & LPUART_STAT_TC_MASK) == 0U) {
		}
	}

	mcux_lpuart_pm_constraints_put(dev);

runtime_put:
	ret = pm_device_runtime_put(dev);
	if (ret < 0) {
		LOG_ERR_PM_DEVICE_RUNTIME_PUT(dev, ret);
	}
}

static int mcux_lpuart_err_check(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (!mcux_lpuart_pm_active(dev)) {
		return -EACCES;
	}

	uint32_t flags = LPUART_GetStatusFlags(get_base(dev));
	int err = 0;

	if (flags & kLPUART_RxOverrunFlag) {
		err |= UART_ERROR_OVERRUN;
	}

	if (flags & kLPUART_ParityErrorFlag) {
		err |= UART_ERROR_PARITY;
	}

	if (flags & kLPUART_FramingErrorFlag) {
		err |= UART_ERROR_FRAMING;
	}

	if (flags & kLPUART_NoiseErrorFlag) {
		err |= UART_ERROR_NOISE;
	}

	LPUART_ClearStatusFlags(get_base(dev), kLPUART_RxOverrunFlag |
					      kLPUART_ParityErrorFlag |
					      kLPUART_FramingErrorFlag |
						  kLPUART_NoiseErrorFlag);

#if LPUART_ASYNC_ENABLE
	struct mcux_lpuart_data *data = dev->data;
	unsigned int key = irq_lock();

	err |= data->async.rx_errors;
	data->async.rx_errors = 0U;
	irq_unlock(key);
#endif

	return err;
}

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
static int mcux_lpuart_fifo_fill(const struct device *dev,
				 const uint8_t *tx_data,
				 int len)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (!mcux_lpuart_pm_active(dev)) {
		return 0;
	}

	int num_tx = 0U;

	while ((len - num_tx > 0) &&
	       (LPUART_GetStatusFlags(get_base(dev))
		& LPUART_STAT_TDRE_MASK)) {

		LPUART_WriteByte(get_base(dev), tx_data[num_tx++]);
	}
	return num_tx;
}

static int mcux_lpuart_fifo_read(const struct device *dev, uint8_t *rx_data,
				 const int len)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (!mcux_lpuart_pm_active(dev)) {
		return 0;
	}

	int num_rx = 0U;

	while ((len - num_rx > 0) &&
	       (LPUART_GetStatusFlags(get_base(dev))
		& kLPUART_RxDataRegFullFlag)) {

		rx_data[num_rx++] = LPUART_ReadByte(get_base(dev));
	}

	return num_rx;
}

static void mcux_lpuart_irq_tx_enable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (!mcux_lpuart_require_active(dev)) {
		return;
	}

	uint32_t mask = kLPUART_TxDataRegEmptyInterruptEnable;
#ifdef CONFIG_PM
	struct mcux_lpuart_data *data = dev->data;
	unsigned int key;
#endif

#ifdef CONFIG_PM
	key = irq_lock();
	data->tx_drain_pending = false;
	data->tx_int_stream_on = true;
	/* Transmission complete interrupt no longer required */
	LPUART_DisableInterrupts(get_base(dev),
		kLPUART_TransmissionCompleteInterruptEnable);
	/* Do not allow system to sleep while UART tx is ongoing */
	mcux_lpuart_pm_policy_state_lock_get(dev);
#endif
	LPUART_EnableInterrupts(get_base(dev), mask);
#ifdef CONFIG_PM
	irq_unlock(key);
#endif
}

static void mcux_lpuart_irq_tx_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (!mcux_lpuart_pm_active(dev)) {
		return;
	}

	uint32_t mask = kLPUART_TxDataRegEmptyInterruptEnable;
#ifdef CONFIG_PM
	struct mcux_lpuart_data *data = dev->data;
	unsigned int key;

	key = irq_lock();
#endif

	LPUART_DisableInterrupts(get_base(dev), mask);
#ifdef CONFIG_PM
	data->tx_int_stream_on = false;
#ifdef CONFIG_PM_DEVICE
	mcux_lpuart_pm_tx_drain(dev);
#endif
	mcux_lpuart_pm_policy_state_lock_put(dev);
	irq_unlock(key);
#endif
}

static int mcux_lpuart_irq_tx_complete(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (!mcux_lpuart_pm_active(dev)) {
		/* Suspension is possible only after the last character has left the wire. */
		return 1;
	}

	uint32_t flags = LPUART_GetStatusFlags(get_base(dev));

	return (flags & kLPUART_TransmissionCompleteFlag) != 0U;
}

static int mcux_lpuart_irq_tx_ready(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (!mcux_lpuart_pm_active(dev)) {
		return 0;
	}

	uint32_t mask = kLPUART_TxDataRegEmptyInterruptEnable;
	uint32_t flags = LPUART_GetStatusFlags(get_base(dev));

	return (LPUART_GetEnabledInterrupts(get_base(dev)) & mask)
		&& (flags & LPUART_STAT_TDRE_MASK);
}

static void mcux_lpuart_irq_rx_enable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (!mcux_lpuart_require_active(dev)) {
		return;
	}

	uint32_t mask = kLPUART_RxDataRegFullInterruptEnable | kLPUART_RxOverrunInterruptEnable;

#if defined(CONFIG_PM_DEVICE) && defined(CONFIG_PM)
	struct mcux_lpuart_data *data = dev->data;
	unsigned int key = irq_lock();

	data->rx_irq_stream_on = true;
	mcux_lpuart_pm_policy_state_lock_get(dev);
#endif
	LPUART_EnableInterrupts(get_base(dev), mask);
#if defined(CONFIG_PM_DEVICE) && defined(CONFIG_PM)
	irq_unlock(key);
#endif
}

static void mcux_lpuart_irq_rx_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (!mcux_lpuart_pm_active(dev)) {
		return;
	}

	uint32_t mask = kLPUART_RxDataRegFullInterruptEnable | kLPUART_RxOverrunInterruptEnable;

#if defined(CONFIG_PM_DEVICE) && defined(CONFIG_PM)
	struct mcux_lpuart_data *data = dev->data;
	unsigned int key = irq_lock();
#endif
	LPUART_DisableInterrupts(get_base(dev), mask);
#if defined(CONFIG_PM_DEVICE) && defined(CONFIG_PM)
	data->rx_irq_stream_on = false;
	mcux_lpuart_pm_policy_state_lock_put(dev);
	irq_unlock(key);
#endif
}

static int mcux_lpuart_irq_rx_full(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (!mcux_lpuart_pm_active(dev)) {
		return 0;
	}

	uint32_t flags = LPUART_GetStatusFlags(get_base(dev));

	return (flags & kLPUART_RxDataRegFullFlag) != 0U;
}

static int mcux_lpuart_irq_rx_pending(const struct device *dev)
{
	uint32_t mask = kLPUART_RxDataRegFullInterruptEnable;

	return (LPUART_GetEnabledInterrupts(get_base(dev)) & mask)
		&& mcux_lpuart_irq_rx_full(dev);
}

static void mcux_lpuart_irq_err_enable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (!mcux_lpuart_require_active(dev)) {
		return;
	}

	uint32_t mask = kLPUART_NoiseErrorInterruptEnable |
			kLPUART_FramingErrorInterruptEnable |
			kLPUART_ParityErrorInterruptEnable;

	LPUART_EnableInterrupts(get_base(dev), mask);
}

static void mcux_lpuart_irq_err_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (!mcux_lpuart_require_active(dev)) {
		return;
	}

	uint32_t mask = kLPUART_NoiseErrorInterruptEnable |
			kLPUART_FramingErrorInterruptEnable |
			kLPUART_ParityErrorInterruptEnable;

	LPUART_DisableInterrupts(get_base(dev), mask);
}

static int mcux_lpuart_irq_is_pending(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (!mcux_lpuart_pm_active(dev)) {
		return 0;
	}

	return (mcux_lpuart_irq_tx_ready(dev)
		|| mcux_lpuart_irq_rx_pending(dev));
}

static void mcux_lpuart_irq_callback_set(const struct device *dev,
					 uart_irq_callback_user_data_t cb,
					 void *cb_data)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct mcux_lpuart_data *data = dev->data;

#if defined(CONFIG_UART_EXCLUSIVE_API_CALLBACKS)
	if (data->api_type == LPUART_ASYNC) {
		LOG_ERR("UART irq and async api are exclusive");
	}
#endif

	data->callback = cb;
	data->cb_data = cb_data;

#if defined(CONFIG_UART_EXCLUSIVE_API_CALLBACKS)
	data->async.user_callback = NULL;
	data->async.user_data = NULL;
	data->api_type = LPUART_IRQ_DRIVEN;
#endif
}

#endif /* CONFIG_UART_INTERRUPT_DRIVEN */


#if LPUART_ASYNC_ENABLE
static inline void async_timer_start(struct k_work_delayable *work, size_t timeout_us)
{
	if (timeout_us != SYS_FOREVER_US) {
		LOG_DBG("async timer started for %d us", timeout_us);
		k_work_reschedule(work, K_USEC(timeout_us));
	}
}

static void async_user_callback(const struct device *dev, struct uart_event *evt)
{
	const struct mcux_lpuart_data *data = dev->data;

	if (data->async.user_callback) {
		data->async.user_callback(dev, evt, data->async.user_data);
	}
}

static void async_evt_tx_done(struct device *dev)
{
	struct mcux_lpuart_data *data = dev->data;

	(void)k_work_cancel_delayable(&data->async.tx_dma_params.timeout_work);

	LOG_DBG("TX done: %d", data->async.tx_dma_params.buf_len);
	struct uart_event event = {
		.type = UART_TX_DONE,
		.data.tx.buf = data->async.tx_dma_params.buf,
		.data.tx.len = data->async.tx_dma_params.buf_len
	};

	/* Reset TX Buffer */
	data->async.tx_dma_params.buf = NULL;
	data->async.tx_dma_params.buf_len = 0U;

#if defined(CONFIG_PM_DEVICE) && defined(CONFIG_PM)
	mcux_lpuart_pm_policy_state_lock_put(dev);
#endif
	async_user_callback(dev, &event);
}

static void async_evt_rx_rdy(const struct device *dev)
{
	struct mcux_lpuart_data *data = dev->data;
	struct mcux_lpuart_rx_dma_params *dma_params = &data->async.rx_dma_params;
	unsigned int key;
	uint8_t *buf;
	size_t counter;
	size_t offset;
	size_t len;

	/*
	 * Snapshot buf/counter/offset under irq_lock() (ISR + workqueue update rx_dma_params).
	 * Locals ensure len = counter - offset uses a consistent view (prevents underflow).
	 * Keep lock short: snapshot + offset update only; log/callback outside critical section.
	 */
	key = irq_lock();
	buf = dma_params->buf;
	counter = dma_params->counter;
	offset = dma_params->offset;

	len = counter - offset;

	/* Update the current pos for new data */
	dma_params->offset = counter;
	irq_unlock(key);

	struct uart_event event = {
		.type = UART_RX_RDY,
		.data.rx.buf = buf,
		.data.rx.len = len,
		.data.rx.offset = offset
	};

	LOG_DBG("RX Ready: (len: %zu off: %zu buf: %p)", event.data.rx.len,
		event.data.rx.offset, (void *)event.data.rx.buf);

	/* Only send event for new data */
	if (event.data.rx.len > 0) {
		/*
		 * Drop lines the CPU may have fetched while the DMA was writing. Flush
		 * first so data sharing a cache line with the buffer is not discarded.
		 */
		(void)sys_cache_data_flush_and_invd_range(&buf[offset], len);
		async_user_callback(dev, &event);
	}
}

static void async_evt_rx_buf_request(const struct device *dev)
{
	struct uart_event evt = {
		.type = UART_RX_BUF_REQUEST,
	};

	async_user_callback(dev, &evt);
}

static void async_evt_rx_buf_release(const struct device *dev)
{
	struct mcux_lpuart_data *data = (struct mcux_lpuart_data *)dev->data;
	unsigned int key;
	uint8_t *released_buf;

	/* Snapshot the buffer pointer atomically for the event payload. */
	key = irq_lock();
	released_buf = data->async.rx_dma_params.buf;
	irq_unlock(key);

	struct uart_event evt = {
		.type = UART_RX_BUF_RELEASED,
		.data.rx_buf.buf = released_buf,
	};

	async_user_callback(dev, &evt);

	/*
	 * Clear RX state, but avoid clobbering a new buffer if RX was restarted or
	 * swapped concurrently.
	 */
	key = irq_lock();
	if (data->async.rx_dma_params.buf == released_buf) {
		data->async.rx_dma_params.buf = NULL;
		data->async.rx_dma_params.buf_len = 0U;
		data->async.rx_dma_params.offset = 0U;
		data->async.rx_dma_params.counter = 0U;
	}
	irq_unlock(key);
}

static void mcux_lpuart_async_rx_flush(const struct device *dev)
{
	struct dma_status status;
	struct mcux_lpuart_data *data = dev->data;
	const struct mcux_lpuart_config *config = dev->config;

	const int get_status_result = dma_get_status(config->rx_dma_config.dma_dev,
						     config->rx_dma_config.dma_channel,
						     &status);

	if (get_status_result == 0) {
		size_t buf_len;
		size_t counter;
		size_t rx_rcv_len;
		bool notify = false;
		unsigned int key;

		key = irq_lock();
		buf_len = data->async.rx_dma_params.buf_len;
		counter = data->async.rx_dma_params.counter;
		irq_unlock(key);

		if (buf_len >= status.pending_length) {
			rx_rcv_len = buf_len - status.pending_length;

			if (status.pending_length && rx_rcv_len > counter) {
				key = irq_lock();
				if (rx_rcv_len > data->async.rx_dma_params.counter) {
					data->async.rx_dma_params.counter = rx_rcv_len;
					notify = true;
				}
				irq_unlock(key);
			}
		} else {
			LOG_WRN("RX DMA status pending_length > buf_len (%u > %zu)",
				status.pending_length, buf_len);
		}

		if (notify) {
			async_evt_rx_rdy(dev);
		}
	} else {
		LOG_ERR("Error getting DMA status");
	}
}

static int mcux_lpuart_rx_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (!mcux_lpuart_pm_active(dev)) {
		return -EFAULT;
	}

	LOG_INF("Disabling UART RX DMA");
	const struct mcux_lpuart_config *config = dev->config;
	struct mcux_lpuart_data *data = (struct mcux_lpuart_data *)dev->data;
	LPUART_Type *lpuart = get_base(dev);
	const unsigned int key = irq_lock();

	LPUART_EnableRx(lpuart, false);
	k_timer_stop(&data->async.rx_dma_params.timeout_timer);
	LPUART_DisableInterrupts(lpuart, kLPUART_IdleLineInterruptEnable |
					 kLPUART_RxOverrunInterruptEnable |
					 kLPUART_NoiseErrorInterruptEnable |
					 kLPUART_FramingErrorInterruptEnable |
					 kLPUART_ParityErrorInterruptEnable);
	LPUART_ClearStatusFlags(lpuart, kLPUART_IdleLineFlag |
					kLPUART_RxOverrunFlag |
					kLPUART_ParityErrorFlag |
					kLPUART_FramingErrorFlag |
					kLPUART_NoiseErrorFlag);
	LPUART_EnableRxDMA(lpuart, false);

	/* No active RX buffer, cannot disable */
	if (!data->async.rx_dma_params.buf) {
		LOG_DBG("No buffers to release from RX DMA!");
	} else {
		mcux_lpuart_async_rx_flush(dev);
		async_evt_rx_buf_release(dev);
		if (data->async.next_rx_buffer != NULL) {
			data->async.rx_dma_params.buf = data->async.next_rx_buffer;
			data->async.rx_dma_params.buf_len = data->async.next_rx_buffer_len;
			data->async.next_rx_buffer = NULL;
			data->async.next_rx_buffer_len = 0;
			/* Release the next buffer as well */
			async_evt_rx_buf_release(dev);
		}
		data->async.rx_dma_params.buf = NULL;
	}
	const int ret = dma_stop(config->rx_dma_config.dma_dev,
				 config->rx_dma_config.dma_channel);

	if (ret != 0) {
		LOG_ERR("Error stopping rx DMA. Reason: %x", ret);
	}
#ifdef CONFIG_PM_DEVICE
	if (ret == 0) {
		data->async.rx_active = false;
#ifdef CONFIG_PM
		mcux_lpuart_pm_policy_state_lock_put(dev);
#endif
	}
#endif
	LOG_DBG("RX: Disabled");
	struct uart_event disabled_event = {
		.type = UART_RX_DISABLED
	};

	async_user_callback(dev, &disabled_event);
	irq_unlock(key);
	return ret;
}

static void prepare_rx_dma_block_config(const struct device *dev)
{
	struct mcux_lpuart_data *data = (struct mcux_lpuart_data *)dev->data;
	LPUART_Type *lpuart = get_base(dev);
	struct mcux_lpuart_rx_dma_params *rx_dma_params = &data->async.rx_dma_params;

	assert(rx_dma_params->buf != NULL);
	assert(rx_dma_params->buf_len > 0);

	struct dma_block_config *head_block_config = &rx_dma_params->active_dma_block;

	head_block_config->dest_address = (uint32_t)rx_dma_params->buf;
	head_block_config->source_address = LPUART_GetDataRegisterAddress(lpuart);
	head_block_config->dest_addr_adj = DMA_ADDR_ADJ_INCREMENT;
	head_block_config->source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
	head_block_config->block_size = rx_dma_params->buf_len;
	head_block_config->dest_scatter_en = true;
}

static int configure_and_start_rx_dma(
	const struct mcux_lpuart_config *config, struct mcux_lpuart_data *data,
	LPUART_Type *lpuart)
{
	LOG_DBG("Configuring and Starting UART RX DMA");
	int ret = dma_config(config->rx_dma_config.dma_dev,
			     config->rx_dma_config.dma_channel,
			     (struct dma_config *)&config->rx_dma_config.dma_cfg);

	if (ret != 0) {
		LOG_ERR("Failed to Configure RX DMA: err: %d", ret);
		return ret;
	}
	ret = dma_start(config->rx_dma_config.dma_dev, config->rx_dma_config.dma_channel);
	if (ret < 0) {
		LOG_ERR("Failed to start DMA(Rx) Ch %d(%d)",
			config->rx_dma_config.dma_channel,
			ret);
		return ret;
	}
	LPUART_EnableRxDMA(lpuart, true);
	return ret;
}

static int uart_mcux_lpuart_dma_replace_rx_buffer(const struct device *dev)
{
	struct mcux_lpuart_data *data = (struct mcux_lpuart_data *)dev->data;
	const struct mcux_lpuart_config *config = dev->config;
	LPUART_Type *lpuart = get_base(dev);

	LOG_DBG("Replacing RX buffer, new length: %d", data->async.next_rx_buffer_len);
	/* There must be a buffer to replace this one with */
	assert(data->async.next_rx_buffer != NULL);
	assert(data->async.next_rx_buffer_len != 0U);

	const int success =
		dma_reload(config->rx_dma_config.dma_dev, config->rx_dma_config.dma_channel,
			   LPUART_GetDataRegisterAddress(lpuart),
			   (uint32_t)data->async.next_rx_buffer, data->async.next_rx_buffer_len);

	if (success != 0) {
		LOG_ERR("Error %d reloading DMA with next RX buffer", success);
	}

	return success;
}

static int mcux_lpuart_tx_abort(const struct device *dev);

static void dma_callback(const struct device *dma_dev, void *callback_arg, uint32_t channel,
			 int dma_status)
{
	struct device *dev = (struct device *)callback_arg;
	const struct mcux_lpuart_config *config = dev->config;
	LPUART_Type *lpuart = get_base(dev);
	struct mcux_lpuart_data *data = (struct mcux_lpuart_data *)dev->data;
	int ret;

	if (!mcux_lpuart_pm_active(dev)) {
		return;
	}

	LOG_DBG("DMA call back on channel %d", channel);
	struct dma_status status;
	const int get_status_result = dma_get_status(dma_dev, channel, &status);

	if (get_status_result < 0) {
		LOG_ERR("error on status get: %d", get_status_result);
	} else {
		LOG_DBG("DMA Status: b: %d dir: %d len_remain: %d", status.busy, status.dir,
			status.pending_length);
	}

	if (dma_status < 0) {
		LOG_ERR("Got error : %d", dma_status);
	}


	if (channel == config->tx_dma_config.dma_channel) {
		LOG_DBG("TX Channel");
		LPUART_EnableTxDMA(lpuart, false);

		/* Stop the TX DMA channel after completion. Required on nxp,4ch-dma to
		 * prevent repeated IRQs; harmless on eDMA where the channel is already idle.
		 */
		ret = dma_stop(config->tx_dma_config.dma_dev, config->tx_dma_config.dma_channel);
		if (ret != 0) {
			LOG_ERR("Error stopping TX DMA. Reason: %d", ret);
		}

		if (dma_status < 0) {
			/* Treat DMA errors as abort, not TX_DONE. */
			(void)mcux_lpuart_tx_abort(dev);
			return;
		}

		/* The DMA only filled the data register; the frame is still in the
		 * shift register.  UART_TX_DONE means the buffer was transmitted,
		 * so defer it to the transmission-complete interrupt.  Reporting it
		 * here truncates the last frames for a caller that drives the line
		 * right after, such as dropping an RS-485 driver enable.
		 */
		data->async.tx_dma_params.wait_tx_complete = true;
		LPUART_EnableInterrupts(lpuart, kLPUART_TransmissionCompleteInterruptEnable);
	} else if (channel == config->rx_dma_config.dma_channel) {
		LOG_DBG("RX Channel");
		struct mcux_lpuart_rx_dma_params *rx_dma_params = &data->async.rx_dma_params;

		/* The RX Event indicates DMA transfer is complete and full buffer is available. */
		rx_dma_params->counter = rx_dma_params->buf_len;

		LOG_DBG("Current Buf (%x) full, swapping to new buf: %x",
			(uint32_t)rx_dma_params->buf,
			(uint32_t)data->async.next_rx_buffer);
		async_evt_rx_rdy(dev);
		if (!mcux_lpuart_pm_active(dev)) {
			return;
		}
		async_evt_rx_buf_release(dev);
		if (!mcux_lpuart_pm_active(dev)) {
			return;
		}

		/* Remember the buf so it can be released after it is done. */
		rx_dma_params->buf = data->async.next_rx_buffer;
		rx_dma_params->buf_len = data->async.next_rx_buffer_len;
		data->async.next_rx_buffer = NULL;
		data->async.next_rx_buffer_len = 0U;

		/* A new buffer was available (and already loaded into the DMA engine on device
		 * with eDMA)
		 */
		if (rx_dma_params->buf != NULL && rx_dma_params->buf_len > 0) {
			/*
			 * For MCXC 4-channel DMA we cannot preload the next buffer while busy.
			 * Re-arm DMA here (DMA driver has cleared busy before invoking callback).
			 */
			if (config->rx_dma_live_reload == false) {
				ret = dma_reload(config->rx_dma_config.dma_dev,
						 config->rx_dma_config.dma_channel,
						 LPUART_GetDataRegisterAddress(lpuart),
						 (uint32_t)rx_dma_params->buf,
						 rx_dma_params->buf_len);
				if (ret != 0) {
					LOG_ERR("Failed to reload RX DMA (4ch) (%d)", ret);
				}

				ret = dma_start(config->rx_dma_config.dma_dev,
						config->rx_dma_config.dma_channel);
				if (ret != 0) {
					LOG_ERR("Failed to start RX DMA (4ch) (%d)", ret);
				}
			}

			/* Request the next buffer */
			async_evt_rx_buf_request(dev);
		} else {
			/* Buffer full without valid next buffer, disable RX DMA */
			LOG_INF("Disabled RX DMA, no valid next buffer ");
			mcux_lpuart_rx_disable(dev);
		}
	} else {
		LOG_ERR("Got unexpected DMA Channel: %d", channel);
	}
}

static void mcux_lpuart_configure_async(const struct device *dev);

static int mcux_lpuart_callback_set(const struct device *dev, uart_callback_t callback,
				    void *user_data)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (!mcux_lpuart_pm_active(dev)) {
		return -EACCES;
	}

	struct mcux_lpuart_data *data = dev->data;

#if defined(CONFIG_UART_EXCLUSIVE_API_CALLBACKS)
	if (data->api_type == LPUART_IRQ_DRIVEN) {
		LOG_ERR("UART irq and async api are exclusive");
		return -ENOTSUP;
	}
#endif

	data->async.user_callback = callback;
	data->async.user_data = user_data;

#if defined(CONFIG_UART_EXCLUSIVE_API_CALLBACKS)
	data->callback = NULL;
	data->cb_data = NULL;
	data->api_type = LPUART_ASYNC;
#endif

	mcux_lpuart_configure_async(dev);
	return 0;
}

static int mcux_lpuart_tx(const struct device *dev, const uint8_t *buf, size_t len,
			  int32_t timeout_us)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (!mcux_lpuart_pm_active(dev)) {
		return -EACCES;
	}

	struct mcux_lpuart_data *data = dev->data;
	const struct mcux_lpuart_config *config = dev->config;
	LPUART_Type *lpuart = get_base(dev);

	unsigned int key = irq_lock();

	/* If a previous transfer is still in progress, the async UART API requires -EBUSY. */
	struct dma_status status;
	const int get_status_result = dma_get_status(config->tx_dma_config.dma_dev,
						     config->tx_dma_config.dma_channel,
						     &status);

	if (get_status_result < 0) {
		irq_unlock(key);
		LOG_ERR("Failed to get DMA(Tx) status (%d)", get_status_result);
		return get_status_result;
	}

	if (status.busy || data->async.tx_dma_params.buf != NULL) {
		irq_unlock(key);
		LOG_DBG("UART TX transfer still active");
		return -EBUSY;
	}

	int ret;

	LPUART_EnableTxDMA(lpuart, false);

	(void)sys_cache_data_flush_range((void *)buf, len);

	data->async.tx_dma_params.active_dma_block.source_address = (uint32_t)buf;
	data->async.tx_dma_params.active_dma_block.dest_address =
		LPUART_GetDataRegisterAddress(lpuart);
	data->async.tx_dma_params.active_dma_block.source_addr_adj = DMA_ADDR_ADJ_INCREMENT;
	data->async.tx_dma_params.active_dma_block.dest_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
	data->async.tx_dma_params.active_dma_block.block_size = len;
	data->async.tx_dma_params.active_dma_block.next_block = NULL;

	ret = dma_config(config->tx_dma_config.dma_dev,
			 config->tx_dma_config.dma_channel,
			 (struct dma_config *)&config->tx_dma_config.dma_cfg);

	if (ret != 0) {
		LOG_ERR("Error configuring UART DMA: %x", ret);
		irq_unlock(key);
		return ret;
	}

	LOG_DBG("Starting UART DMA TX Ch %u",
		config->tx_dma_config.dma_channel);
	ret = dma_start(config->tx_dma_config.dma_dev,
			config->tx_dma_config.dma_channel);
	if (ret != 0) {
		LOG_ERR("Failed to start DMA(Tx) Ch %u (%d)",
			config->tx_dma_config.dma_channel, ret);
		irq_unlock(key);
		return ret;
	}

	data->async.tx_dma_params.buf = buf;
	data->async.tx_dma_params.buf_len = len;
#if defined(CONFIG_PM_DEVICE) && defined(CONFIG_PM)
	mcux_lpuart_pm_policy_state_lock_get(dev);
#endif
	LPUART_EnableTxDMA(lpuart, true);
	if (timeout_us > 0 &&
	    data->uart_config.flow_ctrl == UART_CFG_FLOW_CTRL_RTS_CTS) {
		async_timer_start(&data->async.tx_dma_params.timeout_work,
				  timeout_us);
	}
	irq_unlock(key);
	return 0;
}

static int mcux_lpuart_tx_abort(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (!mcux_lpuart_pm_active(dev)) {
		return -EACCES;
	}

	struct mcux_lpuart_data *data = dev->data;
	const struct mcux_lpuart_config *config = dev->config;
	LPUART_Type *lpuart = get_base(dev);
	unsigned int key = irq_lock();

	if (data->async.tx_dma_params.buf == NULL) {
		irq_unlock(key);
		LOG_DBG("No active UART TX transfer to abort");
		return -EFAULT;
	}

	LPUART_EnableTxDMA(lpuart, false);
	/* An aborted transfer must not report TX_DONE from the armed TC. */
	LPUART_DisableInterrupts(lpuart, kLPUART_TransmissionCompleteInterruptEnable);
	data->async.tx_dma_params.wait_tx_complete = false;
	(void)k_work_cancel_delayable(&data->async.tx_dma_params.timeout_work);
	struct dma_status status;
	const int get_status_result = dma_get_status(config->tx_dma_config.dma_dev,
						     config->tx_dma_config.dma_channel,
						     &status);

	if (get_status_result < 0) {
		LOG_ERR("Error querying TX DMA Status during abort.");
	}

	const size_t bytes_transmitted = (get_status_result == 0) ?
			 data->async.tx_dma_params.buf_len - status.pending_length : 0;

	const int ret = dma_stop(config->tx_dma_config.dma_dev, config->tx_dma_config.dma_channel);

	if (ret == 0) {
		struct uart_event tx_aborted_event = {
			.type = UART_TX_ABORTED,
			.data.tx.buf = data->async.tx_dma_params.buf,
			.data.tx.len = bytes_transmitted
		};

		data->async.tx_dma_params.buf = NULL;
		data->async.tx_dma_params.buf_len = 0U;
#if defined(CONFIG_PM_DEVICE) && defined(CONFIG_PM)
		mcux_lpuart_pm_tx_drain(dev);
		mcux_lpuart_pm_policy_state_lock_put(dev);
#endif
		irq_unlock(key);
		async_user_callback(dev, &tx_aborted_event);
		return 0;
	}

	irq_unlock(key);
	return ret;
}

static int mcux_lpuart_rx_enable(const struct device *dev, uint8_t *buf, const size_t len,
				 const int32_t timeout_us)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (!mcux_lpuart_pm_active(dev)) {
		return -EACCES;
	}

	LOG_DBG("Enabling UART RX DMA");
	struct mcux_lpuart_data *data = dev->data;
	const struct mcux_lpuart_config *config = dev->config;
	LPUART_Type *lpuart = get_base(dev);

	struct mcux_lpuart_rx_dma_params *rx_dma_params = &data->async.rx_dma_params;

	unsigned int key = irq_lock();
	struct dma_status status;
	const int get_status_result = dma_get_status(config->rx_dma_config.dma_dev,
						     config->rx_dma_config.dma_channel,
						     &status);

	if (get_status_result < 0) {
		irq_unlock(key);
		LOG_ERR("Failed to get DMA(Rx) status (%d)", get_status_result);
		return get_status_result;
	}

	if (status.busy) {
		irq_unlock(key);
		LOG_DBG("UART RX busy (DMA ch %u)", config->rx_dma_config.dma_channel);
		return -EBUSY;
	}

	/* Keep dirty lines from being evicted over data written by the DMA */
	(void)sys_cache_data_flush_and_invd_range(buf, len);

	rx_dma_params->timeout_us = timeout_us;
	rx_dma_params->buf = buf;
	rx_dma_params->buf_len = len;
	rx_dma_params->offset = 0U;
	rx_dma_params->counter = 0U;
	data->async.next_rx_buffer = NULL;
	data->async.next_rx_buffer_len = 0U;

	prepare_rx_dma_block_config(dev);
	const int ret = configure_and_start_rx_dma(config, data, lpuart);

	if (ret != 0) {
		rx_dma_params->buf = NULL;
		rx_dma_params->buf_len = 0U;
		irq_unlock(key);
		return ret;
	}

#ifdef CONFIG_PM_DEVICE
	data->async.rx_active = true;
#ifdef CONFIG_PM
	mcux_lpuart_pm_policy_state_lock_get(dev);
#endif
#endif
	LPUART_EnableInterrupts(lpuart, kLPUART_IdleLineInterruptEnable |
				       kLPUART_RxOverrunInterruptEnable |
				       kLPUART_NoiseErrorInterruptEnable |
				       kLPUART_FramingErrorInterruptEnable |
				       kLPUART_ParityErrorInterruptEnable);

	/* Request the next buffer for when this buffer is full for continuous reception */
	async_evt_rx_buf_request(dev);

	/* Clear these status flags as they can prevent the UART device from receiving data */
	LPUART_ClearStatusFlags(get_base(dev), kLPUART_RxOverrunFlag | kLPUART_ParityErrorFlag |
							kLPUART_FramingErrorFlag |
							kLPUART_NoiseErrorFlag);
	/* Errors of a previous reception do not apply to this one */
	data->async.rx_errors = 0U;
	LPUART_EnableRx(lpuart, true);
	irq_unlock(key);
	return ret;
}

static int mcux_lpuart_rx_buf_rsp(const struct device *dev, uint8_t *buf, size_t len)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (!mcux_lpuart_pm_active(dev)) {
		return -EACCES;
	}

	struct mcux_lpuart_data *data = dev->data;
	const struct mcux_lpuart_config *config = dev->config;
	unsigned int key;
	int ret = 0;

	key = irq_lock();
	assert(data->async.next_rx_buffer == NULL);
	assert(data->async.next_rx_buffer_len == 0);
	(void)sys_cache_data_flush_and_invd_range(buf, len);
	data->async.next_rx_buffer = buf;
	data->async.next_rx_buffer_len = len;

	/*
	 * eDMA supports live reload/linked RX, so attempt to preload the next buffer.
	 *
	 * NXP MCXC 4-channel DMA (nxp,4ch-dma) rejects dma_reload() while busy.
	 * For that controller, defer buffer programming to the DMA completion callback.
	 */
	if (config->rx_dma_live_reload == true) {
		ret = uart_mcux_lpuart_dma_replace_rx_buffer(dev);
	}

	irq_unlock(key);
	return ret;
}

static void mcux_lpuart_async_rx_timeout(struct k_timer *timer)
{
	struct mcux_lpuart_rx_dma_params *rx_params = CONTAINER_OF(timer,
								   struct mcux_lpuart_rx_dma_params,
								   timeout_timer);
	struct mcux_lpuart_async_data *async_data = CONTAINER_OF(rx_params,
								 struct mcux_lpuart_async_data,
								 rx_dma_params);
	const struct device *dev = async_data->uart_dev;

	LOG_DBG("RX timeout");
	mcux_lpuart_async_rx_flush(dev);
}

static void mcux_lpuart_async_tx_timeout(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct mcux_lpuart_tx_dma_params *tx_params = CONTAINER_OF(dwork,
								   struct mcux_lpuart_tx_dma_params,
								   timeout_work);
	struct mcux_lpuart_async_data *async_data = CONTAINER_OF(tx_params,
								 struct mcux_lpuart_async_data,
								 tx_dma_params);
	const struct device *dev = async_data->uart_dev;

	LOG_DBG("TX timeout");
	(void)mcux_lpuart_tx_abort(dev);
}

#endif /* LPUART_ASYNC_ENABLE */

#if CONFIG_UART_MCUX_LPUART_ISR_SUPPORT

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
static inline void mcux_lpuart_irq_driven_isr(const struct device *dev,
					      struct mcux_lpuart_data *data,
					      const struct mcux_lpuart_config *config,
					      const uint32_t status) {
	if (data->callback) {
		data->callback(dev, data->cb_data);
	}

	if ((status & kLPUART_RxOverrunFlag) != 0U && mcux_lpuart_pm_active(dev)) {
		LPUART_ClearStatusFlags(get_base(dev), kLPUART_RxOverrunFlag);
	}
}
#endif

#if LPUART_ASYNC_ENABLE
static inline void mcux_lpuart_async_isr(const struct device *dev,
					 struct mcux_lpuart_data *data,
					 const struct mcux_lpuart_config *config,
					 const uint32_t status) {
	/* TC is cleared by hardware only on the next data register write, so it
	 * has to be masked here or it re-fires.  The flag, not api_type, is the
	 * guard: this ISR also runs for instances that never use the async API,
	 * and uart_tx() without uart_callback_set() arms TC while api_type is
	 * still LPUART_NONE, which would then never disarm it.
	 */
	if ((status & kLPUART_TransmissionCompleteFlag) != 0U &&
	    data->async.tx_dma_params.wait_tx_complete) {
		LPUART_DisableInterrupts(get_base(dev),
					 kLPUART_TransmissionCompleteInterruptEnable);
		data->async.tx_dma_params.wait_tx_complete = false;
		async_evt_tx_done((struct device *)dev);
		/* The completion callback can release the last runtime reference. */
		if (!mcux_lpuart_pm_active(dev)) {
			return;
		}
	}

	/*
	 * Handle RX errors first. With CONFIG_UART_MCUX_LPUART_ASYNC_RX_STOP_ON_ERROR
	 * they stop reception, making idle-line processing pointless. Per the async
	 * UART API contract, UART_RX_STOPPED must be followed by UART_RX_BUF_RELEASED
	 * (for each buffer) and UART_RX_DISABLED. mcux_lpuart_rx_disable() provides
	 * that full teardown sequence.
	 *
	 * Otherwise only the flags are cleared. The receiver never stops on these
	 * errors, but while STAT[OR] is set no further data is stored in the FIFO.
	 */
	if (status & (kLPUART_RxOverrunFlag | kLPUART_ParityErrorFlag |
		      kLPUART_FramingErrorFlag | kLPUART_NoiseErrorFlag)) {
		enum uart_rx_stop_reason reason = 0;

		if (status & kLPUART_RxOverrunFlag) {
			reason |= UART_ERROR_OVERRUN;
		}
		if (status & kLPUART_ParityErrorFlag) {
			reason |= UART_ERROR_PARITY;
		}
		if (status & kLPUART_FramingErrorFlag) {
			reason |= UART_ERROR_FRAMING;
		}
		if (status & kLPUART_NoiseErrorFlag) {
			reason |= UART_ERROR_NOISE;
		}

		LPUART_ClearStatusFlags(get_base(dev), kLPUART_RxOverrunFlag |
						      kLPUART_ParityErrorFlag |
						      kLPUART_FramingErrorFlag |
						      kLPUART_NoiseErrorFlag);

#ifdef CONFIG_UART_MCUX_LPUART_ASYNC_RX_STOP_ON_ERROR
		struct uart_event event = {
			.type = UART_RX_STOPPED,
			.data.rx_stop.reason = reason,
		};
		async_user_callback(dev, &event);
		if (mcux_lpuart_pm_active(dev)) {
			mcux_lpuart_rx_disable(dev);
		}
		return;
#else
		data->async.rx_errors |= reason;
#endif
	}

	if (status & kLPUART_IdleLineFlag) {
		if (data->async.rx_dma_params.timeout_us == 0) {
			mcux_lpuart_async_rx_flush(dev);
		} else if (data->async.rx_dma_params.timeout_us != SYS_FOREVER_US) {
			k_timer_start(&data->async.rx_dma_params.timeout_timer,
				      K_USEC(data->async.rx_dma_params.timeout_us), K_NO_WAIT);
		}
		if (mcux_lpuart_pm_active(dev)) {
			LPUART_ClearStatusFlags(get_base(dev), kLPUART_IdleLineFlag);
		}
	}
}
#endif

static void mcux_lpuart_isr(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (!mcux_lpuart_pm_active(dev)) {
		return;
	}

	struct mcux_lpuart_data *data = dev->data;

	const uint32_t status = LPUART_GetStatusFlags(get_base(dev));

#if LPUART_ASYNC_ENABLE || defined(CONFIG_UART_INTERRUPT_DRIVEN)
	const struct mcux_lpuart_config *config = dev->config;
#endif

#if defined(CONFIG_PM) && defined(CONFIG_PM_DEVICE)
	if ((status & kLPUART_TransmissionCompleteFlag) != 0U && data->tx_drain_pending) {
		LPUART_DisableInterrupts(get_base(dev),
					 kLPUART_TransmissionCompleteInterruptEnable);
		data->tx_drain_pending = false;
		mcux_lpuart_pm_policy_state_lock_put(dev);
	}
#endif

#if LPUART_ASYNC_ENABLE && defined(CONFIG_UART_INTERRUPT_DRIVEN)
	if (data->api_type == LPUART_IRQ_DRIVEN) {
		mcux_lpuart_irq_driven_isr(dev, data, config, status);
	} else if (data->api_type == LPUART_ASYNC) {
		mcux_lpuart_async_isr(dev, data, config, status);
	}
#elif defined(CONFIG_UART_INTERRUPT_DRIVEN)
	mcux_lpuart_irq_driven_isr(dev, data, config, status);
#elif LPUART_ASYNC_ENABLE
	mcux_lpuart_async_isr(dev, data, config, status);
#endif /* API */
}
#endif /* CONFIG_UART_MCUX_LPUART_ISR_SUPPORT */

static int mcux_lpuart_config_pinctrl(const struct device *dev, uint8_t flow_ctrl)
{
	const struct mcux_lpuart_config *config = dev->config;

	if (flow_ctrl) {
		const struct pinctrl_state *state;
		int ret = pinctrl_lookup_state(config->pincfg, PINCTRL_STATE_FLOWCONTROL, &state);

		if (ret == 0) {
			return pinctrl_apply_state_direct(config->pincfg, state);
		}
		if (ret != -ENOENT) {
			return ret;
		}
		LOG_WRN("Flow control pins not defined, using default state");
	}

	return pinctrl_apply_state(config->pincfg, PINCTRL_STATE_DEFAULT);
}

#if LPUART_HAS_MODEM
static int mcux_lpuart_config_flowctrl(uint8_t flow_ctrl, lpuart_config_t *uart_config)
{
	switch (flow_ctrl) {
	case UART_CFG_FLOW_CTRL_NONE:
	case UART_CFG_FLOW_CTRL_RS485:
		uart_config->enableTxCTS = false;
		uart_config->enableRxRTS = false;
		break;

	case UART_CFG_FLOW_CTRL_RTS_CTS:
		uart_config->enableTxCTS = true;
		uart_config->enableRxRTS = true;
		break;

	default:
		return -ENOTSUP;
	}

	return 0;
}
#else
static int mcux_lpuart_config_flowctrl(uint8_t flow_ctrl, lpuart_config_t *uart_config)
{
	if (flow_ctrl != UART_CFG_FLOW_CTRL_NONE) {
		return -ENOTSUP;
	}

	return 0;
}
#endif /* LPUART_HAS_MODEM */

static int mcux_lpuart_configure_basic(const struct uart_config *cfg,
				       lpuart_config_t *uart_config)
{
	int ret;

	LPUART_GetDefaultConfig(uart_config);

	/* Translate UART API enum to LPUART enum from HAL */
	switch (cfg->parity) {
	case UART_CFG_PARITY_NONE:
		uart_config->parityMode = kLPUART_ParityDisabled;
		break;
	case UART_CFG_PARITY_ODD:
		uart_config->parityMode = kLPUART_ParityOdd;
		break;
	case UART_CFG_PARITY_EVEN:
		uart_config->parityMode = kLPUART_ParityEven;
		break;
	default:
		return -ENOTSUP;
	}

	switch (cfg->data_bits) {
#if defined(FSL_FEATURE_LPUART_HAS_7BIT_DATA_SUPPORT) && \
	FSL_FEATURE_LPUART_HAS_7BIT_DATA_SUPPORT
	case UART_CFG_DATA_BITS_7:
		uart_config->dataBitsCount  = kLPUART_SevenDataBits;
		break;
#endif
	case UART_CFG_DATA_BITS_8:
		uart_config->dataBitsCount  = kLPUART_EightDataBits;
		break;
	default:
		return -ENOTSUP;
	}

#if defined(FSL_FEATURE_LPUART_HAS_STOP_BIT_CONFIG_SUPPORT) && \
	FSL_FEATURE_LPUART_HAS_STOP_BIT_CONFIG_SUPPORT
	switch (cfg->stop_bits) {
	case UART_CFG_STOP_BITS_1:
		uart_config->stopBitCount = kLPUART_OneStopBit;
		break;
	case UART_CFG_STOP_BITS_2:
		uart_config->stopBitCount = kLPUART_TwoStopBit;
		break;
	default:
		return -ENOTSUP;
	}
#endif

	/* Configure for Flow Control option */
	if (!IS_ENABLED(LPUART_HAS_MCR) && cfg->flow_ctrl == UART_CFG_FLOW_CTRL_DTR_DSR) {
		return -ENOTSUP;
	}

	ret = mcux_lpuart_config_flowctrl(cfg->flow_ctrl, uart_config);
	if (ret) {
		return ret;
	}

	uart_config->baudRate_Bps = cfg->baudrate;
	uart_config->enableRx = false;
	/* Leave TX disabled until the driver has configured RS-485 RTS. */
	uart_config->enableTx = false;

	/* Count the idle character from the stop bit, so trailing 1 data bits of the
	 * last character are not taken as idle time. The async API uses the idle line
	 * interrupt to end a reception.
	 */
	uart_config->rxIdleType = kLPUART_IdleTypeStopBit;
	uart_config->rxIdleConfig = kLPUART_IdleCharacter1;

	return 0;
}

#if LPUART_ASYNC_ENABLE
static void mcux_lpuart_configure_async(const struct device *dev)
{
	struct mcux_lpuart_data *data = dev->data;

	data->async.next_rx_buffer = NULL;
	data->async.next_rx_buffer_len = 0;
	data->async.uart_dev = dev;
	k_timer_init(&data->async.rx_dma_params.timeout_timer, mcux_lpuart_async_rx_timeout, NULL);
	k_work_init_delayable(&data->async.tx_dma_params.timeout_work,
			      mcux_lpuart_async_tx_timeout);

#if defined(FSL_FEATURE_LPUART_HAS_FIFO) && FSL_FEATURE_LPUART_HAS_FIFO
	/* Clearing the fifo of any junk received before the async rx enable was called */
	while (LPUART_GetRxFifoCount(get_base(dev)) > 0) {
		LPUART_ReadByte(get_base(dev));
	}
#else
	while ((LPUART_GetStatusFlags(get_base(dev)) & kLPUART_RxDataRegFullFlag) != 0U) {
		LPUART_ReadByte(get_base(dev));
	}
#endif
}
#endif

static int mcux_lpuart_configure_init(const struct device *dev,
				      const lpuart_config_t *uart_config, uint8_t flow_ctrl)
{
	const struct mcux_lpuart_config *config = dev->config;
#if LPUART_ASYNC_ENABLE
	struct mcux_lpuart_data *data = dev->data;
#endif
	uint32_t clock_freq;
	int ret;

	if (!device_is_ready(config->clock_dev)) {
		return -ENODEV;
	}

	ret = clock_control_configure(config->clock_dev, config->clock_subsys, NULL);
	if (ret != 0) {
		/* Check if error is due to lack of support */
		if (ret != -ENOSYS) {
			/* Real error occurred */
			LOG_ERR("Failed to configure clock: %d", ret);
			return ret;
		}
	}

	if (config->clock_cfg != NULL) {
		/*
		 * This instance describes its own clock source; apply it while the
		 * peripheral clock is still gated off. The cells are opaque here and
		 * interpreted by the clock controller.
		 */
		ret = clock_control_configure(config->clock_dev, config->clock_cfg, NULL);
		if (ret != 0) {
			LOG_ERR("Failed to configure clock source: %d", ret);
			return ret;
		}
	}

	ret = clock_control_on(config->clock_dev, config->clock_subsys);
	if (ret) {
		return ret;
	}

	ret = clock_control_get_rate(config->clock_dev, config->clock_subsys,
								&clock_freq);
	if (ret) {
		LOG_ERR("Failed to get clock rate: %d", ret);
		return -EINVAL;
	}

	status_t status = LPUART_Init(get_base(dev), uart_config, clock_freq);

	if (status != kStatus_Success) {
		LOG_ERR("Unable to initialize LPUART (%d)", status);
		return -EINVAL;
	}

#if LPUART_ASYNC_ENABLE
	/* LPUART_Init() clears the STAT error flags. Errors received with the
	 * previous configuration do not apply to the new one.
	 */
	data->async.rx_errors = 0U;
#endif

#ifdef LPUART_HAS_MODEM
	if (flow_ctrl == UART_CFG_FLOW_CTRL_RS485) {
		/* Set the LPUART into RS485 mode (tx driver enable using RTS) */
		get_base(dev)->MODIR |= LPUART_MODIR_TXRTSE(true);
		if (!config->rs485_de_active_low) {
			get_base(dev)->MODIR |= LPUART_MODIR_TXRTSPOL(1);
		}
	}
#else
	ARG_UNUSED(flow_ctrl);
#endif

	if (config->loopback_en) {
		/* Set the LPUART into loopback mode */
		get_base(dev)->CTRL |= LPUART_CTRL_LOOPS_MASK;
		get_base(dev)->CTRL &= ~LPUART_CTRL_RSRC_MASK;
	} else if (config->single_wire) {
		/* Enable the single wire / half-duplex mode, only possible when
		 * loopback is disabled. We need a critical section to prevent
		 * the UART firing an interrupt during mode switch
		 */
		unsigned int key = irq_lock();

		get_base(dev)->CTRL |= (LPUART_CTRL_LOOPS_MASK | LPUART_CTRL_RSRC_MASK);
		irq_unlock(key);
	} else {
#ifdef LPUART_CTRL_TXINV
		/* Only invert TX in full-duplex mode */
		if (config->tx_invert) {
			get_base(dev)->CTRL |= LPUART_CTRL_TXINV(1);
		}
#endif
	}

#ifdef LPUART_STAT_RXINV
	if (config->rx_invert) {
		get_base(dev)->STAT |= LPUART_STAT_RXINV(1);
	}
#endif

	return 0;
}

#ifdef CONFIG_UART_USE_RUNTIME_CONFIGURE
static int mcux_lpuart_config_get(const struct device *dev, struct uart_config *cfg)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct mcux_lpuart_data *data = dev->data;
	*cfg = data->uart_config;
	return 0;
}

static int mcux_lpuart_configure(const struct device *dev,
				 const struct uart_config *cfg)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct mcux_lpuart_data *data = dev->data;
	LPUART_Type *base;
	lpuart_config_t uart_config;
	bool change_pins;
	uint32_t enable_mask, int_mask;
	unsigned int key;
	int ret;

	if (!mcux_lpuart_pm_active(dev)) {
		return -EACCES;
	}

	ret = mcux_lpuart_configure_basic(cfg, &uart_config);
	if (ret != 0) {
		return ret;
	}

	base = get_base(dev);

	/* Wait for Transmission Complete Flag -- bounded. Under continuous
	 * TX this flag may never set, and an unbounded wait parks the
	 * calling thread for the full duration of the traffic (observed:
	 * a 15 s stall per boot). On timeout, leave the peripheral
	 * untouched and report busy so the caller can quiesce and retry;
	 * proceeding would disable the receiver mid-frame and destroy the
	 * byte being received.
	 *
	 * 300 ms covers this driver's worst-case 12-bit frame (start + 8
	 * data + parity + 2 stop, 240 ms) at 50 baud, the slowest standard
	 * rate, so a transmitter finishing its last frame never times out.
	 * Slower rates are still configurable; for those the bound is an
	 * intentional policy limit: fail fast with a retryable -EBUSY
	 * rather than wait an arbitrary multiple of the frame time.
	 */
	if (!WAIT_FOR((base->STAT & LPUART_STAT_TC_MASK) != 0U,
		      300U * USEC_PER_MSEC, k_busy_wait(100U))) {
		return -EBUSY;
	}

	key = irq_lock();
	if ((base->STAT & LPUART_STAT_TC_MASK) == 0U) {
		irq_unlock(key);
		return -EBUSY;
	}

	int_mask = LPUART_GetEnabledInterrupts(base);
	LPUART_DisableInterrupts(base, int_mask);
	enable_mask = base->CTRL & (LPUART_CTRL_TE_MASK | LPUART_CTRL_RE_MASK);
	base->CTRL &= ~(LPUART_CTRL_TE_MASK | LPUART_CTRL_RE_MASK);
	irq_unlock(key);

	/* A pin configuration error must not reset the running configuration. */
	change_pins = IS_ENABLED(LPUART_HAS_MODEM) && cfg->flow_ctrl != data->uart_config.flow_ctrl;
	if (change_pins) {
		ret = mcux_lpuart_config_pinctrl(dev, cfg->flow_ctrl);
	}
	if (ret == 0) {
		ret = mcux_lpuart_configure_init(dev, &uart_config, cfg->flow_ctrl);
	}

	if (ret == 0) {
		enable_mask = LPUART_CTRL_TE_MASK | LPUART_CTRL_RE_MASK;
		/* Cache the applied configuration for the next power-up. */
		data->uart_config = *cfg;
	} else if (change_pins) {
		int pin_ret = mcux_lpuart_config_pinctrl(dev, data->uart_config.flow_ctrl);

		if (pin_ret != 0) {
			LOG_ERR("Unable to restore LPUART pins (%d)", pin_ret);
		}
	}

	key = irq_lock();
	base->CTRL |= enable_mask;
	LPUART_EnableInterrupts(base, int_mask);
	irq_unlock(key);

	if (ret != 0) {
		return ret;
	}

	/* wait for hardware init */
	k_sleep(K_MSEC(1));

	return 0;
}
#endif /* CONFIG_UART_USE_RUNTIME_CONFIGURE */

#ifdef CONFIG_UART_LINE_CTRL
#if LPUART_HAS_MODEM
static void mcux_lpuart_line_ctrl_set_rts(const struct device *dev, uint32_t val)
{
	uint32_t old_ctrl = get_base(dev)->CTRL;

	/* Disable Transmitter and Receiver */
	get_base(dev)->CTRL &= ~(LPUART_CTRL_TE_MASK | LPUART_CTRL_RE_MASK);

	if (val >= 1U) {
		/* Reset TXRTS to set RXRTSE bit, this provides high-level on RTS line */
		get_base(dev)->MODIR &= ~(LPUART_MODIR_TXRTSPOL_MASK | LPUART_MODIR_TXRTSE_MASK);
		get_base(dev)->MODIR |= LPUART_MODIR_RXRTSE_MASK;
	} else {
		/* Set TXRTSE to reset RXRTSE bit,this provide low-level on RTS line*/
		get_base(dev)->MODIR &= ~(LPUART_MODIR_RXRTSE_MASK);
		get_base(dev)->MODIR |= (LPUART_MODIR_TXRTSPOL_MASK | LPUART_MODIR_TXRTSE_MASK);
	}

	/* Restore Transmitter and Receiver */
	get_base(dev)->CTRL = old_ctrl;
}
#else
#define mcux_lpuart_line_ctrl_set_rts(dev, val) ret = -ENOTSUP
#endif /* LPUART_HAS_MODEM */

#if LPUART_HAS_MCR
static void mcux_lpuart_set_dtr(const struct device *dev, uint32_t val)
{
	if (val >= 1U) {
		/* assert DTR_b */
		get_base(dev)->MCR &= ~LPUART_MCR_DTR_MASK;
	} else {
		/* deassert DTR_b */
		get_base(dev)->MCR |= LPUART_MCR_DTR_MASK;
	}
}
#else
#define mcux_lpuart_set_dtr(dev, val) ret = -ENOTSUP
#endif /* LPUART_HAS_MCR */

static int mcux_lpuart_line_ctrl_set(const struct device *dev,
		uint32_t ctrl, uint32_t val)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (!mcux_lpuart_pm_active(dev)) {
		return -EACCES;
	}

	int ret = 0;

	switch (ctrl) {
	case UART_LINE_CTRL_RTS:
		mcux_lpuart_line_ctrl_set_rts(dev, val);
		break;

	case UART_LINE_CTRL_DTR:
		mcux_lpuart_set_dtr(dev, val);
		break;

	default:
		ret = -ENOTSUP;
	}

	return ret;
}

#if LPUART_HAS_MCR
static int mcux_lpuart_line_ctrl_get(const struct device *dev,
	uint32_t ctrl, uint32_t *val)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (!mcux_lpuart_pm_active(dev)) {
		return -EACCES;
	}

	int ret = 0;

	switch (ctrl) {
	case UART_LINE_CTRL_DSR:
		*val = (get_base(dev)->MSR & LPUART_MSR_DSR_MASK) >> LPUART_MSR_DSR_SHIFT;
		break;

	case UART_LINE_CTRL_DCD:
		*val = (get_base(dev)->MSR & LPUART_MSR_DCD_MASK) >> LPUART_MSR_DCD_SHIFT;
		break;

	default:
		ret = -ENOTSUP;
	}

	return ret;
}
#else
static int mcux_lpuart_line_ctrl_get(const struct device *dev,
	uint32_t ctrl, uint32_t *val)
{
	return -ENOTSUP;
}
#endif /* LPUART_HAS_MCR */
#endif /* CONFIG_UART_LINE_CTRL */

#ifdef CONFIG_PM_DEVICE
static int mcux_lpuart_pm_set_clock(const struct device *dev, bool enable)
{
	const struct mcux_lpuart_config *config = dev->config;

	/* MCXN's LP_FLEXCOMM clock is shared with the wrapper's other functions. */
	if (!IS_ENABLED(CONFIG_SOC_FAMILY_MCXA)) {
		return 0;
	}

	if (enable) {
		return clock_control_on(config->clock_dev, config->clock_subsys);
	}

	return clock_control_off(config->clock_dev, config->clock_subsys);
}

static int mcux_lpuart_pm_apply_sleep_pins(const struct device *dev, bool *has_sleep)
{
	const struct mcux_lpuart_config *config = dev->config;
	const struct pinctrl_state *state;
	int ret = pinctrl_lookup_state(config->pincfg, PINCTRL_STATE_SLEEP, &state);

	if (has_sleep != NULL) {
		*has_sleep = ret == 0;
	}
	if (ret == -ENOENT) {
		return 0;
	}
	if (ret == 0) {
		ret = pinctrl_apply_state_direct(config->pincfg, state);
	}
	if (ret != 0) {
		LOG_ERR("Unable to apply LPUART sleep pin state (%d)", ret);
	}
	return ret;
}

static int mcux_lpuart_pm_suspend(const struct device *dev)
{
	struct mcux_lpuart_data *data = dev->data;
	LPUART_Type *base = get_base(dev);
	const uint32_t busy_ctrl_mask = LPUART_CTRL_RIE_MASK | LPUART_CTRL_TIE_MASK |
					LPUART_CTRL_TCIE_MASK;
	unsigned int key = irq_lock();
	uint32_t enabled_irqs;
	uint32_t enable_mask;
	bool has_sleep;
	int ret;

	/* Leave TX completion to the existing interrupt handler. */
	if ((base->CTRL & busy_ctrl_mask) != 0U || (base->STAT & LPUART_STAT_TC_MASK) == 0U) {
		irq_unlock(key);
		return -EBUSY;
	}
#if LPUART_ASYNC_ENABLE
	if (data->async.rx_active || data->async.tx_dma_params.buf != NULL ||
	    (base->BAUD & LPUART_BAUD_RDMAE_MASK) != 0U) {
		irq_unlock(key);
		return -EBUSY;
	}
#endif

#if defined(CONFIG_UART_LINE_CTRL) && defined(LPUART_HAS_MODEM)
	data->pm_saved_rts = base->MODIR & (LPUART_MODIR_RXRTSE_MASK | LPUART_MODIR_TXRTSE_MASK |
					   LPUART_MODIR_TXRTSPOL_MASK);
#endif
#if defined(CONFIG_UART_LINE_CTRL) && defined(LPUART_HAS_MCR)
	data->pm_saved_dtr = base->MCR & LPUART_MCR_DTR_MASK;
#endif
	enabled_irqs = LPUART_GetEnabledInterrupts(base);
	LPUART_DisableInterrupts(base, enabled_irqs);
	enable_mask = base->CTRL & (LPUART_CTRL_TE_MASK | LPUART_CTRL_RE_MASK);
	base->CTRL &= ~(LPUART_CTRL_TE_MASK | LPUART_CTRL_RE_MASK);
	/* A pending IRQ must not access the UART while its clock is stopped. */
	data->pm_active = false;
	irq_unlock(key);

	ret = mcux_lpuart_pm_apply_sleep_pins(dev, &has_sleep);
	if (ret == 0) {
		ret = mcux_lpuart_pm_set_clock(dev, false);
	}
	if (ret != 0) {
		if (has_sleep) {
			int pin_ret = mcux_lpuart_config_pinctrl(dev, data->uart_config.flow_ctrl);

			if (pin_ret != 0) {
				LOG_ERR("Unable to restore LPUART pins (%d)", pin_ret);
			}
		}
		key = irq_lock();
		base->CTRL |= enable_mask;
		data->pm_active = true;
		LPUART_EnableInterrupts(base, enabled_irqs);
		irq_unlock(key);
		return ret;
	}

	data->pm_saved_int = enabled_irqs;
	data->pm_saved_enable = enable_mask;
#ifdef CONFIG_UART_LINE_CTRL
	data->pm_restore_lines = true;
#endif
	return 0;
}
#endif /* CONFIG_PM_DEVICE */

static int mcux_lpuart_pm_turn_on(const struct device *dev)
{
#ifdef CONFIG_PM_DEVICE
	const struct mcux_lpuart_config *config = dev->config;
#endif
	struct mcux_lpuart_data *data = dev->data;
	lpuart_config_t uart_config;
	int ret = mcux_lpuart_configure_basic(&data->uart_config, &uart_config);

	if (ret == 0) {
		ret = mcux_lpuart_configure_init(dev, &uart_config, data->uart_config.flow_ctrl);
	}

#if defined(CONFIG_PM_DEVICE) && defined(CONFIG_UART_LINE_CTRL)
	if (ret == 0 && data->pm_restore_lines) {
#ifdef LPUART_HAS_MODEM
		const uint32_t rts_mask = LPUART_MODIR_RXRTSE_MASK | LPUART_MODIR_TXRTSE_MASK |
					  LPUART_MODIR_TXRTSPOL_MASK;

		get_base(dev)->MODIR = (get_base(dev)->MODIR & ~rts_mask) | data->pm_saved_rts;
#endif
#ifdef LPUART_HAS_MCR
		get_base(dev)->MCR = (get_base(dev)->MCR & ~LPUART_MCR_DTR_MASK) |
				    data->pm_saved_dtr;
#endif
	}
#endif

#ifdef CONFIG_PM_DEVICE
	if (ret == 0) {
		ret = mcux_lpuart_pm_apply_sleep_pins(dev, NULL);
	}
	if (device_is_ready(config->clock_dev)) {
		int clock_ret = mcux_lpuart_pm_set_clock(dev, false);

		if (clock_ret != 0) {
			LOG_ERR("Unable to stop LPUART clock (%d)", clock_ret);
			if (ret == 0) {
				ret = clock_ret;
			}
		}
	}
#endif

	/* A failed setup is not an unsupported TURN_ON action. */
	return ret == -ENOTSUP ? -EIO : ret;
}

static int mcux_lpuart_pm_resume(const struct device *dev)
{
	struct mcux_lpuart_data *data = dev->data;
	LPUART_Type *base = get_base(dev);
	uint32_t enable_mask = LPUART_CTRL_TE_MASK | LPUART_CTRL_RE_MASK;
	int ret = mcux_lpuart_config_pinctrl(dev, data->uart_config.flow_ctrl);

#ifdef CONFIG_PM_DEVICE
	if (ret == 0) {
		ret = mcux_lpuart_pm_set_clock(dev, true);
	}
#endif

	if (ret != 0) {
#ifdef CONFIG_PM_DEVICE
		(void)mcux_lpuart_pm_apply_sleep_pins(dev, NULL);
#endif
		return ret;
	}

#ifdef CONFIG_PM_DEVICE
	unsigned int key = irq_lock();

	enable_mask = data->pm_saved_enable;
#endif

	base->CTRL |= enable_mask;
#ifdef CONFIG_PM_DEVICE
	data->pm_active = true;
	LPUART_EnableInterrupts(base, data->pm_saved_int);
	irq_unlock(key);
#endif
	return 0;
}

static int mcux_lpuart_pm_action(const struct device *dev, enum pm_device_action action)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	switch (action) {
	case PM_DEVICE_ACTION_TURN_ON:
		return mcux_lpuart_pm_turn_on(dev);
	case PM_DEVICE_ACTION_RESUME:
		return mcux_lpuart_pm_resume(dev);
#ifdef CONFIG_PM_DEVICE
	case PM_DEVICE_ACTION_SUSPEND:
		return mcux_lpuart_pm_suspend(dev);
#endif
	case PM_DEVICE_ACTION_TURN_OFF:
		return 0;
	default:
		return -ENOTSUP;
	}
}

static int mcux_lpuart_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct mcux_lpuart_config *config = dev->config;
	struct mcux_lpuart_data *data = dev->data;
	struct uart_config *uart_api_config = &data->uart_config;
	int err;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	uart_api_config->baudrate = config->baud_rate;
	uart_api_config->parity = config->parity;
	uart_api_config->stop_bits = UART_CFG_STOP_BITS_1;
	uart_api_config->data_bits = UART_CFG_DATA_BITS_8;
	uart_api_config->flow_ctrl = config->flow_ctrl;
#ifdef CONFIG_PM_DEVICE
	/* The first resume has no suspend snapshot. */
	data->pm_saved_enable = LPUART_CTRL_TE_MASK | LPUART_CTRL_RE_MASK;
#endif

	err = pm_device_driver_init(dev, mcux_lpuart_pm_action);
	if (err < 0) {
		return err;
	}

#ifdef CONFIG_UART_MCUX_LPUART_ISR_SUPPORT
	config->irq_config_func(dev);
#endif

#ifdef CONFIG_UART_EXCLUSIVE_API_CALLBACKS
	data->api_type = LPUART_NONE;
#endif

#ifdef CONFIG_PM
	data->pm_state_lock_on = false;
	data->tx_drain_pending = false;
	data->tx_int_stream_on = false;
#endif

	return 0;
}

static DEVICE_API(uart, mcux_lpuart_driver_api) = {
	.poll_in = mcux_lpuart_poll_in,
	.poll_out = mcux_lpuart_poll_out,
	.err_check = mcux_lpuart_err_check,
#ifdef CONFIG_UART_USE_RUNTIME_CONFIGURE
	.configure = mcux_lpuart_configure,
	.config_get = mcux_lpuart_config_get,
#endif
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	.fifo_fill = mcux_lpuart_fifo_fill,
	.fifo_read = mcux_lpuart_fifo_read,
	.irq_tx_enable = mcux_lpuart_irq_tx_enable,
	.irq_tx_disable = mcux_lpuart_irq_tx_disable,
	.irq_tx_complete = mcux_lpuart_irq_tx_complete,
	.irq_tx_ready = mcux_lpuart_irq_tx_ready,
	.irq_rx_enable = mcux_lpuart_irq_rx_enable,
	.irq_rx_disable = mcux_lpuart_irq_rx_disable,
	.irq_rx_ready = mcux_lpuart_irq_rx_full,
	.irq_err_enable = mcux_lpuart_irq_err_enable,
	.irq_err_disable = mcux_lpuart_irq_err_disable,
	.irq_is_pending = mcux_lpuart_irq_is_pending,
	.irq_callback_set = mcux_lpuart_irq_callback_set,
#endif
#if LPUART_ASYNC_ENABLE
	.callback_set = mcux_lpuart_callback_set,
	.tx = mcux_lpuart_tx,
	.tx_abort = mcux_lpuart_tx_abort,
	.rx_enable = mcux_lpuart_rx_enable,
	.rx_buf_rsp = mcux_lpuart_rx_buf_rsp,
	.rx_disable = mcux_lpuart_rx_disable,
#endif /* LPUART_ASYNC_ENABLE */
#ifdef CONFIG_UART_LINE_CTRL
	.line_ctrl_set = mcux_lpuart_line_ctrl_set,
	.line_ctrl_get = mcux_lpuart_line_ctrl_get,
#endif  /* CONFIG_UART_LINE_CTRL */
};


#ifdef CONFIG_UART_MCUX_LPUART_ISR_SUPPORT
#define MCUX_LPUART_IRQ_INSTALL(n, i)					\
	do {								\
		IRQ_CONNECT(DT_INST_IRQN_BY_IDX(n, i),			\
			    DT_INST_IRQ_BY_IDX(n, i, priority),		\
			    mcux_lpuart_isr, DEVICE_DT_INST_GET(n), 0);	\
									\
		irq_enable(DT_INST_IRQ_BY_IDX(n, i, irq));		\
	} while (false)
#define MCUX_LPUART_IRQS_INSTALL(n)					\
		IF_ENABLED(DT_INST_IRQ_HAS_IDX(n, 0),			\
			   (MCUX_LPUART_IRQ_INSTALL(n, 0);))		\
		IF_ENABLED(DT_INST_IRQ_HAS_IDX(n, 1),			\
			   (MCUX_LPUART_IRQ_INSTALL(n, 1);))
/* When using LP Flexcomm driver, register the interrupt handler
 * so we receive notification from the LP Flexcomm interrupt handler.
 */
#define MCUX_LPUART_LPFLEXCOMM_IRQ_CONFIG(n)				\
	nxp_lp_flexcomm_setirqhandler(DEVICE_DT_GET(DT_INST_PARENT(n)),	\
					DEVICE_DT_INST_GET(n),		\
					LP_FLEXCOMM_PERIPH_LPUART,	\
					mcux_lpuart_isr)
#define MCUX_LPUART_IRQ_INIT(n) .irq_config_func = mcux_lpuart_config_func_##n,
#define MCUX_LPUART_IRQ_DEFINE(n)						\
	static void mcux_lpuart_config_func_##n(const struct device *dev)	\
	{									\
		COND_CODE_1(DT_NODE_HAS_COMPAT(DT_INST_PARENT(n), nxp_lp_flexcomm), \
			    (MCUX_LPUART_LPFLEXCOMM_IRQ_CONFIG(n)),		\
			    (MCUX_LPUART_IRQS_INSTALL(n)));			\
	}
#else
#define MCUX_LPUART_IRQ_INIT(n)
#define MCUX_LPUART_IRQ_DEFINE(n)
#endif /* CONFIG_UART_MCUX_LPUART_ISR_SUPPORT */

#if LPUART_ASYNC_ENABLE
/*
 * DMA controller cell naming differs between NXP DMA IPs:
 * - nxp,mcux-edma uses cells: <mux source>
 * - nxp,4ch-dma uses cells: <channel source>
 */
#define MCUX_LPUART_DMA_CHANNEL_CELL(id, dir) \
	COND_CODE_1(DT_NODE_HAS_COMPAT(DT_INST_DMAS_CTLR_BY_NAME(id, dir), nxp_4ch_dma), \
		(DT_INST_DMAS_CELL_BY_NAME(id, dir, channel)), \
		(DT_INST_DMAS_CELL_BY_NAME(id, dir, mux)))

/* True when this UART instance uses the MCX 4-channel DMA controller. */
#define MCUX_LPUART_DMA_IS_4CH(id, dir) \
	DT_NODE_HAS_COMPAT(DT_INST_DMAS_CTLR_BY_NAME(id, dir), nxp_4ch_dma)

#define MCUX_LPUART_HAS_DMA(id) DT_INST_NODE_HAS_PROP(id, dmas)

#define TX_DMA_CONFIG(id)									\
	COND_CODE_1(MCUX_LPUART_HAS_DMA(id), (							\
		.tx_dma_config = {								\
			.dma_dev = DEVICE_DT_GET(DT_INST_DMAS_CTLR_BY_NAME(id, tx)),		\
			.dma_channel = MCUX_LPUART_DMA_CHANNEL_CELL(id, tx),			\
			.dma_cfg = {								\
				.source_burst_length = 1,					\
				.dest_burst_length = 1,						\
				.source_data_size = 1,						\
				.dest_data_size = 1,						\
				.complete_callback_en = 1,					\
				.error_callback_dis = 0,					\
				.block_count = 1,						\
				.head_block =							\
					&mcux_lpuart_##id##_data.async.tx_dma_params.		\
						active_dma_block,				\
				.channel_direction = MEMORY_TO_PERIPHERAL,			\
				.dma_slot = DT_INST_DMAS_CELL_BY_NAME(				\
					id, tx, source),					\
				.dma_callback = dma_callback,					\
				.user_data = (void *)DEVICE_DT_INST_GET(id)			\
			},									\
		},										\
	), ())

#define RX_DMA_CONFIG(id)									\
	COND_CODE_1(MCUX_LPUART_HAS_DMA(id), (							\
		.rx_dma_config = {								\
			.dma_dev = DEVICE_DT_GET(DT_INST_DMAS_CTLR_BY_NAME(id, rx)),		\
			.dma_channel = MCUX_LPUART_DMA_CHANNEL_CELL(id, rx),			\
			.dma_cfg = {								\
				.source_burst_length = 1,					\
				.dest_burst_length = 1,						\
				.source_data_size = 1,						\
				.dest_data_size = 1,						\
				.complete_callback_en = 1,					\
				.error_callback_dis = 0,					\
				.block_count = 1,						\
				.head_block =							\
					&mcux_lpuart_##id##_data.async.rx_dma_params.		\
						active_dma_block,				\
				.channel_direction = PERIPHERAL_TO_MEMORY,			\
				.dma_slot = DT_INST_DMAS_CELL_BY_NAME(				\
					id, rx, source),					\
				.dma_callback = dma_callback,					\
				.user_data = (void *)DEVICE_DT_INST_GET(id),			\
				.cyclic = 1,							\
			},									\
		},										\
	), ())

#define RX_DMA_LIVE_RELOAD_CFG(n) \
	.rx_dma_live_reload = COND_CODE_1(MCUX_LPUART_HAS_DMA(n), \
		(!MCUX_LPUART_DMA_IS_4CH(n, rx)), (false))
#else
#define RX_DMA_CONFIG(n)
#define TX_DMA_CONFIG(n)
#define RX_DMA_LIVE_RELOAD_CFG(n)
#endif /* LPUART_ASYNC_ENABLE */

#define FLOW_CONTROL(n) \
	DT_INST_PROP(n, hw_flow_control)   \
		? UART_CFG_FLOW_CTRL_RTS_CTS     \
		: DT_INST_PROP(n, nxp_rs485_mode)\
				? UART_CFG_FLOW_CTRL_RS485   \
				: UART_CFG_FLOW_CTRL_NONE

#ifdef LPUART_HAS_PM_DEVICE_CONSTRAINTS
#define LPUART_PM_DEVICE_CONSTRAINTS_INIT(n) \
	.pm_device_constraints = DT_INST_NODE_HAS_PROP(n, zephyr_disabling_power_states),
#else
#define LPUART_PM_DEVICE_CONSTRAINTS_INIT(n)
#endif

#define LPUART_MCUX_DECLARE_CFG(n)                                      \
static const struct mcux_lpuart_config mcux_lpuart_##n##_config = {     \
	DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                 \
	.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                   \
	.clock_subsys = (clock_control_subsys_t)COND_CODE_1(                  \
		DT_PHA_HAS_CELL(DT_DRV_INST(n), clocks, name),                \
		(DT_INST_CLOCKS_CELL(n, name)), (0U)),                        \
	.clock_cfg = (clock_control_subsys_t)COND_CODE_1(                     \
		DT_INST_CLOCKS_HAS_NAME(n, source),                           \
		(DT_INST_CLOCKS_CELL_BY_NAME(n, source, name)), (0U)),        \
	.baud_rate = DT_INST_PROP(n, current_speed),                          \
	.flow_ctrl = FLOW_CONTROL(n),                                         \
	.parity = DT_INST_ENUM_IDX(n, parity),                                \
	LPUART_PM_DEVICE_CONSTRAINTS_INIT(n)                                  \
	.rs485_de_active_low = DT_INST_PROP(n, nxp_rs485_de_active_low),      \
	.loopback_en = DT_INST_PROP(n, nxp_loopback),                         \
	.single_wire = DT_INST_PROP(n, single_wire),	                      \
	.rx_invert = DT_INST_PROP(n, rx_invert),	                      \
	.tx_invert = DT_INST_PROP(n, tx_invert),	                      \
	.pincfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),                          \
	MCUX_LPUART_IRQ_INIT(n) \
	RX_DMA_CONFIG(n)        \
	TX_DMA_CONFIG(n)        \
	RX_DMA_LIVE_RELOAD_CFG(n) \
};

#define LPUART_MCUX_INIT(n)						\
									\
	static struct mcux_lpuart_data mcux_lpuart_##n##_data;		\
									\
	PINCTRL_DT_INST_DEFINE(n);					\
	MCUX_LPUART_IRQ_DEFINE(n)					\
									\
	LPUART_MCUX_DECLARE_CFG(n)					\
									\
	PM_DEVICE_DT_INST_DEFINE(n, mcux_lpuart_pm_action);		\
									\
	DEVICE_DT_INST_DEFINE(n,					\
			    mcux_lpuart_init,				\
			    PM_DEVICE_DT_INST_GET(n),			\
			    &mcux_lpuart_##n##_data,			\
			    &mcux_lpuart_##n##_config,			\
			    PRE_KERNEL_1,				\
			    CONFIG_SERIAL_INIT_PRIORITY,		\
			    &mcux_lpuart_driver_api);			\

DT_INST_FOREACH_STATUS_OKAY(LPUART_MCUX_INIT)
