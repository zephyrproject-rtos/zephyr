/*
 * Copyright (c) 2019 Mohamed ElShahawi (extremegtx@hotmail.com)
 * Copyright (c) 2023-2026 Espressif Systems (Shanghai) Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT espressif_esp32_uart

/* Include esp-idf headers first to avoid redefining BIT() macro */
/* TODO: include w/o prefix */
#ifdef CONFIG_SOC_SERIES_ESP32
#include <esp32/rom/ets_sys.h>
#include <esp32/rom/gpio.h>
#include <soc/dport_reg.h>
#elif defined(CONFIG_SOC_SERIES_ESP32S2)
#include <esp32s2/rom/ets_sys.h>
#include <esp32s2/rom/gpio.h>
#include <soc/dport_reg.h>
#elif defined(CONFIG_SOC_SERIES_ESP32S3)
#include <esp32s3/rom/ets_sys.h>
#include <esp32s3/rom/gpio.h>
#include <zephyr/dt-bindings/clock/esp32s3_clock.h>
#elif defined(CONFIG_SOC_SERIES_ESP32C2)
#include <esp32c2/rom/ets_sys.h>
#include <esp32c2/rom/gpio.h>
#include <zephyr/dt-bindings/clock/esp32c2_clock.h>
#elif defined(CONFIG_SOC_SERIES_ESP32C3)
#include <esp32c3/rom/ets_sys.h>
#include <esp32c3/rom/gpio.h>
#include <zephyr/dt-bindings/clock/esp32c3_clock.h>
#elif defined(CONFIG_SOC_SERIES_ESP32C5)
#include <esp32c5/rom/ets_sys.h>
#include <esp32c5/rom/gpio.h>
#include <zephyr/dt-bindings/clock/esp32c5_clock.h>
#elif defined(CONFIG_SOC_SERIES_ESP32C6)
#include <esp32c6/rom/ets_sys.h>
#include <esp32c6/rom/gpio.h>
#include <zephyr/dt-bindings/clock/esp32c6_clock.h>
#elif defined(CONFIG_SOC_SERIES_ESP32H2)
#include <esp32h2/rom/ets_sys.h>
#include <esp32h2/rom/gpio.h>
#include <zephyr/dt-bindings/clock/esp32h2_clock.h>
#elif defined(CONFIG_SOC_SERIES_ESP32P4)
#include <esp32p4/rom/ets_sys.h>
#include <esp32p4/rom/gpio.h>
#include <zephyr/dt-bindings/clock/esp32p4_clock.h>
#elif defined(CONFIG_SOC_SERIES_ESP32S31)
#include <esp32s31/rom/ets_sys.h>
#include <esp32s31/rom/gpio.h>
#include <zephyr/dt-bindings/clock/esp32s31_clock.h>
#endif
#ifdef CONFIG_UART_ASYNC_API
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/dma/dma_esp32.h>
#include <zephyr/cache.h>
#include <string.h>
#include <hal/uhci_ll.h>
#if defined(CONFIG_SOC_SERIES_ESP32C5)
#define UHCI0 UHCI
#endif
#include <hal/gdma_ll.h>
#include <hal/gdma_hal.h>
#include <hal/dma_types.h>
#include <esp_memory_utils.h>
#include <soc/soc_caps.h>
#if defined(SOC_AXI_GDMA_SUPPORTED)
#include <hal/ahb_dma_ll.h>
#endif
#endif
#include <soc/uart_struct.h>
#include <hal/uart_ll.h>
#include <hal/uart_hal.h>
#include <hal/uart_types.h>
#include <esp_clk_tree.h>
#include <esp_private/esp_clk.h>
#include <zephyr/drivers/pinctrl.h>

#include <soc/uart_reg.h>
#include <zephyr/device.h>
#include <soc.h>
#include <zephyr/drivers/uart.h>

#include <zephyr/drivers/interrupt_controller/intc_esp32.h>

#include <zephyr/drivers/clock_control.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/policy.h>
#if defined(CONFIG_PM)
#include <hal/gpio_hal.h>
#include <soc/soc_caps.h>
#if defined(SOC_GPIO_NEED_SOFT_ISOLATE_DURING_PD)
#include <esp_private/esp_gpio_reserve.h>
#endif
#include <zephyr/drivers/pinctrl/pinctrl_esp32_common.h>
#include <zephyr/init.h>
#endif
#include <errno.h>
#include <zephyr/sys/util.h>
#include <esp_attr.h>

#if CONFIG_SOC_FAMILY_ESPRESSIF_PM_POWER_DOWN_PERIPHERAL_IN_LIGHT_SLEEP &&                         \
	SOC_UART_SUPPORT_SLEEP_RETENTION
#define UART_SLEEP_RETENTION_ENABLED 1
#else
#define UART_SLEEP_RETENTION_ENABLED 0
#endif

#if defined(SOC_GPIO_NEED_SOFT_ISOLATE_DURING_PD) && \
	defined(CONFIG_SOC_FAMILY_ESPRESSIF_PM_POWER_DOWN_PERIPHERAL_IN_LIGHT_SLEEP)
#define UART_TOP_PD_PIN_RESERVE 1
#else
#define UART_TOP_PD_PIN_RESERVE 0
#endif

#if UART_SLEEP_RETENTION_ENABLED
#include <hal/uart_periph.h>
#include <esp_private/sleep_retention.h>
#endif
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(uart_esp32, CONFIG_UART_LOG_LEVEL);

/** Mask of RX-class error UART interrupts. */
#define UART_ESP32_RX_ERR_INTR_MASK                                            \
	(UART_INTR_PARITY_ERR | UART_INTR_FRAM_ERR | UART_INTR_BRK_DET |       \
	 UART_INTR_RXFIFO_OVF)

/** Mask of all error-class UART interrupts. */
#define UART_ESP32_ERR_INTR_MASK                                               \
	(UART_ESP32_RX_ERR_INTR_MASK | UART_INTR_RS485_PARITY_ERR |            \
	 UART_INTR_RS485_FRM_ERR | UART_INTR_RS485_CLASH)

struct uart_esp32_config {
	const struct device *clock_dev;
	const struct pinctrl_dev_config *pcfg;
	const clock_control_subsys_t clock_subsys;
	int irq_source;
	int irq_priority;
	int irq_flags;
	bool tx_invert;
	bool rx_invert;
	uint8_t rx_fifo_thresh;
	uint8_t tx_fifo_thresh;
	uint8_t rx_timeout;
#if CONFIG_UART_ASYNC_API
	const struct device *dma_dev;
	uint8_t tx_dma_channel;
	uint8_t rx_dma_channel;
	bool uhci_slip_tx;
	bool uhci_slip_rx;
#endif
};

#if CONFIG_UART_ASYNC_API
struct uart_esp32_async_data {
	struct k_work_delayable tx_timeout_work;
	const uint8_t *tx_buf;
	size_t tx_len;
	struct k_work_delayable rx_timeout_work;
	struct k_work_delayable rx_stop_work;
	uint8_t *rx_buf;
	uint8_t *rx_next_buf;
	size_t rx_len;
	size_t rx_next_len;
	int32_t rx_timeout;
	volatile size_t rx_counter;
	size_t rx_offset;
	uint32_t rx_generation;
	uint32_t rx_stop_delay_us;
	bool rx_stopping;
	bool tx_dma_configured;
	uart_callback_t cb;
	void *user_data;
};
#endif

/* driver data */
struct uart_esp32_data {
	struct uart_config uart_config;
	uart_hal_context_t hal;
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	uart_irq_callback_user_data_t irq_cb;
	void *irq_cb_data;
#endif
#if CONFIG_UART_INTERRUPT_DRIVEN || CONFIG_UART_ASYNC_API || CONFIG_PM
	/** Error flags saved by the ISR before it clears the hardware.
	 *  Consumed and cleared by uart_err_check().
	 */
	uint32_t isr_error_flags;
#endif
#if CONFIG_UART_ASYNC_API
	struct uart_esp32_async_data async;
	uhci_dev_t *uhci_dev;
	const struct device *uart_dev;
#endif
#ifdef CONFIG_PM
	uint8_t pm_lock_bits;
	bool pm_policy_state_on;
#endif
};

#if CONFIG_PM
#define TX_DRAIN      BIT(0)
#define TX_INT_STREAM BIT(1)
#define TX_ASYNC      BIT(2)
#define RX_INT        BIT(3)
#endif

#define UART_FIFO_LIMIT	    (UART_LL_FIFO_DEF_LEN)
#define UART_MAX_FRAME_BITS (12U)
/* RX idle time that ends a UHCI packet, in bit times (hardware reset value) */
#define UART_RX_IDLE_THRESH (256U)
/* Shorter RX idle time used to flush UHCI when async RX stops, in bit times */
#define UART_RX_STOP_THRESH (2U * UART_MAX_FRAME_BITS)
/* CONFIG_DCACHE_LINE_SIZE can be narrower than the line the cache really
 * uses, so take the widest line in this build.
 */
#if defined(CONFIG_DCACHE)
#if defined(CONFIG_SOC_ESP32P4_CACHE_L2_LINE_SIZE)
#define UART_ESP32_SOC_CACHE_LINE CONFIG_SOC_ESP32P4_CACHE_L2_LINE_SIZE
#elif defined(CONFIG_SOC_ESP32S3_DATA_CACHE_LINE_SIZE)
#define UART_ESP32_SOC_CACHE_LINE CONFIG_SOC_ESP32S3_DATA_CACHE_LINE_SIZE
#else
#define UART_ESP32_SOC_CACHE_LINE 0
#endif
#define UART_ESP32_CACHE_LINE MAX(CONFIG_DCACHE_LINE_SIZE, UART_ESP32_SOC_CACHE_LINE)
#endif
#if defined(CONFIG_SOC_SERIES_ESP32C5) || defined(CONFIG_SOC_SERIES_ESP32C6) ||                    \
	defined(CONFIG_SOC_SERIES_ESP32H2) || defined(CONFIG_SOC_SERIES_ESP32P4)
/* UHCI ends a packet after its first byte when the UART core clock, the source
 * clock after the baud rate prescaler, is slower than APB divided by this
 */
#define UART_UHCI_MAX_APB_TO_CORE_CLK (7U)
#endif

#if CONFIG_UART_INTERRUPT_DRIVEN || CONFIG_UART_ASYNC_API || CONFIG_PM
static void uart_esp32_isr(void *arg);
#endif

#if CONFIG_PM
static void uart_esp32_pm_policy_state_lock_get(const struct device *dev, uint8_t lock_bit)
{
	struct uart_esp32_data *data = dev->data;
	unsigned int key = irq_lock();

	data->pm_lock_bits |= lock_bit;

	if (!data->pm_policy_state_on) {
		data->pm_policy_state_on = true;
		pm_policy_state_all_lock_get();
	}

	irq_unlock(key);
}

static void uart_esp32_pm_policy_state_lock_put(const struct device *dev, uint8_t lock_bit)
{
	struct uart_esp32_data *data = dev->data;
	unsigned int key = irq_lock();

	data->pm_lock_bits &= ~lock_bit;

	if (data->pm_policy_state_on && !data->pm_lock_bits) {
		data->pm_policy_state_on = false;
		pm_policy_state_all_lock_put();
	}

	irq_unlock(key);
}
#endif

static int uart_esp32_poll_in(const struct device *dev, unsigned char *p_char)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_esp32_data *data = dev->data;
	int inout_rd_len = 1;

	if (uart_hal_get_rxfifo_len(&data->hal) == 0) {
		return -1;
	}

	uart_hal_read_rxfifo(&data->hal, p_char, &inout_rd_len);

	return 0;
}

static void uart_esp32_poll_out(const struct device *dev, unsigned char c)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_esp32_data *data = dev->data;
	uint32_t written;

	/* Wait for space in FIFO */
	while (uart_hal_get_txfifo_len(&data->hal) == 0) {
		; /* Wait */
	}

#if CONFIG_PM
	if (!(data->pm_lock_bits & TX_DRAIN)) {
		uart_esp32_pm_policy_state_lock_get(dev, TX_DRAIN);

		/* Enable ISR to aid controlling power lock */
		uart_hal_clr_intsts_mask(&data->hal, UART_INTR_TX_DONE);
		uart_hal_ena_intr_mask(&data->hal, UART_INTR_TX_DONE);
	}
#endif

	/* Send a character */
	uart_hal_write_txfifo(&data->hal, &c, 1, &written);
}

static int uart_esp32_err_check(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_esp32_data *data = dev->data;
	unsigned int key = irq_lock();
	uint32_t raw_mask = uart_hal_get_intraw_mask(&data->hal) &
			    UART_ESP32_ERR_INTR_MASK;
	uint32_t mask = raw_mask;
	int errors = 0;

	/*
	 * The ISR clears enabled errors from hardware after saving them in
	 * isr_error_flags, while disabled error interrupts remain latched only
	 * in INT_RAW. Consume both under the lock and clear only the raw bits
	 * sampled from hardware so a newly arriving error is not lost.
	 */
#if CONFIG_UART_INTERRUPT_DRIVEN || CONFIG_UART_ASYNC_API || CONFIG_PM
	mask |= data->isr_error_flags;
	data->isr_error_flags = 0;
#endif
	if (raw_mask != 0U) {
		uart_hal_clr_intsts_mask(&data->hal, raw_mask);
	}
	irq_unlock(key);

	if (mask & (UART_INTR_PARITY_ERR | UART_INTR_RS485_PARITY_ERR)) {
		errors |= UART_ERROR_PARITY;
	}
	if (mask & (UART_INTR_FRAM_ERR | UART_INTR_RS485_FRM_ERR)) {
		errors |= UART_ERROR_FRAMING;
	}
	if (mask & UART_INTR_BRK_DET) {
		errors |= UART_BREAK;
	}
	if (mask & UART_INTR_RXFIFO_OVF) {
		errors |= UART_ERROR_OVERRUN;
	}
	if (mask & UART_INTR_RS485_CLASH) {
		errors |= UART_ERROR_COLLISION;
	}

	return errors;
}

#ifdef CONFIG_UART_USE_RUNTIME_CONFIGURE

static uint32_t uart_esp32_get_standard_baud(uint32_t calc_baud)
{
	const uint32_t standard_bauds[] = {9600,  14400,  19200,  38400,  57600,
					   74880, 115200, 230400, 460800, 921600};
	int num_bauds = ARRAY_SIZE(standard_bauds);
	uint32_t baud = calc_baud;

	/* Find the standard baudrate within 0.1% range. If no close
	 * value is found, input is returned.
	 */
	for (int i = 0; i < num_bauds; i++) {
		float range = (float)abs(calc_baud - standard_bauds[i]) / standard_bauds[i];

		if (range < 0.001f) {
			baud = standard_bauds[i];
			break;
		}
	}

	return baud;
}

static int uart_esp32_config_get(const struct device *dev, struct uart_config *cfg)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_esp32_data *data = dev->data;
	uart_parity_t parity;
	uart_stop_bits_t stop_bit;
	uart_word_length_t data_bit;
	uart_hw_flowcontrol_t hw_flow;
	soc_module_clk_t src_clk;
	uint32_t sclk_freq;
	uint32_t calc_baud;

	uart_hal_get_sclk(&data->hal, &src_clk);
	esp_clk_tree_src_get_freq_hz(src_clk, ESP_CLK_TREE_SRC_FREQ_PRECISION_CACHED, &sclk_freq);

	uart_hal_get_baudrate(&data->hal, &calc_baud, sclk_freq);
	cfg->baudrate = uart_esp32_get_standard_baud(calc_baud);

	uart_hal_get_parity(&data->hal, &parity);
	switch (parity) {
	case UART_PARITY_DISABLE:
		cfg->parity = UART_CFG_PARITY_NONE;
		break;
	case UART_PARITY_EVEN:
		cfg->parity = UART_CFG_PARITY_EVEN;
		break;
	case UART_PARITY_ODD:
		cfg->parity = UART_CFG_PARITY_ODD;
		break;
	default:
		return -ENOTSUP;
	}

	uart_hal_get_stop_bits(&data->hal, &stop_bit);
	switch (stop_bit) {
	case UART_STOP_BITS_1:
		cfg->stop_bits = UART_CFG_STOP_BITS_1;
		break;
	case UART_STOP_BITS_1_5:
		cfg->stop_bits = UART_CFG_STOP_BITS_1_5;
		break;
	case UART_STOP_BITS_2:
		cfg->stop_bits = UART_CFG_STOP_BITS_2;
		break;
	default:
		return -ENOTSUP;
	}

	uart_hal_get_data_bit_num(&data->hal, &data_bit);
	switch (data_bit) {
	case UART_DATA_5_BITS:
		cfg->data_bits = UART_CFG_DATA_BITS_5;
		break;
	case UART_DATA_6_BITS:
		cfg->data_bits = UART_CFG_DATA_BITS_6;
		break;
	case UART_DATA_7_BITS:
		cfg->data_bits = UART_CFG_DATA_BITS_7;
		break;
	case UART_DATA_8_BITS:
		cfg->data_bits = UART_CFG_DATA_BITS_8;
		break;
	default:
		return -ENOTSUP;
	}

	uart_hal_get_hw_flow_ctrl(&data->hal, &hw_flow);
	switch (hw_flow) {
	case UART_HW_FLOWCTRL_DISABLE:
		cfg->flow_ctrl = UART_CFG_FLOW_CTRL_NONE;
		break;
	case UART_HW_FLOWCTRL_CTS_RTS:
		cfg->flow_ctrl = UART_CFG_FLOW_CTRL_RTS_CTS;
		break;
	default:
		return -ENOTSUP;
	}

	if (uart_ll_is_mode_rs485_half_duplex(data->hal.dev)) {
		cfg->flow_ctrl = UART_CFG_FLOW_CTRL_RS485;
	}

	return 0;
}
#endif /* CONFIG_UART_USE_RUNTIME_CONFIGURE */

static int uart_esp32_configure(const struct device *dev, const struct uart_config *cfg)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_esp32_config *config = dev->config;
	struct uart_esp32_data *data = dev->data;
	soc_module_clk_t src_clk;
	uint32_t sclk_freq;
	uint32_t inv_mask = 0;
#if defined(CONFIG_UART_ASYNC_API) && defined(UART_UHCI_MAX_APB_TO_CORE_CLK)
	uint32_t apb_freq;
	uint32_t sclk_div;
#endif

	/*
	 * On P4 and C61, switching UART clock source (e.g. XTAL to PLL_F80M)
	 * breaks the reg_update sync mechanism, causing uart_ll_update()
	 * to spin forever. Keep the ROM-configured clock source (XTAL).
	 * IDF also does not change UART clock source during driver init.
	 *
	 * On C6, UART_SCLK_DEFAULT is PLL_F80M while the reset default
	 * and ROM selection are XTAL, so this switch moves a live port
	 * onto the PLL right after cold-boot PLL bring-up, which
	 * intermittently latches a wrong effective clock: the port then
	 * corrupts essentially every frame for the whole session. Warm
	 * resets never reproduce it (PLL already settled), and re-running
	 * this configure with identical values once the clock tree is
	 * stable heals the port instantly - the fault is the latch, not
	 * the values. Keep the UART on the always-stable XTAL instead;
	 * the fractional divider keeps standard rates within ~0.1%.
	 */
#if defined(CONFIG_SOC_SERIES_ESP32C6)
	uart_hal_set_sclk(&data->hal, UART_SCLK_XTAL);
#elif !defined(CONFIG_SOC_SERIES_ESP32P4) && !defined(CONFIG_SOC_SERIES_ESP32C61)
	uart_hal_set_sclk(&data->hal, UART_SCLK_DEFAULT);
#endif
	uart_hal_get_sclk(&data->hal, &src_clk);
	esp_clk_tree_src_get_freq_hz(src_clk, ESP_CLK_TREE_SRC_FREQ_PRECISION_CACHED, &sclk_freq);

#if defined(CONFIG_UART_ASYNC_API) && defined(UART_UHCI_MAX_APB_TO_CORE_CLK)
	if (config->rx_dma_channel != 0xFF && cfg->baudrate != 0U) {
		apb_freq = (uint32_t)esp_clk_apb_freq();
		sclk_div = DIV_ROUND_UP(sclk_freq, (uint64_t)UART_CLKDIV_V * cfg->baudrate);
		if ((uint64_t)sclk_freq * UART_UHCI_MAX_APB_TO_CORE_CLK <
		    (uint64_t)apb_freq * sclk_div) {
			return -ENOTSUP;
		}
	}
#endif

	uart_hal_set_rxfifo_full_thr(&data->hal, config->rx_fifo_thresh);
	uart_hal_set_txfifo_empty_thr(&data->hal, config->tx_fifo_thresh);
	uart_hal_txfifo_rst(&data->hal);

	switch (cfg->parity) {
	case UART_CFG_PARITY_NONE:
		uart_hal_set_parity(&data->hal, UART_PARITY_DISABLE);
		break;
	case UART_CFG_PARITY_EVEN:
		uart_hal_set_parity(&data->hal, UART_PARITY_EVEN);
		break;
	case UART_CFG_PARITY_ODD:
		uart_hal_set_parity(&data->hal, UART_PARITY_ODD);
		break;
	default:
		return -ENOTSUP;
	}

	switch (cfg->stop_bits) {
	case UART_CFG_STOP_BITS_1:
		uart_hal_set_stop_bits(&data->hal, UART_STOP_BITS_1);
		break;
	case UART_CFG_STOP_BITS_1_5:
		uart_hal_set_stop_bits(&data->hal, UART_STOP_BITS_1_5);
		break;
	case UART_CFG_STOP_BITS_2:
		uart_hal_set_stop_bits(&data->hal, UART_STOP_BITS_2);
		break;
	default:
		return -ENOTSUP;
	}

	switch (cfg->data_bits) {
	case UART_CFG_DATA_BITS_5:
		uart_hal_set_data_bit_num(&data->hal, UART_DATA_5_BITS);
		break;
	case UART_CFG_DATA_BITS_6:
		uart_hal_set_data_bit_num(&data->hal, UART_DATA_6_BITS);
		break;
	case UART_CFG_DATA_BITS_7:
		uart_hal_set_data_bit_num(&data->hal, UART_DATA_7_BITS);
		break;
	case UART_CFG_DATA_BITS_8:
		uart_hal_set_data_bit_num(&data->hal, UART_DATA_8_BITS);
		break;
	default:
		return -ENOTSUP;
	}

	uart_hal_set_mode(&data->hal, UART_MODE_UART);

	switch (cfg->flow_ctrl) {
	case UART_CFG_FLOW_CTRL_NONE:
		uart_hal_set_hw_flow_ctrl(&data->hal, UART_HW_FLOWCTRL_DISABLE, 0);
		break;
	case UART_CFG_FLOW_CTRL_RTS_CTS:
		uart_hal_set_hw_flow_ctrl(&data->hal, UART_HW_FLOWCTRL_CTS_RTS, 10);
		break;
	case UART_CFG_FLOW_CTRL_RS485:
		uart_hal_set_mode(&data->hal, UART_MODE_RS485_HALF_DUPLEX);
		break;
	default:
		return -ENOTSUP;
	}

	uart_hal_set_baudrate(&data->hal, cfg->baudrate, sclk_freq);

	uart_hal_set_rx_timeout(
		&data->hal, MIN(config->rx_timeout, uart_hal_get_max_rx_timeout_thrd(&data->hal)));

	if (config->tx_invert) {
		inv_mask |= UART_SIGNAL_TXD_INV;
	}
	if (config->rx_invert) {
		inv_mask |= UART_SIGNAL_RXD_INV;
	}

	if (inv_mask) {
		uart_hal_inverse_signal(&data->hal, inv_mask);
	}

	/*
	 * Reset the RX FIFO and clear latched/cached error flags atomically
	 * after reconfiguring format/polarity so bytes arriving mid-configure
	 * are not left in the FIFO without their error bits, and discarded
	 * bytes are not reported on the first uart_err_check().
	 */
	unsigned int key = irq_lock();

	uart_hal_rxfifo_rst(&data->hal);
#if CONFIG_UART_INTERRUPT_DRIVEN || CONFIG_UART_ASYNC_API || CONFIG_PM
	data->isr_error_flags = 0;
#endif
	uart_hal_clr_intsts_mask(&data->hal, UART_ESP32_ERR_INTR_MASK);
	irq_unlock(key);

	return 0;
}

#ifdef CONFIG_UART_INTERRUPT_DRIVEN

static int uart_esp32_fifo_fill(const struct device *dev, const uint8_t *tx_data, int len)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_esp32_data *data = dev->data;
	uint32_t written = 0;

	if (len < 0) {
		return 0;
	}

	uart_hal_write_txfifo(&data->hal, tx_data, len, &written);
	return written;
}

static int uart_esp32_fifo_read(const struct device *dev, uint8_t *rx_data, const int len)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_esp32_data *data = dev->data;
	const int num_rx = uart_hal_get_rxfifo_len(&data->hal);
	int read = MIN(len, num_rx);

	if (!read) {
		return 0;
	}

	uart_hal_read_rxfifo(&data->hal, rx_data, &read);
	return read;
}

static void uart_esp32_irq_tx_enable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_esp32_data *data = dev->data;

#ifdef CONFIG_PM
	uart_esp32_pm_policy_state_lock_get(dev, TX_INT_STREAM);
#endif

	uart_hal_clr_intsts_mask(&data->hal, UART_INTR_TXFIFO_EMPTY);
	uart_hal_ena_intr_mask(&data->hal, UART_INTR_TXFIFO_EMPTY);
}

static void uart_esp32_irq_tx_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_esp32_data *data = dev->data;

	uart_hal_disable_intr_mask(&data->hal, UART_INTR_TXFIFO_EMPTY);

#ifdef CONFIG_PM
	unsigned int key = irq_lock();

	/*
	 * The FIFO may still hold bytes to send. Arm TX_DONE, then check
	 * if the transmitter is already idle: TX_DONE only fires at the
	 * end of a transfer, so otherwise the interrupt never comes.
	 */
	uart_esp32_pm_policy_state_lock_get(dev, TX_DRAIN);
	uart_hal_clr_intsts_mask(&data->hal, UART_INTR_TX_DONE);
	uart_hal_ena_intr_mask(&data->hal, UART_INTR_TX_DONE);

	if (uart_hal_is_tx_idle(&data->hal)) {
		uart_hal_disable_intr_mask(&data->hal, UART_INTR_TX_DONE);
		uart_esp32_pm_policy_state_lock_put(dev, TX_DRAIN);
	}

	uart_esp32_pm_policy_state_lock_put(dev, TX_INT_STREAM);

	irq_unlock(key);
#endif
}

static int uart_esp32_irq_tx_ready(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_esp32_data *data = dev->data;

	return (uart_hal_get_txfifo_len(&data->hal) > 0 &&
		uart_hal_get_intr_ena_status(&data->hal) & UART_INTR_TXFIFO_EMPTY);
}

static int uart_esp32_irq_tx_complete(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_esp32_data *data = dev->data;

	return uart_hal_is_tx_idle(&data->hal);
}

static int uart_esp32_irq_rx_ready(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_esp32_data *data = dev->data;

	return (uart_hal_get_rxfifo_len(&data->hal) > 0);
}

static void uart_esp32_irq_err_enable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_esp32_data *data = dev->data;

	uart_hal_ena_intr_mask(&data->hal, UART_ESP32_ERR_INTR_MASK);
}

static void uart_esp32_irq_err_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_esp32_data *data = dev->data;

	uart_hal_disable_intr_mask(&data->hal, UART_ESP32_ERR_INTR_MASK);
}

static int uart_esp32_irq_is_pending(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_esp32_data *data = dev->data;

	/* Data ready or error-only interrupt (e.g. framing error with no data ready). */
	return uart_esp32_irq_rx_ready(dev) ||
	       uart_esp32_irq_tx_ready(dev) ||
	       data->isr_error_flags;
}

static void uart_esp32_irq_update(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_esp32_data *data = dev->data;

	uart_hal_clr_intsts_mask(&data->hal, UART_INTR_RXFIFO_FULL);
	uart_hal_clr_intsts_mask(&data->hal, UART_INTR_RXFIFO_TOUT);
	uart_hal_clr_intsts_mask(&data->hal, UART_INTR_TXFIFO_EMPTY);
}

static void uart_esp32_irq_callback_set(const struct device *dev, uart_irq_callback_user_data_t cb,
					void *cb_data)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_esp32_data *data = dev->data;

	data->irq_cb = cb;
	data->irq_cb_data = cb_data;

#if defined(CONFIG_UART_EXCLUSIVE_API_CALLBACKS)
	data->async.cb = NULL;
	data->async.user_data = NULL;
#endif
}

#endif /* CONFIG_UART_INTERRUPT_DRIVEN */

#ifdef CONFIG_UART_ASYNC_API

/* Invalidates the reported part of the RX buffer. The bytes outside the buffer
 * that share its first and last cache line belong to the CPU, so they are
 * saved across the invalidate.
 */
static void uart_esp32_async_rx_invd(struct uart_esp32_data *data, size_t offset, size_t len)
{
#if defined(CONFIG_DCACHE)
	uintptr_t buf_start = (uintptr_t)data->async.rx_buf;
	uintptr_t buf_end = buf_start + data->async.rx_len;
	uintptr_t base = ROUND_DOWN(buf_start + offset, UART_ESP32_CACHE_LINE);
	uintptr_t top = ROUND_UP(buf_start + offset + len, UART_ESP32_CACHE_LINE);
	size_t head_len = (base < buf_start) ? (buf_start - base) : 0U;
	size_t tail_len = (top > buf_end) ? (top - buf_end) : 0U;
	uint8_t head[UART_ESP32_CACHE_LINE];
	uint8_t tail[UART_ESP32_CACHE_LINE];

	if (len == 0U) {
		return;
	}

	if (head_len > 0U) {
		memcpy(head, (void *)base, head_len);
	}
	if (tail_len > 0U) {
		memcpy(tail, (void *)buf_end, tail_len);
	}

	sys_cache_data_invd_range((void *)base, top - base);

	if (head_len > 0U) {
		memcpy((void *)base, head, head_len);
	}
	if (tail_len > 0U) {
		memcpy((void *)buf_end, tail, tail_len);
	}
#else
	ARG_UNUSED(data);
	ARG_UNUSED(offset);
	ARG_UNUSED(len);
#endif
}

static inline void uart_esp32_async_timer_start(struct k_work_delayable *work, int32_t timeout)
{
	if ((timeout != SYS_FOREVER_US) && (timeout != 0)) {
		LOG_DBG("Async timer started for %d us", timeout);
		k_work_reschedule(work, K_USEC(timeout));
	}
}

#endif
#if CONFIG_UART_INTERRUPT_DRIVEN

static void uart_esp32_irq_rx_enable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_esp32_data *data = dev->data;

	uart_hal_clr_intsts_mask(&data->hal, UART_INTR_RXFIFO_FULL);
	uart_hal_clr_intsts_mask(&data->hal, UART_INTR_RXFIFO_TOUT);
	uart_hal_ena_intr_mask(&data->hal, UART_INTR_RXFIFO_FULL);
	uart_hal_ena_intr_mask(&data->hal, UART_INTR_RXFIFO_TOUT);
}

#endif
#if CONFIG_UART_ASYNC_API || CONFIG_UART_INTERRUPT_DRIVEN

static void uart_esp32_irq_rx_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_esp32_data *data = dev->data;

	uart_hal_disable_intr_mask(&data->hal, UART_INTR_RXFIFO_FULL);
	uart_hal_disable_intr_mask(&data->hal, UART_INTR_RXFIFO_TOUT);
}

#endif
#if CONFIG_UART_ASYNC_API || CONFIG_UART_INTERRUPT_DRIVEN || CONFIG_PM

static void IRAM_ATTR uart_esp32_isr(void *arg)
{
	const struct device *dev = (const struct device *)arg;
	struct uart_esp32_data *data = dev->data;
	uint32_t uart_intr_status = uart_hal_get_intsts_mask(&data->hal);
#if CONFIG_UART_ASYNC_API
	struct uart_event evt = {0};
#endif

	if (uart_intr_status == 0) {
		return;
	}

	/* Save error flags before clearing so that uart_err_check()
	 * can report them from the user callback.
	 */
	data->isr_error_flags |= uart_intr_status & UART_ESP32_ERR_INTR_MASK;

	uart_hal_clr_intsts_mask(&data->hal, uart_intr_status);

#if CONFIG_PM
	if (uart_intr_status & UART_INTR_TX_DONE) {
		uart_hal_disable_intr_mask(&data->hal, UART_INTR_TX_DONE);
		uart_esp32_pm_policy_state_lock_put(dev, TX_DRAIN);
	}
#endif

#if CONFIG_UART_INTERRUPT_DRIVEN
	/* Verify if the callback has been registered */
	if (data->irq_cb) {
		data->irq_cb(dev, data->irq_cb_data);
	}
#endif

#if CONFIG_UART_ASYNC_API
	if ((uart_intr_status & UART_INTR_TX_DONE) && (data->async.tx_len != 0U)) {
		if (!uart_hal_is_tx_idle(&data->hal)) {
			uart_hal_ena_intr_mask(&data->hal, UART_INTR_TX_DONE);
		} else {
			uart_hal_disable_intr_mask(&data->hal, UART_INTR_TX_DONE);
			k_work_cancel_delayable(&data->async.tx_timeout_work);

			evt.type = UART_TX_DONE;
			evt.data.tx.buf = data->async.tx_buf;
			evt.data.tx.len = data->async.tx_len;

			data->async.tx_buf = NULL;
			data->async.tx_len = 0U;

#ifdef CONFIG_PM
			uart_esp32_pm_policy_state_lock_put(dev, TX_ASYNC);
#endif

			if (data->async.cb) {
				data->async.cb(dev, &evt, data->async.user_data);
			}
		}
	}
#endif
}

#endif

#if CONFIG_UART_ASYNC_API

static inline void uart_esp32_async_save_rx_err(struct uart_esp32_data *data)
{
	uint32_t rx_err = uart_hal_get_intraw_mask(&data->hal) &
			  UART_ESP32_RX_ERR_INTR_MASK;

	data->isr_error_flags |= rx_err;
	uart_hal_clr_intsts_mask(&data->hal, rx_err);
}

/*
 * Number of bytes received into the armed RX buffer, derived from the
 * successful-EOF descriptor. A buffer larger than one descriptor spans several
 * descriptors, so the position is the EOF descriptor's buffer address relative
 * to rx_buf plus its length. A descriptor that does not describe the current
 * buffer falls back to its raw length, clamped to the buffer.
 */
static size_t uart_esp32_async_rx_position(const struct device *dev)
{
	const struct uart_esp32_config *config = dev->config;
	struct uart_esp32_data *data = dev->data;
	gdma_hal_context_t *dma_hal = config->dma_dev->data;
	dma_descriptor_t *desc;
	uintptr_t base = (uintptr_t)data->async.rx_buf;
	uintptr_t address;
	size_t position;

#if defined(SOC_AXI_GDMA_SUPPORTED)
	desc = (dma_descriptor_t *)ahb_dma_ll_rx_get_success_eof_desc_addr(
		dma_hal->ahb_dma_dev, config->rx_dma_channel / 2);
#else
	desc = (dma_descriptor_t *)gdma_ll_rx_get_success_eof_desc_addr(dma_hal->dev,
									config->rx_dma_channel / 2);
#endif
	if (desc == NULL) {
		return data->async.rx_len;
	}

	/*
	 * The descriptor length only covers one descriptor, so relate it to the
	 * start of the armed buffer to support buffers split across several
	 * descriptors. A descriptor that does not belong to the buffer, or a
	 * length past its size, is ignored and the raw length is used instead.
	 * The result is clamped to the buffer so a stale descriptor can never
	 * make the caller underflow.
	 */
#if defined(SOC_NON_CACHEABLE_OFFSET_SRAM)
	if ((uintptr_t)desc >= SOC_DRAM_LOW && (uintptr_t)desc < SOC_DRAM_HIGH) {
		desc = (dma_descriptor_t *)((uintptr_t)desc + SOC_NON_CACHEABLE_OFFSET_SRAM);
	}
#else
	sys_cache_data_invd_range(desc, sizeof(*desc));
#endif
	address = (uintptr_t)desc->buffer;
	position = desc->dw0.length;
	if (address >= base && address < base + data->async.rx_len &&
	    desc->dw0.length <= desc->dw0.size) {
		size_t candidate = (size_t)(address - base) + desc->dw0.length;

		if (candidate <= data->async.rx_len) {
			position = candidate;
		}
	}
	return position <= data->async.rx_len ? position : data->async.rx_len;
}

static int uart_esp32_async_rx_reload(const struct device *dev, uint8_t *buf, size_t len)
{
	const struct uart_esp32_config *config = dev->config;
	struct uart_esp32_data *data = dev->data;
	int err;

	uhci_ll_rx_set_packet_threshold(data->uhci_dev, len);
	err = dma_reload(config->dma_dev, config->rx_dma_channel, 0, (uint32_t)buf, len);
	if (err == 0) {
		err = dma_start(config->dma_dev, config->rx_dma_channel);
	}
	if (err != 0) {
		LOG_ERR("Failed to rearm Rx DMA (%d)", err);
		data->async.rx_stopping = true;
		k_work_reschedule(&data->async.rx_stop_work, K_NO_WAIT);
	}

	return err;
}

static void uart_esp32_async_rx_start_next(const struct device *dev)
{
	struct uart_esp32_data *data = dev->data;

	data->async.rx_buf = data->async.rx_next_buf;
	data->async.rx_len = data->async.rx_next_len;
	data->async.rx_generation++;
	if (uart_esp32_async_rx_reload(dev, data->async.rx_buf, data->async.rx_len) != 0) {
		/* Stop work releases the queued buffer without reporting any data. */
		data->async.rx_buf = NULL;
		return;
	}

	data->async.rx_next_buf = NULL;
	data->async.rx_next_len = 0U;
	uart_esp32_async_timer_start(&data->async.rx_timeout_work, data->async.rx_timeout);
}

static void IRAM_ATTR uart_esp32_dma_rx_done(const struct device *dma_dev, void *user_data,
					     uint32_t channel, int status)
{
	const struct device *uart_dev = user_data;
	struct uart_esp32_data *data = uart_dev->data;
	struct uart_event evt = {0};
	uint8_t *done_buf;
	size_t done_offset;
	size_t done_counter;
	uint32_t generation;
	unsigned int key = irq_lock();

	if (status == DMA_STATUS_BLOCK || data->async.rx_buf == NULL || data->async.rx_len == 0U) {
		goto unlock;
	}

	k_work_cancel_delayable(&data->async.rx_timeout_work);
	data->async.rx_counter = uart_esp32_async_rx_position(uart_dev);
	if (data->async.rx_stopping) {
		goto unlock;
	}

	if (data->async.rx_counter < data->async.rx_len &&
	    data->async.rx_timeout == SYS_FOREVER_US) {
		uart_esp32_async_rx_reload(uart_dev, data->async.rx_buf + data->async.rx_counter,
					  data->async.rx_len - data->async.rx_counter);
		goto unlock;
	}

	done_buf = data->async.rx_buf;
	done_offset = data->async.rx_offset;
	done_counter = data->async.rx_counter;

	/* Keep rx_len nonzero while callbacks can still supply a successor. */
	data->async.rx_buf = NULL;
	data->async.rx_offset = 0U;
	data->async.rx_counter = 0U;
	if (data->async.rx_next_buf != NULL) {
		uart_esp32_async_rx_start_next(uart_dev);
	}
	generation = data->async.rx_generation;

	if (done_offset < done_counter) {
		evt.type = UART_RX_RDY;
		evt.data.rx.buf = done_buf;
		evt.data.rx.len = done_counter - done_offset;
		evt.data.rx.offset = done_offset;
		if (data->async.cb) {
			data->async.cb(uart_dev, &evt, data->async.user_data);
		}
	}

	evt.type = UART_RX_BUF_RELEASED;
	evt.data.rx_buf.buf = done_buf;
	if (data->async.cb) {
		data->async.cb(uart_dev, &evt, data->async.user_data);
	}
	if (data->async.rx_generation != generation || data->async.rx_stopping) {
		goto unlock;
	}

	if (data->async.rx_buf == NULL) {
		if (data->async.rx_next_buf == NULL && data->async.cb != NULL) {
			evt.type = UART_RX_BUF_REQUEST;
			data->async.cb(uart_dev, &evt, data->async.user_data);
			if (data->async.rx_generation != generation || data->async.rx_stopping) {
				goto unlock;
			}
		}
		if (data->async.rx_next_buf != NULL) {
			uart_esp32_async_rx_start_next(uart_dev);
		}
	}

	if (data->async.rx_buf != NULL) {
		evt.type = UART_RX_BUF_REQUEST;
	} else if (!data->async.rx_stopping) {
		uart_esp32_async_save_rx_err(data);
		data->async.rx_len = 0U;
		uart_esp32_irq_rx_disable(uart_dev);
		k_work_cancel_delayable(&data->async.rx_stop_work);
		k_work_cancel_delayable(&data->async.rx_timeout_work);
#ifdef CONFIG_PM
		uart_esp32_pm_policy_state_lock_put(uart_dev, RX_INT);
#endif
		evt.type = UART_RX_DISABLED;
	} else {
		goto unlock;
	}

	if (data->async.cb) {
		data->async.cb(uart_dev, &evt, data->async.user_data);
	}

unlock:
	irq_unlock(key);
}

static void IRAM_ATTR uart_esp32_dma_tx_done(const struct device *dma_dev, void *user_data,
					     uint32_t channel, int status)
{
	const struct device *uart_dev = user_data;
	struct uart_esp32_data *data = uart_dev->data;

	/* The tail of the buffer is still in the TX FIFO: UART_TX_DONE is
	 * reported from the ISR once the transmitter goes idle.
	 */
	uart_hal_ena_intr_mask(&data->hal, UART_INTR_TX_DONE);
}

static int uart_esp32_async_tx_abort(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_esp32_config *config = dev->config;
	struct uart_esp32_data *data = dev->data;
	struct dma_status dma_status = {0};
	struct uart_event evt = {0};
	size_t tx_sent;
	int err = 0;
	unsigned int key = irq_lock();

	k_work_cancel_delayable(&data->async.tx_timeout_work);

	/*
	 * Get actual transferred bytes from DMA status before stopping.
	 * This tells us how many bytes were actually sent before the abort.
	 */
	if (dma_get_status(config->dma_dev, config->tx_dma_channel, &dma_status) == 0) {
		tx_sent = dma_status.total_copied;
	} else {
		tx_sent = data->async.tx_len;
	}

	err = dma_stop(config->dma_dev, config->tx_dma_channel);
	if (err) {
		LOG_ERR("Error stopping Tx DMA (%d)", err);
		goto unlock;
	}

	uart_hal_disable_intr_mask(&data->hal, UART_INTR_TX_DONE);
	uart_hal_txfifo_rst(&data->hal);

	evt.type = UART_TX_ABORTED;
	evt.data.tx.buf = data->async.tx_buf;
	evt.data.tx.len = tx_sent;

	data->async.tx_buf = NULL;
	data->async.tx_len = 0U;

#ifdef CONFIG_PM
	uart_esp32_pm_policy_state_lock_put(dev, TX_DRAIN);
	uart_esp32_pm_policy_state_lock_put(dev, TX_ASYNC);
#endif

	if (data->async.cb) {
		data->async.cb(dev, &evt, data->async.user_data);
	}

unlock:
	irq_unlock(key);
	return err;
}

static void uart_esp32_async_tx_timeout(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct uart_esp32_async_data *async =
		CONTAINER_OF(dwork, struct uart_esp32_async_data, tx_timeout_work);
	struct uart_esp32_data *data = CONTAINER_OF(async, struct uart_esp32_data, async);

	uart_esp32_async_tx_abort(data->uart_dev);
}

static void uart_esp32_async_rx_stop(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct uart_esp32_async_data *async =
		CONTAINER_OF(dwork, struct uart_esp32_async_data, rx_stop_work);
	struct uart_esp32_data *data = CONTAINER_OF(async, struct uart_esp32_data, async);
	const struct device *dev = data->uart_dev;
	const struct uart_esp32_config *config = dev->config;
	unsigned int key = irq_lock();
	int err;
	struct uart_event evt = {0};

	if (!data->async.rx_stopping) {
		goto unlock;
	}

	if (data->async.rx_len == 0U) {
		data->async.rx_stopping = false;
		goto unlock;
	}

	err = dma_stop(config->dma_dev, config->rx_dma_channel);
	if (err) {
		LOG_ERR("Error stopping Rx DMA (%d)", err);
#ifdef CONFIG_PM
		uart_esp32_pm_policy_state_lock_put(dev, RX_INT);
#endif
		data->async.rx_stopping = false;
		goto unlock;
	}

#ifdef CONFIG_PM
	uart_esp32_pm_policy_state_lock_put(dev, RX_INT);
#endif
	data->async.rx_generation++;
	if (data->async.rx_buf != NULL) {
		size_t rx_count = MIN(data->async.rx_counter, data->async.rx_len);

		if (data->async.rx_offset < rx_count) {
			size_t length = rx_count - data->async.rx_offset;

			uart_esp32_async_rx_invd(data, data->async.rx_offset, length);

			evt.type = UART_RX_RDY;
			evt.data.rx.buf = data->async.rx_buf;
			evt.data.rx.len = length;
			evt.data.rx.offset = data->async.rx_offset;
			if (data->async.cb) {
				data->async.cb(dev, &evt, data->async.user_data);
			}
		}

		evt.type = UART_RX_BUF_RELEASED;
		evt.data.rx_buf.buf = data->async.rx_buf;
		if (data->async.cb) {
			data->async.cb(dev, &evt, data->async.user_data);
		}
	}

	data->async.rx_offset = 0;
	data->async.rx_counter = 0;
	data->async.rx_len = 0;
	data->async.rx_buf = NULL;

	/*Release next buffer*/
	if (data->async.rx_next_len) {
		evt.type = UART_RX_BUF_RELEASED;
		evt.data.rx_buf.buf = data->async.rx_next_buf;
		if (data->async.cb) {
			data->async.cb(dev, &evt, data->async.user_data);
		}

		data->async.rx_next_len = 0;
		data->async.rx_next_buf = NULL;
	}

	uart_esp32_async_save_rx_err(data);
	data->async.rx_stopping = false;
	evt.type = UART_RX_DISABLED;
	if (data->async.cb) {
		data->async.cb(dev, &evt, data->async.user_data);
	}

unlock:
	irq_unlock(key);
}

static void uart_esp32_async_rx_timeout(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct uart_esp32_async_data *async =
		CONTAINER_OF(dwork, struct uart_esp32_async_data, rx_timeout_work);
	struct uart_esp32_data *data = CONTAINER_OF(async, struct uart_esp32_data, async);
	const struct uart_esp32_config *config = data->uart_dev->config;
	struct dma_status dma_status = {0};
	struct uart_event evt = {0};
	uint8_t *snapshot_buf = data->async.rx_buf;
	uint32_t snapshot_generation = data->async.rx_generation;
	size_t rx_count;
	unsigned int key;

	if (dma_get_status(config->dma_dev, config->rx_dma_channel, &dma_status) == 0) {
		rx_count = dma_status.total_copied;
	} else {
		/* Fallback to rx_counter if DMA status unavailable */
		rx_count = data->async.rx_counter;
	}

	key = irq_lock();

	/*
	 * This work may have been scheduled for a previous buffer and run after
	 * the DMA completion released it or the consumer re-armed. A running
	 * work item cannot be cancelled, so drop it when the session moved on.
	 */
	if (data->async.rx_generation != snapshot_generation ||
	    data->async.rx_buf != snapshot_buf || data->async.rx_buf == NULL ||
	    data->async.rx_len == 0U || data->async.rx_stopping) {
		irq_unlock(key);
		return;
	}

	if (rx_count > data->async.rx_len) {
		rx_count = data->async.rx_len;
	}

	/* The timeout is an inactivity period: only report once the count has
	 * stopped moving, and give the data another interval otherwise.
	 */
	if (rx_count != data->async.rx_counter) {
		data->async.rx_counter = rx_count;
		uart_esp32_async_timer_start(&data->async.rx_timeout_work, data->async.rx_timeout);
		irq_unlock(key);
		return;
	}

	if (rx_count > data->async.rx_offset) {
		size_t length = rx_count - data->async.rx_offset;

		uart_esp32_async_rx_invd(data, data->async.rx_offset, length);

		evt.type = UART_RX_RDY;
		evt.data.rx.buf = data->async.rx_buf;
		evt.data.rx.len = length;
		evt.data.rx.offset = data->async.rx_offset;
		data->async.rx_offset = rx_count;
		if (data->async.cb) {
			data->async.cb(data->uart_dev, &evt, data->async.user_data);
		}
		if (data->async.rx_generation != snapshot_generation || data->async.rx_stopping) {
			irq_unlock(key);
			return;
		}
	}

	uart_esp32_async_timer_start(&data->async.rx_timeout_work, data->async.rx_timeout);
	irq_unlock(key);
}

static int uart_esp32_async_callback_set(const struct device *dev, uart_callback_t callback,
					 void *user_data)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_esp32_data *data = dev->data;

	if (!callback) {
		return -EINVAL;
	}

	data->async.cb = callback;
	data->async.user_data = user_data;

#if defined(CONFIG_UART_EXCLUSIVE_API_CALLBACKS)
	data->irq_cb = NULL;
	data->irq_cb_data = NULL;
#endif

	return 0;
}

static bool uart_esp32_tx_dma_capable(const uint8_t *buf)
{
	if (esp_ptr_dma_capable(buf)) {
		return true;
	}

#if defined(CONFIG_SOC_FAMILY_ESPRESSIF_SPIRAM)
	if (esp_ptr_dma_ext_capable(buf)) {
		return true;
	}
#endif

#if defined(SOC_DMA_CAN_ACCESS_FLASH)
	if (esp_ptr_in_drom(buf)) {
		return true;
	}
#endif

	return false;
}

static int uart_esp32_async_tx(const struct device *dev, const uint8_t *buf, size_t len,
			       int32_t timeout)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_esp32_config *config = dev->config;
	struct uart_esp32_data *data = dev->data;
	struct dma_status dma_status = {0};
	uart_hw_flowcontrol_t hw_flow;
	int err = 0;
	unsigned int key = irq_lock();

	if (config->tx_dma_channel == 0xFF) {
		LOG_ERR("Tx DMA channel is not configured");
		err = -ENOTSUP;
		goto unlock;
	}

	if (len == 0U) {
		err = -EINVAL;
		goto unlock;
	}

	if (data->async.tx_len != 0U) {
		err = -EBUSY;
		goto unlock;
	}

	if (!uart_esp32_tx_dma_capable(buf)) {
		LOG_ERR("Tx buffer not in DMA capable memory: %p", buf);
		err = -ENOTSUP;
		goto unlock;
	}

	err = dma_get_status(config->dma_dev, config->tx_dma_channel, &dma_status);
	if (err) {
		LOG_ERR("Unable to get Tx status (%d)", err);
		goto unlock;
	}

	if (dma_status.busy) {
		LOG_ERR("Tx DMA Channel is busy");
		err = -EBUSY;
		goto unlock;
	}

	if (data->async.tx_dma_configured) {
		err = dma_reload(config->dma_dev, config->tx_dma_channel, (uint32_t)buf, 0, len);
	} else {
		struct dma_block_config dma_blk = {
			.block_size = len,
			.source_address = (uint32_t)buf,
		};
		struct dma_config dma_cfg = {
			.channel_direction = MEMORY_TO_PERIPHERAL,
			.dma_callback = uart_esp32_dma_tx_done,
			.user_data = (void *)dev,
			.dma_slot = ESP_GDMA_TRIG_PERIPH_UHCI0,
			.block_count = 1,
			.head_block = &dma_blk,
		};

		err = dma_config(config->dma_dev, config->tx_dma_channel, &dma_cfg);
		data->async.tx_dma_configured = (err == 0);
	}
	if (err != 0) {
		LOG_ERR("Error preparing Tx DMA (%d)", err);
		goto unlock;
	}

	data->async.tx_buf = buf;
	data->async.tx_len = len;

	uart_hal_get_hw_flow_ctrl(&data->hal, &hw_flow);
	if (hw_flow == UART_HW_FLOWCTRL_CTS_RTS) {
		uart_esp32_async_timer_start(&data->async.tx_timeout_work, timeout);
	}

#ifdef CONFIG_PM
	uart_esp32_pm_policy_state_lock_get(dev, TX_ASYNC);
#endif

	uart_hal_clr_intsts_mask(&data->hal, UART_INTR_TX_DONE);

	err = dma_start(config->dma_dev, config->tx_dma_channel);
	if (err) {
		LOG_ERR("Error starting Tx DMA (%d)", err);
		k_work_cancel_delayable(&data->async.tx_timeout_work);
#ifdef CONFIG_PM
		uart_esp32_pm_policy_state_lock_put(dev, TX_ASYNC);
#endif
		data->async.tx_buf = NULL;
		data->async.tx_len = 0U;
		goto unlock;
	}

unlock:
	irq_unlock(key);
	return err;
}

static int uart_esp32_async_rx_enable(const struct device *dev, uint8_t *buf, size_t len,
				      int32_t timeout)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_esp32_config *config = dev->config;
	struct uart_esp32_data *data = dev->data;
	struct dma_config dma_cfg = {0};
	struct dma_block_config dma_blk = {0};
	struct dma_status dma_status = {0};
	int err = 0;
	struct uart_event evt = {0};
	soc_module_clk_t src_clk;
	uint32_t sclk_freq = 0U;
	uint32_t baud = 0U;

	if (config->rx_dma_channel == 0xFF) {
		LOG_ERR("Rx DMA channel is not configured");
		return -ENOTSUP;
	}

	if (buf == NULL || len == 0U || len > UHCI_LL_MAX_RECEIVE_PACKET_THRESHOLD) {
		LOG_ERR("Invalid Rx buffer or length");
		return -EINVAL;
	}

	err = dma_get_status(config->dma_dev, config->rx_dma_channel, &dma_status);
	if (err) {
		LOG_ERR("Unable to get Rx status (%d)", err);
		return err;
	}

	unsigned int key = irq_lock();

	if (dma_status.busy || data->async.rx_len != 0U || data->async.rx_stopping) {
		LOG_ERR("Rx DMA Channel is busy");
		err = -EBUSY;
		goto unlock;
	}

	data->async.rx_buf = buf;
	data->async.rx_len = len;
	data->async.rx_timeout = timeout;
	/*
	 * A new session starts a new buffer from the beginning: a prefix
	 * reported by the idle-timeout path for the previous buffer must not
	 * leak into this one, and any work still scheduled for the previous
	 * buffer must be invalidated.
	 */
	data->async.rx_offset = 0;
	data->async.rx_counter = 0;
	data->async.rx_generation++;

	dma_cfg.channel_direction = PERIPHERAL_TO_MEMORY;
	dma_cfg.dma_callback = uart_esp32_dma_rx_done;
	dma_cfg.user_data = (void *)dev;
	dma_cfg.dma_slot = ESP_GDMA_TRIG_PERIPH_UHCI0;
	dma_cfg.block_count = 1;
	dma_cfg.head_block = &dma_blk;
	dma_blk.block_size = len;
	dma_blk.dest_address = (uint32_t)data->async.rx_buf;

	err = dma_config(config->dma_dev, config->rx_dma_channel, &dma_cfg);
	if (err) {
		LOG_ERR("Error configuring Rx DMA (%d)", err);
		data->async.rx_buf = NULL;
		data->async.rx_len = 0U;
		goto unlock;
	}

	uart_ll_set_rx_idle_thr(data->hal.dev, UART_RX_IDLE_THRESH);

	uart_hal_get_sclk(&data->hal, &src_clk);
	esp_clk_tree_src_get_freq_hz(src_clk, ESP_CLK_TREE_SRC_FREQ_PRECISION_CACHED, &sclk_freq);
	uart_hal_get_baudrate(&data->hal, &baud, sclk_freq);
	/* Stop idle period plus two maximum-length frames */
	data->async.rx_stop_delay_us = 0U;
	if (baud != 0U) {
		data->async.rx_stop_delay_us = DIV_ROUND_UP(
			(UART_RX_STOP_THRESH + 2U * UART_MAX_FRAME_BITS) * USEC_PER_SEC, baud);
	}
	data->async.rx_stopping = false;

	uart_hal_rxfifo_rst(&data->hal);
	uart_hal_clr_intsts_mask(&data->hal, UART_ESP32_RX_ERR_INTR_MASK);

#ifdef CONFIG_PM
	uart_esp32_pm_policy_state_lock_get(dev, RX_INT);
#endif
	uart_esp32_async_timer_start(&data->async.rx_timeout_work, timeout);

	uhci_ll_rx_set_packet_threshold(data->uhci_dev, len);

	/*
	 * Configure UHCI EOF mode based on timeout setting.
	 * For SYS_FOREVER_US, only use length-based EOF to avoid spurious
	 * callbacks when UART goes idle before buffer is full.
	 * For other timeouts, also enable idle-based EOF.
	 * Note: Direct register access needed because uhci_ll_rx_set_eof_mode
	 * only enables bits, it cannot clear them.
	 */
	if (timeout == SYS_FOREVER_US) {
		data->uhci_dev->conf0.len_eof_en = 1;
		data->uhci_dev->conf0.uart_idle_eof_en = 0;
	} else {
		data->uhci_dev->conf0.len_eof_en = 1;
		data->uhci_dev->conf0.uart_idle_eof_en = 1;
	}

	err = dma_start(config->dma_dev, config->rx_dma_channel);
	if (err) {
		LOG_ERR("Error starting Rx DMA (%d)", err);
#ifdef CONFIG_PM
		uart_esp32_pm_policy_state_lock_put(dev, RX_INT);
#endif
		k_work_cancel_delayable(&data->async.rx_timeout_work);
		data->async.rx_buf = NULL;
		data->async.rx_len = 0U;
		goto unlock;
	}

	/**
	 * Request next buffer
	 */
	evt.type = UART_RX_BUF_REQUEST;
	if (data->async.cb) {
		data->async.cb(dev, &evt, data->async.user_data);
	}

unlock:
	irq_unlock(key);
	return err;
}

static int uart_esp32_async_rx_buf_rsp(const struct device *dev, uint8_t *buf, size_t len)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_esp32_data *data = dev->data;
	unsigned int key;
	int err = 0;

	if (buf == NULL || len == 0U || len > UHCI_LL_MAX_RECEIVE_PACKET_THRESHOLD) {
		return -EINVAL;
	}

	key = irq_lock();
	if (data->async.rx_len == 0U || data->async.rx_stopping) {
		err = -EACCES;
	} else if (data->async.rx_next_buf != NULL) {
		err = -EBUSY;
	} else {
		data->async.rx_next_buf = buf;
		data->async.rx_next_len = len;
	}
	irq_unlock(key);

	return err;
}

static int uart_esp32_async_rx_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_esp32_data *data = dev->data;
	unsigned int key = irq_lock();
	int err = 0;

	if (!data->async.rx_len || data->async.rx_stopping) {
		err = -EINVAL;
		goto unlock;
	}

	k_work_cancel_delayable(&data->async.rx_timeout_work);
	uart_esp32_irq_rx_disable(dev);

	/* Let a short idle EOF flush the bytes held by UHCI, then stop */
	uart_ll_set_rx_idle_thr(data->hal.dev, UART_RX_STOP_THRESH);
	data->uhci_dev->conf0.uart_idle_eof_en = 1;
	data->async.rx_stopping = true;
	k_work_reschedule(&data->async.rx_stop_work, K_USEC(data->async.rx_stop_delay_us));

unlock:
	irq_unlock(key);
	return err;
}

#endif /* CONFIG_UART_ASYNC_API */

#if UART_SLEEP_RETENTION_ENABLED
static esp_err_t uart_create_sleep_retention_cb(void *arg)
{
	int port = (int)(uintptr_t)arg;
	sleep_retention_module_t module = uart_reg_retention_info[port].module;
	/*
	 * Disable RX SCLK at PRI_0 on wake so an unrouted RX input does not
	 * shift a 0x00 break into RXFIFO before restore; the PRI_7 retention
	 * scheduled below re-enables it after the GPIO matrix is restored.
	 */
	const sleep_retention_entries_config_t rx_clk_gate[] = {
		{
			.config = REGDMA_LINK_WRITE_INIT(REGDMA_UART_LINK(0x03),
							 UART_CLK_CONF_REG(port), 0,
							 UART_RX_SCLK_EN_M, 1, 0),
			.owner = uart_reg_retention_info[port].regdma_entry_array[0].owner,
		},
	};
	esp_err_t err = sleep_retention_entries_create(rx_clk_gate, ARRAY_SIZE(rx_clk_gate),
						       REGDMA_LINK_PRI_SYS_CLK, module);

	if (err != ESP_OK) {
		return err;
	}

	return sleep_retention_entries_create(uart_reg_retention_info[port].regdma_entry_array,
					      uart_reg_retention_info[port].array_size,
					      REGDMA_LINK_PRI_UART, module);
}

static void uart_esp32_sleep_retention_init(int port)
{
	if (port == CONFIG_SOC_FAMILY_ESPRESSIF_CONSOLE_UART_NUM) {
		return;
	}

	sleep_retention_module_t module = uart_reg_retention_info[port].module;
	sleep_retention_module_init_param_t init_param = {
		.cbs = {.create = {.handle = uart_create_sleep_retention_cb,
				   .arg = (void *)(uintptr_t)port}},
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
		LOG_WRN("UART%d sleep retention init failed (%d)", port, err);
	}
}
#endif

#if CONFIG_UART_ASYNC_API
static void uart_esp32_uhci_hw_init(const struct device *dev)
{
	struct uart_esp32_data *data = dev->data;
	const struct uart_esp32_config *config = dev->config;

	uhci_ll_init(data->uhci_dev);
	uhci_ll_rx_set_eof_mode(data->uhci_dev, UHCI_RX_IDLE_EOF | UHCI_RX_LEN_EOF);

	/*
	 * Clear the escape_conf reset defaults (all bits 1) first, then
	 * enable the C0 and DB escape pairs together as SLIP requires.
	 */
	data->uhci_dev->escape_conf.val = 0;
	data->uhci_dev->escape_conf.tx_c0_esc_en = config->uhci_slip_tx ? 1 : 0;
	data->uhci_dev->escape_conf.tx_db_esc_en = config->uhci_slip_tx ? 1 : 0;
	data->uhci_dev->escape_conf.rx_c0_esc_en = config->uhci_slip_rx ? 1 : 0;
	data->uhci_dev->escape_conf.rx_db_esc_en = config->uhci_slip_rx ? 1 : 0;

	uhci_ll_attach_uart_port(data->uhci_dev, uart_hal_get_port_num(&data->hal));
}
#endif

static int uart_esp32_pm_action(const struct device *dev, enum pm_device_action action)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_esp32_config *config = dev->config;
	int ret;

	switch (action) {
	case PM_DEVICE_ACTION_RESUME:
#if CONFIG_UART_ASYNC_API && CONFIG_SOC_FAMILY_ESPRESSIF_PM_POWER_DOWN_PERIPHERAL_IN_LIGHT_SLEEP
		/*
		 * UHCI has no sleep-retention link and is reset when the peripheral
		 * power domain is powered down. Re-apply configuration on wake.
		 */
		if (config->dma_dev != NULL) {
			struct uart_esp32_data *data = dev->data;

			data->async.tx_dma_configured = false;
			uart_esp32_uhci_hw_init(dev);
		}
#endif
		break;

	case PM_DEVICE_ACTION_SUSPEND:
		break;

	case PM_DEVICE_ACTION_TURN_ON:

		ret = pinctrl_apply_state(config->pcfg, PINCTRL_STATE_DEFAULT);
		if (ret) {
			LOG_ERR("Failed to configure UART pins (%d)", ret);
			return ret;
		}

#if UART_SLEEP_RETENTION_ENABLED
		struct uart_esp32_data *data = dev->data;

		uart_esp32_sleep_retention_init(uart_hal_get_port_num(&data->hal));
#endif
		break;

	case PM_DEVICE_ACTION_TURN_OFF:
		break;

	default:
		return -ENOTSUP;
	}

	return 0;
}

static int uart_esp32_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	int ret;
	struct uart_esp32_data *data = dev->data;
	const struct uart_esp32_config *config = dev->config;

	ret = pm_device_driver_init(dev, uart_esp32_pm_action);
	if (ret < 0) {
		return ret;
	}

	if (!device_is_ready(config->clock_dev)) {
		return -ENODEV;
	}

	clock_control_on(config->clock_dev, config->clock_subsys);
	uart_ll_sclk_enable(data->hal.dev);

	ret = uart_esp32_configure(dev, &data->uart_config);
	if (ret < 0) {
		LOG_ERR("Error configuring UART (%d)", ret);
		return ret;
	}

#if CONFIG_UART_INTERRUPT_DRIVEN || CONFIG_UART_ASYNC_API || CONFIG_PM
	ret = esp_intr_alloc(config->irq_source,
			     ESP_PRIO_TO_FLAGS(config->irq_priority) |
				     ESP_INT_FLAGS_CHECK(config->irq_flags) | ESP_INTR_FLAG_IRAM,
			     (intr_handler_t)uart_esp32_isr, (void *)dev, NULL);
	if (ret < 0) {
		LOG_ERR("Error allocating UART interrupt (%d)", ret);
		return ret;
	}
#endif
#if CONFIG_UART_ASYNC_API
	if (config->dma_dev) {
		if (!device_is_ready(config->dma_dev)) {
			LOG_ERR("DMA device is not ready");
			return -ENODEV;
		}

		clock_control_on(config->clock_dev, (clock_control_subsys_t)ESP32_UHCI0_MODULE);
		uart_esp32_uhci_hw_init(dev);
		data->uart_dev = dev;

		k_work_init_delayable(&data->async.tx_timeout_work, uart_esp32_async_tx_timeout);
		k_work_init_delayable(&data->async.rx_timeout_work, uart_esp32_async_rx_timeout);
		k_work_init_delayable(&data->async.rx_stop_work, uart_esp32_async_rx_stop);
	}
#endif
	return 0;
}

static DEVICE_API(uart, uart_esp32_api) = {
	.poll_in = uart_esp32_poll_in,
	.poll_out = uart_esp32_poll_out,
	.err_check = uart_esp32_err_check,
#ifdef CONFIG_UART_USE_RUNTIME_CONFIGURE
	.configure = uart_esp32_configure,
	.config_get = uart_esp32_config_get,
#endif
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	.fifo_fill = uart_esp32_fifo_fill,
	.fifo_read = uart_esp32_fifo_read,
	.irq_tx_enable = uart_esp32_irq_tx_enable,
	.irq_tx_disable = uart_esp32_irq_tx_disable,
	.irq_tx_ready = uart_esp32_irq_tx_ready,
	.irq_rx_enable = uart_esp32_irq_rx_enable,
	.irq_rx_disable = uart_esp32_irq_rx_disable,
	.irq_tx_complete = uart_esp32_irq_tx_complete,
	.irq_rx_ready = uart_esp32_irq_rx_ready,
	.irq_err_enable = uart_esp32_irq_err_enable,
	.irq_err_disable = uart_esp32_irq_err_disable,
	.irq_is_pending = uart_esp32_irq_is_pending,
	.irq_update = uart_esp32_irq_update,
	.irq_callback_set = uart_esp32_irq_callback_set,
#endif /* CONFIG_UART_INTERRUPT_DRIVEN */
#if CONFIG_UART_ASYNC_API
	.callback_set = uart_esp32_async_callback_set,
	.tx = uart_esp32_async_tx,
	.tx_abort = uart_esp32_async_tx_abort,
	.rx_enable = uart_esp32_async_rx_enable,
	.rx_buf_rsp = uart_esp32_async_rx_buf_rsp,
	.rx_disable = uart_esp32_async_rx_disable,
#endif /*CONFIG_UART_ASYNC_API*/
};

#if CONFIG_UART_ASYNC_API
#define ESP_UART_DMA_INIT(n)                                                                       \
	.dma_dev = ESP32_DT_INST_DMA_CTLR(n, tx),                                                  \
	.tx_dma_channel = ESP32_DT_INST_DMA_CELL(n, tx, channel),                                  \
	.rx_dma_channel = ESP32_DT_INST_DMA_CELL(n, rx, channel),                                  \
	.uhci_slip_tx = DT_INST_PROP_OR(n, uhci_slip_tx, false),                                   \
	.uhci_slip_rx = DT_INST_PROP_OR(n, uhci_slip_rx, false)

#define ESP_UART_UHCI_INIT(n)                                                                      \
	.uhci_dev = COND_CODE_1(DT_INST_NODE_HAS_PROP(n, dmas), (&UHCI0), (NULL))

#else
#define ESP_UART_DMA_INIT(n)
#define ESP_UART_UHCI_INIT(n)
#endif

#define ESP_UART_RX_FIFO_THRESH(idx)                                                               \
	DT_INST_PROP_OR(idx, rx_fifo_threshold, CONFIG_UART_ESP32_RX_FIFO_THRESH)
#define ESP_UART_TX_FIFO_THRESH(idx)                                                               \
	DT_INST_PROP_OR(idx, tx_fifo_threshold, CONFIG_UART_ESP32_TX_FIFO_THRESH)

#define ESP32_UART_INIT(idx)                                                                       \
                                                                                                   \
	PINCTRL_DT_INST_DEFINE(idx);                                                               \
                                                                                                   \
	static const DRAM_ATTR struct uart_esp32_config uart_esp32_cfg_port_##idx = {              \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(idx)),                              \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(idx),                                       \
		.clock_subsys = (clock_control_subsys_t)DT_INST_CLOCKS_CELL(idx, offset),          \
		.irq_source = DT_INST_IRQ_BY_IDX(idx, 0, irq),                                     \
		.irq_priority = DT_INST_IRQ_BY_IDX(idx, 0, priority),                              \
		.irq_flags = DT_INST_IRQ_BY_IDX(idx, 0, flags),                                    \
		.tx_invert = DT_INST_PROP_OR(idx, tx_invert, false),                               \
		.rx_invert = DT_INST_PROP_OR(idx, rx_invert, false),                               \
		.rx_fifo_thresh = ESP_UART_RX_FIFO_THRESH(idx),                                    \
		.tx_fifo_thresh = ESP_UART_TX_FIFO_THRESH(idx),                                    \
		.rx_timeout = DT_INST_PROP(idx, rx_timeout),                                       \
		ESP_UART_DMA_INIT(idx)};                                                           \
                                                                                                   \
	static struct uart_esp32_data uart_esp32_data_##idx = {                                    \
		.uart_config = {                                                                   \
			.baudrate = DT_INST_PROP(idx, current_speed),                              \
			.parity = DT_INST_ENUM_IDX(idx, parity),                                   \
			.stop_bits = DT_INST_ENUM_IDX(idx, stop_bits),                             \
			.data_bits = DT_INST_ENUM_IDX(idx, data_bits),                             \
			.flow_ctrl = MAX(COND_CODE_1(DT_INST_PROP(idx, hw_rs485_hd_mode),          \
							     (UART_CFG_FLOW_CTRL_RS485),           \
							     (UART_CFG_FLOW_CTRL_NONE)),           \
				 COND_CODE_1(DT_INST_PROP(idx, hw_flow_control),   \
							     (UART_CFG_FLOW_CTRL_RTS_CTS),         \
							     (UART_CFG_FLOW_CTRL_NONE)))},         \
				.hal =                                                             \
					{                                                          \
						.dev = (uart_dev_t *)DT_INST_REG_ADDR(idx),        \
					},                                                         \
				ESP_UART_UHCI_INIT(idx)};                                          \
                                                                                                   \
	PM_DEVICE_DT_INST_DEFINE(idx, uart_esp32_pm_action);                                       \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(idx, uart_esp32_init, PM_DEVICE_DT_INST_GET(idx),                    \
			      &uart_esp32_data_##idx, &uart_esp32_cfg_port_##idx, PRE_KERNEL_1,    \
			      CONFIG_SERIAL_INIT_PRIORITY, &uart_esp32_api);

DT_INST_FOREACH_STATUS_OKAY(ESP32_UART_INIT);

#if defined(CONFIG_PM)
/*
 * GPIO driver enables sleep pin isolate function at init, after UART runs.
 * In order to properly exclude the UART pins from this functionality,
 * we need to run switch disable after GPIO init, so at POST_KERNEL.
 */
static void uart_esp32_sleep_switch_dis(const struct pinctrl_dev_config *pcfg)
{
	const struct pinctrl_state *state;
	gpio_hal_context_t gpio_hal = {.dev = GPIO_HAL_GET_HW(GPIO_PORT_0)};

	if (pinctrl_lookup_state(pcfg, PINCTRL_STATE_DEFAULT, &state) < 0) {
		return;
	}

	for (uint8_t i = 0; i < state->pin_cnt; i++) {
		uint32_t pin = ESP32_PIN_NUM(state->pins[i].pinmux);

		gpio_hal_sleep_sel_dis(&gpio_hal, pin);
#if UART_TOP_PD_PIN_RESERVE
		/* Soft isolation skips reserved pins, which keeps RX from sampling a break. */
		esp_gpio_reserve(BIT64(pin));
#endif
	}
}

#define UART_ESP32_SLEEP_SWITCH_DIS(inst)                                                          \
	uart_esp32_sleep_switch_dis(PINCTRL_DT_INST_DEV_CONFIG_GET(inst));

static int uart_esp32_sleep_switch_init(void)
{
	DT_INST_FOREACH_STATUS_OKAY(UART_ESP32_SLEEP_SWITCH_DIS);

	return 0;
}

BUILD_ASSERT(CONFIG_SERIAL_INIT_PRIORITY > CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
	     "UART sleep switch must run after GPIO init");

SYS_INIT(uart_esp32_sleep_switch_init, POST_KERNEL, CONFIG_SERIAL_INIT_PRIORITY);
#endif
